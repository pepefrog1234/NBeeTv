#include "freedv_reporter.h"

#ifdef NBTV_REPORTER_DISABLED
nbtv_spots* nbtv_spots_create() { return nullptr; }
nbtv_spots* nbtv_hamdv_spots_create() { return nullptr; }
void nbtv_spots_destroy(nbtv_spots*) {}
void nbtv_spots_set_open(nbtv_spots*, int) {}
void nbtv_spots_set_local(nbtv_spots*, int, int64_t, const char*) {}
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
#include <optional>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr auto rx_window = 5s;
constexpr auto hamdv_last_heard = 5min;

struct Reception {
    Clock::time_point at;
    std::optional<double> snr_db;
    bool matchable = true; // A map snapshot or an RX carried across a QSY is history only.
};

// The web dashboard joins events by Socket.IO session ID, not callsign. A
// station can be connected from several rigs at once. See qso.freedv.org/static/js/index.js.
struct Station {
    uint64_t id = 0;
    std::string call, grid, message, mode, heard;
    int64_t hz = 0;
    bool nbeetv = false, tx = false;
    std::optional<Reception> received;
    uint64_t last_map_rx = 0;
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

bool same_ascii(std::string_view a, std::string_view b) {
    auto upper = [](char c) { return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : int(c); };
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [&](char x, char y) {
        return upper(x) == upper(y);
    });
}

// Protocol v2 batches live reports. Use their UTC time so an event sent before
// key-down cannot become a match just because its packet arrived afterwards.
// Convert the age once; expiry and local TX boundaries use the monotonic clock.
std::optional<Clock::time_point> rx_time(yyjson_val* stamp) {
    using namespace std::chrono;
    const auto now = Clock::now();
    if (!stamp) return now;
    auto s = text(stamp);
    if (s.ends_with("+00:00")) s.remove_suffix(6);
    else if (s.ends_with('Z')) s.remove_suffix(1);
    else return {};
    // UTC datetime.isoformat(): YYYY-MM-DDTHH:MM:SS[.ffffff]
    if (s.size() < 19 || s.size() > 26 || s[4] != '-' || s[7] != '-' || s[10] != 'T' ||
        s[13] != ':' || s[16] != ':' || (s.size() > 19 && (s[19] != '.' || s.size() == 20))) return {};
    auto number = [s](size_t offset, size_t n) {
        int value = 0;
        for (char c : s.substr(offset, n)) {
            if (c < '0' || c > '9') return -1;
            value = 10 * value + (c - '0');
        }
        return value;
    };
    const int y = number(0, 4), mo = number(5, 2), d = number(8, 2);
    const int h = number(11, 2), m = number(14, 2), sec = number(17, 2);
    int us = s.size() > 19 ? number(20, 6) : 0;
    if (y < 1970 || mo < 1 || d < 1 || h < 0 || h > 23 || m < 0 || m > 59 ||
        sec < 0 || sec > 59 || us < 0) return {};
    const auto date = year(y) / mo / d;
    if (!date.ok()) return {};
    for (size_t i = s.size(); i < 26; ++i) us *= 10;
    const auto sent = sys_days(date) + hours(h) + minutes(m) + seconds(sec) + microseconds(us);
    const auto age = floor<microseconds>(system_clock::now()) - sent;
    if (age >= rx_window || age < -rx_window) return {};
    return now - duration_cast<Clock::duration>(std::max(age, 0us));
}

bool by_call(const Station& a, const Station& b) {
    return std::tie(a.call, a.id) < std::tie(b.call, b.id);
}

// Worker-owned. Station details and reports arrive separately, both as live
// events and inside multiple bulk_update packets.
struct Directory {
    uint64_t& next_id;
    std::map<std::string, Station> entries;

    bool apply(yyjson_val* event) {
        auto kind = text(yyjson_arr_get(event, 0));
        if (kind != "new_connection" && kind != "remove_connection" && kind != "tx_report" &&
            kind != "freq_change" && kind != "message_update" && kind != "rx_report") return false;
        auto* data = yyjson_arr_get(event, 1);
        auto field = [data](const char* key) { return yyjson_obj_get(data, key); };
        auto sid = text(field("sid"));
        if (sid.empty() || sid.size() > 128) return false;
        std::string key(sid);
        if (kind == "remove_connection") return entries.erase(key) != 0;
        if (kind == "rx_report") {
            auto it = entries.find(key);
            if (it == entries.end() || !it->second.nbeetv || it->second.tx) return false;
            auto& s = it->second;
            // sid is the receiver. A voice-only signal has no decoded callsign.
            // Reporter clears RX with an empty mode and callsign on a QSY.
            if (!yyjson_is_str(field("mode"))) return false;
            const auto mode = text(field("mode"));
            if (mode.empty()) {
                if (!s.received || !yyjson_is_str(field("callsign")) || !text(field("callsign")).empty()) return false;
                s.received.reset();
            } else {
                if (mode.find_first_not_of(" \t\n\r") == std::string_view::npos) return false;
                const auto time = rx_time(field("last_update"));
                if (!time || (s.received && *time <= s.received->at)) return false;
                // Use only this report's measurement. Never carry an SNR over
                // to another report, even for the same station and frequency.
                Reception report{*time, std::nullopt};
                if (auto* snr = field("snr"); yyjson_is_num(snr)) {
                    const double db = yyjson_get_num(snr);
                    if (db >= -128 && db <= 127) report.snr_db = db;
                }
                s.received = report;
            }
            return true;
        }
        if (entries.size() >= 4096 && !entries.contains(key)) return false;
        auto& s = entries[key];
        if (kind == "new_connection") {
            if (s.id != 0) s = {};  // A replacement must not inherit old tuning data.
            s.id = ++next_id;
            s.call = label(field("callsign"), 32);
            s.grid = label(field("grid_square"), 12);
        } else if (kind == "freq_change") {
            const auto hz = frequency(field("freq"));
            if (s.hz != hz) s.received.reset();
            s.hz = hz;
        } else if (kind == "tx_report") {
            // A station's FreeDV mode carried in NBeeTV is reported via containing_mode
            // (e.g. mode "RADEV2" + containing_mode "NBeeTV"); a subsequent tx_report
            // without containing_mode clears it.
            const auto mode = text(field("mode"));
            const bool valid_mode = mode.find_first_not_of(" \t\n\r") != std::string_view::npos;
            const bool carried_in_nbeetv = same_ascii(text(field("containing_mode")), "NBeeTV") ||
                                           same_ascii(mode, "NBeeTV");
            s.nbeetv = valid_mode && carried_in_nbeetv && yyjson_is_bool(field("transmitting"));
            s.tx = yyjson_get_bool(field("transmitting"));
            if (s.tx || !s.nbeetv) s.received.reset();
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
        std::sort(list.begin(), list.end(), by_call);
        return list;
    }
};

// Public map station records, separate from the write-only Socket.IO login.
// https://hamdv.rfcake.com/app.js uses /api/state followed by sequenced /live deltas.
std::string hamdv_mode(yyjson_val* value) {
    auto mode = label(value, 32);
    if (mode == "RADEV1") return "RADE V1";
    if (mode == "RADEV2") return "RADE V2";
    if (mode == "NORA" || mode == "NORA1" || mode == "NORAV1") return "NORA V1";
    if (mode == "NORA2" || mode == "NORAV2") return "NORA V2";
    if (mode == "MONDRIAN1" || mode == "MONDRIAN") return "Mondrian";
    if (mode == "ESCHER1" || mode == "ESCHER") return "Escher";
    if (mode == "PACEV1") return "PACE V1";
    return mode;  // Other modes on the map are viewable even without a local codec.
}

struct HamDVDirectory {
    uint64_t& next_id;
    std::map<uint64_t, Station> entries;
    uint64_t seq = 0;
    bool changed = false;

    // The map sends complete stations, not patches. A new record with no RX
    // must clear the old SNR, even when the same callsign is still online.
    bool update(const std::string& json, bool initial, Clock::time_point received) {
        std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc(
            yyjson_read(json.data(), json.size(), 0), yyjson_doc_free);
        if (!doc) return false;
        auto* root = yyjson_doc_get_root(doc.get());
        auto* serial = yyjson_obj_get(root, "seq");
        auto* stamp = yyjson_obj_get(root, "now");
        if (!yyjson_is_uint(serial) || !yyjson_is_uint(stamp)) return false;
        const auto index = yyjson_get_uint(serial);
        if (!initial && index <= seq) return true;
        auto* items = yyjson_obj_get(root, initial ? "stations" : "s");
        auto* removed = yyjson_obj_get(root, "r");
        if (!yyjson_is_arr(items) || (!initial && !yyjson_is_arr(removed))) return false;
        seq = index;
        size_t i, count;
        yyjson_val* item;
        if (!initial) {
            yyjson_arr_foreach(removed, i, count, item) {
                if (yyjson_is_uint(item) && entries.erase(yyjson_get_uint(item))) changed = true;
            }
        }
        const auto now = yyjson_get_uint(stamp);
        yyjson_arr_foreach(items, i, count, item) {
            auto* id = yyjson_obj_get(item, "id");
            if (!yyjson_is_uint(id)) continue;
            const auto key = yyjson_get_uint(id);
            auto call = label(yyjson_obj_get(item, "call"), 32);
            if (call.empty()) {
                if (entries.erase(key)) changed = true;
                continue;
            }
            if (entries.size() >= 4096 && !entries.contains(key)) return false;
            auto& s = entries[key];
            if (!s.id || s.call != call) {
                s = {};
                s.id = ++next_id;
            }
            const auto previous_hz = s.hz;
            const auto previous_rx = s.received;
            s.call = std::move(call);
            s.grid = label(yyjson_obj_get(item, "grid"), 12);
            s.hz = frequency(yyjson_obj_get(item, "freq"));
            s.mode = hamdv_mode(yyjson_obj_get(item, "mode"));
            s.message = label(yyjson_obj_get(item, "msg"), 1024);
            s.tx = yyjson_get_bool(yyjson_obj_get(item, "tx"));
            s.heard.clear();
            s.received.reset();
            auto* rx = yyjson_obj_get(item, "rx");
            auto* at = yyjson_obj_get(rx, "at");
            auto* snr = yyjson_obj_get(rx, "snr");
            // Use the site's own time base. The operator's wall clock can be off.
            if (yyjson_is_uint(at) && yyjson_get_uint(at) <= now && yyjson_is_num(snr)) {
                const auto age = now - yyjson_get_uint(at);
                const auto db = yyjson_get_num(snr);
                if (age < std::chrono::duration_cast<std::chrono::milliseconds>(hamdv_last_heard).count() &&
                    db >= -128 && db <= 127) {
                    // /live repeats rx.at on unrelated status and dial changes.
                    // Do not restart the RX clock or match a previous frequency
                    // against a new local transmission when that happens.
                    const auto rx_stamp = yyjson_get_uint(at);
                    Reception rx_report{received - std::chrono::milliseconds(age), db,
                                        !initial && !s.tx && rx_stamp > s.last_map_rx};
                    if (rx_stamp == s.last_map_rx && previous_rx) {
                        rx_report.at = std::min(rx_report.at, previous_rx->at);
                        rx_report.matchable = previous_rx->matchable && previous_hz == s.hz && !s.tx;
                    }
                    s.last_map_rx = std::max(rx_stamp, s.last_map_rx);
                    s.received = rx_report;
                    s.heard = label(yyjson_obj_get(rx, "call"), 32);
                }
            }
            changed = true;
        }
        return true;
    }

    std::vector<Station> visible() {
        std::vector<Station> list;
        list.reserve(entries.size());
        for (const auto& [key, s] : entries) list.push_back(s);
        std::sort(list.begin(), list.end(), by_call);
        changed = false;
        return list;
    }
};
} // namespace

struct nbtv_spots {
    explicit nbtv_spots(bool map) : hamdv(map) {}
    const bool hamdv;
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
    int64_t local_tx_hz = 0;
    std::string local_call;
    Clock::time_point tx_since{};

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
            const int result = hamdv ? hamdv_session(id) : session(id);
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

    int hamdv_session(unsigned id) {
        using namespace nbtv::reporter;
        auto socket = connect(hamdv_live_endpoint);
        if (!socket) return NBTV_REPORTER_RETRY;
        HamDVDirectory directory{next_id, {}};
        std::unique_ptr<SnapshotRequest> request;
        std::vector<std::pair<Clock::time_point, std::string>> waiting;
        size_t pending = 0;
        bool loaded = false;
        auto deadline = Clock::now() + 20s;
        while (Clock::now() < deadline) {
            std::string packet;
            if (!socket->poll(packet)) break;
            const auto now = Clock::now();
            {
                std::lock_guard lock(mutex);
                if (stopping || generation != id) return NBTV_REPORTER_OFF;
            }
            // Subscribe before the single snapshot request. Updates arriving
            // during download are replayed only if newer than the snapshot.
            bool publish = false;
            if (!loaded) {
                if (!packet.empty()) {
                    pending += packet.size();
                    if (waiting.size() >= 512 || pending > max_snapshot) break;
                    waiting.emplace_back(now, std::move(packet));
                }
                if (!request && socket->ready()) {
                    request = fetch_hamdv_state();
                    if (!request) break;
                }
                std::string body;
                if (request && !request->poll(body)) break;
                if (!body.empty()) {
                    request.reset();
                    if (!directory.update(body, true, now)) break;
                    for (const auto& [when, update] : waiting)
                        if (!directory.update(update, false, when)) return NBTV_REPORTER_RETRY;
                    waiting.clear();
                    loaded = true;
                    publish = true;
                    deadline = now + 90s;
                }
            } else if (!packet.empty()) {
                if (!directory.update(packet, false, now)) break;
                deadline = now + 90s;
                publish = directory.changed;
            }
            if (publish) {
                auto list = directory.visible();
                std::lock_guard lock(mutex);
                if (stopping || generation != id) return NBTV_REPORTER_OFF;
                live.swap(list);
                status = NBTV_REPORTER_ONLINE;
            }
            if (packet.empty()) {
                std::unique_lock lock(mutex);
                if (changed.wait_for(lock, 50ms, [&] { return stopping || generation != id; }))
                    return NBTV_REPORTER_OFF;
            }
        }
        return NBTV_REPORTER_RETRY;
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

nbtv_spots* nbtv_spots_create() { return new nbtv_spots(false); }
nbtv_spots* nbtv_hamdv_spots_create() { return new nbtv_spots(true); }
void nbtv_spots_destroy(nbtv_spots* v) { delete v; }

void nbtv_spots_set_open(nbtv_spots* v, int open) {
    if (!v) return;
    std::lock_guard lock(v->mutex);
    if (v->open == (open != 0)) return;
    v->open = open != 0;
    if (!open) v->local_tx_hz = 0;
    ++v->generation;
    v->live.clear();
    v->status = open ? NBTV_REPORTER_CONNECTING : NBTV_REPORTER_OFF;
    if (open && !v->worker.joinable()) v->worker = std::thread(&nbtv_spots::run, v);
    v->changed.notify_one();
}

void nbtv_spots_set_local(nbtv_spots* v, int transmitting, int64_t hz, const char* callsign) {
    if (!v) return;
    const auto tx_hz = transmitting && hz > 0 ? hz : 0;
    const char* call = callsign ? callsign : "";
    if (tx_hz == v->local_tx_hz && same_ascii(v->local_call, call)) return;
    v->local_tx_hz = tx_hz;
    v->local_call = call;
    v->tx_since = Clock::now();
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
    const auto now = Clock::now();
    for (const auto& s : v->displayed) {
        const bool receiving = !s.tx && s.received && now - s.received->at < rx_window;
        const bool related = receiving && s.received->matchable && s.hz > 0 &&
                             s.hz == v->local_tx_hz && s.received->at >= v->tx_since &&
                             !same_ascii(s.call, v->local_call);
        const bool recent = v->hamdv && s.received && now - s.received->at < hamdv_last_heard;
        const auto snr = (recent || receiving) ? s.received->snr_db : std::nullopt;
        v->rows.push_back({s.id, s.hz, s.tx, s.call.c_str(), s.grid.c_str(), s.message.c_str(), receiving, related,
                           snr.has_value(), snr.value_or(0), s.mode.c_str(), recent ? s.heard.c_str() : ""});
    }
    if (v->hamdv) {
        std::stable_sort(v->rows.begin(), v->rows.end(), [](const auto& a, const auto& b) {
            return std::tie(a.transmitting, a.receiving) > std::tie(b.transmitting, b.receiving);
        });
    }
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
