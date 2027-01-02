#include "freedv_reporter.h"
#include "reporter_socket.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string_view>
#include <thread>

namespace {
using namespace std::chrono_literals;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "Spots test failed at %d: %s\n", __LINE__, #x); std::abort(); } } while (false)

std::mutex mutex;
std::condition_variable event;
std::deque<std::string> incoming;
int opened = 0, closed = 0, auth = 0, pong = 0;
bool hamdv = false, connected = false;
int requests = 0, packets = 0;
std::string response;

struct LocalSnapshot final : nbtv::reporter::SnapshotRequest {
    bool poll(std::string& body) override {
        std::lock_guard lock(mutex);
        body.swap(response);
        return true;
    }
};

struct LocalSocket final : nbtv::reporter::Socket {
    bool ready() const override {
        std::lock_guard lock(mutex);
        return connected;
    }
    ~LocalSocket() override {
        std::lock_guard lock(mutex);
        ++closed;
        event.notify_one();
    }
    bool poll(std::string& packet) override {
        std::lock_guard lock(mutex);
        if (!incoming.empty()) {
            packet = std::move(incoming.front());
            incoming.pop_front();
            ++packets;
            event.notify_one();
        }
        return true;
    }
    bool send(const std::string& packet) override {
        std::lock_guard lock(mutex);
        CHECK(!hamdv);  // The map reader must never send application messages.
        // The viewer may never publish a callsign, a chat message or a report.
        if (packet == R"(40{"role":"view","protocol_version":2})") ++auth;
        else if (packet == "3") ++pong;
        else CHECK(false);
        event.notify_one();
        return true;
    }
};

void receive(std::string packet) {
    std::lock_guard lock(mutex);
    incoming.push_back(std::move(packet));
}

void wait_for(const int& counter, int expected) {
    std::unique_lock lock(mutex);
    CHECK(event.wait_for(lock, 6s, [&] { return counter >= expected; }));
}

// A heartbeat after a packet confirms the worker has consumed the entire batch.
void deliver(std::string packet) {
    static int expected = 0;
    receive(std::move(packet));
    receive("2");
    wait_for(pong, ++expected);
}

// Same wire format as Reporter v2. Tests use the age of the server report,
// independent of the local machine's time zone.
std::string stamped_rx(std::chrono::milliseconds age) {
    using namespace std::chrono;
    const auto t = floor<microseconds>(system_clock::now() - age);
    const auto date = floor<days>(t);
    const year_month_day ymd(date);
    const hh_mm_ss time(t - date);
    char stamp[48];
    std::snprintf(stamp, sizeof(stamp), "%04d-%02u-%02uT%02d:%02d:%02d.%06d+00:00",
                  int(ymd.year()), unsigned(ymd.month()), unsigned(ymd.day()), int(time.hours().count()),
                  int(time.minutes().count()), int(time.seconds().count()), int(time.subseconds().count()));
    return std::string(R"(42["bulk_update",[["rx_report",{"sid":"a","receiver_callsign":"K1ABC","callsign":"","mode":"RADEV2","containing_mode":"NBeeTV","snr":-5,"last_update":")") +
           stamp + R"("}]]])";
}
} // namespace

namespace nbtv::reporter {
std::unique_ptr<Socket> connect(const char* url) {
    CHECK(std::string_view(url) == (hamdv ? "wss://hamdv.rfcake.com/live" : endpoint));
    std::lock_guard lock(mutex);
    ++opened;
    event.notify_one();
    return std::make_unique<LocalSocket>();
}
std::unique_ptr<SnapshotRequest> fetch_hamdv_state() {
    std::lock_guard lock(mutex);
    CHECK(hamdv && connected && std::string_view(hamdv_state_endpoint) == "https://hamdv.rfcake.com/api/state");
    ++requests;
    event.notify_one();
    return std::make_unique<LocalSnapshot>();
}
}

static void test_hamdv() {
    hamdv = true;
    auto* viewer = nbtv_hamdv_spots_create();
    const nbtv_spot* rows = nullptr;
    int count = 0;
    auto await_rows = [&](int expected, int state = NBTV_REPORTER_ONLINE, std::string_view message = {}) {
        for (int i = 0; i < 300; ++i) {
            if (nbtv_spots_snapshot(viewer, &rows, &count) == state && count == expected &&
                (message.empty() || (count == 1 && rows[0].message == message))) return;
            std::this_thread::sleep_for(10ms);
        }
        CHECK(false);
    };
    await_rows(0, NBTV_REPORTER_OFF);
    CHECK(!opened && !requests);
    nbtv_spots_set_open(viewer, 1);
    nbtv_spots_set_open(viewer, 1);
    wait_for(opened, 1);
    {
        std::lock_guard lock(mutex);
        CHECK(!requests);
        connected = true;
    }
    wait_for(requests, 1);
    // The first delta is already covered by the snapshot. The second must win.
    receive(R"({"seq":7,"now":999000,"s":[],"r":[2]})");
    receive(R"({"seq":9,"now":1000250,"s":[{"id":1,"call":"W1AW","grid":"FN31","freq":7140125,
        "mode":"NORAV2","tx":false,"msg":"hello\nworld","rx":{"at":1000000,"call":"W2AW","snr":0}}],"r":[3]})");
    wait_for(packets, 2);
    await_rows(0, NBTV_REPORTER_CONNECTING);
    {
        std::lock_guard lock(mutex);
        response = R"({"seq":8,"now":1000000,"chat":[{"text":"ignore"}],"stations":[
          {"id":1,"call":"W1AW","freq":3650000,"mode":"NORAV1"},
          {"id":2,"call":"W2AW","mode":"MONDRIAN1","tx":true,"freq":7140125},
          {"id":3,"call":"K3ABC","tx":true},
          {"id":4,"call":"A1BC","mode":"RADEV1","rx":{"at":990000,"snr":-7,"call":"K1ABC"}},
          {"id":5,"call":"B2CD","mode":"PACEV1","freq":-1,"rx":{"at":700000,"snr":17,"call":"expired"}},
          {"id":6,"call":"C3DE","rx":{"snr":null,"at":999950}},
          {"id":7,"call":"D4EF","rx":{"at":1999999,"snr":20}},
          {"id":8,"call":""}]})";
    }
    nbtv_spots_set_local(viewer, 1, 7140125, "K1ABC");
    await_rows(6);
    CHECK(rows[0].transmitting && std::string_view(rows[0].mode) == "Mondrian");
    const auto id = rows[1].id;
    CHECK(id && rows[1].hz == 7140125 && rows[1].receiving && !rows[1].related);
    CHECK(rows[1].has_snr && rows[1].snr_db == 0 && std::string_view(rows[1].heard) == "W2AW");
    CHECK(std::string_view(rows[1].mode) == "NORA V2" && std::string_view(rows[1].message) == "hello world");
    CHECK(nbtv_spots_current(viewer, id, 7140125));
    CHECK(!nbtv_spots_current(viewer, id, 7140126));
    CHECK(!nbtv_spots_current(viewer, rows[3].id, 0));
    const auto removed_id = rows[0].id;
    CHECK(!rows[2].receiving && rows[2].has_snr && rows[2].snr_db == -7 && std::string_view(rows[2].heard) == "K1ABC");
    CHECK(!rows[3].has_snr && !*rows[3].heard && !rows[3].hz && std::string_view(rows[3].mode) == "PACE V1");
    CHECK(!rows[4].has_snr && !rows[5].has_snr);
    receive(R"({"seq":9,"now":1000300,"s":[],"r":[1]})");
    receive(R"({"seq":10,"now":1000500,"s":[{"id":1,"call":"W1AW","mode":"RADEV2","freq":14123000}],"r":[2,4,5,6,7]})");
    await_rows(1);
    CHECK(rows[0].id == id && !rows[0].has_snr && !*rows[0].heard && rows[0].hz == 14123000);
    CHECK(std::string_view(rows[0].mode) == "RADE V2");
    CHECK(!nbtv_spots_current(viewer, id, 7140125) && !nbtv_spots_current(viewer, removed_id, 7140125));
    CHECK(nbtv_spots_current(viewer, id, 14123000));
    // A real-time RX may be highlighted. Merely updating the message or
    // changing the dial must never make an earlier reception a new match.
    auto update = [&](int seq, int hz, int at, bool related) {
        const std::string tag = std::to_string(seq);
        receive("{\"seq\":" + tag + ",\"now\":" + std::to_string(1001000 + seq) +
                ",\"s\":[{\"id\":1,\"call\":\"W1AW\",\"freq\":" + std::to_string(hz) +
                ",\"msg\":\"" + tag + "\",\"rx\":{\"at\":" + std::to_string(1001000 + at) +
                ",\"snr\":-5}}],\"r\":[]}");
        await_rows(1, NBTV_REPORTER_ONLINE, tag);
        CHECK(rows[0].id == id && rows[0].receiving && rows[0].related == related);
    };
    nbtv_spots_set_local(viewer, 1, 14123000, "K1ABC");
    update(11, 14123000, 11, true);
    update(12, 14123000, 11, true);
    nbtv_spots_set_local(viewer, 0, 14123000, "K1ABC");
    await_rows(1);
    CHECK(!rows[0].related);
    nbtv_spots_set_local(viewer, 1, 14123000, "K1ABC");
    update(13, 14123000, 11, false);
    update(14, 14123000, 14, true);
    update(15, 14123001, 15, false);
    update(16, 14123000, 15, false);
    update(17, 14123000, 17, true);
    nbtv_spots_set_local(viewer, 1, 14123000, "w1aw");
    update(18, 14123000, 18, false);
    receive(R"({"seq":19,"now":1001019,"s":[{"id":1,"call":"N0CALL","freq":14123000,"msg":"new"}],"r":[]})");
    await_rows(1, NBTV_REPORTER_ONLINE, "new");
    CHECK(!nbtv_spots_current(viewer, id, 14123000));
    const auto replacement = rows[0].id;
    CHECK(replacement != id && nbtv_spots_current(viewer, replacement, 14123000));
    nbtv_spots_set_open(viewer, 0);
    await_rows(0, NBTV_REPORTER_OFF);
    CHECK(!nbtv_spots_current(viewer, replacement, 14123000));
    wait_for(closed, 1);
    CHECK(requests == 1);
    nbtv_spots_set_open(viewer, 1);
    wait_for(requests, 2);
    nbtv_spots_set_local(viewer, 1, 14123000, "K1ABC");
    {
        std::lock_guard lock(mutex);
        response = R"({"seq":1,"now":1100000,"stations":[{"id":1,"call":"W1AW","mode":"NORA","freq":14123000,"rx":{"at":1100000,"snr":0}}]})";
    }
    await_rows(1);
    CHECK(rows[0].id != id && std::string_view(rows[0].mode) == "NORA V1");
    CHECK(rows[0].receiving && !rows[0].related && !nbtv_spots_current(viewer, replacement, 14123000));
    const auto reconnected = rows[0].id;
    CHECK(nbtv_spots_current(viewer, reconnected, 14123000));
    receive("not JSON");
    await_rows(0, NBTV_REPORTER_RETRY);
    CHECK(!nbtv_spots_current(viewer, reconnected, 14123000));
    nbtv_spots_destroy(viewer);
    CHECK(closed == 2 && requests == 2);
    std::puts("HamDV viewer: anonymous read, current dial checks, same-frequency TX, RX age, SNR and reconnect passed");
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--hamdv") {
        test_hamdv();
        return 0;
    }
    auto* viewer = nbtv_spots_create();
    const nbtv_spot* rows = nullptr;
    int count = 0;
    auto snapshot = [&](int n, int status = NBTV_REPORTER_ONLINE) {
        CHECK(nbtv_spots_snapshot(viewer, &rows, &count) == status);
        CHECK(count == n && (rows != nullptr) == (n != 0));
    };
    snapshot(0, NBTV_REPORTER_OFF);
    CHECK(opened == 0);
    nbtv_spots_set_open(viewer, 1);
    nbtv_spots_set_open(viewer, 1);
    receive("0{}");
    wait_for(auth, 1);
    snapshot(0, NBTV_REPORTER_CONNECTING);
    receive("40{}");
    deliver(R"(42["bulk_update",[["chat_message",{"content":"NBeeTV"}]]])");
    snapshot(0);

    const auto initial = R"(42["bulk_update",[
        ["new_connection",{"sid":"a","callsign":"K1ABC","grid_square":"FN31"}],
        ["freq_change",{"sid":"a","freq":7140125}],
        ["tx_report",{"sid":"a","mode":"RADEV2","containing_mode":"NBeeTV","transmitting":false}],
        ["message_update",{"sid":"a","message":"CQ \u53f0\u7063 \"V2\" \ud83d\udcfb"}],
        ["new_connection",{"sid":"b","callsign":"W1AW","version":"NBeeTV"}],
        ["tx_report",{"sid":"b","mode":"RADEV2","transmitting":true}],
        ["rx_report",{"sid":"b","mode":"RADEV2","containing_mode":"NBeeTV","receiver_callsign":"W1AW"}],
        ["new_connection",{"sid":"c","callsign":"W1AW"}],
        ["tx_report",{"sid":"c","mode":"RADEV2","containing_mode":"NBeeTV-other","transmitting":true}]
    ]])";
    deliver(initial);
    snapshot(1);
    auto id = rows[0].id;
    CHECK(!rows[0].transmitting && rows[0].hz == 7140125 && std::string_view(rows[0].grid) == "FN31");
    CHECK(!rows[0].receiving && !rows[0].related && !rows[0].has_snr);
    CHECK(std::string_view(rows[0].message) == "CQ 台灣 \"V2\" 📻");
    CHECK(nbtv_spots_current(viewer, id, 7140125));
    auto rx_status = [&](bool receiving, bool related) {
        snapshot(1);
        CHECK(rows[0].id == id && rows[0].receiving == receiving && rows[0].related == related);
        if (!receiving) CHECK(!rows[0].has_snr);
    };
    const char* rx = R"(42["rx_report",{"sid":"a","mode":"RADEV2","containing_mode":"NBeeTV","snr":2,"callsign":"N0CALL"}])";
    const char* clear = R"(42["rx_report",{"sid":"a","mode":"","snr":0,"callsign":""}])";
    nbtv_spots_set_local(viewer, 1, 7140125, "N0CALL");
    deliver(stamped_rx(6s)); // stale even though just delivered
    deliver(R"(42["rx_report",{"sid":"a","mode":"RADEV2","containing_mode":"NBeeTV","last_update":"invalid"}])");
    deliver(R"(42["rx_report",{"sid":"a","mode":"  "}])");
    rx_status(false, false);
    deliver(stamped_rx(2s)); // received before this TX, delivered after it
    rx_status(true, false);
    CHECK(rows[0].has_snr && rows[0].snr_db == -5);
    deliver(stamped_rx(0ms)); // pure voice, no decoded callsign
    nbtv_spots_set_local(viewer, 1, 7140125, "n0call"); // ordinary UI refresh
    rx_status(true, true);
    CHECK(rows[0].has_snr && rows[0].snr_db == -5);
    deliver(R"(42["rx_report",{"sid":"a","mode":"RADEV2","containing_mode":"NBeeTV","snr":7.5}])");
    deliver(stamped_rx(3s)); // out-of-order old batch must not replace the match
    rx_status(true, true);
    CHECK(rows[0].has_snr && rows[0].snr_db == 7.5);
    // Standard V2 has no containing_mode; the NBeeTV station is still listening in RADEV2 (NBeeTV).
    deliver(R"(42["rx_report",{"sid":"a","mode":"RADEV2","callsign":"","snr":-4}])");
    rx_status(true, true);
    CHECK(rows[0].has_snr && rows[0].snr_db == -4);
    for (const char* value : {"null", "false", "\"8\"", "128", "-129"}) {
        deliver(std::string(R"(42["rx_report",{"sid":"a","mode":"RADEV2","containing_mode":"NBeeTV","snr":)") + value + "}]");
        rx_status(true, true);
        CHECK(!rows[0].has_snr);
    }
    deliver(rx);
    rx_status(true, true);
    CHECK(rows[0].has_snr && rows[0].snr_db == 2);
    deliver(R"(42["rx_report",{"sid":"a","mode":"RADEV2","containing_mode":"NBeeTV"}])");
    rx_status(true, true);
    CHECK(!rows[0].has_snr);
    nbtv_spots_set_local(viewer, 0, 7140125, "N0CALL");
    rx_status(true, false);
    nbtv_spots_set_local(viewer, 1, 7140125, "N0CALL");
    rx_status(true, false); // keying up again cannot reuse a previous match
    deliver(rx);
    rx_status(true, true);
    deliver(clear);
    rx_status(false, false);
    nbtv_spots_set_local(viewer, 1, 7140126, "N0CALL");
    deliver(rx);
    rx_status(true, false); // different by one Hz
    nbtv_spots_set_local(viewer, 1, 7140125, "N0CALL");
    rx_status(true, false);
    nbtv_spots_set_local(viewer, 1, 0, "N0CALL");
    deliver(rx);
    rx_status(true, false);
    nbtv_spots_set_local(viewer, 1, 7140125, "k1abc");
    deliver(rx);
    rx_status(true, false); // own station
    nbtv_spots_set_local(viewer, 1, 7140125, "N0CALL");
    deliver(rx);
    deliver(R"(42["tx_report",{"sid":"a","mode":"RADEV2","containing_mode":"NBeeTV","transmitting":true}])");
    deliver(rx);
    rx_status(false, false);
    CHECK(rows[0].transmitting);
    deliver(R"(42["tx_report",{"sid":"a","mode":"RADEV2","containing_mode":"NBeeTV","transmitting":false}])");
    rx_status(false, false);
    deliver(rx);
    rx_status(true, true);
    std::this_thread::sleep_for(5050ms);
    rx_status(false, false); // no socket traffic at all during expiry
    deliver(stamped_rx(0ms)); // a later report during a long TX still qualifies
    rx_status(true, true);
    deliver(R"(42["message_update",{"sid":"a","message":""}])");
    deliver(R"(42["freq_change",{"sid":"a","freq":14236000}])");
    // An action on the old UI snapshot cannot tune to a stale frequency.
    CHECK(!nbtv_spots_current(viewer, id, 7140125));
    CHECK(std::string_view(rows[0].message) == "CQ 台灣 \"V2\" 📻");
    rx_status(false, false);
    deliver(R"(42["tx_report",{"sid":"a","mode":"RADEV2","containing_mode":"NBeeTV","transmitting":true}])");
    snapshot(1);
    CHECK(rows[0].id == id && rows[0].transmitting && !*rows[0].message && rows[0].hz == 14236000);
    deliver(R"(42["bulk_update",[["freq_change",{"sid":"d","freq":50123000}],
        ["tx_report",{"sid":"d","mode":"RADEV2","containing_mode":"nbeetv","transmitting":false}],
        ["new_connection",{"sid":"d","callsign":"K1ABC"}]]])");
    snapshot(2);
    CHECK(rows[0].id != rows[1].id && rows[1].hz == 50123000);
    // Two connections with the same callsign have independent RX state.
    deliver(R"(42["bulk_update",[["freq_change",{"sid":"d","freq":7140125}],
        ["rx_report",{"sid":"d","mode":"RADEV2","containing_mode":"NBeeTV","snr":0,"callsign":""}]]])");
    snapshot(2);
    CHECK(rows[0].transmitting && !rows[0].receiving && !rows[0].related && rows[1].receiving && rows[1].related);
    CHECK(!rows[0].has_snr && rows[1].has_snr && rows[1].snr_db == 0);
    deliver(R"(42["remove_connection",{"sid":"d"}])");
    // Omitting containing_mode (switching to pure RADEV2 or RADEV1) clears NBeeTV qualification.
    deliver(R"(42["tx_report",{"sid":"a","mode":"RADEV2","transmitting":false}])");
    snapshot(0);
    CHECK(!nbtv_spots_current(viewer, id, 14236000));
    deliver(R"(42["tx_report",{"sid":"a","mode":"RADEV1","transmitting":true}])");
    snapshot(0);
    deliver(R"(42["tx_report",{"sid":"a","mode":"RADEV2","containing_mode":"NBeeTV","transmitting":false}])");
    for (const auto* bad : {"-1", "0", "null", "1.5", "true", "1000000000001", "\"7140000\\nT 1\""}) {
        deliver(std::string(R"(42["freq_change",{"sid":"a","freq":)") + bad + "}]");
        snapshot(1);
        CHECK(!rows[0].hz && !nbtv_spots_current(viewer, id, 0));
    }
    deliver("42[invalid");
    deliver(R"(42["freq_change",{"sid":"a","freq":7140125}])");
    CHECK(nbtv_spots_current(viewer, id, 7140125));
    receive("1");
    wait_for(closed, 1);
    receive("0{}");
    wait_for(auth, 2);
    snapshot(0, NBTV_REPORTER_CONNECTING);
    receive("40{}");
    deliver(initial);
    snapshot(1);
    CHECK(rows[0].id != id && !nbtv_spots_current(viewer, id, 7140125));
    CHECK(!rows[0].receiving && !rows[0].related);
    id = rows[0].id;
    nbtv_spots_set_open(viewer, 0);
    snapshot(0, NBTV_REPORTER_OFF);
    CHECK(!nbtv_spots_current(viewer, id, 7140125));
    wait_for(closed, 2);
    nbtv_spots_set_open(viewer, 1);
    receive("0{}");
    wait_for(auth, 3);
    receive("44{}");
    wait_for(closed, 3);
    nbtv_spots_destroy(viewer);
    CHECK(opened == 3 && closed == 3 && auth == 3);
    std::puts("NBeeTV Spots: view-only auth, bulk and live updates, RX expiry, same-frequency TX, stale rows and reconnect passed");
}
