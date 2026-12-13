#include "freedv_reporter.h"
#include "reporter_socket.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string_view>

namespace {
using namespace std::chrono_literals;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "Spots test failed at %d: %s\n", __LINE__, #x); std::abort(); } } while (false)

std::mutex mutex;
std::condition_variable event;
std::deque<std::string> incoming;
int opened = 0, closed = 0, auth = 0, pong = 0;

struct LocalSocket final : nbtv::reporter::Socket {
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
        }
        return true;
    }
    bool send(const std::string& packet) override {
        std::lock_guard lock(mutex);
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
} // namespace

namespace nbtv::reporter {
std::unique_ptr<Socket> connect(const char* url) {
    CHECK(std::string_view(url) == endpoint);
    std::lock_guard lock(mutex);
    ++opened;
    return std::make_unique<LocalSocket>();
}
}

int main() {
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
        ["tx_report",{"sid":"a","mode":"NBeeTV","transmitting":false}],
        ["message_update",{"sid":"a","message":"CQ \u53f0\u7063 \"V2\" \ud83d\udcfb"}],
        ["new_connection",{"sid":"b","callsign":"W1AW","version":"NBeeTV"}],
        ["tx_report",{"sid":"b","mode":"RADEV2","transmitting":true}],
        ["rx_report",{"sid":"b","mode":"NBeeTV","receiver_callsign":"W1AW"}],
        ["new_connection",{"sid":"c","callsign":"W1AW"}],
        ["tx_report",{"sid":"c","mode":"NBeeTV-other","transmitting":true}]
    ]])";
    deliver(initial);
    snapshot(1);
    auto id = rows[0].id;
    CHECK(!rows[0].transmitting && rows[0].hz == 7140125 && std::string_view(rows[0].grid) == "FN31");
    CHECK(std::string_view(rows[0].message) == "CQ 台灣 \"V2\" 📻");
    CHECK(nbtv_spots_current(viewer, id, 7140125));
    deliver(R"(42["message_update",{"sid":"a","message":""}])");
    deliver(R"(42["freq_change",{"sid":"a","freq":14236000}])");
    // An action on the old UI snapshot cannot tune to a stale frequency.
    CHECK(!nbtv_spots_current(viewer, id, 7140125));
    CHECK(std::string_view(rows[0].message) == "CQ 台灣 \"V2\" 📻");
    deliver(R"(42["tx_report",{"sid":"a","mode":"NBeeTV","transmitting":true}])");
    snapshot(1);
    CHECK(rows[0].id == id && rows[0].transmitting && !*rows[0].message && rows[0].hz == 14236000);
    deliver(R"(42["bulk_update",[["freq_change",{"sid":"d","freq":50123000}],
        ["tx_report",{"sid":"d","mode":"nbeetv","transmitting":false}],
        ["new_connection",{"sid":"d","callsign":"K1ABC"}]]])");
    snapshot(2);
    CHECK(rows[0].id != rows[1].id && rows[1].hz == 50123000);
    deliver(R"(42["remove_connection",{"sid":"d"}])");
    deliver(R"(42["tx_report",{"sid":"a","mode":"RADEV1","transmitting":true}])");
    snapshot(0);
    CHECK(!nbtv_spots_current(viewer, id, 14236000));
    deliver(R"(42["tx_report",{"sid":"a","mode":"NBeeTV","transmitting":false}])");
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
    std::puts("NBeeTV Spots: view-only auth, bulk and live updates, filtering, stale rows and reconnect passed");
}
