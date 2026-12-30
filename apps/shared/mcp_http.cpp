// Stateless Streamable HTTP for the read-only receive service. One request per
// connection. Only the separate hosted connector has browser authorization routes.
#include "mcp_http.hpp"
#include "mcp_claude.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#ifndef __APPLE__
#include <sys/random.h>
#endif
#endif

namespace nbtv::mcp {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using View = std::string_view;
constexpr unsigned max_clients = 8;
constexpr size_t max_headers = 16 * 1024;
constexpr size_t max_body = 64 * 1024;
constexpr size_t max_response = 1024 * 1024;
constexpr char hex[] = "0123456789abcdef";

#ifdef _WIN32
using Handle = SOCKET;
constexpr Handle invalid = INVALID_SOCKET;
struct Winsock {
    WSADATA data{};
    bool ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    ~Winsock() { if (ready) WSACleanup(); }
};
bool retry() {
    const int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINTR;
}
#else
using Handle = int;
constexpr Handle invalid = -1;
bool retry() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
#endif

struct Socket {
    Handle fd;
    explicit Socket(Handle h) : fd(h) {}
    Socket(Socket&& other) noexcept : fd(std::exchange(other.fd, invalid)) {}
    ~Socket() {
        if (fd == invalid) return;
#ifdef _WIN32
        closesocket(fd);
#else
        ::close(fd);
#endif
    }

    bool option(int name) const {
        const int yes = 1;
        return setsockopt(fd, SOL_SOCKET, name, reinterpret_cast<const char*>(&yes), sizeof yes) == 0;
    }

    bool configure() const {
        if (fd == invalid) return false;
#ifdef _WIN32
        u_long nonblocking = 1;
        return SetHandleInformation(reinterpret_cast<HANDLE>(fd), HANDLE_FLAG_INHERIT, 0) &&
               ioctlsocket(fd, FIONBIO, &nonblocking) == 0;
#else
#ifdef __APPLE__
        if (!option(SO_NOSIGPIPE)) return false;
#endif
        return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && fcntl(fd, F_SETFL, O_NONBLOCK) == 0;
#endif
    }

    bool open(uint16_t port) {
        fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (!configure()) return false;
#ifdef _WIN32
        if (!option(SO_EXCLUSIVEADDRUSE)) return false;
#else
        if (!option(SO_REUSEADDR)) return false;
#endif
        sockaddr_in address{};
#ifdef __APPLE__
        address.sin_len = sizeof address;
#endif
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        return ::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0 &&
               ::listen(fd, max_clients) == 0;
    }
};

std::string lower(View text) {
    std::string result(text);
    for (auto& c : result) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return result;
}

View trim(View value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
    return value;
}

bool valid_token(View token) {
    return token.size() == 64 && token.find_first_not_of(hex) == View::npos;
}

bool authorized(View value, View token) {
    if (lower(value.substr(0, 7)) != "bearer ") return false;
    value = trim(value.substr(7));
    if (value.size() != token.size()) return false;
    // Fixed-length credentials. Always visit every byte, even on a mismatch.
    volatile unsigned difference = 0;
    for (size_t i = 0; i < token.size(); ++i)
        difference = difference | static_cast<unsigned char>(token[i] ^ value[i]);
    return difference == 0;
}

bool tailscale_name(View name) {
    if (name.size() > 253 || !name.ends_with(".ts.net")) return false;
    while (!name.empty()) {
        const auto end = name.find('.');
        const auto label = name.substr(0, end);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-' ||
            label.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != View::npos) return false;
        if (end == View::npos) break;
        name.remove_prefix(end + 1);
    }
    return true;
}

// Tailscale Serve forwards the original Host. Never infer identity or origin
// from X-Forwarded-* or from Tailscale identity headers supplied by the peer.
bool allowed_host(const std::string& host, const std::string& origin, uint16_t port) {
    const auto colon = host.find(':');
    const auto name = View(host).substr(0, colon);
    const bool local = name == "127.0.0.1" || name == "localhost";
    if (!local && !tailscale_name(name)) return false;
    if (colon != View::npos) {
        const auto suffix = View(host).substr(colon + 1);
        uint16_t value = 0;
        const auto end = suffix.data() + suffix.size();
        auto parsed = std::from_chars(suffix.data(), end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end || !value || (local && value != port)) return false;
    }
    return origin.empty() || origin == (local ? "http://" : "https://") + host;
}

bool json_type(View type) {
    const auto separator = type.find(';');
    if (lower(trim(type.substr(0, separator))) != "application/json") return false;
    if (separator == View::npos) return true;
    const auto param = trim(type.substr(separator + 1));
    const auto equals = param.find('=');
    if (equals == View::npos || lower(trim(param.substr(0, equals))) != "charset") return false;
    const auto charset = lower(trim(param.substr(equals + 1)));
    return charset == "utf-8" || charset == "\"utf-8\"";
}

constexpr View bad_request = "400 Bad Request";
constexpr View forbidden = "403 Forbidden";

bool field_name(View name) {
    return !name.empty() && name.find_first_not_of(
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!#$%&'*+-.^_`|~") == View::npos;
}

// Keep only a phase number. Never retain a URL, query, cookie or credential.
int claude_phase(View target) {
    const auto path = target.substr(0, target.find('?'));
    if (path == "/mcp") return 1;
    if (path == "/.well-known/oauth-protected-resource/mcp" ||
        path == "/.well-known/oauth-protected-resource" ||
        path == "/.well-known/oauth-authorization-server") return 2;
    if (path == "/register") return 3;
    if (path == "/authorize") return 4;
    if (path == "/token") return 5;
    return 0;
}

// Parse only a bounded CRLF header block. A single decimal Content-Length is
// the only supported framing. No continuation lines or ambiguous duplicates.
View parse(View headers, uint16_t port, View token, size_t& length, HttpHeaders& metadata,
           const ClaudeAuthorization* claude, WebRequest& web, std::string& extra, std::string& bearer,
           int& phase) {
    auto line = [](View& text) {
        const auto end = text.find("\r\n");
        const auto value = text.substr(0, end);
        text.remove_prefix(end == View::npos ? text.size() : end + 2);
        return value;
    };
    const auto request = line(headers);
    const auto first = request.find(' '), last = request.rfind(' ');
    if (first == last || !field_name(request.substr(0, first)) ||
        (request.substr(last + 1) != "HTTP/1.1" && request.substr(last + 1) != "HTTP/1.0")) return bad_request;
    const View target = request.substr(first + 1, last - first - 1);
    if (claude) phase = claude_phase(target);

    std::map<std::string, View> fields;
    while (!headers.empty()) {
        const auto row = line(headers);
        const auto colon = row.find(':');
        if (colon == View::npos || !field_name(row.substr(0, colon))) return bad_request;
        const auto key = lower(row.substr(0, colon));
        const auto value = trim(row.substr(colon + 1));
        // The app's own readiness check is excluded from diagnostics only.
        if (key == "x-nbeetv-check" && value == "1") phase = 0;
        for (unsigned char c : value) if ((c < 32 && c != '\t') || c == 127) return bad_request;
        if (key == "transfer-encoding" || key == "trailer") return bad_request;
        const bool mirrored = key == "mcp-protocol-version" || key == "mcp-method" || key == "mcp-name";
        if (mirrored) {
            if (value.empty()) return bad_request;
            for (unsigned char c : value) if (c < 32 || c > 126) return bad_request;
        }
        if (mirrored || (claude && (key == "cookie" || key == "x-forwarded-proto")) ||
            key == "host" || key == "origin" || key == "authorization" || key == "content-length" ||
            key == "content-type" || key == "content-encoding" || key == "expect") {
            if (!fields.emplace(key, value).second) return bad_request;
        }
    }
    if (!fields.contains("host")) return bad_request;
    if (fields.contains("origin") && fields["origin"].empty()) return forbidden;
    const auto host = lower(fields["host"]), origin = lower(fields["origin"]);
    const View method = request.substr(0, first);
    if (claude) {
        if (!claude->valid_origin(host, origin) ||
            (fields.contains("x-forwarded-proto") && lower(fields["x-forwarded-proto"]) != "https")) return forbidden;
        if (target == "/mcp") {
            const auto auth = fields["authorization"];
            if (lower(auth.substr(0, 7)) != "bearer " || !claude->accepts(trim(auth.substr(7)))) {
                extra = claude->challenge();
                return "401 Unauthorized";
            }
            bearer = trim(auth.substr(7));
        } else {
            // Non-RPC requests can only enter the OAuth dispatcher below.
            if (target.empty() || !target.starts_with('/') || target.find_first_of(" #\t") != View::npos) return bad_request;
            web = {std::string(method), std::string(target), origin, std::string(fields["cookie"])};
            if (method == "GET") {
                if (fields.contains("content-length") && fields["content-length"] != "0") return bad_request;
                return {};
            }
            if (target != "/register" && target != "/token" && target != "/authorize") return "404 Not Found";
        }
    } else {
        if (!allowed_host(host, origin, port)) return forbidden;
        if (!authorized(fields["authorization"], token)) return "401 Unauthorized";
        if (target != "/mcp") return "404 Not Found";
    }
    if (method != "POST") return "405 Method Not Allowed";
    // Client checks the negotiated version and mirrored values against the
    // parsed JSON before dispatch, including unsupported-version error bodies.
    metadata.version = fields["mcp-protocol-version"];
    metadata.method = fields["mcp-method"];
    metadata.name = fields["mcp-name"];
    const auto type = fields["content-type"];
    const bool form = target == "/authorize" || target == "/token";
    if (fields.contains("content-encoding") || (form ?
        lower(trim(type.substr(0, type.find(';')))) != "application/x-www-form-urlencoded" : !json_type(type)))
        return "415 Unsupported Media Type";
    if (fields.contains("expect")) return "417 Expectation Failed";
    if (!fields.contains("content-length")) return "411 Length Required";
    const auto bytes = fields["content-length"];
    const auto end = bytes.data() + bytes.size();
    const auto parsed = std::from_chars(bytes.data(), end, length);
    if (parsed.ptr != end || parsed.ec == std::errc::invalid_argument) return bad_request;
    if (parsed.ec != std::errc{} || length > max_body) return "413 Content Too Large";
    return length ? View{} : bad_request;
}

// Detached workers retain this state, never the listener or GUI. Only the
// socket write and generation check share a lock with revocation. Encoding a
// picture or waiting for a stalled peer cannot hold up a rotation or shutdown.
struct Workers {
#ifdef _WIN32
    Winsock winsock;
#endif
    Factory make;
    uint16_t port;
    std::string token;
    std::unique_ptr<ClaudeAuthorization> claude;
    std::mutex mutex;
    std::condition_variable wake;
    std::atomic<uint64_t> generation{1}; // zero stops the acceptor and all clients
    uint64_t dataRevision = 1;
    int lastResponse = 0; // guarded by mutex, cleared with each new Claude grant
    std::atomic<unsigned> active{0};

    void update(std::string next) {
        {
            std::lock_guard lock(mutex);
            token.swap(next);
            generation = token.empty() ? 0 : generation + 1;
        }
        wake.notify_all();
    }

    void pause(uint64_t epoch, std::chrono::milliseconds duration) {
        std::unique_lock lock(mutex);
        wake.wait_for(lock, duration, [&] { return epoch != generation; });
    }

    void reply(Handle fd, uint64_t epoch, int phase, View status, View body = {}, View extra = {}, bool html = false,
               uint64_t revision = 0) {
        std::string text = "HTTP/1.1 ";
        text += status;
        text += "\r\nConnection: close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n";
        text += extra;
        if (status.starts_with("401") && extra.empty()) text += "WWW-Authenticate: Bearer realm=\"NBeeTV\"\r\n";
        if (status.starts_with("405")) text += "Allow: POST\r\n";
        if (!body.empty()) text += html ? "Content-Type: text/html; charset=utf-8\r\n" : "Content-Type: application/json\r\n";
        text += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
        text += body;
        View pending(text);
        const auto until = Clock::now() + 5s;
        while (!pending.empty() && Clock::now() < until) {
            const int size = static_cast<int>(std::min<size_t>(pending.size(), 16384));
            {
                std::lock_guard lock(mutex);
                if (epoch != generation || (revision && revision != dataRevision)) return;
#ifdef __linux__
                const auto n = send(fd, pending.data(), size, MSG_NOSIGNAL);
#else
                const auto n = send(fd, pending.data(), size, 0);
#endif
                if (n > 0) {
                    pending.remove_prefix(n);
                    if (phase && pending.empty()) {
                        int code = 0;
                        std::from_chars(status.data(), status.data() + 3, code);
                        lastResponse = phase * 1000 + code;
                    }
                    continue;
                }
                if (!n || !retry()) return;
            }
            pause(epoch, 5ms);
        }
    }

    void serve(Handle fd, uint64_t epoch) {
        std::string input;
        HttpHeaders metadata;
        WebRequest web;
        std::string bearer;
        int phase = 0;
        size_t header = 0, length = 0;
        const auto until = Clock::now() + 5s;
        while (epoch == generation) {
            if (Clock::now() >= until) return reply(fd, epoch, phase, "408 Request Timeout");
            char block[8192];
            const auto count = recv(fd, block, sizeof block, 0);
            if (count <= 0) {
                if (!count || !retry()) return;
                pause(epoch, 5ms);
                continue;
            }
            const auto previous = input.size();
            input.append(block, count);
            if (!header) {
                const auto end = input.find("\r\n\r\n", previous > 3 ? previous - 3 : 0);
                if (end == View::npos && input.size() < max_headers) continue;
                if (end == View::npos || end + 4 > max_headers)
                    return reply(fd, epoch, phase, "431 Request Header Fields Too Large");
                header = end + 4;
                std::string extra;
                View error;
                {
                    std::lock_guard lock(mutex);
                    if (epoch != generation) return;
                    error = parse(View(input).substr(0, end), port, token, length, metadata, claude.get(), web, extra, bearer, phase);
                }
                if (!error.empty()) return reply(fd, epoch, phase, error, {}, extra);
            }
            if (input.size() < header + length) continue;
            if (input.size() > header + length) return reply(fd, epoch, phase, bad_request);
            if (epoch != generation) return;
            if (!web.target.empty()) {
                WebReply response;
                {
                    std::lock_guard lock(mutex);
                    if (epoch != generation || !claude) return;
                    response = claude->handle(web, View(input).substr(header));
                }
                return reply(fd, epoch, phase, response.status, response.body, response.headers, response.html);
            }
            uint64_t revision;
            {
                std::lock_guard lock(mutex);
                revision = dataRevision;
            }
            auto session = make();
            if (!session) return reply(fd, epoch, phase, "503 Service Unavailable");
            session->headers = std::move(metadata);
            if (claude) {
                session->authorized = [this, epoch, revision, &bearer] {
                    std::lock_guard lock(mutex);
                    return generation == epoch && revision == dataRevision && claude->accepts(bearer);
                };
            }
            const auto body = session->request(input.substr(header));
            // The token may have expired or rotated while waiting for an image.
            if (session->authorized && !session->authorized()) {
                std::string challenge;
                {
                    std::lock_guard lock(mutex);
                    if (epoch != generation || revision != dataRevision) return;
                    challenge = claude->challenge();
                }
                return reply(fd, epoch, phase, "401 Unauthorized", {}, challenge);
            }
            if (body.size() > max_response) return reply(fd, epoch, phase, "500 Internal Server Error");
            const View status = session->http_status == 400 ? bad_request :
                                session->http_status == 404 ? "404 Not Found" :
                                body.empty() ? "202 Accepted" : "200 OK";
            return reply(fd, epoch, phase, status, body, {}, false, revision);
        }
    }
};

struct HttpListener final : Listener {
    std::shared_ptr<Workers> workers = std::make_shared<Workers>();
    Socket server{invalid};
    std::thread acceptor;

    void run() {
        while (const uint64_t epoch = workers->generation.load()) {
            Socket client(accept(server.fd, nullptr, nullptr));
            if (!client.configure()) {
                workers->pause(epoch, 20ms);
                continue;
            }
            if (workers->active >= max_clients) continue;
            ++workers->active;
            try {
                std::thread([state = workers, socket = std::move(client), epoch]() mutable {
                    Socket peer(std::move(socket)); // close before releasing Winsock
                    try { state->serve(peer.fd, epoch); }
                    catch (...) {} // a failed session closes only this peer
                    --state->active;
                }).detach();
            } catch (...) { --workers->active; }
        }
    }

    ~HttpListener() override {
        workers->update({});
        if (acceptor.joinable()) acceptor.join();
    }
};

} // namespace

std::string new_http_token() try {
    unsigned char bytes[32];
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, bytes, sizeof bytes, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return {};
#elif defined(__APPLE__)
    arc4random_buf(bytes, sizeof bytes);
#else
    for (size_t i = 0; i < sizeof bytes;) {
        const auto n = getrandom(bytes + i, sizeof bytes - i, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return {};
        i += n;
    }
#endif
    std::string result;
    result.reserve(2 * sizeof bytes);
    for (auto byte : bytes) {
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
} catch (...) { return {}; }

static std::unique_ptr<Listener> start_http(uint16_t port, const std::string& token, Factory make, bool hosted) try {
    if (!port || (!hosted && !valid_token(token)) || !make) return {};
    auto listener = std::make_unique<HttpListener>();
    auto& workers = *listener->workers;
#ifdef _WIN32
    if (!workers.winsock.ready) return {};
#endif
    if (!listener->server.open(port)) return {};
    workers.make = std::move(make);
    workers.port = port;
    workers.token = token;
    if (hosted) workers.claude = std::make_unique<ClaudeAuthorization>();
    listener->acceptor = std::thread([p = listener.get()] { p->run(); });
    return listener;
} catch (...) { return {}; }

std::unique_ptr<Listener> listen_http(uint16_t port, const std::string& token, Factory make) {
    return start_http(port, token, std::move(make), false);
}

std::unique_ptr<Listener> listen_claude(uint16_t port, Factory make) {
    return start_http(port, {}, std::move(make), true);
}

#ifdef __APPLE__
bool suspend_claude(Listener& listener, void* buffer, size_t capacity, size_t& used) {
    auto& w = *dynamic_cast<HttpListener&>(listener).workers;
    // Serialize against token rotation. No old worker can send another
    // reply or mutate the grant once the snapshot has been taken.
    std::lock_guard lock(w.mutex);
    if (!w.claude->save_grant(w.port, buffer, capacity, used)) return false;
    w.generation = 0;
    return true;
}

std::string resume_claude(Listener& listener, const std::string& origin, const void* buffer, size_t size) {
    auto& w = *dynamic_cast<HttpListener&>(listener).workers;
    std::lock_guard lock(w.mutex);
    auto url = w.claude->restore_grant(origin, w.port, buffer, size);
    if (!url.empty()) {
        ++w.generation;
        w.lastResponse = 0;
    }
    return url;
}
#endif

void invalidate_http_data(Listener* listener) {
    if (auto* http = dynamic_cast<HttpListener*>(listener)) {
        std::lock_guard lock(http->workers->mutex);
        ++http->workers->dataRevision;
    }
}

std::string publish_claude(Listener& listener, const std::string& origin) {
    auto& w = *dynamic_cast<HttpListener&>(listener).workers;
    std::lock_guard lock(w.mutex);
    auto url = w.claude->publish(origin);
    if (!url.empty()) {
        ++w.generation;
        w.lastResponse = 0;
    }
    return url;
}

std::string claude_code(Listener& listener) {
    auto& w = *dynamic_cast<HttpListener&>(listener).workers;
    std::lock_guard lock(w.mutex);
    return w.claude->pin();
}

bool claude_connected(Listener& listener) {
    auto& w = *dynamic_cast<HttpListener&>(listener).workers;
    std::lock_guard lock(w.mutex);
    return w.claude->connected();
}

void set_claude_days(Listener& listener, int days) {
    auto& w = *dynamic_cast<HttpListener&>(listener).workers;
    std::lock_guard lock(w.mutex);
    w.claude->set_days(days);
}

void set_claude_cache_minutes(Listener& listener, int minutes) {
    auto& w = *dynamic_cast<HttpListener&>(listener).workers;
    std::lock_guard lock(w.mutex);
    w.claude->set_cache_minutes(minutes);
}

int64_t claude_remaining_seconds(Listener& listener) {
    auto& w = *dynamic_cast<HttpListener&>(listener).workers;
    std::lock_guard lock(w.mutex);
    return w.claude->remaining_seconds();
}

int claude_last_response(Listener& listener) {
    auto& w = *dynamic_cast<HttpListener&>(listener).workers;
    std::lock_guard lock(w.mutex);
    return w.lastResponse;
}

bool renew_claude(Listener& listener) {
    auto& w = *dynamic_cast<HttpListener&>(listener).workers;
    std::lock_guard lock(w.mutex);
    ++w.generation; // also terminate any in-flight reply under the previous grant
    w.lastResponse = 0;
    return w.claude->renew();
}

bool rotate_http_token(Listener& listener, const std::string& token) try {
    auto http = dynamic_cast<HttpListener*>(&listener);
    if (!http || http->workers->claude || !valid_token(token)) return false;
    http->workers->update(token);
    return true;
} catch (...) { return false; }

} // namespace nbtv::mcp
