#include "mcp_transport.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace nbtv::mcp {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr unsigned max_clients = 8;
using InputBytes = char[8192];
constexpr std::size_t max_request = 64 * 1024;
constexpr std::size_t max_response = 1024 * 1024;

bool valid(const std::string& name) {
    return !name.empty() && name.size() <= 32 &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == std::string::npos;
}

#ifdef _WIN32
using Handle = HANDLE;
const Handle invalid = INVALID_HANDLE_VALUE;
void release(Handle h) { CloseHandle(h); }
#else
using Handle = int;
constexpr Handle invalid = -1;
void release(Handle h) { ::close(h); }
#endif

struct Pipe {
    Handle fd = invalid;
    Pipe() = default;
    explicit Pipe(Handle h) : fd(h) {}
    Pipe(Pipe&& other) noexcept : fd(std::exchange(other.fd, invalid)) {}
    Pipe& operator=(Pipe&& other) noexcept { std::swap(fd, other.fd); return *this; }
    ~Pipe() { if (fd != invalid) release(fd); }
    explicit operator bool() const { return fd != invalid; }
};

// Nonblocking byte streams. A zero count means try later, -1 means closed.
#ifdef _WIN32
struct Endpoint {
    std::wstring name, guard;
    PSECURITY_DESCRIPTOR security = nullptr;
    Pipe reservation, server;

    ~Endpoint() { if (security) LocalFree(security); }

    bool identify(const std::string& instance) {
        HANDLE h;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &h)) return false;
        Pipe token(h);
        alignas(TOKEN_USER) BYTE buf[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
        DWORD len;
        if (!GetTokenInformation(token.fd, TokenUser, buf, sizeof buf, &len)) return false;
        LPWSTR text = nullptr;
        if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf)->User.Sid, &text)) return false;
        std::wstring sid(text);
        LocalFree(text);
        name = L"\\\\.\\pipe\\NBeeTV-MCP-" + sid + L"-" + std::wstring(instance.begin(), instance.end());
        guard = L"Local\\NBeeTV-MCP-" + sid + L"-" + std::wstring(instance.begin(), instance.end());
        // Explicit owner and protected DACL granting access only to this user.
        const auto acl = L"O:" + sid + L"D:P(A;;GA;;;" + sid + L")";
        return ConvertStringSecurityDescriptorToSecurityDescriptorW(acl.c_str(), SDDL_REVISION_1, &security, nullptr);
    }

    Pipe create(DWORD flags) const {
        SECURITY_ATTRIBUTES attrs{sizeof attrs, security, FALSE};
        return Pipe(CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | flags,
                                     PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                     max_clients + 2, 65536, 65536, 0, &attrs));
    }

    bool open(const std::string& instance) {
        if (!identify(instance)) return false;
        SECURITY_ATTRIBUTES attrs{sizeof attrs, security, FALSE};
        // Also serialize listeners on hosts that ignore FILE_FLAG_FIRST_PIPE_INSTANCE.
        auto h = CreateMutexW(&attrs, FALSE, guard.c_str());
        if (!h) return false;
        const bool taken = GetLastError() == ERROR_ALREADY_EXISTS;
        reservation = Pipe(h);
        if (taken) return false;
        server = create(FILE_FLAG_FIRST_PIPE_INSTANCE);
        return bool(server);
    }

    Pipe accept_one() {
        // With PIPE_NOWAIT a nonzero result means the pipe started listening.
        // Only ERROR_PIPE_CONNECTED confirms there is a client to hand off.
        if (ConnectNamedPipe(server.fd, nullptr)) return {};
        const DWORD e = GetLastError();
        if (e == ERROR_NO_DATA) DisconnectNamedPipe(server.fd);
        if (e != ERROR_PIPE_CONNECTED) return {};
        // Keep the name reserved even while clients connect and disconnect.
        Pipe next = create(0);
        if (!next) {
            DisconnectNamedPipe(server.fd);
            return {};
        }
        std::swap(next, server);
        return next;
    }

    Pipe connect_to(const std::string& instance) {
        if (!identify(instance)) return {};
        Pipe client;
        for (int attempt = 0; attempt < 5; ++attempt) {
            client = Pipe(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                      SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
            if (client) break;
            if (GetLastError() != ERROR_PIPE_BUSY) return {};
            WaitNamedPipeW(name.c_str(), 100);
        }
        if (!client) return {};
        PSID actual = nullptr, expected = nullptr;
        BOOL ignored;
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (GetSecurityInfo(client.fd, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION,
                            &actual, nullptr, nullptr, nullptr, &descriptor) != ERROR_SUCCESS) return {};
        const bool ok = actual && GetSecurityDescriptorOwner(security, &expected, &ignored) &&
                        expected && EqualSid(actual, expected);
        LocalFree(descriptor);
        DWORD mode = PIPE_NOWAIT | PIPE_READMODE_BYTE;
        if (!ok || !SetNamedPipeHandleState(client.fd, &mode, nullptr, nullptr)) return {};
        return client;
    }
};

int receive(Handle fd, char* data, int size) {
    DWORD n = 0;
    if (ReadFile(fd, data, size, &n, nullptr)) return static_cast<int>(n);
    return GetLastError() == ERROR_NO_DATA ? 0 : -1;
}
int send_bytes(Handle fd, const char* data, int size) {
    DWORD n = 0;
    return WriteFile(fd, data, size, &n, nullptr) ? static_cast<int>(n) : -1;
}
// A native host can hand us a console or any redirected handle. Blocking
// ReadFile stays on the dedicated --mcp process's input thread, independently
// of peer notifications/disconnects. Keep just one block pending at a time.
struct Input {
    struct Block {
        std::atomic<int> count{0};
        InputBytes data;
        std::atomic<bool> closed{false};
    };
    std::shared_ptr<Block> block = std::make_shared<Block>();
    Input() {
        std::thread([b = block] {
            const auto h = GetStdHandle(STD_INPUT_HANDLE);
            while (!b->closed) {
                if (b->count) {
                    std::this_thread::sleep_for(2ms);
                    continue;
                }
                DWORD n;
                if (!ReadFile(h, b->data, sizeof b->data, &n, nullptr) || !n) {
                    b->count = -1;
                    break;
                }
                b->count = static_cast<int>(n);
            }
        }).detach();
    }
    ~Input() { block->closed = true; }
    int read(InputBytes& data) {
        const int n = block->count;
        if (n > 0) {
            std::memcpy(data, block->data, n);
            block->count = 0;
        }
        return n;
    }
};
int write_output(const char* data, int size) {
    return send_bytes(GetStdHandle(STD_OUTPUT_HANDLE), data, size);
}
#else

bool same_user(int fd) {
#ifdef __APPLE__
    uid_t uid;
    gid_t gid;
    return getpeereid(fd, &uid, &gid) == 0 && uid == geteuid();
#else
    ucred peer{};
    socklen_t size = sizeof peer;
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && peer.uid == geteuid();
#endif
}

bool configure(int fd) {
#ifdef __APPLE__
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one)) return false;
#endif
    return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && fcntl(fd, F_SETFL, O_NONBLOCK) == 0;
}

struct Endpoint {
    sockaddr_un address{};
    Pipe lock, server;
    bool bound = false;
    ~Endpoint() { if (bound) unlink(address.sun_path); }

    bool identify(const std::string& instance, bool create) {
        const auto dir = "/tmp/nbeetv-mcp-" + std::to_string(geteuid());
        if (create && mkdir(dir.c_str(), 0700) && errno != EEXIST) return false;
        struct stat st{};
        if (lstat(dir.c_str(), &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077)) return false;
        const auto path = dir + "/" + instance + ".sock";
        if (path.size() >= sizeof address.sun_path) return false;
        address.sun_family = AF_UNIX;
#ifdef __APPLE__
        address.sun_len = sizeof address;
#endif
        std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
        return true;
    }

    bool open(const std::string& instance) {
        if (!identify(instance, true)) return false;
        // Serialize stale socket cleanup after a crash. Never unlink the lock:
        // all launches must contend on the same inode.
        const auto file = std::string(address.sun_path) + ".lock";
        lock = Pipe(::open(file.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (!lock || flock(lock.fd, LOCK_EX | LOCK_NB)) return false;
        server = Pipe(socket(AF_UNIX, SOCK_STREAM, 0));
        if (!server || !configure(server.fd)) return false;
        if (unlink(address.sun_path) && errno != ENOENT) return false;
        if (bind(server.fd, reinterpret_cast<sockaddr*>(&address), sizeof address)) return false;
        bound = true;
        return chmod(address.sun_path, 0600) == 0 && ::listen(server.fd, max_clients) == 0;
    }

    Pipe accept_one() {
        Pipe client(accept(server.fd, nullptr, nullptr));
        if (!client || !configure(client.fd) || !same_user(client.fd)) return {};
        return client;
    }

    Pipe connect_to(const std::string& instance) {
        if (!identify(instance, false)) return {};
        Pipe client(socket(AF_UNIX, SOCK_STREAM, 0));
        if (!client || !configure(client.fd) ||
            connect(client.fd, reinterpret_cast<sockaddr*>(&address), sizeof address) || !same_user(client.fd)) return {};
        return client;
    }
};

int count_io(ssize_t n) {
    if (n > 0) return static_cast<int>(n);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    return -1;
}
int receive(int fd, char* data, int size) { return count_io(recv(fd, data, size, 0)); }
int send_bytes(int fd, const char* data, int size) {
#ifdef __APPLE__
    return count_io(send(fd, data, size, 0));
#else
    return count_io(send(fd, data, size, MSG_NOSIGNAL));
#endif
}
struct Input {
    int read(InputBytes& data) {
        pollfd input{STDIN_FILENO, POLLIN, 0};
        if (poll(&input, 1, 0) <= 0) return 0;
        return count_io(::read(STDIN_FILENO, data, sizeof data));
    }
};
int write_output(const char* data, int size) { return count_io(::write(STDOUT_FILENO, data, size)); }
#endif

struct Group {
    Factory make;
    std::atomic<bool> stopped{false};
    std::atomic<unsigned> active{0};
    std::mutex mutex;
    std::condition_variable wake;

    void pause(std::chrono::milliseconds duration) {
        std::unique_lock lock(mutex);
        wake.wait_for(lock, duration, [&] { return stopped.load(); });
    }

    bool write(Handle fd, std::string_view data) {
        if (data.size() > max_response) return false;
        const auto until = Clock::now() + 5s;
        while (!data.empty()) {
            if (stopped || Clock::now() > until) return false;
            const int n = send_bytes(fd, data.data(), static_cast<int>(std::min<std::size_t>(16384, data.size())));
            if (n < 0) return false;
            if (!n) pause(5ms);
            data.remove_prefix(n);
        }
        return true;
    }

    void serve(Handle fd) {
        auto session = make();
        if (!session) return;
        auto next = Clock::now() + 100ms;
        std::string line;
        char block[8192];
        while (!stopped) {
            if (Clock::now() >= next) {
                if (!write(fd, session->tick())) return;
                next = Clock::now() + 100ms;
            }
            const int n = receive(fd, block, sizeof block);
            if (n < 0) return;
            if (!n) pause(25ms);
            for (int i = 0; i < n; ++i) {
                if (block[i] == '\n') {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (stopped || !write(fd, session->request(line))) return;
                    line.clear();
                } else {
                    if (line.size() == max_request) return;
                    line.push_back(block[i]);
                }
            }
        }
    }
};

struct LocalListener final : Listener {
    Endpoint endpoint;
    std::function<void()> housekeeping;
    std::shared_ptr<Group> group = std::make_shared<Group>();
    std::thread acceptor;

    void run() {
        auto next = Clock::now() + 1s;
        while (!group->stopped) {
            if (housekeeping && Clock::now() >= next) {
                housekeeping();
                next = Clock::now() + 1s;
            }
            auto client = endpoint.accept_one();
            if (!client) {
                group->pause(30ms);
                continue;
            }
            if (group->active >= max_clients) continue;
            ++group->active;
            // An in-flight encoder or a blocked reader must not delay disabling
            // access. Workers own their session and the stop flag, never this.
            try {
                std::thread([g = group, pipe = std::move(client)] {
                    try { if (!g->stopped) g->serve(pipe.fd); }
                    catch (...) {} // An individual failed session closes only this peer.
                    --g->active;
                }).detach();
            } catch (...) { --group->active; }
        }
    }

    ~LocalListener() override {
        {
            std::lock_guard lock(group->mutex);
            group->stopped = true;
        }
        group->wake.notify_all();
        if (acceptor.joinable()) acceptor.join();
    }
};

int forward(Handle fd) {
    Input input;
    InputBytes incoming;
    char outgoing[16384];
    std::string_view pending;
    auto eof = Clock::time_point::max();
    for (;;) {
        bool busy = false;
        if (eof == Clock::time_point::max() && pending.empty()) {
            const int n = input.read(incoming);
            if (n < 0) {
                // Allow the last response to a piped request to drain.
                eof = Clock::now() + 500ms;
#ifndef _WIN32
                shutdown(fd, SHUT_WR);
#endif
            } else if (n) pending = {incoming, static_cast<std::size_t>(n)};
        }
        if (!pending.empty()) {
            const int n = send_bytes(fd, pending.data(), static_cast<int>(pending.size()));
            if (n < 0) return 1;
            pending.remove_prefix(n);
            busy = n > 0;
        }
        const int n = receive(fd, outgoing, sizeof outgoing);
        if (n < 0) return 0;
        for (int sent = 0; sent < n;) {
            const int written = write_output(outgoing + sent, n - sent);
            if (written <= 0) return 1;
            sent += written;
        }
        if (Clock::now() >= eof) return 0;
        if (!busy && !n) {
#ifdef _WIN32
            std::this_thread::sleep_for(15ms);
#else
            pollfd fds[] = {{fd, static_cast<short>(POLLIN | (pending.empty() ? 0 : POLLOUT)), 0},
                            {pending.empty() && eof == Clock::time_point::max() ? STDIN_FILENO : -1, POLLIN, 0}};
            if (poll(fds, 2, eof == Clock::time_point::max() ? -1 : 100) < 0 && errno != EINTR) return 1;
#endif
        }
    }
}
} // namespace

std::unique_ptr<Listener> listen(const std::string& instance, Factory make, std::function<void()> housekeeping) try {
    if (!valid(instance) || !make) return {};
    auto result = std::make_unique<LocalListener>();
    if (!result->endpoint.open(instance)) return {};
    result->group->make = std::move(make);
    result->housekeeping = std::move(housekeeping);
    result->acceptor = std::thread([p = result.get()] { p->run(); });
    return result;
} catch (...) { return {}; }

int relay(const std::string& instance) try {
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    if (!valid(instance)) return 1;
    Endpoint endpoint;
    auto client = endpoint.connect_to(instance);
    if (!client) {
        std::fputs("NBeeTV MCP: open the desktop app and enable local MCP access in Settings.\n", stderr);
        return 1;
    }
    return forward(client.fd);
} catch (...) { return 1; }

} // namespace nbtv::mcp
