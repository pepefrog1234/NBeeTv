#include "freedv_reporter.h"
#include "reporter_socket.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <thread>
#include <utility>

// FreeDV Reporter v2, write-only. The public server speaks Socket.IO over Engine.IO v4.
// https://github.com/freedv/freedv-backend/blob/main/src/reporting/FreeDVReporter.cpp
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using nbtv::reporter::Socket;

std::string upper(const char* value) {
    std::string s(value ? value : "");
    for (auto& c : s) if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
    return s;
}

// Callsigns and grids are constrained ASCII. Public messages are escaped separately.
bool valid_call(const std::string& call) {
    static const std::regex pattern("([A-Z0-9]+/)?[A-Z0-9]{1,3}[0-9][A-Z0-9]*[A-Z](/[A-Z0-9]+)?");
    return call.size() <= 24 && std::regex_match(call, pattern);
}

int validate(const std::string& call, const std::string& grid, int64_t hz) {
    if (!valid_call(call)) return NBTV_REPORTER_CALLSIGN;
    static const std::regex locator("[A-R]{2}[0-9]{2}([A-X]{2})?");
    if (!std::regex_match(grid, locator)) return NBTV_REPORTER_GRID;
    if (hz <= 0 || hz > 1'000'000'000'000) return NBTV_REPORTER_FREQUENCY;
    return NBTV_REPORTER_OFF;
}

struct Station {
    std::string call, grid;
    int64_t hz = 0;
    bool tx = false;
    bool operator==(const Station&) const = default;
};

std::string auth(const Station& s) {
#if defined(__APPLE__)
    constexpr auto os = "macOS";
#elif defined(_WIN32)
    constexpr auto os = "Windows";
#else
    constexpr auto os = "Linux";
#endif
    return "40{\"role\":\"report_wo\",\"protocol_version\":2,\"callsign\":\"" + s.call +
           "\",\"grid_square\":\"" + s.grid + "\",\"version\":\"NBeeTV " NBTV_REPORTER_VERSION
           "\",\"rx_only\":false,\"os\":\"" + os + "\"}";
}

std::string tx_report(bool tx) {
    return std::string("42[\"tx_report\",{\"mode\":\"NBeeTV\",\"transmitting\":") + (tx ? "true}]" : "false}]");
}

std::string message_update(const std::string& message) {
    std::string packet = "42[\"message_update\",{\"message\":\"";
    // The validator already excludes control characters.
    for (char c : message) {
        if (c == '"' || c == '\\') packet += '\\';
        packet += c;
    }
    return packet + "\"}]";
}

struct Spot {
    std::string call;
    int snr;
    Clock::time_point received;
};
} // namespace

struct nbtv_reporter {
    std::mutex mutex;
    std::condition_variable changed;
    Station wanted;
    std::string message;
    unsigned generation = 0;
    int status = NBTV_REPORTER_OFF;
    bool stopping = false;
    std::optional<Spot> spot;
    Clock::time_point next_spot{};
    std::thread worker;

    ~nbtv_reporter() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        changed.notify_one();
        if (worker.joinable()) worker.join();
    }

    int update(Station s) {
        std::lock_guard lock(mutex);
        if (wanted == s) return status;
        if (wanted.call != s.call || wanted.grid != s.grid) {
            ++generation;  // Even a quick off/on invalidates the old authenticated socket.
            status = s.call.empty() ? NBTV_REPORTER_OFF : NBTV_REPORTER_CONNECTING;
        }
        spot.reset();
        if (s.hz != wanted.hz) next_spot = {};
        wanted = std::move(s);
        if (!worker.joinable() && !wanted.call.empty()) worker = std::thread(&nbtv_reporter::run, this);
        changed.notify_one();
        return status;
    }

    // Only this worker owns the transport. Do not hold mutex during DNS, I/O or reconnect.
    void run() {
        auto delay = 2s;
        std::unique_lock lock(mutex);
        while (!stopping) {
            changed.wait(lock, [&] { return stopping || (!wanted.call.empty() && status != NBTV_REPORTER_REFUSED); });
            if (stopping) break;
            status = NBTV_REPORTER_CONNECTING;
            const unsigned id = generation;
            lock.unlock();
            const int result = session(id);
            lock.lock();
            if (stopping) break;
            if (generation != id) { delay = 2s; continue; }
            if (status == NBTV_REPORTER_ONLINE) delay = 2s;
            status = result;
            spot.reset(); // never replay an old reception after reconnect
            if (result == NBTV_REPORTER_RETRY) {
                changed.wait_for(lock, delay, [&] { return stopping || generation != id; });
                delay = generation != id ? 2s : std::min(60s, delay * 2);
            }
        }
    }

    int session(unsigned id) {
#ifdef NBTV_REPORTER_DISABLED
        return NBTV_REPORTER_OFF;
#else
        auto socket = nbtv::reporter::connect(nbtv::reporter::endpoint);
        if (!socket) return NBTV_REPORTER_RETRY;
        enum class Phase { open, auth, ready };
        Phase phase = Phase::open;
        auto deadline = Clock::now() + 15s;
        auto next_frequency = Clock::time_point{};
        int64_t sent_hz = 0;
        std::optional<bool> sent_tx;
        std::string sent_message;
        while (Clock::now() < deadline) {
            std::string packet;
            if (!socket->poll(packet)) break;
            Station station;
            std::string current_message;
            std::optional<Spot> rx;
            {
                std::unique_lock lock(mutex);
                if (stopping || generation != id) {
                    lock.unlock();
                    if (sent_tx.value_or(false)) socket->send(tx_report(false));
                    if (phase == Phase::ready) socket->send("41");
                    return NBTV_REPORTER_OFF;
                }
                station = wanted;
                current_message = message;
                rx = std::exchange(spot, std::nullopt);
            }
            const auto now = Clock::now();
            if (packet == "2") {
                if (!socket->send("3")) break;
                if (phase == Phase::ready) deadline = now + 60s;
            } else if (packet.starts_with("0{") && phase == Phase::open) {
                if (!socket->send(auth(station))) break;
                phase = Phase::auth;
            } else if (packet.starts_with("44") || (packet.starts_with("41") && packet.size() > 2)) {
                return NBTV_REPORTER_REFUSED;
            } else if (packet == "41" || packet == "1") {
                break;
            } else if (phase == Phase::auth && packet.starts_with("42[\"connection_successful\"")) {
                // The server can acknowledge Socket.IO with 40 and still refuse the station.
                phase = Phase::ready;
                deadline = now + 60s;
            }
            if (phase == Phase::ready) {
                const bool edge = sent_tx != station.tx;
                if (sent_hz != station.hz && (edge || now >= next_frequency)) {
                    if (!socket->send("42[\"freq_change\",{\"freq\":" + std::to_string(station.hz) + "}]")) break;
                    sent_hz = station.hz;
                    next_frequency = now + 500ms;
                }
                if (edge) {
                    if (!socket->send(tx_report(station.tx))) break;
                    sent_tx = station.tx;
                    std::lock_guard lock(mutex);
                    if (generation == id) status = NBTV_REPORTER_ONLINE;
                }
                if (sent_message != current_message) {
                    if (!socket->send(message_update(current_message))) break;
                    sent_message = current_message;
                }
                if (rx && !station.tx && sent_hz == station.hz && now - rx->received < 2s) {
                    if (!socket->send("42[\"rx_report\",{\"callsign\":\"" + rx->call +
                                      "\",\"mode\":\"NBeeTV\",\"snr\":" + std::to_string(rx->snr) + "}]")) break;
                }
            }
            if (packet.empty()) {
                std::unique_lock lock(mutex);
                changed.wait_for(lock, 80ms, [&] {
                    return stopping || generation != id || station != wanted || message != current_message || spot;
                });
            }
        }
        return NBTV_REPORTER_RETRY;
#endif
    }
};

nbtv_reporter* nbtv_reporter_create() { return new nbtv_reporter; }
void nbtv_reporter_destroy(nbtv_reporter* reporter) { delete reporter; }

int nbtv_reporter_validate(const char* call, const char* grid, int64_t hz) {
    return validate(upper(call), upper(grid), hz);
}

int nbtv_reporter_message_valid(const char* message) {
    if (!message) return 0;
    auto p = reinterpret_cast<const unsigned char*>(message);
    int count = 0;
    while (*p) {
        if (++count > NBTV_REPORTER_MESSAGE_MAX) return 0;
        const unsigned lead = *p++;
        if (lead < 0x20 || lead == 0x7f) return 0;
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return 0;
        const int extra = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        unsigned scalar = lead & (0x3f >> extra);
        for (int i = 0; i < extra; ++i) {
            if ((*p & 0xc0) != 0x80) return 0;
            scalar = (scalar << 6) | (*p++ & 0x3f);
        }
        // Reject overlong encodings, surrogates, controls and line separators.
        if ((extra == 2 && scalar < 0x800) || (extra == 3 && scalar < 0x10000) ||
            (scalar >= 0xd800 && scalar <= 0xdfff) || scalar > 0x10ffff ||
            scalar < 0xa0 || scalar == 0x2028 || scalar == 0x2029) return 0;
    }
    return 1;
}

void nbtv_reporter_set_message(nbtv_reporter* r, const char* message) {
    if (!r || !nbtv_reporter_message_valid(message)) return;
    std::lock_guard lock(r->mutex);
    if (r->message == message) return;
    r->message = message;
    r->changed.notify_one();
}

int nbtv_reporter_update(nbtv_reporter* r, int active, const char* call, const char* grid, int64_t hz, int tx) {
    if (!r) return NBTV_REPORTER_OFF;
#ifdef NBTV_REPORTER_DISABLED
    return NBTV_REPORTER_OFF;
#endif
    if (!active) return r->update({});
    Station s{upper(call), upper(grid), hz, tx != 0};
    if (int invalid = validate(s.call, s.grid, hz)) {
        r->update({});
        return invalid;
    }
    return r->update(std::move(s));
}

void nbtv_reporter_rx(nbtv_reporter* r, const char* call, double db) {
    if (!r || !call || !std::isfinite(db)) return;
    const auto source = upper(call);
    if (!source.empty() && !valid_call(source)) return;
    const auto now = Clock::now();
    std::lock_guard lock(r->mutex);
    if (r->status != NBTV_REPORTER_ONLINE || r->wanted.tx || source == r->wanted.call || now < r->next_spot) return;
    r->spot = Spot{source, int(std::round(std::clamp(db, -128.0, 127.0))), now};
    r->next_spot = now + 1s;
    r->changed.notify_one();
}
