#include "freedv_reporter.h"

#ifdef NBTV_REPORTER_DISABLED
nbtv_spots* nbtv_spots_create() { return nullptr; }
void nbtv_spots_destroy(nbtv_spots*) {}
void nbtv_spots_set_open(nbtv_spots*, int) {}
int nbtv_spots_snapshot(nbtv_spots*, const nbtv_spot** rows, int* count) {
    if (rows) *rows = nullptr;
    if (count) *count = 0;
    return NBTV_REPORTER_OFF;
}
int nbtv_spots_current(nbtv_spots*, uint64_t, int64_t) { return 0; }
#else

#include "reporter_socket.hpp"
#include <yyjson.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// The web dashboard joins events by Socket.IO session ID, not callsign. A
// station can be connected from several rigs at once. See qso.freedv.org/static/js/index.js.
struct Station {
    uint64_t id = 0;
    std::string call, grid, message;
    int64_t hz = 0;
    bool nbeetv = false, tx = false;
};

std::string_view text(yyjson_val* value) {
    if (!yyjson_is_str(value)) return {};
    return {yyjson_get_str(value), yyjson_get_len(value)};
}

std::string label(yyjson_val* value, size_t limit) {
    auto s = text(value);
    if (s.size() > limit) return {};
    std::string out(s);
    for (auto& c : out) if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) c = ' ';
    return out;
}

int64_t frequency(yyjson_val* value) {
    if (!yyjson_is_num(value)) return 0;
    const double hz = yyjson_get_num(value);
    return hz > 0 && hz <= 1'000'000'000'000 && std::floor(hz) == hz ? static_cast<int64_t>(hz) : 0;
}

bool is_nbeetv(std::string_view mode) {
    constexpr std::string_view name = "nbeetv";
    return mode.size() == name.size() && std::equal(mode.begin(), mode.end(), name.begin(), [](char c, char lower) {
        return c == lower || c == lower - ('a' - 'A');
    });
}

// Worker-owned. new_connection, freq_change, tx_report and message_update
// arrive separately, both as live events and inside multiple bulk_update packets.
struct Directory {
    uint64_t& next_id;
    std::map<std::string, Station> entries;

    bool apply(yyjson_val* event) {
        auto kind = text(yyjson_arr_get(event, 0));
        if (kind != "new_connection" && kind != "remove_connection" && kind != "tx_report" &&
            kind != "freq_change" && kind != "message_update") return false;
        auto* data = yyjson_arr_get(event, 1);
        auto field = [data](const char* key) { return yyjson_obj_get(data, key); };
        auto sid = text(field("sid"));
        if (sid.empty() || sid.size() > 128) return false;
        std::string key(sid);
        if (kind == "remove_connection") return entries.erase(key) != 0;
        if (entries.size() >= 4096 && !entries.contains(key)) return false;
        auto& s = entries[key];
        if (kind == "new_connection") {
            if (s.id != 0) s = {};  // A replacement must not inherit old tuning data.
            s.id = ++next_id;
            s.call = label(field("callsign"), 32);
            s.grid = label(field("grid_square"), 12);
        } else if (kind == "freq_change") {
            s.hz = frequency(field("freq"));
        } else if (kind == "tx_report") {
            // Only the station's own TX Mode qualifies it, even while listening.
            s.nbeetv = is_nbeetv(text(field("mode"))) && yyjson_is_bool(field("transmitting"));
            s.tx = yyjson_get_bool(field("transmitting"));
        } else {
            s.message = label(field("message"), 1024);
        }
        return true;
    }

    bool update(std::string_view json) {
        if (json.size() > nbtv::reporter::max_message) return false;
        std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc(
            yyjson_read(json.data(), json.size(), 0), yyjson_doc_free);
        if (!doc) return false;
        auto* event = yyjson_doc_get_root(doc.get());
        if (text(yyjson_arr_get(event, 0)) != "bulk_update") return apply(event);
        bool changed = false;
        size_t i, count;
        auto* items = yyjson_arr_get(event, 1);
        yyjson_val* item;
        yyjson_arr_foreach(items, i, count, item) {
            if (apply(item)) changed = true;
        }
        return changed;
    }

    std::vector<Station> visible() const {
        std::vector<Station> list;
        for (const auto& [sid, s] : entries)
            if (s.id && s.nbeetv && !s.call.empty()) list.push_back(s);
        // Keep row order stable when a station keys up or changes frequency.
        std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) {
            return std::tie(a.call, a.id) < std::tie(b.call, b.id);
        });
        return list;
    }
};
} // namespace

struct nbtv_spots {
    std::mutex mutex;
    std::condition_variable changed;
    bool open = false, stopping = false;
    unsigned generation = 0;
    int status = NBTV_REPORTER_OFF;
    std::vector<Station> live;
    uint64_t next_id = 0;
    std::thread worker;

    // UI only. Keep strings alive across network updates until the next UI snapshot.
    std::vector<Station> displayed;
    std::vector<nbtv_spot> rows;

    ~nbtv_spots() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        changed.notify_one();
        if (worker.joinable()) worker.join();
    }

    void run() {
        auto delay = 2s;
        std::unique_lock lock(mutex);
        while (!stopping) {
            changed.wait(lock, [&] { return stopping || (open && status != NBTV_REPORTER_REFUSED); });
            if (stopping) break;
            const unsigned id = generation;
            status = NBTV_REPORTER_CONNECTING;
            lock.unlock();
            const int result = session(id);
            lock.lock();
            if (stopping) break;
            if (generation != id) { delay = 2s; continue; }
            live.clear();
            if (status == NBTV_REPORTER_ONLINE) delay = 2s;
            status = result;
            if (result == NBTV_REPORTER_RETRY) {
                changed.wait_for(lock, delay, [&] { return stopping || generation != id; });
                delay = generation != id ? 2s : std::min(60s, delay * 2);
            }
        }
    }

    int session(unsigned id) {
        auto socket = nbtv::reporter::connect(nbtv::reporter::endpoint);
        if (!socket) return NBTV_REPORTER_RETRY;
        Directory directory{next_id, {}};
        enum class Phase { open, auth, ready };
        auto phase = Phase::open;
        auto deadline = Clock::now() + 15s;
        while (Clock::now() < deadline) {
            std::string packet;
            if (!socket->poll(packet)) break;
            {
                std::unique_lock lock(mutex);
                if (packet.empty())
                    changed.wait_for(lock, 30ms, [&] { return stopping || generation != id; });
                if (stopping || generation != id) return NBTV_REPORTER_OFF;
            }
            if (packet.empty()) continue;
            if (packet == "2") {
                if (!socket->send("3")) break;
                if (phase == Phase::ready) deadline = Clock::now() + 60s;
            } else if (phase == Phase::open && packet.starts_with("0{")) {
                if (!socket->send(R"(40{"role":"view","protocol_version":2})")) break;
                phase = Phase::auth;
            } else if (packet.starts_with("44") || packet.starts_with("41{")) {
                return NBTV_REPORTER_REFUSED;
            } else if (packet == "41" || packet == "1") {
                break;
            } else if (phase == Phase::auth && (packet == "40" || packet.starts_with("40{"))) {
                // The view role gets a Socket.IO acknowledgement, no connection_successful event.
                phase = Phase::ready;
                deadline = Clock::now() + 60s;
                std::lock_guard lock(mutex);
                if (generation == id) status = NBTV_REPORTER_ONLINE;
            } else if (phase == Phase::ready && packet.starts_with("42") &&
                       directory.update(std::string_view(packet).substr(2))) {
                auto list = directory.visible();
                std::lock_guard lock(mutex);
                if (generation == id) live.swap(list);
            }
        }
        return NBTV_REPORTER_RETRY;
    }
};

nbtv_spots* nbtv_spots_create() { return new nbtv_spots; }
void nbtv_spots_destroy(nbtv_spots* v) { delete v; }

void nbtv_spots_set_open(nbtv_spots* v, int open) {
    if (!v) return;
    std::lock_guard lock(v->mutex);
    if (v->open == (open != 0)) return;
    v->open = open != 0;
    ++v->generation;
    v->live.clear();
    v->status = open ? NBTV_REPORTER_CONNECTING : NBTV_REPORTER_OFF;
    if (open && !v->worker.joinable()) v->worker = std::thread(&nbtv_spots::run, v);
    v->changed.notify_one();
}

int nbtv_spots_snapshot(nbtv_spots* v, const nbtv_spot** rows, int* count) {
    if (rows) *rows = nullptr;
    if (count) *count = 0;
    if (!v || !rows || !count) return NBTV_REPORTER_OFF;
    int status;
    {
        std::lock_guard lock(v->mutex);
        status = v->status;
        v->displayed = v->live;
    }
    v->rows.clear();
    v->rows.reserve(v->displayed.size());
    for (const auto& s : v->displayed)
        v->rows.push_back({s.id, s.hz, s.tx, s.call.c_str(), s.grid.c_str(), s.message.c_str()});
    *count = static_cast<int>(v->rows.size());
    if (*count) *rows = v->rows.data();
    return status;
}

int nbtv_spots_current(nbtv_spots* v, uint64_t id, int64_t hz) {
    if (!v || !id || hz <= 0) return 0;
    std::lock_guard lock(v->mutex);
    return v->status == NBTV_REPORTER_ONLINE &&
           std::any_of(v->live.begin(), v->live.end(), [&](const auto& s) { return s.id == id && s.hz == hz; });
}
#endif
