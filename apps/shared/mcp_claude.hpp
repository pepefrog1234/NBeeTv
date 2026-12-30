#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <string_view>

namespace nbtv::mcp {

// Only plain values cross the socket boundary. All authorization state is
// owned by a dedicated HTTP listener and accessed under its workers' lock.
struct WebReply {
    std::string status, body, headers;
    bool html = false;
};

struct WebRequest {
    std::string method, target, origin, cookie;
};

class ClaudeAuthorization {
public:
    static constexpr int default_days = 90;
    static constexpr int default_cache_minutes = 10;
    static constexpr bool valid_cache_minutes(int minutes) {
        return minutes == 10 || minutes == 30 || minutes == 60 || minutes == 360 ||
               minutes == 720 || minutes == 1440;
    }
    void set_cache_minutes(int minutes) { if (valid_cache_minutes(minutes)) cache_minutes_ = minutes; }
    static constexpr bool valid_days(int days) {
        return days == 7 || days == 30 || days == 90 || days == 365;
    }
    void set_days(int days) { if (valid_days(days)) next_days_ = days; }
    int64_t remaining_seconds() const;
    std::string publish(std::string origin);
    bool renew();
    std::string pin() const;
    bool connected() const;
    bool valid_origin(std::string_view host, std::string_view origin) const;
    bool accepts(std::string_view bearer) const;
    std::string challenge() const;
    WebReply handle(const WebRequest&, std::string_view body);
#ifdef __APPLE__
    bool save_grant(uint16_t port, void* buffer, size_t capacity, size_t& used) const;
    std::string restore_grant(std::string_view origin, uint16_t port, const void* buffer, size_t size);
#endif

private:
    using Deadline = std::chrono::nanoseconds;
    using Fields = std::map<std::string, std::string>;
    struct Grant {
        std::string client, challenge, state, cookie;
        Deadline expires;
        int days = default_days; // bound to the duration shown on this consent page
    };
    int next_days_ = default_days;
    int cache_minutes_ = default_cache_minutes;
    std::string base_, pin_, grant_code_, access_, refresh_;
    int remaining_ = 0;
    Deadline pin_until_{}, access_until_{}, refresh_until_{};
    std::deque<std::string> clients_;
    std::map<std::string, Grant> pending_;
    Grant grant_;
    std::string owner_;

    WebReply registration(std::string_view body);
    WebReply authorize(Fields& params);
    WebReply confirm(Fields& params, const WebRequest& request);
    WebReply token(Fields& params);
};

} // namespace nbtv::mcp
