#pragma once
#include <memory>
#include <string>

namespace nbtv::reporter {
inline constexpr char endpoint[] = "wss://qso.freedv.org/socket.io/?EIO=4&transport=websocket";
inline constexpr int max_message = 256 * 1024;

// One complete Engine.IO text packet per WebSocket message. poll never waits on network I/O.
struct Socket {
    virtual ~Socket() = default;
    virtual bool poll(std::string& message) = 0; // no packet yet: true and empty; disconnected: false
    virtual bool send(const std::string& message) = 0;
};
std::unique_ptr<Socket> connect(const char* url);
} // namespace nbtv::reporter
