#include "cat_control.h"
#include "../desktop/src/net.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
using nbtvgui::net::LineServer;
using namespace std::chrono_literals;

void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

nbtv_cat_state run(const LineServer& rig, int model = 0, int64_t hz = 0, int mode = 0, int receiver = 0) {
    check(rig.port() > 0, "loopback listener");
    nbtv_cat_state state{};
    nbtv_cat_run("127.0.0.1", std::to_string(rig.port()).c_str(), model, receiver, hz, mode, &state);
    return state;
}

std::vector<std::string> writes(const LineServer& rig) {
    auto log = rig.received();
    std::erase_if(log, [](const auto& line) {
        return line == "+f" || line == "f" || line == "+1" || line == "+t" || line == "+m" || line == "m";
    });
    return log;
}

const std::string caps = "dump_caps:\nCaps dump for model: 3073\nCan get Frequency:\tY\nCan set Frequency:\tY\n"
                         "Can get Mode:\tY\nCan set Mode:\tY\nMode list: USB LSB PKTUSB PKTLSB CW FM FM-D\n"
                         "Can get PTT:\tY\nRPRT 0\n";

struct MockRadio {
    std::string capabilities = caps;
    std::string frequency = "7128000";
    std::string mode = "LSB";
    std::string ptt = "get_ptt:\nPTT: 0\nRPRT 0\n";

    std::string operator()(const std::string& command) {
        if (command == "+1") return capabilities;
        if (command == "+f") return "get_freq:\r\nFrequency: " + frequency + ".000\r\nRPRT 0\r\n";
        if (command == "+m") return "get_mode:\nMode: " + mode + "\nPassband: 2400\nRPRT 0\n";
        if (command == "+t") return ptt;
        if (command == "+F 7128005") {
            frequency = "7128005";
            return "set_freq: 7128005\nRPRT 0\n";
        }
        if (command == "+F 7128006") return "set_freq: 7128006\nRPRT 0\n";  // 回覆成功，但電台沒有改變
        if (command == "+F 7128007") return {};  // 寫入後斷線
        if (command == "+M PKTUSB 0" || command == "+M FM-D 0") {
            mode = command == "+M PKTUSB 0" ? "PKTUSB" : "FM-D";
            return "set_mode: " + mode + " 0\nRPRT 0\n";
        }
        return "RPRT -11\n";
    }
};

void validateInput() {
    check(nbtv_cat_parse_khz("7128") == 7128000 && nbtv_cat_parse_khz(" 7128.005 ") == 7128005 &&
          nbtv_cat_parse_khz("14060,5") == 14060500 && nbtv_cat_parse_khz("14060.01") == 14060010 &&
          nbtv_cat_parse_khz("0.001") == 1 && nbtv_cat_parse_khz("1000000000") == 1000000000000LL, "kHz precision");
    for (auto text : {"", "0", "0.0", "-1", "+1", "1e3", "1 2", ".1", "3.", "3,1.1", "1.2345",
                      "1000000000.001", "999999999999999999999", "4\nT 1", "4\n", "5.2 MHz"})
        check(nbtv_cat_parse_khz(text) == 0, "bad kHz");
    LineServer rig(MockRadio{});
    std::atomic<bool> cancel{false};
    for (auto command : {"+M LSB 0", "+M USB 0", "+M FM 0", "+M PKTUSB 0\nT 1", "T 1", "+F -1", "+F 23.4",
                         "+F 0", "+F 11\nT 0", "+F 1000000000001"})
        check(!nbtvgui::net::rigctld_request("127.0.0.1", std::to_string(rig.port()), command, cancel), "blocked command");
    check(run(rig, 0, 7128000).status == NBTV_CAT_UNSUPPORTED &&
          run(rig, 3073, -1).status == NBTV_CAT_UNSUPPORTED &&
          run(rig, 3073, 7128000, NBTV_CAT_PKTUSB).status == NBTV_CAT_UNSUPPORTED, "bad write request");
    check(rig.received().empty(), "bad command reached radio");
}

void reporterFrequency() {
    auto poll = [](const LineServer& rig) {
        return nbtv_cat_read_frequency("127.0.0.1", std::to_string(rig.port()).c_str());
    };
    LineServer rig(MockRadio{});
    check(poll(rig) == 7128000 && rig.received() == std::vector<std::string>{"+f"}, "only frequency query");
    LineServer legacy([](const auto& command) { return command == "f" ? "14236123.000\r\n" : "RPRT -4\n"; });
    check(poll(legacy) == 14236123 && legacy.received() == std::vector<std::string>{"+f", "f"}, "basic query fallback");
    LineServer broken([](const auto& command) {
        return command == "+f" ? "get_freq:\nFrequency: 7140000\nRPRT -1\n" : "nan\n";
    });
    check(!poll(broken) && writes(broken).empty() && !nbtv_cat_read_frequency(nullptr, "4532"), "ignore bad replies");
}

void readStatus() {
    auto poll = [](const LineServer& rig, int64_t& hz, int& mode) {
        return nbtv_cat_read_status("127.0.0.1", std::to_string(rig.port()).c_str(), &hz, &mode);
    };
    MockRadio mock;
    mock.mode = "LSB";
    LineServer rig(mock);
    int64_t hz = 0;
    int mode = 0;
    check(poll(rig, hz, mode) == NBTV_CAT_OK && hz == 7128000 && mode == NBTV_CAT_LSB &&
          rig.received() == std::vector<std::string>{"+f", "+m"}, "read frequency and LSB mode");
    MockRadio pktlsb;
    pktlsb.mode = "PKTLSB";
    LineServer rig2(pktlsb);
    check(poll(rig2, hz, mode) == NBTV_CAT_OK && hz == 7128000 && mode == NBTV_CAT_PKTLSB, "read PKTLSB mode");
    LineServer plain([](const auto& command) {
        if (command == "f") return std::string("7128500\r\n");
        if (command == "m") return std::string("LSB\n2400\n");
        return std::string("RPRT -4\n");
    });
    check(poll(plain, hz, mode) == NBTV_CAT_OK && hz == 7128500 && mode == NBTV_CAT_LSB, "plain f/m fallback");
    check(nbtv_cat_read_status(nullptr, "4532", &hz, &mode) == NBTV_CAT_UNAVAILABLE && hz == 0 && mode == 0,
          "null host status unavailable");
}

void readWrite() {
    LineServer rig(MockRadio{});
    auto state = run(rig);
    check(state.status == NBTV_CAT_OK && state.model == 3073 && state.hz == 7128000 && state.can_set_freq &&
          state.mode == NBTV_CAT_LSB && state.width == 2400 &&
          state.modes == (NBTV_CAT_PKTUSB | NBTV_CAT_PKTFM), "read and filter modes");
    check(run(rig, 3085, 7128005).status == NBTV_CAT_MISMATCH, "radio changed");
    constexpr int invalidModes[] = {NBTV_CAT_LSB, NBTV_CAT_PKTLSB, NBTV_CAT_USB, NBTV_CAT_FM, NBTV_CAT_PKTUSB | NBTV_CAT_PKTFM};
    for (int bad : invalidModes)
        check(run(rig, 3073, 0, bad).status == NBTV_CAT_UNSUPPORTED, "invalid mode write");
    check(writes(rig).empty(), "unexpected write");
    state = run(rig, 3073, 7128005);
    check(state.status == NBTV_CAT_OK && state.hz == 7128005 && state.mode == NBTV_CAT_LSB, "set and verify frequency");
    state = run(rig, 3073, 0, NBTV_CAT_PKTUSB);
    check(state.status == NBTV_CAT_OK && state.hz == 7128005 && state.mode == NBTV_CAT_PKTUSB, "set and verify mode");
    state = run(rig, 3073, 0, NBTV_CAT_PKTFM);
    check(state.status == NBTV_CAT_OK && state.mode == NBTV_CAT_PKTFM, "FM-D spelling");
    state = run(rig, 3073, 7128006);
    check(state.status == NBTV_CAT_UNCONFIRMED && state.hz == 7128005, "incorrect readback");
    check(run(rig, 3073, 7128007).status == NBTV_CAT_UNCONFIRMED, "dropped write reply");
    check(writes(rig) == std::vector<std::string>{"+F 7128005", "+M PKTUSB 0", "+M FM-D 0", "+F 7128006", "+F 7128007"},
          "unexpected write or retransmission");
}

void readOnly() {
    MockRadio mock;
    mock.mode = "FM";
    mock.capabilities = "dump_caps:\nCaps dump for model: 3073\nCan get Frequency: Y\nCan set Frequency: Y\n"
                        "Mode list: USB FM\nCan get Mode: Y\nCan set Mode: Y\nRPRT 0\n";
    LineServer analog(mock);
    const auto tuned = run(analog, 3073, 7128005);
    check(tuned.status == NBTV_CAT_OK && tuned.can_set_freq && tuned.mode == NBTV_CAT_FM && !tuned.modes &&
          writes(analog) == std::vector<std::string>{"+F 7128005"}, "frequency-only control on analog radio");
    mock.capabilities = "dump_caps:\nCaps dump for model: 3073\nCan get Frequency: Y\nCan set Frequency: N\n"
                        "  Mode list: PKTUSB\nMode list: AM LSB\nCan get Mode: Y\nCan set Mode: Y\nRPRT 0\n";
    LineServer rig(mock);
    auto state = run(rig);
    check(state.status == NBTV_CAT_OK && state.hz == 7128000 && !state.can_set_freq && !state.modes, "read-only capabilities");
    check(run(rig, 3073, 7128005).status == NBTV_CAT_UNSUPPORTED &&
          run(rig, 3073, 0, NBTV_CAT_PKTUSB).status == NBTV_CAT_UNSUPPORTED && writes(rig).empty(), "read-only radio");
    LineServer basic([](const auto& line) { return line == "f" ? "7128005\n" : "RPRT -4\n"; });
    state = run(basic);
    check(state.status == NBTV_CAT_OK && state.hz == 7128005 && !state.model && !state.can_set_freq && !state.modes, "basic f");
    check(run(basic, 3073, 7128005).status == NBTV_CAT_UNSUPPORTED && writes(basic).empty(), "missing capabilities");
    mock.capabilities = "dump_caps:\nCaps dump for model: 3073\nMfg Name: Icom\nModel Name: IC-7300\n"
                        "Port type: Network link\nRig type: Transceiver\nRPRT 0\n";
    mock.mode = "CW";
    LineServer wfview(mock);
    state = run(wfview);
    check(state.status == NBTV_CAT_OK && state.modes == NBTV_CAT_PKTUSB && !state.can_set_freq, "abbreviated wfview");
    mock.mode = "UNKNOWN";
    LineServer unknown(mock);
    check(!run(unknown).modes, "unrecognized abbreviated reply");
}

void smartSDR() {
    // SmartSDR for Mac 27.0.19, FLEX-6600. Omit unrelated level/function lists.
    const std::string prefix = "dump_caps:\nCaps dump for model: 2\nModel name:\tFLEX-6600\n"
                               "Mfg name:\tSmartSDR for Mac — Common Radio Interface\n";
    const std::string slice = prefix + "Receiver:\tA\n";
    const std::string modes = "Mode list:\tAM CW USB LSB RTTY FM PKTLSB PKTUSB PKTFM SAM FMN PKTAM\nRPRT 0\n";
    MockRadio mock;
    mock.capabilities = slice + modes;
    mock.mode = "PKTUSB";
    LineServer rig([mock](const std::string& command) mutable -> std::string {
        if (command == "+M PKTFM 0") {
            mock.mode = "PKTFM";
            return "set_mode:\nRPRT 0\n";
        }
        if (command == "+F 7128009") return "RPRT -1\n";
        return mock(command);
    });
    const auto first = run(rig);
    check(first.status == NBTV_CAT_OK && first.model == 2 && first.receiver == 'A' && first.can_set_freq &&
          first.modes == (NBTV_CAT_PKTUSB | NBTV_CAT_PKTFM) && writes(rig).empty(), "SmartSDR capability detection");
    check(run(rig, 2, 7128005).status == NBTV_CAT_MISMATCH &&
          run(rig, 2, 7128005, 0, 'B').status == NBTV_CAT_MISMATCH && writes(rig).empty(), "require same slice");
    const auto tuned = run(rig, first.model, 7128005, 0, first.receiver);
    check(tuned.status == NBTV_CAT_OK && tuned.hz == 7128005 && tuned.receiver == 'A', "SmartSDR frequency");
    const auto fm = run(rig, 2, 0, NBTV_CAT_PKTFM, 'A');
    check(fm.status == NBTV_CAT_OK && fm.mode == NBTV_CAT_PKTFM && fm.receiver == 'A', "SmartSDR FM-D");
    check(run(rig, 2, 0, NBTV_CAT_PKTUSB, 'A').mode == NBTV_CAT_PKTUSB, "SmartSDR USB-D");
    check(run(rig, 2, 7128006, 0, 'A').status == NBTV_CAT_UNCONFIRMED, "SmartSDR ignored write");
    const auto denied = run(rig, 2, 7128009, 0, 'A');
    check(denied.status == NBTV_CAT_UNCONFIRMED && !denied.can_set_freq && !denied.modes, "SmartSDR denied write");
    check(writes(rig) == std::vector<std::string>{"+F 7128005", "+M PKTFM 0", "+M PKTUSB 0", "+F 7128006", "+F 7128009"},
          "SmartSDR unexpected command or retry");

    mock.ptt = "get_ptt:\nPTT: 1\nRPRT 0\n";
    LineServer keyed(mock);
    check(run(keyed, 2, 7128005, 0, 'A').status == NBTV_CAT_TRANSMITTING && writes(keyed).empty(), "SmartSDR PTT active");
    mock.ptt = "RPRT -4\n";
    LineServer noPTT(mock);
    check(run(noPTT, 2, 0, NBTV_CAT_PKTFM, 'A').status == NBTV_CAT_UNAVAILABLE && writes(noPTT).empty(),
          "SmartSDR PTT unreadable");
    mock.ptt = "get_ptt:\nPTT: 0\nRPRT 0\n";
    mock.capabilities = slice + "Can set Frequency: N\nCan set Mode: N\n" + modes;
    LineServer readOnly(mock);
    const auto ro = run(readOnly);
    check(ro.receiver == 'A' && !ro.can_set_freq && !ro.modes &&
          run(readOnly, 2, 7128005, 0, 'A').status == NBTV_CAT_UNSUPPORTED && writes(readOnly).empty(),
          "explicit read-only capabilities have priority");
    mock.capabilities = slice + "Mode list: USB PKTUSB FM\nRPRT 0\n";
    LineServer partial(mock);
    check(run(partial).modes == NBTV_CAT_PKTUSB, "SmartSDR offers only advertised data modes");
    for (const auto& head : {prefix, prefix + "Receiver: AB\n",
                             std::string("dump_caps:\nCaps dump for model: 2\nModel name: FLEX-6600\nReceiver: A\n")}) {
        mock.capabilities = head + modes;
        LineServer unknown(mock);
        const auto state = run(unknown);
        check(!state.receiver && !state.can_set_freq && !state.modes &&
              run(unknown, 2, 7128005, 0, 'A').status == NBTV_CAT_MISMATCH && writes(unknown).empty(),
              "do not grant control to another model 2 endpoint");
    }
    mock.capabilities = slice + modes;
    LineServer moved([mock, next = prefix + "Receiver: B\n" + modes](const std::string& command) mutable {
        if (command == "+F 7128005") mock.capabilities = next;
        return mock(command);
    });
    check(run(moved, 2, 7128005, 0, 'A').status == NBTV_CAT_UNCONFIRMED &&
          writes(moved) == std::vector<std::string>{"+F 7128005"}, "slice changed during verification");
}

void pttAndTimeout() {
    MockRadio mock;
    mock.ptt = "get_ptt:\nPTT: 2\nRPRT 0\n";
    LineServer tx(mock);
    check(run(tx, 3073, 7128005).status == NBTV_CAT_TRANSMITTING &&
          run(tx, 3073, 0, NBTV_CAT_PKTUSB).status == NBTV_CAT_TRANSMITTING && writes(tx).empty(), "already transmitting");
    mock.ptt = "get_ptt:\nPTT: 0\nRPRT -1\n";
    LineServer error(mock);
    check(run(error, 3073, 7128005).status == NBTV_CAT_UNAVAILABLE && writes(error).empty(), "invalid PTT reply");
    LineServer slow([](const auto&) { std::this_thread::sleep_for(2300ms); return caps; });
    check(run(slow, 3073, 7128005).status != NBTV_CAT_OK && writes(slow).empty(), "caps timeout");
}
}  // namespace

int main() try {
    validateInput();
    reporterFrequency();
    readStatus();
    readWrite();
    readOnly();
    smartSDR();
    pttAndTimeout();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
