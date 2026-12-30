#pragma once

#include <functional>
#include <memory>
#include <string>

namespace nbtv::mcp {

// HTTP request metadata is validated against the parsed RPC, before dispatch.
struct HttpHeaders { std::string version, method, name; };

// Each client has a separate worker and session. Input lines omit CR/LF.
// Output may be empty or contain one or more complete LF-terminated messages.
struct Session {
    virtual ~Session() = default;
    virtual std::string request(const std::string& line) = 0;
    HttpHeaders headers;
    // Scoped to this HTTP request. Recheck after blocking on a local event.
    std::function<bool()> authorized;
    int http_status = 200;
    virtual std::string tick() = 0;
};
using Factory = std::function<std::unique_ptr<Session>()>;

struct Listener {
    virtual ~Listener() = default;
};

// The factory runs off the GUI thread. A null listener means the local endpoint
// could not be reserved (for example, another instance already owns it).
// Periodic housekeeping runs on the existing acceptor even with no clients.
std::unique_ptr<Listener> listen(const std::string& instance, Factory make, std::function<void()> housekeeping = {});

// Dedicated --mcp process. stdin and stdout are exclusively JSON-RPC.
int relay(const std::string& instance);

} // namespace nbtv::mcp
