#include "settings.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <map>

#include "i18n.hpp"
#include "model_file.hpp"
#include "voice.hpp"

namespace nbtvgui {

namespace {

std::string trim(const std::string& text) {
    std::size_t first = 0, last = text.size();
    while (first < last && (text[first] == ' ' || text[first] == '\t' || text[first] == '\r' || text[first] == '\n')) ++first;
    while (last > first && (text[last - 1] == ' ' || text[last - 1] == '\t' || text[last - 1] == '\r' || text[last - 1] == '\n')) --last;
    return text.substr(first, last - first);
}

/// 值裡面的換行存檔前換成空白（一行一項）
std::string one_line(std::string text) {
    std::replace(text.begin(), text.end(), '\n', ' ');
    std::replace(text.begin(), text.end(), '\r', ' ');
    return text;
}

std::tm local_time(double time) {
    const std::time_t seconds = static_cast<std::time_t>(std::floor(time));
    std::tm parts{};
#if defined(_WIN32)
    localtime_s(&parts, &seconds);
#else
    localtime_r(&seconds, &parts);
#endif
    return parts;
}

}  // namespace

std::string Settings::serialized() const {
    std::string out;
    const auto put = [&out](const char* key, const std::string& value) { out += std::string(key) + "=" + one_line(value) + "\n"; };
    char number[64];
    if (!muse.pairing.empty()) {
        put("museSignal", muse.signal ? "1" : "0");
        put("museWaitForHQ", muse.wait_for_hq ? "1" : "0");
        put("museInterval", std::to_string(muse.interval));
        put("museNotifyPairing", muse.pairing);
    }
    put("setupPromptHandled", setup_prompt_handled ? "1" : "0");
    put("mcpEnabled", mcp_enabled ? "1" : "0");
    put("mcpImages", mcp_images ? "1" : "0");
    put("mcpCallsigns", mcp_callsigns ? "1" : "0");
    put("mcpNotify", mcp_notify ? "1" : "0");
    put("mcpClaudeDays", std::to_string(claude_days));
    put("mcpClaudeCacheMinutes", std::to_string(claude_cache_minutes));
    put("setupModel", std::to_string(setup_model));
    put("setupModelName", setup_model_name);
    put("setupOtherBuiltin", setup_other_builtin ? "1" : "0");
    put("setupOtherUnsure", setup_other_unsure ? "1" : "0");
    put("setupNetwork", setup_network ? "1" : "0");
    put("setupNetworkHost", setup_network_host);
    put("setupNetworkPort", setup_network_port);
    put("setupIcomNetwork", setup_icom_network ? "1" : "0");
    put("setupIcomModel", std::to_string(setup_icom_model));
    put("setupIcomHost", setup_icom_host);
    put("setupIcomPort", setup_icom_port);
    put("setupIcomUser", setup_icom_user);
    put("setupDevicePort", setup_device_port);
    put("callsign", callsign);
    put("reporterEnabled", reporter_enabled ? "1" : "0");
    put("hamdvEnabled", hamdv_enabled ? "1" : "0");
    put("reporterGrid", reporter_grid);
    put("reporterKHz", reporter_khz);
    put("inputDevice", input_device);
    put("outputDevice", output_device);
    std::snprintf(number, sizeof number, "%.1f", output_level_db);
    put("outputLevelDb", number);
    put("pttMode", to_string(ptt_mode));
    put("serialPort", serial_port);
    put("serialLine", serial_line == SerialLine::rts ? "rts" : "dtr");
    put("rigHost", rig_host);
    put("rigPort", rig_port);
    put("rigModel", std::to_string(rig_model));
    put("rigModelName", rig_model_name);
    put("serialBaud", std::to_string(serial_baud));
    put("txModeID", std::to_string(tx_mode_id));
    put("hqGroups", std::to_string(hq_groups));
    put("hfSplitGroups", std::to_string(hf_split_groups));
    put("hfSplitMode9Groups", std::to_string(hf_split_mode9_groups));
    put("hfSplitMode10Single", hf_split_mode10_single ? "1" : "0");
    put("sourceKind", source_kind == SourceKind::camera ? "camera" : source_kind == SourceKind::images ? "images" : "video");
    put("scaleMode", scale_mode == ScaleMode::fill ? "fill" : "fit");
    put("cameraName", camera_name);
    put("loopVideo", loop_video ? "1" : "0");
    put("videoPath", video_path);
    put("loopImages", loop_images ? "1" : "0");
    // 圖片序列的那一批路徑：一行一個，imagePath1、imagePath2…
    for (std::size_t i = 0; i < image_paths.size(); ++i) put(("imagePath" + std::to_string(i + 1)).c_str(), image_paths[i]);
    put("scheduleIntervalMinutes", std::to_string(schedule_interval_minutes));
    put("scheduleSkipWhenBusy", schedule_skip_when_busy ? "1" : "0");
    put("showFrameSNR", show_frame_snr ? "1" : "0");
    put("stampVideoSNR", stamp_video_snr ? "1" : "0");
    put("canvasEnabled", canvas_enabled ? "1" : "0");
    put("canvasText", canvas_text);
    put("canvasPosition", canvas_position == CanvasPosition::top ? "top" : "bottom");
    put("voiceEnabled", voice_enabled ? "1" : "0");
    put("receiveMode", voice::receive_key(receive_mode));
    put("voiceLayout", voice::layout_key(voice_layout));
    put("voiceSource", voice_source == VoiceSource::video ? "video" : "microphone");
    put("standardV2OnPause", standard_v2_on_pause ? "1" : "0");
    put("voiceOnly", voice_only_enabled ? "1" : "0");
    put("voiceOnlyLayout", voice::layout_key(voice_only_layout));
    put("microphone", microphone);
    put("speaker", speaker);
    put("language", language);
    put("transmitHotkey", transmit_hotkey ? transmit_hotkey->encode() : "none");
    put("modelGeneration", to_string(model_generation));
    put("legacyModelNoticeSeen", legacy_model_notice_seen ? "1" : "0");
    put("windowWidth", std::to_string(window_width));
    put("windowHeight", std::to_string(window_height));
    return out;
}

Settings Settings::load(const std::string& path) {
    Settings s;
    s.path_ = path;
    s.tx_mode_id = modes::default_id();
    std::map<std::string, std::string> values;
    std::vector<std::uint8_t> bytes;
    if (!path.empty() && nbtv::tools::read_file(path, bytes)) {
        const std::string text(bytes.begin(), bytes.end());
        std::size_t start = 0;
        while (start < text.size()) {
            std::size_t end = text.find('\n', start);
            if (end == std::string::npos) end = text.size();
            const std::string line = text.substr(start, end - start);
            if (const std::size_t equals = line.find('='); equals != std::string::npos) values[trim(line.substr(0, equals))] = trim(line.substr(equals + 1));
            start = end + 1;
        }
    }
    const auto text = [&values](const char* key, const std::string& fallback) {
        const auto found = values.find(key);
        return found == values.end() ? fallback : found->second;
    };
    // 設定檔可能壞掉（寫到一半斷電、被別的程式蓋掉）、也可能被人改過，裡面什麼都有可能：
    // 不是有限的數字（nan、inf）不用——輸出音量是 nan 的話，送進電台的每一個取樣都會是 nan
    const auto number = [&values](const char* key, double fallback) {
        const auto found = values.find(key);
        if (found == values.end() || found->second.empty()) return fallback;
        const double value = std::atof(found->second.c_str());
        return std::isfinite(value) ? value : fallback;
    };
    // 整數的設定：超出 int 範圍的浮點數（1e300）直接轉成 int 是未定義行為，先看範圍；不在範圍裡的不用
    const auto whole = [&number](const char* key, int fallback, int low, int high) {
        const double value = number(key, fallback);
        return value >= low && value <= high ? static_cast<int>(value) : fallback;
    };
    const auto flag = [&values](const char* key, bool fallback) {
        const auto found = values.find(key);
        return found == values.end() || found->second.empty() ? fallback : found->second != "0";
    };
    // 舊版、殘缺或無效的設定一律不啟用。重新啟用前還須比對憑證庫內的配對和條款。
    const auto pairing = text("museNotifyPairing", "");
    const auto signal = text("museSignal", "");
    const auto hq = text("museWaitForHQ", "");
    const auto muse_interval = text("museInterval", "");
    if (pairing.size() == 64 && pairing.find_first_not_of("0123456789abcdef") == std::string::npos &&
        (signal == "0" || signal == "1") && (hq == "0" || hq == "1")) {
        for (int seconds : {0, 10, 30, 60, 300}) {
            if (muse_interval == std::to_string(seconds)) s.muse = {pairing, signal == "1", hq == "1", seconds};
        }
    }
    // 舊版每次存檔都有 callsign，即使呼號是空的。升級後仍可從設定開啟精靈。
    s.setup_prompt_handled = flag("setupPromptHandled", values.contains("callsign"));
    // 只有明確的 1 才授權，讀到損毀的設定不能開放接收資料。
    s.mcp_enabled = text("mcpEnabled", "") == "1";
    s.mcp_images = text("mcpImages", "") == "1";
    s.mcp_callsigns = text("mcpCallsigns", "") == "1";
    s.mcp_notify = text("mcpNotify", "1") == "1";
    const auto saved_days = text("mcpClaudeDays", "");
    for (int days : claude_day_options) {
        if (saved_days == std::to_string(days)) s.claude_days = days;
    }
    const auto saved_minutes = text("mcpClaudeCacheMinutes", "");
    for (int minutes : claude_cache_options) {
        if (saved_minutes == std::to_string(minutes)) s.claude_cache_minutes = minutes;
    }
    s.setup_model = whole("setupModel", -1, -1, 99999999);
    s.setup_model_name = text("setupModelName", "");
    s.setup_other_builtin = flag("setupOtherBuiltin", false);
    s.setup_other_unsure = flag("setupOtherUnsure", false);
    s.setup_network = flag("setupNetwork", text("pttMode", "none") == "rigctld");
    s.setup_network_host = text("setupNetworkHost", "");
    s.setup_network_port = text("setupNetworkPort", "");
    s.setup_icom_network = flag("setupIcomNetwork", false);
    s.setup_icom_model = whole("setupIcomModel", 0, 0, 99999999);
    s.setup_icom_host = text("setupIcomHost", "");
    s.setup_icom_port = text("setupIcomPort", "");
    s.setup_icom_user = text("setupIcomUser", "");
    s.setup_device_port = text("setupDevicePort", "");
    s.callsign = normalize_callsign(text("callsign", ""));
    s.reporter_enabled = text("reporterEnabled", "0") == "1";
    s.hamdv_enabled = text("hamdvEnabled", "0") == "1";
    s.reporter_grid = text("reporterGrid", "");
    s.reporter_khz = text("reporterKHz", "");
    s.input_device = text("inputDevice", "");
    s.output_device = text("outputDevice", "");
    s.output_level_db = std::clamp(number("outputLevelDb", -6), -40.0, 0.0);
    s.ptt_mode = ptt_mode_from(text("pttMode", "none"));
    s.serial_port = text("serialPort", "");
    s.serial_line = text("serialLine", "rts") == "dtr" ? SerialLine::dtr : SerialLine::rts;
    s.rig_host = text("rigHost", "127.0.0.1");
    s.rig_port = text("rigPort", "4532");
    s.rig_model = whole("rigModel", 0, 0, 99999999);
    s.rig_model_name = text("rigModelName", "");
    const int baud = whole("serialBaud", 0, 0, 99999999);
    s.serial_baud = std::find(hamlib::baud_rates().begin(), hamlib::baud_rates().end(), baud) != hamlib::baud_rates().end() ? baud : 0;
    const int mode = whole("txModeID", modes::default_id(), 0, 999999);
    s.tx_mode_id = modes::find(mode) != nullptr ? mode : modes::default_id();
    const double groups = number("hqGroups", 11);
    if (groups >= 4 && groups <= 11) s.hq_groups = static_cast<int>(groups);
    s.hf_split_groups = number("hfSplitGroups", 2) == 1 ? 1 : 2;
    s.hf_split_mode9_groups = number("hfSplitMode9Groups", 4) == 1 ? 1 : 4;
    s.hf_split_mode10_single = flag("hfSplitMode10Single", false);
    const std::string source = text("sourceKind", "video");
    s.source_kind = source == "camera" ? SourceKind::camera : source == "images" ? SourceKind::images : SourceKind::video;
    s.scale_mode = text("scaleMode", "fill") == "fit" ? ScaleMode::fit : ScaleMode::fill;
    s.camera_name = text("cameraName", "");
    s.loop_video = flag("loopVideo", true);
    s.video_path = text("videoPath", "");
    s.loop_images = flag("loopImages", false);
    // imagePath1、imagePath2…：數到沒有的那一個為止
    for (std::size_t i = 1;; ++i) {
        const auto found = values.find("imagePath" + std::to_string(i));
        if (found == values.end() || found->second.empty()) break;
        s.image_paths.push_back(found->second);
    }
    const int interval = whole("scheduleIntervalMinutes", schedule::kDefaultInterval, 0, 999999);
    s.schedule_interval_minutes = std::find(schedule::intervals().begin(), schedule::intervals().end(), interval) != schedule::intervals().end() ? interval : schedule::kDefaultInterval;
    s.schedule_skip_when_busy = flag("scheduleSkipWhenBusy", true);
    s.show_frame_snr = flag("showFrameSNR", false);
    s.stamp_video_snr = flag("stampVideoSNR", false);
    s.canvas_enabled = flag("canvasEnabled", false);
    s.canvas_text = text("canvasText", "");
    s.canvas_position = text("canvasPosition", "top") == "bottom" ? CanvasPosition::bottom : CanvasPosition::top;
    s.voice_enabled = flag("voiceEnabled", false);
    const auto receive_mode = text("receiveMode", "auto");
    for (auto choice : voice::kReceiveModes) {
        if (receive_mode == voice::receive_key(choice)) s.receive_mode = choice;
    }
    s.voice_layout = voice::layout_from_key(text("voiceLayout", "standard"));
    if (voice_only(s.voice_layout)) {
        // 舊版共用一個選單。即使當時沒勾「啟用語音」，也保留選過的版本。
        s.voice_only_enabled = s.voice_enabled;
        s.voice_only_layout = s.voice_layout;
        s.voice_enabled = false;
        s.voice_layout = VoiceLayout::standard;
    } else {
        s.voice_only_enabled = text("voiceOnly", "0") == "1";
        const auto version = voice::layout_from_key(text("voiceOnlyLayout", ""));
        if (voice_only(version)) s.voice_only_layout = version;
    }
    s.voice_source = text("voiceSource", "microphone") == "video" ? VoiceSource::video : VoiceSource::microphone;
    if (s.source_kind == SourceKind::camera) s.voice_source = VoiceSource::microphone;
    s.standard_v2_on_pause = flag("standardV2OnPause", true);
    s.microphone = text("microphone", "");
    s.speaker = text("speaker", "");
    const std::string language = text("language", "");
    s.language = std::find(i18n::languages().begin(), i18n::languages().end(), language) != i18n::languages().end() ? language : "";
    if (const auto found = values.find("transmitHotkey"); found != values.end()) {
        const std::string& raw = found->second;
        if (raw.empty() || raw == "none" || raw == "NONE" || raw == "off" || raw == "OFF") s.transmit_hotkey.reset();
        else if (const auto parsed = KeyShortcut::decode(raw)) s.transmit_hotkey = *parsed;
        else s.transmit_hotkey = KeyShortcut::default_transmit();
    }
    s.model_generation = model_generation_from(text("modelGeneration", "legacy"));
    if (s.model_generation == ModelGeneration::clean_room && !Models::shared().has_clean_room_models())
        s.model_generation = ModelGeneration::legacy;
    s.legacy_model_notice_seen = flag("legacyModelNoticeSeen", false);
    // 視窗的大小：app 自己存的不會比視窗的下限小、也不會比螢幕大。不像話的（1×1、幾十億）不用，照預設的大小開
    s.window_width = whole("windowWidth", 0, 200, 32768);
    s.window_height = whole("windowHeight", 0, 150, 32768);
    if (s.window_width == 0 || s.window_height == 0) s.window_width = s.window_height = 0;
    s.saved_ = s.serialized();
    return s;
}

bool Settings::save() {
    if (path_.empty()) return false;
    const std::string text = serialized();
    if (text == saved_) return true;
    if (std::FILE* f = std::fopen(path_.c_str(), "wb")) {
        const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
        if (std::fclose(f) == 0 && ok) {
            saved_ = text;
            return true;
        }
        saved_.clear();
    }
    return false;
}

std::string Settings::ptt_summary() const {
    switch (ptt_mode) {
    case PTTMode::none: return L("不控制（VOX）");
    case PTTMode::serial: return LF("序列埠 %@", {title(serial_line)});
    case PTTMode::cat: return rig_model > 0 ? "CAT " + rig_model_title() : L("CAT（還沒選電台型號）");
    case PTTMode::rigctld: break;
    }
    return "rigctld " + rig_host + ":" + rig_port;
}

std::string Settings::rig_model_title() const {
    if (rig_model <= 0) return {};
    return rig_model_name.empty() ? LF("型號 %d", {rig_model}) : rig_model_name;
}

std::optional<CanvasStyle> Settings::canvas_style() const {
    const std::string text = trim(canvas_text);
    if (!canvas_enabled || text.empty()) return std::nullopt;
    return CanvasStyle{text, canvas_position};
}

std::unique_ptr<PTTDriver> Settings::make_ptt_driver() const {
    if (debug_ptt_driver) return debug_ptt_driver();
    switch (ptt_mode) {
    case PTTMode::none: return std::make_unique<NoPTT>();
    case PTTMode::serial: return std::make_unique<SerialPTT>(serial_port, serial_line);
    case PTTMode::cat: return std::make_unique<HamlibPTT>(rig_model, serial_port, serial_baud);
    case PTTMode::rigctld: break;
    }
    return std::make_unique<RigctldPTT>(rig_host, rig_port);
}

float Settings::output_gain() const { return static_cast<float>(std::pow(10.0, output_level_db / 20.0)); }

namespace schedule {

const std::vector<int>& intervals() {
    static const std::vector<int> list = {5, 10, 15, 20, 30, 60};
    return list;
}

double next_fire(double time, int interval_minutes) {
    const double step = static_cast<double>(std::max(interval_minutes, 1) * 60);
    // 從「這個小時的開頭」往後數，不是從某個固定的起點數：時區和世界協調時間差的不是整點的地方（例如印度的 +5:30），整點的位置才對
    const std::tm parts = local_time(time);
    const double into_hour = parts.tm_min * 60.0 + parts.tm_sec + (time - std::floor(time));
    const double hour_start = time - into_hour;
    const double slot = std::floor(into_hour / step) + 1;
    return std::min(hour_start + slot * step, hour_start + 3600.0);
}

std::string minutes_text(int interval_minutes) {
    std::vector<std::string> minutes;
    for (int minute = 0; minute < 60; minute += std::max(interval_minutes, 1)) {
        char text[8];
        std::snprintf(text, sizeof text, "%02d", minute);
        minutes.emplace_back(text);
    }
    const std::string separator = L("、");   // 列舉的分隔：中文、日文是頓號，英文、西班牙文是逗號加空白
    const auto join = [&](std::size_t count) {
        std::string joined;
        for (std::size_t i = 0; i < count; ++i) joined += (i > 0 ? separator : std::string()) + minutes[i];
        return joined;
    };
    if (minutes.size() <= 6) return join(minutes.size());
    return join(3) + " … " + minutes.back();
}

std::string clock_text(double time) {
    const std::tm parts = local_time(time);
    char text[16];
    std::snprintf(text, sizeof text, "%02d:%02d", parts.tm_hour, parts.tm_min);
    return text;
}

std::string time_text(double time) {
    const std::tm parts = local_time(time);
    char text[16];
    std::snprintf(text, sizeof text, "%02d:%02d:%02d", parts.tm_hour, parts.tm_min, parts.tm_sec);
    return text;
}

std::string date_text(double time) {
    const std::tm parts = local_time(time);
    char text[32];
    std::snprintf(text, sizeof text, "%04d-%02d-%02d", parts.tm_year + 1900, parts.tm_mon + 1, parts.tm_mday);
    return text;
}

std::string stamp_text(double time) {
    const std::tm parts = local_time(time);
    char text[32];
    std::snprintf(text, sizeof text, "%04d%02d%02d-%02d%02d%02d", parts.tm_year + 1900, parts.tm_mon + 1, parts.tm_mday, parts.tm_hour, parts.tm_min, parts.tm_sec);
    return text;
}

double now() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }

}  // namespace schedule

int Settings::picture_groups(int mode_id, bool hf_split) const {
    if (mode_id == 8) return hf_split ? hf_split_groups : 2;
    if (mode_id == 9) return hf_split ? hf_split_mode9_groups : 4;
    if (mode_id == 10) return hf_split && hf_split_mode10_single ? 1 : hq_groups;
    return 1;
}

void Settings::set_picture_groups(int mode_id, bool hf_split, int groups) {
    if (hf_split && mode_id == 8) hf_split_groups = groups;
    if (hf_split && mode_id == 9) hf_split_mode9_groups = groups;
    if (mode_id == 10) {
        if (hf_split) hf_split_mode10_single = groups == 1;
        if (groups >= 4 && groups <= 11) hq_groups = groups;
    }
}

}  // namespace nbtvgui
