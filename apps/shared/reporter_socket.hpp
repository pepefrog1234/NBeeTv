#pragma once
#include <memory>
#include <string>
#include <string_view>

namespace nbtv::reporter {
inline constexpr char endpoint[] = "wss://qso.freedv.org/socket.io/?EIO=4&transport=websocket";
inline constexpr char hamdv_endpoint[] = "wss://hamdv.rfcake.com/socket.io/?EIO=4&transport=websocket";
inline constexpr char hamdv_live_endpoint[] = "wss://hamdv.rfcake.com/live";
inline constexpr char hamdv_state_endpoint[] = "https://hamdv.rfcake.com/api/state";
inline constexpr std::size_t max_snapshot = 4 * 1024 * 1024;
inline bool allowed_endpoint(std::string_view url) {
    return url == endpoint || url == hamdv_endpoint || url == hamdv_live_endpoint || url.starts_with("ws://127.0.0.1:");
}
inline constexpr int max_message = 256 * 1024;

// One complete text packet per WebSocket message. poll never waits on network I/O.
struct Socket {
    virtual ~Socket() = default;
    virtual bool ready() const { return true; } // Handshake complete, safe to request the initial snapshot.
    virtual bool poll(std::string& message) = 0; // no packet yet: true and empty; disconnected: false
    virtual bool send(const std::string& message) = 0;
};
std::unique_ptr<Socket> connect(const char* url);

// Read the public map once after the live stream opens. Destruction cancels an in-flight GET.
struct SnapshotRequest {
    virtual ~SnapshotRequest() = default;
    virtual bool poll(std::string& body) = 0; // waiting: true and empty; complete: true and nonempty; error: false
};
std::unique_ptr<SnapshotRequest> fetch_hamdv_state();
} // namespace nbtv::reporter
