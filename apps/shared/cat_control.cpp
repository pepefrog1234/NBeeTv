#include "cat_control.h"
#include "../desktop/src/net.hpp"

#include <charconv>
#include <chrono>
#include <climits>
#include <string>
#include <string_view>
#include <thread>

namespace {
namespace net = nbtvgui::net;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

std::string_view trim(std::string_view s) {
    const auto first = s.find_first_not_of(" \t");
    if (first == s.npos) return {};
    return s.substr(first, s.find_last_not_of(" \t") - first + 1);
}

// 不接受正負號、科學記號、數字之間的空白或任何額外字元。
int64_t number(std::string_view text, int64_t limit = INT_MAX) {
    if (text.empty() || text.front() < '0' || text.front() > '9') return -1;
    int64_t n = 0;
    const auto parsed = std::from_chars(text.data(), text.data()+text.size(), n);
    return parsed.ec == std::errc{} && parsed.ptr == text.data()+text.size() && n <= limit ? n : -1;
}

// 只認頂層欄位。Hamlib 的頻段及濾波器清單裡也有縮排的 Mode list。
std::string_view field(std::string_view reply, std::string_view key) {
    while (!reply.empty()) {
        const auto end = reply.find('\n');
        auto line = reply.substr(0, end);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.starts_with(key)) return trim(line.substr(key.size()));
        if (end == reply.npos) break;
        reply.remove_prefix(end+1);
    }
    return {};
}

int modeBit(std::string_view mode) {
    if (mode == "USB") return NBTV_CAT_USB;
    if (mode == "PKTUSB") return NBTV_CAT_PKTUSB;
    if (mode == "FM") return NBTV_CAT_FM;
    if (mode == "PKTFM" || mode == "FM-D") return NBTV_CAT_PKTFM;
    if (mode == "LSB") return NBTV_CAT_LSB;
    if (mode == "PKTLSB") return NBTV_CAT_PKTLSB;
    return 0;
}

// 與設定精靈相同：wfview 2.23 的精簡規格只對已知型號開放 USB-D。
bool abbreviatedWfview(std::string_view caps, int model, const std::string& mode) {
    const std::string_view known = " AM CW USB LSB RTTY FM WFM CWR RTTYR PKTLSB PKTUSB FM-D AM-D D-STAR DV ";
    if (known.find(" " + mode + " ") == known.npos) return false;
    if (field(caps, "Mfg Name:") != "Icom" || field(caps, "Port type:") != "Network link" ||
        field(caps, "Rig type:") != "Transceiver" || !field(caps, "Mode list:").empty() ||
        !field(caps, "Can get Mode:").empty() || !field(caps, "Can set Mode:").empty()) return false;
    const auto name = field(caps, "Model Name:");
    return (model == 3073 && name == "IC-7300") || (model == 3085 && name == "IC-705") ||
           (model == 3078 && name == "IC-7610") || (model == 3081 && name == "IC-9700");
}

// SmartSDR for Mac 27.0.19 的 Hamlib 服務只回報通用型號 2。另核對實際電台與
// Slice，避免把其他 NET rigctl 服務當成已知的精簡規格。
int smartSDRReceiver(std::string_view caps) {
    if (field(caps, "Caps dump for model:") != "2" ||
        field(caps, "Model name:") != "FLEX-6600" ||
        field(caps, "Mfg name:") != "SmartSDR for Mac — Common Radio Interface") return 0;
    const auto slice = field(caps, "Receiver:");
    return slice.size() == 1 && slice[0] >= 'A' && slice[0] <= 'H' ? slice[0] : 0;
}

struct Radio {
    std::string host;
    std::string port;
    const std::atomic<bool> cancel{false};

    // 每次交談鎖定第一次回應的 IP。網域有多個位址時，查規格與寫入必須是同一端點。
    std::string request(const std::string& command, std::string_view header, Clock::time_point deadline) {
        auto reply = net::rigctld_request(host, port, command, cancel, deadline);
        if (!reply || reply->text.find('\0') != std::string::npos) return {};
        auto first = std::string_view(reply->text).substr(0, reply->text.find('\n'));
        if (first.ends_with('\r')) first.remove_suffix(1);
        if (!header.empty() && first != header) return {};
        host = reply->numeric_host;
        return std::move(reply->text);
    }

    int64_t frequency(Clock::time_point deadline, Clock::time_point extendedDeadline = Clock::time_point::max()) {
        auto response = request("+f", "get_freq:", extendedDeadline < deadline ? extendedDeadline : deadline);
        if (response.empty()) response = request("f", "", deadline);
        auto text = response.starts_with("get_freq:") ? field(response, "Frequency:") : trim(response);
        // 有些橋接程式將整數 Hz 印成浮點數。
        const auto dot = text.find('.');
        if (dot != text.npos && dot+1 < text.size() && text.find_first_not_of('0', dot+1) == text.npos)
            text = text.substr(0, dot);
        auto hz = number(text, net::kMaxRigFrequencyHz);
        return hz > 0 ? hz : 0;
    }

    std::string mode(nbtv_cat_state& state, Clock::time_point deadline,
                     Clock::time_point extendedDeadline = Clock::time_point::max()) {
        const auto extLimit = extendedDeadline < deadline ? extendedDeadline : deadline;
        auto response = request("+m", "get_mode:", extLimit);
        std::string_view name;
        int64_t width = -1;
        if (!response.empty()) {
            name = field(response, "Mode:");
            width = number(field(response, "Passband:"));
        } else {
            response = request("m", "", deadline);
            if (!response.empty()) {
                const auto nl = response.find('\n');
                auto first = std::string_view(response).substr(0, nl);
                if (first.ends_with('\r')) first.remove_suffix(1);
                name = trim(first);
                if (nl != response.npos) {
                    auto rest = std::string_view(response).substr(nl + 1);
                    const auto nl2 = rest.find('\n');
                    auto second = rest.substr(0, nl2);
                    if (second.ends_with('\r')) second.remove_suffix(1);
                    width = number(trim(second));
                } else {
                    width = 0;
                }
            }
        }
        if (name.empty() || name.size() > 16 || name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != name.npos ||
            width < 0) return {};
        state.width = static_cast<int>(width);
        state.mode = modeBit(name);
        return std::string(name);
    }

    int run(int expectedModel, int expectedReceiver, int64_t setHz, int setMode, nbtv_cat_state& state) {
        const bool write = setHz || setMode;
        if (expectedModel < 0 || (write && !expectedModel) || (setHz && setMode) || setHz < 0 ||
            setHz > net::kMaxRigFrequencyHz) return NBTV_CAT_UNSUPPORTED;

        const auto deadline = Clock::now() + 6s;
        const auto caps = request("+1", "dump_caps:", Clock::now() + 2s);
        const auto id = number(field(caps, "Caps dump for model:"));
        if (id > 0) state.model = static_cast<int>(id);
        state.receiver = smartSDRReceiver(caps);
        if (expectedModel && state.model && expectedModel != state.model) return NBTV_CAT_MISMATCH;
        if (write && expectedReceiver != state.receiver) return NBTV_CAT_MISMATCH;
        if (write && !state.model) return NBTV_CAT_UNSUPPORTED;

        state.hz = frequency(Clock::now() + 2s);
        const auto currentMode = mode(state, deadline);
        if (!state.hz && currentMode.empty()) return NBTV_CAT_UNAVAILABLE;
        if (!state.model) return NBTV_CAT_OK;  // 只回基本查詢的橋接程式，保留唯讀顯示。

        auto modes = field(caps, "Mode list:");
        // SmartSDR 省略 Can get/set，若有明示權限則仍以實際回報為準。
        const bool abbreviated = state.receiver && !modes.empty();
        const auto writable = [&](std::string_view readKey, std::string_view writeKey) {
            const auto get = field(caps, readKey), set = field(caps, writeKey);
            return (get == "Y" && set == "Y") || (abbreviated && get.empty() && set.empty());
        };
        state.can_set_freq = state.hz && writable("Can get Frequency:", "Can set Frequency:");
        std::string nextMode;
        if (!currentMode.empty()) {
            if (abbreviatedWfview(caps, state.model, currentMode)) modes = "PKTUSB";
            else if (!writable("Can get Mode:", "Can set Mode:")) modes = {};
            while (!modes.empty()) {
                const auto token = modes.substr(0, modes.find_first_of(" \t"));
                const auto bit = modeBit(token);
                if (bit == NBTV_CAT_PKTUSB || bit == NBTV_CAT_PKTFM) {
                    state.modes |= bit;
                    if (setMode == bit) nextMode = token;
                }
                modes = trim(modes.substr(token.size()));
            }
        }
        if (!write) return NBTV_CAT_OK;
        if ((setHz && !state.can_set_freq) || (setMode && nextMode.empty())) return NBTV_CAT_UNSUPPORTED;
        if (state.receiver || field(caps, "Can get PTT:") == "Y") {
            const auto ptt = request("+t", "get_ptt:", deadline);
            const auto on = number(field(ptt, "PTT:"));
            if (on < 0) return NBTV_CAT_UNAVAILABLE;
            if (on) return NBTV_CAT_TRANSMITTING;
        }

        // 只發一次寫入指令。回覆遺失或不一致時，不能把舊讀值當成目前狀態。
        const auto args = setHz ? std::to_string(setHz) : nextMode + " 0";
        const std::string header = setHz ? "set_freq:" : "set_mode:";
        const auto response = net::rigctld_request(host, port, (setHz ? "+F " : "+M ") + args, cancel, deadline);
        state.hz = state.mode = state.width = 0;
        // rigctld_request 已核對 RPRT 0。僅已辨識的 SmartSDR 可省略指令回顯，仍須讀回。
        if (!response || response->text.find('\0') != std::string::npos) return NBTV_CAT_UNCONFIRMED;
        const auto echo = std::string_view(response->text).substr(0, response->text.find_first_of("\r\n"));
        if (echo != header + " " + args && !(state.receiver && (response->text.empty() || trim(echo) == header)))
            return NBTV_CAT_UNCONFIRMED;

        // 等 Hamlib 預設的一秒快取過期。換頻可能也會切換模式，因此兩項都讀回。
        std::this_thread::sleep_for(1150ms);
        const auto until = Clock::now() + 3s;
        if (state.receiver && smartSDRReceiver(request("+1", "dump_caps:", until)) != state.receiver)
            return NBTV_CAT_UNCONFIRMED;
        state.hz = frequency(until);
        if (mode(state, until).empty()) state.modes = 0;
        if (!state.hz) state.can_set_freq = 0;
        if ((setHz && setHz != state.hz) || (setMode && setMode != state.mode)) return NBTV_CAT_UNCONFIRMED;
        return NBTV_CAT_OK;
    }
};
}  // namespace

int64_t nbtv_cat_parse_khz(const char* text) {
    if (!text) return 0;
    const auto input = trim(text);
    const auto point = input.find_first_of(".,");
    const auto khz = number(input.substr(0, point), net::kMaxRigFrequencyHz / 1000);
    if (khz < 0) return 0;
    int64_t hz = khz * 1000;
    if (point != input.npos) {
        const auto tail = input.substr(point+1);
        if (tail.size() > 3) return 0;
        const auto fraction = number(tail);
        if (fraction < 0) return 0;
        hz += fraction * (tail.size() == 1 ? 100 : tail.size() == 2 ? 10 : 1);
    }
    return hz <= net::kMaxRigFrequencyHz ? hz : 0;
}

int64_t nbtv_cat_read_frequency(const char* host, const char* port) {
    if (!host || !port) return 0;
    try {
        // 有些橋接程式不回答 +f，替基本的 f 查詢留出時間。
        const auto now = Clock::now();
        return Radio{host, port}.frequency(now + 1s, now + 600ms);
    } catch (...) {
        return 0;
    }
}

int nbtv_cat_read_status(const char* host, const char* port, int64_t* hz_out, int* mode_out) {
    if (hz_out) *hz_out = 0;
    if (mode_out) *mode_out = 0;
    if (!host || !port) return NBTV_CAT_UNAVAILABLE;
    try {
        const auto [name, service] = net::normalized_endpoint(host, port);
        if (name.empty()) return NBTV_CAT_UNAVAILABLE;
        Radio radio{name, service};
        const auto now = Clock::now();
        const int64_t hz = radio.frequency(now + 1s, now + 600ms);
        nbtv_cat_state state{};
        const auto mode_now = Clock::now();
        const auto currentMode = radio.mode(state, mode_now + 1s, mode_now + 600ms);
        if (hz_out) *hz_out = hz;
        if (mode_out) *mode_out = state.mode;
        return (hz > 0 || !currentMode.empty()) ? NBTV_CAT_OK : NBTV_CAT_UNAVAILABLE;
    } catch (...) {
        return NBTV_CAT_UNAVAILABLE;
    }
}

void nbtv_cat_run(const char* host, const char* port, int expected_model, int expected_receiver, int64_t set_hz,
                  int set_mode, nbtv_cat_state* out) {
    if (!out) return;
    *out = {};
    try {
        const auto [name, service] = net::normalized_endpoint(host ? host : "", port ? port : "");
        out->status = name.empty() ? NBTV_CAT_UNAVAILABLE :
            Radio{name, service}.run(expected_model, expected_receiver, set_hz, set_mode, *out);
    } catch (...) {
        *out = {};
        out->status = set_hz || set_mode ? NBTV_CAT_UNCONFIRMED : NBTV_CAT_UNAVAILABLE;
    }
    if (out->status != NBTV_CAT_OK) out->can_set_freq = out->modes = 0;
}
