#pragma once

#include "mcp_transport.hpp"

#include <cstdint>

namespace nbtv::mcp {

// A new 256-bit bearer secret encoded as lowercase hex, or empty on failure.
std::string new_http_token();

// One JSON-RPC message and one fresh Session per authenticated POST to
// http://127.0.0.1:<port>/mcp. The factory must be safe on worker threads.
std::unique_ptr<Listener> listen_http(uint16_t port, const std::string& token, Factory make);

// Keep the socket reserved and invalidate pending replies using the old token.
bool rotate_http_token(Listener& listener, const std::string& token);
// Abort queued data replies when the user removes a picture or withdraws
// permission. OAuth messages never carry receiver data and stay independent.
void invalidate_http_data(Listener* listener);

std::unique_ptr<Listener> listen_claude(uint16_t port, Factory make);
std::string publish_claude(Listener& listener, const std::string& origin);
std::string claude_code(Listener& listener);
bool claude_connected(Listener& listener);
void set_claude_days(Listener& listener, int days);
void set_claude_cache_minutes(Listener& listener, int minutes);
int64_t claude_remaining_seconds(Listener& listener);
int claude_last_response(Listener& listener);
bool renew_claude(Listener& listener);
#ifdef __APPLE__
bool suspend_claude(Listener& listener, void* buffer, size_t capacity, size_t& used);
std::string resume_claude(Listener& listener, const std::string& origin, const void* buffer, size_t size);
#endif

} // namespace nbtv::mcp
