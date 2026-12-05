#include "setup_radio.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <map>
#include <optional>
#include <sstream>
#include <string_view>
#include <thread>

#include "ptt.hpp"
#include "net.hpp"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace nbtvgui::setup {

const std::vector<RadioProfile>& radioProfiles() {
    static const std::vector<RadioProfile> profiles = {
        {"Icom IC-7300", 3073, true, "USB-D", 19200},
        {"Icom IC-705", 3085, true, "USB-D", 19200},
        {"Yaesu FT-891", 1036, false, "D-U", 4800},
        {"其他型號", 0, false, "", 0},
    };
    return profiles;
}

namespace {

int portScore(std::string name) {
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    // 雙埠介面（例如 FT-891）用 Enhanced 埠控制電台。其餘線索只決定先試哪個埠。
    if (name.find("enhanced") != std::string::npos) return 4;
    for (const char* word : {"icom", "yaesu", "digirig", "rigblaster", "microham", "signalink"}) {
        if (name.find(word) != std::string::npos) return 3;
    }
    for (const char* word : {"ftdi", "silab", "cp210", "ftser", "ch34", "vcp"}) {
        if (name.find(word) != std::string::npos) return 2;
    }
    return name.find("usb") != std::string::npos || name.find("ttyacm") != std::string::npos ? 1 : 0;
}

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// SDL 的輸出管線是非阻塞的。等電台的同時也接受取消，離開時 Process 會收掉子行程並釋放序列埠。
std::optional<std::string> capture(std::vector<std::string> args, Clock::time_point deadline, const std::atomic<bool>& cancel) {
    if (cancel.load() || Clock::now() >= deadline) return std::nullopt;
    Process::Options options;
    options.args = std::move(args);
    options.pipe_stdout = true;
    auto process = Process::spawn(options, nullptr);
    if (!process) return std::nullopt;
    auto* out = process->out();
    if (!out) return std::nullopt;
    std::string result;
    while (!cancel.load() && Clock::now() < deadline) {
        char chunk[4096];
        const auto n = SDL_ReadIO(out, chunk, sizeof chunk);
        if (n > 0) {
            result.append(chunk, n);
            if (result.size() > 512 * 1024) return std::nullopt;
            continue;
        }
        const auto status = SDL_GetIOStatus(out);
        if (status == SDL_IO_STATUS_ERROR) return std::nullopt;
        int exitCode = 0;
        if (status == SDL_IO_STATUS_EOF && process->exited(&exitCode)) {
            if (exitCode == 0) return result;
            return std::nullopt;
        }
        std::this_thread::sleep_for(10ms);
    }
    return std::nullopt;
}

struct RadioCaps {
    hamlib::SerialCaps serial;
    bool supportsDataMode;
};

// 只讀頂層欄位；後面各頻段、濾波器的資料也會有縮排的「Mode list:」。
std::string_view capField(std::string_view dump, std::string_view key) {
    while (!dump.empty()) {
        const auto end = dump.find('\n');
        auto line = dump.substr(0, end);
        if (line.starts_with(key)) {
            line.remove_prefix(key.size());
            const auto first = line.find_first_not_of(" \t\r");
            if (first == std::string_view::npos) return {};
            return line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
        }
        if (end == std::string_view::npos) break;
        dump.remove_prefix(end + 1);
    }
    return {};
}

bool supportsDataMode(std::string_view dump) {
    std::istringstream modes{std::string(capField(dump, "Mode list:"))};
    std::string mode;
    bool pktUsb = false;
    while (modes >> mode) {
        if (mode == "PKTUSB") { pktUsb = true; break; }
    }
    return pktUsb && capField(dump, "Can set Mode:") == "Y" && capField(dump, "Can get Mode:") == "Y";
}

std::optional<RadioCaps> radioCaps(const std::string& tool, int model, const std::atomic<bool>& cancel) {
    // Hamlib 的 generic 家族包含測試及網路後端。特別是 NET rigctl，連 --dump-caps 都會連網。
    if (model < 100) return std::nullopt;
    const auto dump = capture({tool, "-m", std::to_string(model), "-u"}, Clock::now() + 3s, cancel);
    if (!dump || capField(*dump, "Port type:") != "RS-232") return std::nullopt;
    const auto serial = hamlib::parse_serial_caps(*dump);
    if (!serial) return std::nullopt;
    return RadioCaps{*serial, supportsDataMode(*dump)};
}

std::vector<std::string> command(const std::string& tool, int model, const std::string& port, int baud,
                                 const hamlib::SerialCaps& caps, std::initializer_list<std::string> action) {
    std::string config = "timeout=350,retry=0,dtr_state=OFF";
    if (!caps.hardware_handshake) config += ",rts_state=OFF";
    std::vector<std::string> args = {tool, "-m", std::to_string(model), "-r", port, "-s", std::to_string(baud), "-C", config};
    args.insert(args.end(), action);
    return args;
}

double frequencyReply(const std::string& output) {
    std::istringstream stream(output);
    stream.imbue(std::locale::classic());
    double hz = 0;
    if ((stream >> hz) && std::isfinite(hz) && hz > 0 && (stream >> std::ws).eof()) return hz;
    return 0;
}

CatResult failure(CatStatus code, const std::atomic<bool>& cancel) {
    return {false, {}, 0, cancel.load() ? CatStatus::Cancelled : code};
}

}  // namespace

std::vector<std::string> rankedPorts() {
    auto ports = serial_ports();
    std::map<std::string, int> scores;
    for (const auto& port : ports) {
        std::string descriptor = port;
#if defined(_WIN32)
        // COM 號碼本身沒有線索；其 NT 裝置名稱通常含有 Silabser、USBSER、VCP 等驅動名稱。
        char device[1024] = {};
        if (QueryDosDeviceA(port.c_str(), device, sizeof device)) descriptor += std::string(" ") + device;
#endif
        scores[port] = portScore(descriptor);
    }
#if defined(__linux__)
    // udev 的 by-id 名稱裡可能包含型號、晶片或介面名稱。回傳 /dev/tty… 以沿用設定裡的埠名。
    std::error_code ec;
    for (std::filesystem::directory_iterator it("/dev/serial/by-id", ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code readError;
        const auto target = std::filesystem::canonical(it->path(), readError);
        if (readError) continue;
        const auto match = scores.find(target.string());
        if (match != scores.end()) match->second = std::max(match->second, portScore(it->path().filename().string()));
    }
#endif
    std::stable_sort(ports.begin(), ports.end(), [&](const auto& a, const auto& b) { return scores.at(a) > scores.at(b); });
    return ports;
}

CatResult findRadio(const RadioProfile& profile, const std::vector<std::string>& ports, const std::atomic<bool>& cancel) {
    if (profile.hamlibId <= 0) return failure(CatStatus::Unsupported, cancel);
    if (ports.empty()) return failure(CatStatus::NoPorts, cancel);
    const auto tool = hamlib::tool("rigctl");
    if (tool.empty()) return failure(CatStatus::MissingHamlib, cancel);
    const auto caps = radioCaps(tool, profile.hamlibId, cancel);
    if (!caps) return failure(CatStatus::Unsupported, cancel);
    std::vector<int> rates;
    auto addRate = [&](int baud) {
        if (baud >= caps->serial.min_baud && baud <= caps->serial.max_baud && std::find(rates.begin(), rates.end(), baud) == rates.end()) rates.push_back(baud);
    };
    addRate(profile.preferredBaud);
    addRate(caps->serial.max_baud);
    for (const int baud : {19200, 9600, 38400}) addRate(baud);
    for (const int baud : hamlib::baud_rates()) addRate(baud);
    addRate(caps->serial.min_baud);

    const auto deadline = Clock::now() + 45s;
    for (const auto& port : ports) {
        if (port.empty()) continue;
        for (const int baud : rates) {
            const auto now = Clock::now();
            if (cancel.load() || now >= deadline) return failure(CatStatus::NoReply, cancel);
            const auto reply = capture(command(tool, profile.hamlibId, port, baud, caps->serial, {"f"}), std::min(deadline, now + 3s), cancel);
            const double hz = reply ? frequencyReply(*reply) : 0;
            if (hz > 0) return {true, port, baud, CatStatus::Success, caps->supportsDataMode, true, hz};
        }
    }
    return failure(CatStatus::NoReply, cancel);
}

CatResult setDataMode(const RadioProfile& profile, const std::string& port, int baud, const std::atomic<bool>& cancel) {
    if (profile.hamlibId <= 0) return failure(CatStatus::Unsupported, cancel);
    if (port.empty() || baud <= 0) return failure(CatStatus::NoPorts, cancel);
    const auto tool = hamlib::tool("rigctl");
    if (tool.empty()) return failure(CatStatus::MissingHamlib, cancel);
    const auto caps = radioCaps(tool, profile.hamlibId, cancel);
    if (!caps || !caps->supportsDataMode) return failure(CatStatus::Unsupported, cancel);
    // Hamlib 的 PKTUSB 是上邊帶數據模式。0 表示採用該模式的預設濾波器寬度。
    if (!capture(command(tool, profile.hamlibId, port, baud, caps->serial, {"M", "PKTUSB", "0"}), Clock::now() + 4s, cancel)) {
        return failure(CatStatus::ModeUnconfirmed, cancel);
    }
    const auto reply = capture(command(tool, profile.hamlibId, port, baud, caps->serial, {"m"}), Clock::now() + 4s, cancel);
    std::istringstream readback(reply.value_or(""));
    std::string mode;
    int bandwidth = 0;
    if ((readback >> mode >> bandwidth) && (readback >> std::ws).eof() && mode == "PKTUSB") {
        return {true, port, baud, CatStatus::Success, true};
    }
    return failure(CatStatus::ModeUnconfirmed, cancel);
}

std::pair<std::string, std::string> normalizedNetworkEndpoint(const std::string& host, const std::string& port) {
    return net::normalized_endpoint(host, port);
}

bool validNetworkEndpoint(const std::string& host, const std::string& port) {
    return !normalizedNetworkEndpoint(host, port).first.empty();
}

namespace {

bool replyHeader(std::string_view text, std::string_view command) {
    auto first = text.substr(0, text.find('\n'));
    if (first.ends_with('\r')) first.remove_suffix(1);
    return first == command;
}

struct RemoteCaps {
    std::string peer;
    bool dataMode = false;
    bool ptt = true;
    int model = 0;
};

std::string remoteMode(const std::string& host, const std::string& port, const std::atomic<bool>& cancel) {
    const auto get = net::rigctld_request(host, port, "+m", cancel);
    if (!get || !replyHeader(get->text, "get_mode:")) return {};
    const auto mode = capField(get->text, "Mode:");
    const auto width = capField(get->text, "Passband:");
    if (mode.empty() || mode.size() > 16 || width.empty()) return {};
    int bandwidth = 0;
    const auto parsed = std::from_chars(width.data(), width.data()+width.size(), bandwidth);
    if (parsed.ec != std::errc{} || parsed.ptr != width.data()+width.size() || bandwidth < 0) return {};
    return std::string(mode);
}

bool abbreviatedWfviewCaps(std::string_view dump, int id) {
    if (capField(dump, "Mfg Name:") != "Icom" || capField(dump, "Port type:") != "Network link" ||
        capField(dump, "Rig type:") != "Transceiver" || !capField(dump, "Can set Mode:").empty() ||
        !capField(dump, "Can get Mode:").empty() || !capField(dump, "Mode list:").empty()) return false;
    const auto model = capField(dump, "Model Name:");
    return (id == 3073 && model == "IC-7300") || (id == 3085 && model == "IC-705") ||
           (id == 3078 && model == "IC-7610") || (id == 3081 && model == "IC-9700");
}

RemoteCaps remoteCaps(const std::string& host, const std::string& port, const RadioProfile& profile, const std::atomic<bool>& cancel) {
    const auto caps = net::rigctld_request(host, port, "+1", cancel);
    if (!caps || !replyHeader(caps->text, "dump_caps:")) return {};
    const auto type = capField(caps->text, "Rig type:");
    const bool receiveOnly = type.find("Receiver") != type.npos && type.find("Transmitter") == type.npos && type.find("Transceiver") == type.npos;
    const bool ptt = !receiveOnly && capField(caps->text, "Can set PTT:") != "N";
    const auto value = capField(caps->text, "Caps dump for model:");
    if (value.empty()) return {caps->numeric_host, false, ptt};
    int actual = 0;
    const auto id = std::from_chars(value.data(), value.data()+value.size(), actual);
    if (id.ec != std::errc{} || id.ptr != value.data()+value.size() || actual < 100 || (profile.hamlibId && profile.hamlibId != actual)) {
        return {caps->numeric_host, false, false};
    }
    bool dataMode = supportsDataMode(caps->text);
    // wfview 2.23 的精簡規格省略了模式清單。限已知有 USB-D 的 Icom 機型，並向同一端點讀回有效的模式。
    if (!dataMode && abbreviatedWfviewCaps(caps->text, actual)) {
        const auto mode = remoteMode(caps->numeric_host, port, cancel);
        const std::string known = " AM CW USB LSB RTTY FM WFM CWR RTTYR PKTLSB PKTUSB FM-D AM-D D-STAR DV ";
        dataMode = !mode.empty() && mode.find(' ') == mode.npos && known.find(" " + mode + " ") != known.npos;
    }
    return {caps->numeric_host, dataMode, ptt, actual};
}

std::string endpointLabel(const std::string& host, const std::string& port) {
    return (host.find(':') == std::string::npos ? host : "[" + host + "]") + ":" + port;
}

}  // namespace

CatResult findNetworkRadio(const std::string& host, const std::string& port, const RadioProfile& profile, const std::atomic<bool>& cancel) {
    const auto [name, service] = normalizedNetworkEndpoint(host, port);
    if (name.empty()) return failure(CatStatus::InvalidEndpoint, cancel);
    const auto start = Clock::now();
    auto freq = net::rigctld_request(name, service, "+f", cancel, start + 1800ms);
    double hz = freq && replyHeader(freq->text, "get_freq:") ? frequencyReply(std::string(capField(freq->text, "Frequency:"))) : 0;
    if (!freq && !cancel.load()) {
        // 只支援基本協定的橋接軟體會拒絕 +f，改讀一行頻率，仍共用三秒的查詢期限。
        freq = net::rigctld_request(name, service, "f", cancel, start + 3s);
        hz = freq ? frequencyReply(freq->text) : 0;
    }
    if (!hz) return failure(CatStatus::NoReply, cancel);
    const auto caps = remoteCaps(freq->numeric_host, service, profile, cancel);
    if (cancel.load()) return failure(CatStatus::Cancelled, cancel);
    return {true, endpointLabel(name, service), 0, CatStatus::Success, caps.dataMode, caps.ptt, hz, caps.model};
}

CatResult setNetworkDataMode(const std::string& host, const std::string& port, const RadioProfile& profile, const std::atomic<bool>& cancel) {
    const auto [name, service] = normalizedNetworkEndpoint(host, port);
    if (name.empty()) return failure(CatStatus::InvalidEndpoint, cancel);
    if (profile.hamlibId <= 0) return failure(CatStatus::Unsupported, cancel);
    const auto caps = remoteCaps(name, service, profile, cancel);
    if (!caps.dataMode) return failure(CatStatus::Unsupported, cancel);
    const auto set = net::rigctld_request(caps.peer, service, "+M PKTUSB 0", cancel);
    if (!set || !replyHeader(set->text, "set_mode: PKTUSB 0")) return failure(CatStatus::ModeUnconfirmed, cancel);
    // Hamlib 預設快取一秒。等它更新後再要求伺服器回報模式。
    for (int i = 0; i < 40 && !cancel.load(); ++i) std::this_thread::sleep_for(30ms);
    auto observed = remoteMode(caps.peer, service, cancel);
    if (!observed.empty() && observed != "PKTUSB") {
        // wfview 會先將寫入排給電台，再更新讀值。只重新讀取，不重複寫入。
        for (int i = 0; i < 12 && !cancel.load(); ++i) std::this_thread::sleep_for(30ms);
        observed = remoteMode(caps.peer, service, cancel);
    }
    if (observed != "PKTUSB") return failure(CatStatus::ModeUnconfirmed, cancel);
    return {true, endpointLabel(name, service), 0, CatStatus::Success, true, caps.ptt, 0, caps.model};
}

}  // namespace nbtvgui::setup
