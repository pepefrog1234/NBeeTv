#include "net.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstring>
#include <future>
#include <mutex>
#include <string_view>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
static const socket_t kNoSocket = INVALID_SOCKET;
static void close_socket(socket_t s) { closesocket(s); }
static int last_error() { return WSAGetLastError(); }
static bool in_progress(int error) { return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS; }
static bool would_block(int error) { return error == WSAETIMEDOUT || error == WSAEWOULDBLOCK; }
static std::string error_text(int error) {
    char buffer[256] = {};
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, static_cast<DWORD>(error), 0, buffer, sizeof buffer, nullptr);
    std::string text = buffer;
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
    return text.empty() ? "error " + std::to_string(error) : text;
}
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using socket_t = int;
static const socket_t kNoSocket = -1;
static void close_socket(socket_t s) { close(s); }
static int last_error() { return errno; }
static bool in_progress(int error) { return error == EINPROGRESS; }
static bool would_block(int error) { return error == EAGAIN || error == EWOULDBLOCK; }
static std::string error_text(int error) { return std::strerror(error); }
#endif

namespace nbtvgui::net {

void startup() {
#if defined(_WIN32)
    static std::once_flag started;
    std::call_once(started, [] {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
    });
#endif
}

namespace {

bool set_blocking(socket_t s, bool blocking) {
#if defined(_WIN32)
    u_long mode = blocking ? 0 : 1;
    return ioctlsocket(s, FIONBIO, &mode) == 0;
#else
    const int flags = fcntl(s, F_GETFL, 0);
    return flags >= 0 && fcntl(s, F_SETFL, blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK)) == 0;
#endif
}

void set_timeouts(socket_t s, int seconds) {
#if defined(_WIN32)
    const DWORD ms = static_cast<DWORD>(seconds) * 1000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof ms);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&ms), sizeof ms);
#else
    timeval tv{};
    tv.tv_sec = seconds;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#if defined(SO_NOSIGPIPE)
    // 對方若在我們送指令前就斷線，send 要回報錯誤，而不是讓整個程式收到 SIGPIPE 結束
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
#endif
}

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

bool wait_socket(socket_t fd, short events, Clock::time_point deadline, const std::atomic<bool>* cancel) {
    while (!cancel || !cancel->load()) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (left <= 0ms) return false;
        const int ms = static_cast<int>((cancel ? std::min(left, 30ms) : left).count());
#if defined(_WIN32)
        WSAPOLLFD pollfd{fd, events, 0};
        const int ready = WSAPoll(&pollfd, 1, ms);
#else
        pollfd pfd{fd, events, 0};
        const int ready = poll(&pfd, 1, ms);
        if (ready < 0 && errno == EINTR) continue;
#endif
        if (ready != 0) return ready > 0;
    }
    return false;
}

// 成功時維持非阻塞；連線和後續讀寫共用同一個截止時間。
bool connect_until(socket_t s, const sockaddr* address, int length, Clock::time_point deadline,
                   const std::atomic<bool>* cancel, std::string& reason) {
    if (!set_blocking(s, false)) return false;
    if (connect(s, address, static_cast<socklen_t>(length)) == 0) return true;
    int error = last_error();
    if (in_progress(error)) {
        if (!wait_socket(s, POLLOUT, deadline, cancel)) { reason = "timeout"; return false; }
        socklen_t size = sizeof error;
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size) != 0) error = last_error();
        if (error == 0) return true;
    }
    reason = error_text(error);
    return false;
}

bool connect_with_timeout(socket_t s, const sockaddr* address, int length, int timeout_seconds, std::string& reason) {
    const bool ok = connect_until(s, address, length, Clock::now() + std::chrono::seconds(timeout_seconds), nullptr, reason);
    return set_blocking(s, true) && ok;
}

bool ascii_alnum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

std::string unbracket(const std::string& host) {
    return host.size() > 2 && host.front() == '[' && host.back() == ']' ? host.substr(1, host.size()-2) : host;
}

using AddressList = std::shared_ptr<addrinfo>;
AddressList addresses(const std::string& host, const std::string& port, int flags) {
    addrinfo hints{};
    hints.ai_flags = flags | AI_NUMERICSERV;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* list = nullptr;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &list) != 0 || !list) return {};
    return AddressList(list, freeaddrinfo);
}

AddressList resolve_until(const std::string& host, const std::string& port, Clock::time_point deadline, const std::atomic<bool>& cancel) {
    if (auto numeric = addresses(host, port, AI_NUMERICHOST)) return numeric;
    // 作業系統的同步 DNS 有時要等數十秒。只將名稱解析交給獨立工作，逾時或取消後不會連線。
    // 限制尚未返回的查詢數量，反覆重試同樣無法解析的名稱也不會累積執行緒。
    static std::atomic<int> pending{0};
    if (pending.fetch_add(1) >= 4) { --pending; return {}; }
    std::promise<AddressList> done;
    auto result = done.get_future();
    try {
        std::thread([host, port, done = std::move(done)]() mutable {
            done.set_value(addresses(host, port, 0));
            --pending;
        }).detach();
    } catch (const std::system_error&) {
        --pending;
        return {};
    }
    while (!cancel.load() && Clock::now() < deadline) {
        if (result.wait_for(20ms) == std::future_status::ready) return result.get();
    }
    return {};
}

sockaddr_in loopback(int port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<unsigned short>(port));
    return address;
}

}  // namespace

struct LineConnection::Socket {
    explicit Socket(socket_t s) : fd(s) {}
    ~Socket() { close_socket(fd); }
    socket_t fd;
};

LineConnection::LineConnection() = default;
LineConnection::~LineConnection() = default;
void LineConnection::close() { socket_.reset(); }

Reply LineConnection::start(const std::string& host, const std::string& port, const std::string& text, int timeout_seconds) {
    close();
    startup();
    Reply reply;
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* list = nullptr;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &list) != 0 || list == nullptr) {
        reply.failure = Reply::Failure::resolve;
        return reply;
    }
    const AddressList addresses_guard(list, freeaddrinfo);
    reply.failure = Reply::Failure::connect;
    for (addrinfo* info = list; info != nullptr; info = info->ai_next) {
        // 連線可能留到發射結束，不讓後續啟動的影片解碼等子程序持有它。
#if defined(_WIN32)
        const socket_t s = WSASocketW(info->ai_family, info->ai_socktype, info->ai_protocol, nullptr, 0,
                                      WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
#elif defined(SOCK_CLOEXEC)
        const socket_t s = socket(info->ai_family, info->ai_socktype | SOCK_CLOEXEC, info->ai_protocol);
#else
        const socket_t s = socket(info->ai_family, info->ai_socktype, info->ai_protocol);
        if (s != kNoSocket) fcntl(s, F_SETFD, FD_CLOEXEC);
#endif
        if (s == kNoSocket) continue;
        std::string reason;
        if (!connect_with_timeout(s, info->ai_addr, static_cast<int>(info->ai_addrlen), timeout_seconds, reason)) {
            reply.detail = reason;
            close_socket(s);
            continue;
        }
        set_timeouts(s, timeout_seconds);
        socket_ = std::make_unique<Socket>(s);
        return next(text);
    }
    return reply;
}

Reply LineConnection::next(const std::string& text) {
    Reply reply;
#if defined(MSG_NOSIGNAL)
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0;
#endif
    if (!socket_ || send(socket_->fd, text.data(), static_cast<int>(text.size()), flags) != static_cast<int>(text.size())) {
        reply.failure = Reply::Failure::send;
        close();
        return reply;
    }
    char buffer[256];
    while (reply.text.find('\n') == std::string::npos) {
        const int n = static_cast<int>(recv(socket_->fd, buffer, sizeof buffer, 0));
        if (n <= 0) {
            reply.timed_out = n < 0 && would_block(last_error());
            close();
            break;
        }
        reply.text.append(buffer, static_cast<std::size_t>(n));
    }
    if (reply.text.empty()) reply.failure = Reply::Failure::no_reply;
    return reply;
}

Reply request(const std::string& host, const std::string& port, const std::string& text, int timeout_seconds) {
    return LineConnection().start(host, port, text, timeout_seconds);
}

std::pair<std::string, std::string> normalized_endpoint(const std::string& host, const std::string& port) {
    if (host.empty() || host.size() > 255 || host.find('\0') != std::string::npos || port.empty() || port.size() > 5) return {};
    unsigned number = 0;
    const auto parsed = std::from_chars(port.data(), port.data()+port.size(), number);
    if (parsed.ec != std::errc{} || parsed.ptr != port.data()+port.size() || !number || number > 65535) return {};
    auto name = unbracket(host);
    if (name.find(':') != std::string::npos) {
        const auto zone = name.find('%');
        if (zone != std::string::npos) {
            const auto id = name.substr(zone+1);
            if (id.empty() || id.size() > 64 || !std::all_of(id.begin(), id.end(), [](char c) { return ascii_alnum(c) || c == '-' || c == '_' || c == '.'; })) return {};
            name.resize(zone);
        }
        in6_addr v6{};
        if (inet_pton(AF_INET6, name.c_str(), &v6) != 1) return {};
        char canonical[INET6_ADDRSTRLEN] = {};
        if (!inet_ntop(AF_INET6, &v6, canonical, sizeof canonical)) return {};
        const auto scope = unbracket(host);
        return {std::string(canonical) + (zone == std::string::npos ? "" : scope.substr(zone)), std::to_string(number)};
    }
    if (name != host) return {};
    if (name.find_first_not_of(".0123456789") == std::string::npos) {
        in_addr v4{};
        if (inet_pton(AF_INET, name.c_str(), &v4) != 1) return {};
        return {name, std::to_string(number)};
    }
    if (name.ends_with('.')) name.pop_back();
    if (name.empty() || name.size() > 253) return {};
    std::string_view rest(name);
    for (;;) {
        const auto dot = rest.find('.');
        const auto label = rest.substr(0,dot);
        if (label.empty() || label.size() > 63 || !ascii_alnum(label.front()) || !ascii_alnum(label.back())) return {};
        if (!std::all_of(label.begin(), label.end(), [](char c) { return ascii_alnum(c) || c == '-'; })) return {};
        if (dot == std::string_view::npos) break;
        rest.remove_prefix(dot+1);
    }
    std::string dns = host;  // 完整網域名末尾的點保留，避免被加上本機 DNS 搜尋尾碼。
    for (auto& c : dns) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return {dns, std::to_string(number)};
}

namespace {

std::optional<RigReply> exchange(const AddressList& list, const std::string& command, Clock::time_point deadline,
                                 const std::atomic<bool>& cancel, bool& disconnected) {
    disconnected = false;
    struct Socket {
        socket_t fd;
        ~Socket() { if (fd != kNoSocket) close_socket(fd); }
    };
    for (auto* addr = list.get(); addr && !cancel.load() && Clock::now() < deadline; addr = addr->ai_next) {
        Socket socket{::socket(addr->ai_family, addr->ai_socktype, addr->ai_protocol)};
        if (socket.fd == kNoSocket) continue;
        std::string error;
        if (!connect_until(socket.fd, addr->ai_addr, static_cast<int>(addr->ai_addrlen), deadline, &cancel, error)) continue;
        char peer[NI_MAXHOST] = {};
        if (getnameinfo(addr->ai_addr, static_cast<socklen_t>(addr->ai_addrlen), peer, sizeof peer, nullptr, 0, NI_NUMERICHOST) != 0) return std::nullopt;
        set_timeouts(socket.fd, 3);  // 同時在支援的平台設定 SO_NOSIGPIPE。
#if defined(MSG_NOSIGNAL)
        const int flags = MSG_NOSIGNAL;
#else
        const int flags = 0;
#endif
        const std::string line = command + "\n";
        size_t sent = 0;
        while (sent < line.size()) {
            if (!wait_socket(socket.fd, POLLOUT, deadline, &cancel) || cancel.load()) return std::nullopt;
            const int n = static_cast<int>(send(socket.fd, line.data()+sent, static_cast<int>(line.size()-sent), flags));
            if (n < 0 && would_block(last_error())) continue;
            if (n <= 0) { disconnected = true; return std::nullopt; }
            sent += static_cast<size_t>(n);
        }
        std::string output;
        size_t start = 0, scan = 0;
        while (wait_socket(socket.fd, POLLIN, deadline, &cancel)) {
            char chunk[4096];
            const int n = static_cast<int>(recv(socket.fd, chunk, sizeof chunk, 0));
            if (n < 0 && would_block(last_error())) continue;
            if (n <= 0) { disconnected = true; return std::nullopt; }
            if (output.size()+static_cast<size_t>(n) > 512*1024) return std::nullopt;
            output.append(chunk, static_cast<size_t>(n));
            for (auto end = output.find('\n', scan); end != std::string::npos; end = output.find('\n', start)) {
                auto field = std::string_view(output).substr(start, end-start);
                if (field.ends_with('\r')) field.remove_suffix(1);
                if (command == "f") return RigReply{std::string(field), peer};
                if (command == "m") {
                    if (field.starts_with("RPRT ")) return std::nullopt;
                    if (start > 0) return RigReply{output.substr(0, end), peer};
                }
                if (field.starts_with("RPRT ")) {
                    if (field != "RPRT 0" || cancel.load()) return std::nullopt;
                    output.resize(start);
                    return RigReply{std::move(output), peer};
                }
                start = end+1;
            }
            scan = output.size();
        }
        return std::nullopt;
    }
    return std::nullopt;
}

// 僅接受固定的模式與單一整數頻率。寫入不走查詢的斷線重試。
bool rig_write(std::string_view command) {
    if (command == "+M PKTUSB 0" || command == "+M PKTFM 0" || command == "+M FM-D 0") return true;
    if (!command.starts_with("+F ")) return false;
    command.remove_prefix(3);
    if (command.empty() || command.front() == '0') return false;
    std::int64_t hz = 0;
    const auto parsed = std::from_chars(command.data(), command.data()+command.size(), hz);
    return parsed.ec == std::errc{} && parsed.ptr == command.data()+command.size() && hz > 0 && hz <= kMaxRigFrequencyHz;
}

}  // namespace

std::optional<RigReply> rigctld_request(const std::string& host, const std::string& port, const std::string& command,
                                       const std::atomic<bool>& cancel, Clock::time_point deadline) {
    const auto [name, service] = normalized_endpoint(host, port);
    const bool query = command == "f" || command == "+f" || command == "+1" || command == "m" || command == "+m" || command == "+t";
    if (cancel.load() || name.empty() || (!query && !rig_write(command))) return std::nullopt;
    startup();
    const auto list = resolve_until(name, service, deadline, cancel);
    bool disconnected = false;
    auto reply = exchange(list, command, deadline, cancel, disconnected);
    if (!query || !disconnected || cancel.load()) return reply;
    // 某些 rigctld 在前一條連線剛關閉時會立刻重設下一條連線。只重送查詢，共用原截止時間。
    const auto retry = Clock::now() + 100ms;
    if (retry >= deadline) return std::nullopt;
    while (!cancel.load() && Clock::now() < retry) std::this_thread::sleep_for(10ms);
    return exchange(list, command, deadline, cancel, disconnected);
}

int free_local_port() {
    startup();
    const socket_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == kNoSocket) return 0;
    sockaddr_in address = loopback(0);
    socklen_t length = sizeof address;
    int port = 0;
    if (bind(s, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0 && getsockname(s, reinterpret_cast<sockaddr*>(&address), &length) == 0) {
        port = ntohs(address.sin_port);
    }
    close_socket(s);
    return port;
}

bool can_connect_local(int port) {
    startup();
    const socket_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == kNoSocket) return false;
    const sockaddr_in address = loopback(port);
    std::string reason;
    const bool ok = connect_with_timeout(s, reinterpret_cast<const sockaddr*>(&address), sizeof address, 1, reason);
    close_socket(s);
    return ok;
}

// ---------------------------------------------------------------- 自我測試用的假 rigctld

struct LineServer::Impl {
    socket_t listener = kNoSocket;
    int port = 0;
    std::function<std::string(const std::string&)> reply;
    std::function<void()> disconnected;
    std::atomic<bool> stopping{false};
    mutable std::mutex mutex;
    std::vector<std::string> lines;
    std::thread thread;

    void serve() {
        while (!stopping.load()) {
            // 每 50 毫秒看一次要不要結束
#if defined(_WIN32)
            WSAPOLLFD pfd{};
            pfd.fd = listener;
            pfd.events = POLLIN;
            const int ready = WSAPoll(&pfd, 1, 50);
#else
            pollfd pfd{};
            pfd.fd = listener;
            pfd.events = POLLIN;
            const int ready = poll(&pfd, 1, 50);
#endif
            if (ready <= 0) continue;
            const socket_t client = accept(listener, nullptr, nullptr);
            if (client == kNoSocket) continue;
            set_blocking(client, true);
            set_timeouts(client, 2);
            std::string text;
            do {
                char buffer[256];
                while (text.find('\n') == std::string::npos) {
                    const int n = static_cast<int>(recv(client, buffer, sizeof buffer, 0));
                    if (n <= 0) break;
                    text.append(buffer, static_cast<std::size_t>(n));
                }
                if (text.empty()) break;
                const auto end = text.find('\n');
                const std::string line = text.substr(0, end);
                text.erase(0, end == std::string::npos ? end : end + 1);
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    lines.push_back(line);
                }
                const std::string answer = reply ? reply(line) : std::string();
#if defined(MSG_NOSIGNAL)
                const int flags = MSG_NOSIGNAL;
#else
                const int flags = 0;
#endif
                if (answer.empty() || send(client, answer.data(), static_cast<int>(answer.size()), flags) <= 0) break;
            } while (disconnected && !stopping.load());
            if (disconnected) disconnected();
            close_socket(client);
        }
    }
};

LineServer::LineServer(std::function<std::string(const std::string&)> reply, std::function<void()> disconnected) : impl_(std::make_unique<Impl>()) {
    startup();
    impl_->reply = std::move(reply);
    impl_->disconnected = std::move(disconnected);
    impl_->listener = socket(AF_INET, SOCK_STREAM, 0);
    if (impl_->listener == kNoSocket) return;
    sockaddr_in address = loopback(0);
    socklen_t length = sizeof address;
    if (bind(impl_->listener, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0 || listen(impl_->listener, 8) != 0 ||
        getsockname(impl_->listener, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        close_socket(impl_->listener);
        impl_->listener = kNoSocket;
        return;
    }
    impl_->port = ntohs(address.sin_port);
    impl_->thread = std::thread([impl = impl_.get()] { impl->serve(); });
}

LineServer::~LineServer() {
    impl_->stopping = true;
    if (impl_->thread.joinable()) impl_->thread.join();
    if (impl_->listener != kNoSocket) close_socket(impl_->listener);
}

int LineServer::port() const { return impl_->port; }

std::vector<std::string> LineServer::received() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->lines;
}

}  // namespace nbtvgui::net
