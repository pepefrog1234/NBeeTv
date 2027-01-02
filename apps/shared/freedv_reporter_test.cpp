#include "freedv_reporter.h"
#include "reporter_socket.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "Reporter test failed at %d: %s\n", __LINE__, #x); std::abort(); } } while (false)

std::mutex mutex;
std::condition_variable event;
std::deque<std::string> incoming;
std::vector<std::string> sent;
int connections = 0;
constexpr char map_url[] = "wss://hamdv.rfcake.com/socket.io/?EIO=4&transport=websocket";
const char* expected_url = "wss://qso.freedv.org/socket.io/?EIO=4&transport=websocket";

struct LocalSocket : nbtv::reporter::Socket {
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
        sent.push_back(packet);
        event.notify_one();
        return true;
    }
};

void receive(std::string packet) {
    std::lock_guard lock(mutex);
    incoming.push_back(std::move(packet));
}

std::string packet(size_t i) {
    std::unique_lock lock(mutex);
    CHECK(event.wait_for(lock, 5s, [&] { return sent.size() > i; }));
    return sent[i];
}

void no_extra(size_t n, int count) {
    std::this_thread::sleep_for(180ms);
    std::lock_guard lock(mutex);
    CHECK(connections == count && sent.size() == n);
}

void test_hamdv() {
    expected_url = map_url;
    CHECK(nbtv::reporter::allowed_endpoint(map_url));
    CHECK(!nbtv::reporter::allowed_endpoint("ws://hamdv.rfcake.com/socket.io/?EIO=4&transport=websocket"));
    CHECK(!nbtv::reporter::allowed_endpoint("wss://hamdv.rfcake.com.example.org/"));
    constexpr int v1 = NBTV_REPORTER_MODE_NORA_V1, v2 = NBTV_REPORTER_MODE_NORA_V2;
    constexpr int mondrian = NBTV_REPORTER_MODE_MONDRIAN;
    auto* free = nbtv_reporter_create();
    CHECK(nbtv_reporter_update(free, 1, "N0CALL", "FN31", 14236000, v1, 0) == NBTV_REPORTER_OFF);
    nbtv_reporter_destroy(free);
    auto* r = nbtv_hamdv_create();
    const auto update = [r](int mode, bool tx = false, int hz = 14236000) {
        return nbtv_reporter_update(r, 1, "n0call", "fn31", hz, mode, tx);
    };
    CHECK(nbtv_reporter_update(r, 0, "N0CALL", "FN31", 14236000, v1, 1) == NBTV_REPORTER_OFF);
    CHECK(nbtv_reporter_update(r, 1, "", "FN31", 14236000, v1, 0) == NBTV_REPORTER_CALLSIGN);
    CHECK(nbtv_reporter_update(r, 1, "N0CALL", "AB99ZZ", 14236000, v1, 0) == NBTV_REPORTER_GRID);
    CHECK(update(v1, false, 0) == NBTV_REPORTER_FREQUENCY);
    CHECK(update(NBTV_REPORTER_MODE_NBEETV) == NBTV_REPORTER_OFF);
    CHECK(update(999) == NBTV_REPORTER_OFF);
    nbtv_reporter_set_message(r, "FreeDV only");
    no_extra(0, 0);
    CHECK(update(v1) == NBTV_REPORTER_CONNECTING);
    receive("0{}");
    const auto auth = packet(0);
    CHECK(auth.starts_with(R"(40{"role":"report_wo","protocol_version":2,"callsign":"N0CALL","grid_square":"FN31","version":"NBeeTV )"));
    CHECK(auth.find(R"("rx_only":false)") != std::string::npos);
    receive("40{}");
    nbtv_hamdv_rx(r, "w1aw", v1, -3.6);
    nbtv_hamdv_rx(r, "", v1, -6);
    no_extra(1, 1);
    receive(R"(42["connection_successful",{}])");
    const std::string freq = R"(42["freq_change",{"freq":14236000,"sideband":""}])";
    const std::string status = R"(42["status_report",{"status":"trx"}])";
    CHECK(packet(1) == freq);
    CHECK(packet(2) == R"(42["tx_report",{"mode":"NORAV1","transmitting":false}])");
    CHECK(packet(3) == status);
    CHECK(packet(4) == R"(42["rx_report",{"callsign":"W1AW","mode":"NORAV1","snr":-4}])");
    nbtv_hamdv_rx(r, "W1AW", v1, 2); // invalidated by mode change
    CHECK(update(v2) == NBTV_REPORTER_ONLINE);
    CHECK(packet(5) == R"(42["tx_report",{"mode":"NORAV2","transmitting":false}])");
    nbtv_hamdv_rx(r, "N0CALL", v2, 5);
    nbtv_hamdv_rx(r, "a bad call", v2, 5);
    nbtv_hamdv_rx(r, "K1ABC", v1, 4);
    nbtv_hamdv_rx(r, "K1ABC", v2, std::numeric_limits<double>::infinity());
    nbtv_reporter_rx(r, "K1ABC", 5);
    nbtv_reporter_rx_radev2(r, 5);
    nbtv_reporter_set_message(r, "Never forward this");
    no_extra(6, 1);
    nbtv_hamdv_rx(r, "", v2, 0);
    CHECK(packet(6) == R"(42["rx_report",{"callsign":"","mode":"NORAV2","snr":0}])");
    update(mondrian, true, 7140125);
    CHECK(packet(7) == R"(42["freq_change",{"freq":7140125,"sideband":""}])");
    CHECK(packet(8) == R"(42["tx_report",{"mode":"MONDRIAN1","transmitting":true}])");
    nbtv_hamdv_rx(r, "K1ABC", mondrian, 5);
    no_extra(9, 1);
    update(mondrian, false, 7140125);
    CHECK(packet(9) == R"(42["tx_report",{"mode":"MONDRIAN1","transmitting":false}])");
    nbtv_hamdv_rx(r, "K1ABC", mondrian, 4);
    no_extra(10, 1); // suppress self echo after PTT
    update(NBTV_REPORTER_MODE_RADEV1, false, 7140125);
    CHECK(packet(10) == R"(42["tx_report",{"mode":"RADEV1","transmitting":false}])");
    update(NBTV_REPORTER_MODE_RADEV2, true, 7140125);
    CHECK(packet(11) == R"(42["tx_report",{"mode":"RADEV2","transmitting":true}])");
    receive("2");
    CHECK(packet(12) == "3");
    CHECK(nbtv_reporter_update(r, 0, "", "", 0, 0, 0) == NBTV_REPORTER_OFF);
    CHECK(packet(13) == R"(42["tx_report",{"mode":"RADEV2","transmitting":false}])");
    CHECK(packet(14) == "41");
    no_extra(15, 1);
    CHECK(update(v2) == NBTV_REPORTER_CONNECTING);
    receive("0{}");
    CHECK(packet(15) == auth);
    receive("44{}");
    for (int i = 0; i < 200 && update(v2) != NBTV_REPORTER_REFUSED; ++i) std::this_thread::sleep_for(10ms);
    CHECK(update(v2) == NBTV_REPORTER_REFUSED);
    no_extra(16, 2);
    nbtv_reporter_destroy(r);
    std::puts("HamDV: independent opt-in, handshake, all pure modes, live spots, quiet period, shutdown and refusal passed");
}
} // namespace

namespace nbtv::reporter {
std::unique_ptr<Socket> connect(const char* url) {
    CHECK(std::string(url) == expected_url);
    std::lock_guard lock(mutex);
    ++connections;
    return std::make_unique<LocalSocket>();
}
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--hamdv") {
        test_hamdv();
        return 0;
    }
    CHECK(std::string(nbtv_reporter_mode_label(NBTV_REPORTER_MODE_NBEETV)) == "RADEV2 (NBeeTV)");
    CHECK(std::string(nbtv_reporter_mode_label(NBTV_REPORTER_MODE_RADEV2)) == "RADEV2");
    CHECK(std::string(nbtv_reporter_mode_label(NBTV_REPORTER_MODE_RADEV1)) == "RADEV1");

    auto* r = nbtv_reporter_create();
    auto update = [&](bool tx, int hz = 7140125, int mode = NBTV_REPORTER_MODE_NBEETV) {
        return nbtv_reporter_update(r, 1, "n0call", "fn31ab", hz, mode, tx);
    };
    auto wait_status = [&](int state, bool tx, int mode = NBTV_REPORTER_MODE_NBEETV) {
        for (int i = 0; i < 200 && update(tx, 7140125, mode) != state; ++i) std::this_thread::sleep_for(10ms);
        CHECK(update(tx, 7140125, mode) == state);
    };
    CHECK(nbtv_reporter_validate("BX4ACP/P", "PL05", 7140000) == 0);
    CHECK(nbtv_reporter_validate("XX\"\n", "FN31", 7140000) == NBTV_REPORTER_CALLSIGN);
    CHECK(nbtv_reporter_validate("N0CALL", "AS00", 7140000) == NBTV_REPORTER_GRID);
    CHECK(nbtv_reporter_validate("N0CALL", "FN31AY", 7140000) == NBTV_REPORTER_GRID);
    CHECK(nbtv_reporter_message_valid(""));
    CHECK(!nbtv_reporter_message_valid(nullptr));
    std::string limit;
    for (int i = 0; i < NBTV_REPORTER_MESSAGE_MAX; ++i) limit += "📻";
    CHECK(nbtv_reporter_message_valid(limit.c_str()));
    CHECK(!nbtv_reporter_message_valid((limit + "台").c_str()));
    for (auto invalid : {"a\nb", "a\rb", "a\tb", "\x7f", "\xc2\x85", "\xe2\x80\xa8", "\xc0\x80",
                         "\xe0\x80\xaf", "\xf0\x80\x80\x80", "\xed\xa0\x80", "\xf4\x90\x80\x80", "\xf0\x9f"}) {
        CHECK(!nbtv_reporter_message_valid(invalid));
    }
    nbtv_reporter_set_message(r, "offline");
    nbtv_reporter_set_message(r, "");
    CHECK(nbtv_reporter_update(r, 0, "", "", 0, 0, 1) == NBTV_REPORTER_OFF);
    CHECK(update(false, 0) == NBTV_REPORTER_FREQUENCY);
    nbtv_reporter_rx_radev2(r, 8);
    no_extra(0, 0);
    CHECK(update(false) == NBTV_REPORTER_CONNECTING);
    receive("0{\"sid\":\"engine\",\"pingInterval\":25000,\"pingTimeout\":20000}");
    auto auth = packet(0);
    CHECK(auth.starts_with("40{") && auth.find("\"callsign\":\"N0CALL\"") != std::string::npos &&
          auth.find("\"grid_square\":\"FN31AB\"") != std::string::npos &&
          auth.find("\"role\":\"report_wo\"") != std::string::npos &&
          auth.find("\"protocol_version\":2") != std::string::npos &&
          auth.find("\"rx_only\":false") != std::string::npos);
    receive("40{\"sid\":\"socket\"}");
    no_extra(1, 1); // Acknowledgement alone is not authorization.
    receive("42[\"connection_successful\",{}]");
    const std::string freq = "42[\"freq_change\",{\"freq\":7140125}]";
    const std::string off = R"(42["tx_report",{"mode":"RADEV2","transmitting":false,"containing_mode":"NBeeTV"}])";
    const std::string on = R"(42["tx_report",{"mode":"RADEV2","transmitting":true,"containing_mode":"NBeeTV"}])";
    const std::string v2_off = R"(42["tx_report",{"mode":"RADEV2","transmitting":false}])";
    const std::string v2_on = R"(42["tx_report",{"mode":"RADEV2","transmitting":true}])";
    const std::string v1_off = R"(42["tx_report",{"mode":"RADEV1","transmitting":false}])";
    const std::string v1_on = R"(42["tx_report",{"mode":"RADEV1","transmitting":true}])";
    CHECK(packet(1) == freq && packet(2) == off);
    wait_status(NBTV_REPORTER_ONLINE, false);
    receive("2");
    CHECK(packet(3) == "3");
    nbtv_reporter_rx(r, "N0CALL", 23);
    nbtv_reporter_rx(r, "not a call", 23);
    nbtv_reporter_rx(r, "W1AW", std::numeric_limits<double>::quiet_NaN());
    nbtv_reporter_rx(r, "w1aw", -2.8);
    CHECK(packet(4) == R"(42["rx_report",{"callsign":"W1AW","mode":"RADEV2","snr":-3,"containing_mode":"NBeeTV"}])");
    nbtv_reporter_rx(r, "W1AW", 20);
    for (int i = 0; i < 20; ++i) update(true);
    nbtv_reporter_rx(r, "K2ABC", 12);
    CHECK(packet(5) == on);
    no_extra(6, 1);
    update(false, 14236000);
    CHECK(packet(6) == "42[\"freq_change\",{\"freq\":14236000}]" && packet(7) == off);
    nbtv_reporter_rx(r, "", 4.4);
    CHECK(packet(8) == R"(42["rx_report",{"callsign":"","mode":"RADEV2","snr":4,"containing_mode":"NBeeTV"}])");
    update(true);
    CHECK(packet(9) == freq && packet(10) == on);
    constexpr auto text = "CQ 台灣 📻 \"V2\" \\ 73";
    const std::string message = R"(42["message_update",{"message":"CQ 台灣 📻 \"V2\" \\ 73"}])";
    for (int i = 0; i < 20; ++i) nbtv_reporter_set_message(r, text);
    CHECK(packet(11) == message);
    nbtv_reporter_set_message(r, "bad\nmessage");
    no_extra(12, 1); // Updating a message during TX does not touch PTT, CAT or the socket.
    receive("1"); // Lost connection. Reconnect with current radio state, never replay old spots.
    receive("0{}");
    CHECK(packet(12) == auth);
    receive("40{}");
    no_extra(13, 2);
    receive("42[\"connection_successful\",{}]");
    CHECK(packet(13) == freq && packet(14) == on && packet(15) == message);
    nbtv_reporter_set_message(r, "");
    CHECK(packet(16) == R"(42["message_update",{"message":""}])");
    nbtv_reporter_set_message(r, "");
    nbtv_reporter_update(r, 0, "", "", 0, 0, 0);
    CHECK(packet(17) == off && packet(18) == "41");
    nbtv_reporter_set_message(r, "queued");
    no_extra(19, 2);
    update(true);
    receive("0{}");
    CHECK(packet(19) == auth);
    receive("40{}");
    receive("41{\"message\":\"Rejected\"}");
    wait_status(NBTV_REPORTER_REFUSED, true);
    no_extra(20, 3);
    nbtv_reporter_destroy(r);

    // A fresh app session starts with the same version that we advertise at login.
    const std::string version = "NBeeTV " NBTV_REPORTER_VERSION;
    CHECK(nbtv_reporter_default_message() == version);
    CHECK(auth.find("\"version\":\"" + version + "\"") != std::string::npos);
    r = nbtv_reporter_create();
    no_extra(20, 3);
    CHECK(update(false) == NBTV_REPORTER_CONNECTING);
    receive("0{}");
    CHECK(packet(20) == auth);
    receive("42[\"connection_successful\",{}]");
    CHECK(packet(21) == freq && packet(22) == off);
    CHECK(packet(23) == "42[\"message_update\",{\"message\":\"" + version + "\"}]");
    nbtv_reporter_set_message(r, "");
    CHECK(packet(24) == R"(42["message_update",{"message":""}])");
    for (int i = 0; i < 5; ++i) update(false);
    no_extra(25, 4);
    nbtv_reporter_rx_radev2(r, std::numeric_limits<double>::quiet_NaN());
    no_extra(25, 4);
    nbtv_reporter_rx_radev2(r, -4.6);
    CHECK(packet(25) == R"(42["rx_report",{"callsign":"","mode":"RADEV2","snr":-5}])");
    for (int i = 0; i < 10; ++i) nbtv_reporter_rx(r, "", i);
    nbtv_reporter_rx(r, "W1AW", 6.5);
    nbtv_reporter_rx(r, "", -4);
    no_extra(26, 4);
    CHECK(packet(26) == R"(42["rx_report",{"callsign":"W1AW","mode":"RADEV2","snr":7,"containing_mode":"NBeeTV"}])");
    nbtv_reporter_rx_radev2(r, 0);
    no_extra(27, 4);
    CHECK(packet(27) == R"(42["rx_report",{"callsign":"","mode":"RADEV2","snr":0}])");

    // Switching to Pure Voice V2 omits containing_mode (clears "(NBeeTV)" on FreeDV Reporter);
    // switching to Pure Voice V1 reports RADEV1 without containing_mode; switching back restores NBeeTV.
    update(false, 7140125, NBTV_REPORTER_MODE_RADEV2);
    CHECK(packet(28) == v2_off);
    update(true, 7140125, NBTV_REPORTER_MODE_RADEV2);
    CHECK(packet(29) == v2_on);
    update(false, 7140125, NBTV_REPORTER_MODE_RADEV1);
    CHECK(packet(30) == v1_off);
    nbtv_reporter_rx_radev1(r, 6.2);
    CHECK(packet(31) == R"(42["rx_report",{"callsign":"","mode":"RADEV1","snr":6}])");
    update(true, 7140125, NBTV_REPORTER_MODE_RADEV1);
    CHECK(packet(32) == v1_on);
    // Reconnect during Pure Voice V1 replays RADEV1 without containing_mode.
    receive("1");
    receive("0{}");
    CHECK(packet(33) == auth);
    receive("40{}");
    receive("42[\"connection_successful\",{}]");
    CHECK(packet(34) == freq && packet(35) == v1_on);
    // Switching back to image+voice restores RADEV2 + containing_mode="NBeeTV".
    update(false, 7140125, NBTV_REPORTER_MODE_NBEETV);
    CHECK(packet(36) == off);
    // Start a 1 s RX rate-limit window so the next queued RX spot is held until cancelled by TX.
    nbtv_reporter_rx_radev2(r, 0);
    CHECK(packet(37) == R"(42["rx_report",{"callsign":"","mode":"RADEV2","snr":0}])");
    nbtv_reporter_rx_radev2(r, 1);
    update(true, 7140125, NBTV_REPORTER_MODE_NBEETV);
    CHECK(packet(38) == on);
    nbtv_reporter_rx_radev2(r, 2);
    update(false, 7140125, NBTV_REPORTER_MODE_NBEETV);
    CHECK(packet(39) == off);
    std::this_thread::sleep_for(1s);
    no_extra(40, 5);
    nbtv_reporter_destroy(r);
    std::puts("FreeDV Reporter: opt-in, auth, frequency, containing_mode, pure V1/V2, TX edges, RX, version default, message, ping, reconnect, stop, refusal passed");
}
