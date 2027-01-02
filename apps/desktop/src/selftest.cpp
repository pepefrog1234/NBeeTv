#include "selftest.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <numbers>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <vector>

#include "ai_setup.h"
#include "app.hpp"
#include "audio.hpp"
#include "canvas.hpp"
#include "demo.hpp"
#include "fonts.hpp"
#include "i18n.hpp"
#include "imgui.h"
#include "log.hpp"
#include "model_file.hpp"
#include "muse_ffi.h"
#include "net.hpp"
#include "nbtv/voice.h"
#include "offscreen.hpp"
#include "png.hpp"
#include "process.hpp"
#include "ptt.hpp"
#include "recording.hpp"
#include "serial.hpp"
#include "settings.hpp"
#include "setup_discovery.hpp"
#include "snapshot.hpp"
#include "sources.hpp"
#include "tasks.hpp"
#include "voice.hpp"
#include "waterfall.hpp"

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nbtvgui::selftest {

namespace {

/// 一項測試裡用的：記下不對的地方、補充的資訊，或說明為什麼略過。
class Check {
public:
    void expect(bool ok, const std::string& what) {
        if (!ok) failures_.push_back(what);
    }
    void info(const std::string& text) { notes_.push_back(text); }
    /// 這台電腦上缺了什麼所以跑不了。needs：缺的是哪一樣（ffmpeg、hamlib、cjk、audio），CI 上用 NBTV_SELFTEST_REQUIRE 指定哪些不准缺。
    void skip(const std::string& why, const std::string& needs) {
        skipped_ = why;
        const char* required = std::getenv("NBTV_SELFTEST_REQUIRE");
        if (required != nullptr && ("," + std::string(required) + ",").find("," + needs + ",") != std::string::npos) failures_.push_back("這裡應該要有 " + needs + "，卻沒有：" + why);
    }
    const std::vector<std::string>& failures() const { return failures_; }
    const std::vector<std::string>& notes() const { return notes_; }
    const std::optional<std::string>& skipped() const { return skipped_; }

private:
    std::vector<std::string> failures_;
    std::vector<std::string> notes_;
    std::optional<std::string> skipped_;
};

struct Case {
    const char* name;
    const char* title;
    std::function<void(Check&)> body;
};

std::string number(double value, int digits = 2) {
    char text[64];
    std::snprintf(text, sizeof text, "%.*f", digits, value);
    return text;
}

bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

bool file_size(const std::string& path, std::uint64_t* size) {
    SDL_PathInfo info{};
    if (!SDL_GetPathInfo(path.c_str(), &info) || info.type != SDL_PATHTYPE_FILE) return false;
    if (size != nullptr) *size = info.size;
    return true;
}

/// 開發用：設了 NBTV_SELFTEST_SCREENS=<目錄> 時，把測試中途的幾個畫面存成 PNG
/// （跳出來的選單、滑鼠停著時的說明這些，示範圖裡看不到的）。
void keep_screen(const OffscreenUI& screen, const std::string& name) {
    const char* directory = std::getenv("NBTV_SELFTEST_SCREENS");
    if (directory == nullptr || *directory == '\0') return;
    SDL_CreateDirectory(directory);
    screen.save_png(std::string(directory) + "/" + name + ".png");
}

// ---------------------------------------------------------------- 測試用的 PTT 與輸出

struct PttLog {
    std::mutex mutex;
    std::vector<std::pair<bool, double>> events;   // 按下（true）或放開、發生的時刻
    /// 按下要花幾秒（像真的 PTT 要等電台回覆那樣）：這段時間裡發射停在「準備中」，用來測還沒開始送就取消
    std::atomic<double> press_delay{0.0};
    std::vector<bool> keys() {
        std::lock_guard<std::mutex> lock(mutex);
        std::vector<bool> result;
        for (const auto& event : events) result.push_back(event.first);
        return result;
    }
    /// 同 keys，但取走之後清掉（同一個 app 接著測下一次發射）
    std::vector<bool> take() {
        std::vector<bool> result = keys();
        std::lock_guard<std::mutex> lock(mutex);
        events.clear();
        return result;
    }
};

/// 不碰任何硬體、只把每一次按下與放開記下來的 PTT。fail_press：按下時回報失敗（uncertain：而且說不準電台有沒有按下）。
class RecordingPTT : public PTTDriver {
public:
    RecordingPTT(std::shared_ptr<PttLog> log, bool fail_press, bool uncertain) : log_(std::move(log)), fail_press_(fail_press), uncertain_(uncertain) {}
    PTTResult key(bool on) override {
        const double delay = log_->press_delay.load();
        if (on && delay > 0) std::this_thread::sleep_for(std::chrono::duration<double>(delay));
        {
            std::lock_guard<std::mutex> lock(log_->mutex);
            log_->events.emplace_back(on, uptime_seconds());
        }
        if (on && fail_press_) {
            PTTError error{"模擬的 PTT 失敗"};
            error.may_be_keyed = uncertain_;
            return error;
        }
        return std::nullopt;
    }

private:
    std::shared_ptr<PttLog> log_;
    bool fail_press_, uncertain_;
};

struct Sink {
    std::mutex mutex;
    std::vector<float> samples;
    double first_call = -1;
    std::vector<float> take() {
        std::lock_guard<std::mutex> lock(mutex);
        return samples;
    }
    /// 同 take，但取走之後清掉（同一個 app 接著測下一次發射）
    std::vector<float> drain() {
        std::lock_guard<std::mutex> lock(mutex);
        std::vector<float> taken;
        taken.swap(samples);
        return taken;
    }
};

/// 一個不碰裝置的 app：發射的聲音由模擬的輸出照實際的時間取走、存進 sink，PTT 只記錄。
/// 沒有呼叫 start()，所以不會去開音訊輸入、鏡頭。
struct Rig {
    std::shared_ptr<PttLog> ptt = std::make_shared<PttLog>();
    std::shared_ptr<Sink> sink = std::make_shared<Sink>();
    std::unique_ptr<App> app;

    explicit Rig(int mode_id = 12, std::optional<double> stall_after = std::nullopt, bool fail_press = false, bool uncertain = false) {
        Settings settings = Settings::load("");
        settings.callsign = "BX4ACP";
        settings.tx_mode_id = mode_id;
        settings.output_level_db = 0;
        settings.source_kind = SourceKind::video;
        const std::shared_ptr<PttLog> log = ptt;
        settings.debug_ptt_driver = [log, fail_press, uncertain] { return std::make_unique<RecordingPTT>(log, fail_press, uncertain); };
        app = std::make_unique<App>(std::move(settings), true);
        const std::shared_ptr<Sink> target = sink;
        app->debug_use_simulated_output(
            [target](const std::vector<float>& block) {
                std::lock_guard<std::mutex> lock(target->mutex);
                if (target->first_call < 0) target->first_call = uptime_seconds();
                target->samples.insert(target->samples.end(), block.begin(), block.end());
            },
            stall_after);
    }

    /// 把一張畫面直接當成來源目前的那一格（來源多大就是這張畫面多大，送出去之前照發射模式的大小縮放）。
    void set_still(const Picture& picture) {
        auto frame = std::make_shared<SourceFrame>();
        frame->width = picture.width();
        frame->height = picture.height();
        frame->rgb = picture.rgb;
        app->debug_set_source_frame(frame);
    }

    bool wait(double timeout, const std::function<bool()>& condition) { return demo::wait_until(app.get(), timeout, condition); }
    bool wait_idle(double timeout) {
        return wait(timeout, [this] { return app->tx_phase == App::TxPhase::idle; }) && wait(3, [this] { return ptt->keys().size() % 2 == 0; });
    }
};

/// 把一段音訊交給接收機，回傳解出來的每一幀（後面補半秒靜音，讓最後一幀解完）。
std::vector<DecodedFrame> decode(std::vector<float> audio) {
    const std::vector<float> pad = demo::silence(0.5);
    audio.insert(audio.end(), pad.begin(), pad.end());
    std::vector<DecodedFrame> frames;
    for (const RxUpdate& update : demo::receive(audio)) {
        for (const DecodedFrame& frame : update.frames) frames.push_back(frame);
    }
    return frames;
}

/// 內附的測試圖；size 比 96×72 大時每個像素重複放大（模式 5–7 與 15 的 192×144）。
Picture picture_or_gray(const char* name, PictureSize size = kStandardPicture) {
    if (const std::optional<Picture> picture = demo::test_image(name, size)) return *picture;
    return Picture(size, 128);
}

// ---------------------------------------------------------------- 各項測試

void test_i18n(Check& c) {
    const std::string original = i18n::language();
    c.expect(i18n::languages().size() == 5, "語言應該有五種");
    for (const std::string& language : i18n::languages()) {
        i18n::use(language);
        c.expect(!L("設定").empty() && !L("開始發射").empty(), language + "：句子是空的");
        c.expect(contains(UI::ai_setup_prompt(NBTV_AI_CLAUDE_FIXED, 0, 0, 90), "127.0.0.1:8767") &&
                 contains(UI::ai_setup_prompt(NBTV_AI_HTTP, 0, 0, 90), "127.0.0.1:8765/mcp"),
                 language + "：尚未啟用服務時，提示詞應分別顯示預設連接埠");
        for (int i = 0; i < NBTV_AI_GUIDE_COUNT; ++i) {
            const auto prompt = UI::ai_setup_prompt(i, 18767, 18765, 365);
            c.expect(contains(prompt, "NBeeTV") && !contains(prompt, "{OS}") && !contains(prompt, "{CLAUDE_PORT}") &&
                     !contains(prompt, "{HTTP_PORT}") && !contains(prompt, "{DAYS}"), language + "：AI 提示詞有未代入的欄位");
            if (i == NBTV_AI_CLAUDE_FIXED)
                c.expect(contains(prompt, "127.0.0.1:18767") && contains(prompt, "365") && !contains(prompt, "18765"),
                         language + "：Claude 必須使用專用連接埠與所選授權天數");
            if (i == NBTV_AI_HTTP)
                c.expect(contains(prompt, "127.0.0.1:18765/mcp") && !contains(prompt, "18767"),
                         language + "：HTTP 提示詞必須使用目前的 HTTP 連接埠");
        }
        c.expect(contains(LF("已同步 %@", {"BX4ACP"}), "BX4ACP"), language + "：%@ 沒有填進去");
        c.expect(contains(LF("來源 %d×%d → 送出 %@", {1920, 1080, "96×72"}), "1920") && contains(LF("來源 %d×%d → 送出 %@", {1920, 1080, "96×72"}), "1080") &&
                     contains(LF("來源 %d×%d → 送出 %@", {1920, 1080, "96×72"}), "96×72"),
                 language + "：%d 沒有填進去");
        c.expect(contains(LF("%d 張", {3}), "3"), language + "：數量沒有填進去");
        // 給 FM 用的大畫面那幾句：兩個要填的值都填得進去（有的語言順序不同）
        const std::string large_summary = LF("每張 %@ · %@ 的大畫面，給 FM 用，實驗中", {"2.72 秒", "192×144"});
        const std::string free_summary = LF("每張 %@ · %@ 的大畫面，幀裡沒有導頻，只給 FM 用，實驗中", {"2.29 秒", "192×144"});
        c.expect(contains(large_summary, "2.72 秒") && contains(large_summary, "192×144") && contains(free_summary, "2.29 秒") && contains(free_summary, "192×144") && large_summary != free_summary &&
                     !contains(large_summary, "%") && !contains(free_summary, "%"),
                 language + "：大畫面模式的說明沒有填好：「" + large_summary + "」「" + free_summary + "」");
        const std::string large_note = LF("畫面 %@，比較清楚。給 VHF／UHF 的 FM 用：訊號弱時比上面的模式差，不適合短波", {"192×144"});
        const std::string free_note = LF("畫面 %@。同樣的時間多送 2 成的資料；只給訊號穩定的 FM 用，不適合短波", {"192×144"});
        c.expect(contains(large_note, "192×144") && contains(free_note, "192×144") && !contains(large_note, "%@") && !contains(free_note, "%@"), language + "：模式選單那兩組的說明沒有填好");
        // 英文、西班牙文的說明裡寫的是「20%」：百分號要原樣留著，不能被當成要填值的記號吃掉
        if (language == "en" || language == "es") c.expect(contains(free_note, "20") && contains(free_note, "%"), language + "：「20%」的百分號不見了：「" + free_note + "」");
        const std::string quick_note = LF("畫面 %@。和最快的模式一樣快、比較清楚；只給訊號穩定的 FM 用，不適合短波", {"96×72"});
        const std::string quick_summary = LF("每張 %@ · 幀裡沒有導頻，只給 FM 用，實驗中", {"0.67 秒"});
        c.expect(contains(quick_note, "96×72") && !contains(quick_note, "%@") && contains(quick_summary, "0.67") && !contains(quick_summary, "%@"),
                 language + "：快速模式那一組的說明沒有填好：「" + quick_note + "」「" + quick_summary + "」");
        for (const char* key : {"FM 大畫面", "FM 無導頻", "快速", "標準", "較細", "細緻", "FM 語音通道用的大畫面（實驗中）", "FM 大畫面，幀裡沒有導頻（實驗中）",
                                "FM 語音通道用的快速模式，幀裡沒有導頻（實驗中）", "畫面 %@。和最快的模式一樣快、比較清楚；只給訊號穩定的 FM 用，不適合短波",
                                "每張 %@ · 幀裡沒有導頻，只給 FM 用，實驗中"}) {
            c.expect(i18n::has_translation(language, key), language + "：「" + key + "」沒有翻譯");
        }
        if (language != "zh-Hant") c.expect(L("設定") != "設定" || language == "ja", language + "：「設定」沒有翻譯");
    }
    i18n::use("en");
    c.expect(L("設定") == "Settings", "英文的「設定」應該是 Settings，得到 " + L("設定"));
    c.expect(LF("%d 張", {1}) != LF("%d 張", {2}) && !contains(LF("%d 張", {1}), "frames"), "英文的單數：「" + LF("%d 張", {1}) + "」");
    i18n::use("zh-Hant");
    c.expect(L("設定") == "設定", "繁體中文就是原文");
    c.expect(i18n::language_for({"zh-TW"}) == "zh-Hant" && i18n::language_for({"zh_Hant_HK"}) == "zh-Hant", "zh-TW 應該挑到繁體中文");
    c.expect(i18n::language_for({"zh-CN"}) == "zh-Hans" && i18n::language_for({"zh_Hans_SG"}) == "zh-Hans", "zh-CN 應該挑到簡體中文");
    c.expect(i18n::language_for({"ja-JP"}) == "ja" && i18n::language_for({"es-419"}) == "es" && i18n::language_for({"en-GB"}) == "en", "ja、es、en");
    c.expect(i18n::language_for({"fr-FR"}) == "en" && i18n::language_for({}) == "en", "沒有翻譯的語言用英文");
    c.expect(i18n::language_for({"fr-FR", "ja-JP", "en-US"}) == "ja", "清單裡排最前面、有翻譯的那一個");
    c.info("系統的語言偏好挑到：" + i18n::system_language());
    i18n::use(original);
}

struct PureVoiceCase {
    const char* key;
    VoiceLayout layout;
    ReceiveMode rx;
    App::TransmitMode tx;
};
constexpr PureVoiceCase kNoraModes[] = {
    {"nora-v1", VoiceLayout::nora_v1, ReceiveMode::nora_v1, App::TransmitMode::nora_v1},
    {"nora-v2", VoiceLayout::nora_v2, ReceiveMode::nora_v2, App::TransmitMode::nora_v2},
    {"mondrian", VoiceLayout::mondrian, ReceiveMode::mondrian, App::TransmitMode::mondrian},
};

void test_settings(Check& c, const std::string& work) {
    const std::string path = work + "/settings 設定.txt";
    SDL_RemovePath(path.c_str());
    Settings fresh = Settings::load(path);
    c.expect(!fresh.setup_prompt_handled && fresh.setup_model == -1, "首次啟動要邀請使用者設定無線電");
    c.expect(!fresh.mcp_enabled && !fresh.mcp_images && !fresh.mcp_callsigns && fresh.mcp_notify,
             "預設關閉 MCP，啟用時預設只提供接收資訊與通知");
    c.expect(fresh.claude_days == 90, "Claude 新授權預設為 90 天");
    c.expect(fresh.claude_cache_minutes == 10, "Claude 預設只提供最近 10 分鐘的收圖");
    for (int days : {7, 30, 90, 365}) {
        Settings duration = Settings::load(path);
        duration.claude_days = days;
        c.expect(duration.save(), "寫入 Claude 授權期限");
        const auto saved = Settings::load(path);
        c.expect(saved.claude_days == days && !saved.mcp_enabled, "記住 Claude 授權期限，不啟用 MCP");
    }
    for (int minutes : Settings::claude_cache_options) {
        Settings history = Settings::load(path);
        history.claude_days = 30;
        history.claude_cache_minutes = minutes;
        c.expect(history.save(), "寫入 Claude 收圖範圍");
        const auto saved = Settings::load(path);
        c.expect(saved.claude_cache_minutes == minutes && saved.claude_days == 30 &&
                 !saved.mcp_enabled && !saved.mcp_images && !saved.mcp_callsigns,
                 "記住 Claude 收圖範圍，保留授權期限與 MCP 權限");
    }
    c.expect(!fresh.voice_only_enabled && fresh.voice_only_layout == VoiceLayout::voice_only_v2, "首次啟動用影像，純語音預選 V2");
    c.expect(fresh.standard_v2_on_pause, "預設暫停影像時切換標準 RADE V2");
    c.expect(!fresh.reporter_enabled && !fresh.hamdv_enabled && fresh.reporter_grid.empty() && fresh.reporter_khz.empty(), "首次啟動不公開回報電台");
    fresh.setup_prompt_handled = true;
    fresh.mcp_enabled = true;
    fresh.mcp_images = true;
    fresh.mcp_callsigns = true;
    fresh.mcp_notify = false;
    fresh.setup_model = 3073;
    fresh.setup_network = true;
    fresh.setup_network_host = "wfview.local";
    fresh.setup_network_port = "4580";
    fresh.setup_icom_network = true;
    fresh.setup_icom_model = 3085;
    fresh.setup_icom_host = "radio-705.local";
    fresh.setup_icom_port = "50001";
    fresh.setup_icom_user = "station";
    c.expect(fresh.callsign.empty() && fresh.source_kind == SourceKind::video && fresh.ptt_mode == PTTMode::none && fresh.tx_mode_id == modes::default_id(), "沒有設定檔時的預設值");
    fresh.callsign = "BX4ACP";
    fresh.reporter_enabled = true;
    fresh.hamdv_enabled = true;
    fresh.reporter_grid = "PL05";
    fresh.reporter_khz = "7140.125";
    fresh.input_device = "USB Audio CODEC";
    fresh.output_device = "喇叭 (USB Audio)";
    fresh.output_level_db = -12;
    fresh.ptt_mode = PTTMode::cat;
    fresh.serial_port = "COM7";
    fresh.serial_line = SerialLine::dtr;
    fresh.rig_host = "radio.local";
    fresh.rig_port = "4533";
    fresh.rig_model = 3073;
    fresh.rig_model_name = "Icom IC-7300";
    fresh.serial_baud = 19200;
    fresh.tx_mode_id = 13;
    fresh.source_kind = SourceKind::video;
    fresh.scale_mode = ScaleMode::fit;
    fresh.camera_name = "HD Webcam";
    fresh.loop_video = false;
    fresh.video_path = work + "/影片 video.mp4";
    fresh.schedule_interval_minutes = 30;
    fresh.schedule_skip_when_busy = false;
    fresh.show_frame_snr = true;
    fresh.canvas_enabled = true;
    fresh.canvas_text = "CQ CQ de BX4ACP";
    fresh.canvas_position = CanvasPosition::bottom;
    fresh.language = "ja";
    fresh.window_width = 1400;
    fresh.window_height = 900;
    c.expect(!fresh.loop_images && fresh.image_paths.empty() && !fresh.stamp_video_snr, "圖片序列與「存影片時印上訊雜比」的預設值");
    c.expect(fresh.hq_groups == 11, "HQ 預設每張 11 組");
    fresh.hq_groups = 6;
    fresh.voice_enabled = true;
    fresh.voice_layout = VoiceLayout::narrow;
    fresh.voice_source = VoiceSource::video;
    fresh.standard_v2_on_pause = false;
    fresh.voice_only_enabled = true;
    fresh.voice_only_layout = VoiceLayout::voice_only_v1;
    c.expect(fresh.receive_mode == ReceiveMode::automatic, "接收預設自動辨識");
    fresh.receive_mode = ReceiveMode::voice_v2;
    fresh.loop_images = true;
    fresh.image_paths = {work + "/相片 photos/IMG_0002.jpg", work + "/相片 photos/IMG_0010.jpg", "C:\\Users\\me\\Pictures\\a=b.png"};
    fresh.stamp_video_snr = true;
    fresh.save();
    std::uint64_t size = 0;
    c.expect(file_size(path, &size) && size > 100, "設定檔沒有寫出來：" + path);
    const Settings back = Settings::load(path);
    c.expect(back.receive_mode == ReceiveMode::voice_v2 && back.voice_only_layout == VoiceLayout::voice_only_v1,
             "接收與發射版本分開保存");
    c.expect(back.mcp_enabled && back.mcp_images && back.mcp_callsigns && !back.mcp_notify, "保留 MCP 的四個獨立設定");
    c.expect(!back.standard_v2_on_pause, "記住暫停影像時維持分頻語音的選擇");
    c.expect(back.setup_icom_network && back.setup_icom_model == 3085 && back.setup_icom_host == "radio-705.local" && back.setup_icom_port == "50001" &&
             back.setup_icom_user == "station", "記住 Icom 電台地址及帳號，與轉接服務的設定分開");
    c.expect(back.setup_prompt_handled && back.setup_model == 3073 && back.setup_network &&
             back.setup_network_host == "wfview.local" && back.setup_network_port == "4580", "重新開啟時保留精靈的網路電台選擇");
    c.expect(back.callsign == "BX4ACP" && back.input_device == "USB Audio CODEC" && back.output_device == "喇叭 (USB Audio)", "呼號、裝置");
    c.expect(back.reporter_enabled && back.hamdv_enabled && back.reporter_grid == "PL05" && back.reporter_khz == "7140.125", "記住兩個回報開關、網格與手動頻率");
    c.expect(back.output_level_db == -12 && back.ptt_mode == PTTMode::cat && back.serial_port == "COM7" && back.serial_line == SerialLine::dtr, "音量、PTT、序列埠");
    c.expect(back.rig_host == "radio.local" && back.rig_port == "4533" && back.rig_model == 3073 && back.rig_model_name == "Icom IC-7300" && back.serial_baud == 19200, "電台");
    c.expect(back.hq_groups == 6 && back.tx_mode_id == 13 && back.source_kind == SourceKind::video && back.scale_mode == ScaleMode::fit && back.camera_name == "HD Webcam", "模式、來源");
    c.expect(!back.loop_video && back.video_path == work + "/影片 video.mp4" && back.schedule_interval_minutes == 30 && !back.schedule_skip_when_busy, "影片、定時");
    c.expect(back.show_frame_snr && back.canvas_enabled && back.canvas_text == "CQ CQ de BX4ACP" && back.canvas_position == CanvasPosition::bottom, "顯示、畫布");
    c.expect(back.voice_enabled && back.voice_layout == VoiceLayout::narrow && back.voice_source == VoiceSource::video, "窄版面與影片音軌的設定存檔後讀回");
    {
        Settings cam = back;
        cam.source_kind = SourceKind::camera;
        cam.voice_source = VoiceSource::video;
        cam.save();
        const Settings loaded_cam = Settings::load(path);
        c.expect(loaded_cam.source_kind == SourceKind::camera && loaded_cam.voice_source == VoiceSource::microphone,
                 "鏡頭模式載入設定時語音來源必須鎖定為麥克風");
    }
    c.expect(back.voice_only_enabled && back.voice_only_layout == VoiceLayout::voice_only_v1, "純語音選擇和版本與影像設定分別儲存");
    c.expect(back.language == "ja" && back.window_width == 1400 && back.window_height == 900, "語言、視窗大小");
    c.expect(back.loop_images && back.stamp_video_snr && back.image_paths == fresh.image_paths, "圖片序列的循環播放與那一批路徑、存影片時印上訊雜比");
    Settings pictures = back;
    pictures.source_kind = SourceKind::images;
    pictures.voice_layout = VoiceLayout::hf_split_v2;
    c.expect(pictures.hf_split_groups == 2, "短波分頻預設使用原雙組");
    c.expect(pictures.picture_groups(9, true) == 4 && pictures.picture_groups(10, true) == 6, "短波分頻預設沿用原版組數");
    for (int id : {8, 9, 10}) pictures.set_picture_groups(id, true, 1);
    if (!pictures.image_paths.empty()) pictures.image_paths.pop_back();
    pictures.save();
    const Settings fewer = Settings::load(path);
    c.expect(fewer.hf_split_groups == 1 && fewer.picture_groups(9, true) == 1 && fewer.picture_groups(10, true) == 1, "三個模式的單組設定應可讀回");
    c.expect(fewer.picture_groups(8, false) == 2 && fewer.picture_groups(9, false) == 4 && fewer.picture_groups(10, false) == 6, "單組設定限短波分頻版面");
    c.expect(fewer.voice_layout == VoiceLayout::hf_split_v2 && fewer.voice_layout != VoiceLayout::narrow, "短波分頻 V2 的選擇應獨立存檔並讀回");
    for (auto layout : {VoiceLayout::hf_split_nora_v2, VoiceLayout::standard_nora_v2, VoiceLayout::narrow_nora_v2}) {
        pictures.voice_layout = layout;
        pictures.save();
        const Settings saved = Settings::load(path);
        c.expect(saved.voice_enabled && saved.voice_layout == layout && !voice_only(layout) &&
                 saved.voice_only_layout == back.voice_only_layout && saved.receive_mode == back.receive_mode,
                 "分頻 NORA V2 存檔不影響純語音與接收設定");
    }
    c.expect(fewer.source_kind == SourceKind::images && fewer.image_paths.size() == 2 && fewer.image_paths == pictures.image_paths, "來源是圖片序列；那一批少了一張之後，檔案裡不能留著舊的那一行");
    c.expect(fewer.loop_images && fewer.stamp_video_snr, "沒有動到的設定要留著");
    c.expect(back.ptt_summary() != fresh.callsign && !back.ptt_summary().empty() && back.rig_model_title() == "Icom IC-7300", "PTT 的說明");
    // 不合理的值改回預設
    if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
        std::fprintf(file, "museNotifyPairing=%s\nmuseSignal=1\nmuseWaitForHQ=1\nmuseInterval=oops\n", std::string(64, 'a').c_str());
        std::fputs("mcpEnabled=2\nmcpImages=unknown\nmcpCallsigns=-1\nmcpClaudeDays=365oops\nmcpClaudeCacheMinutes=1440oops\n", file);
        std::fputs("callsign=bx4acp/p!!\noutputLevelDb=99\nserialBaud=12345\nvoiceLayout=overlay\noverlayV2VoiceGainDb=-6\ntxModeID=999\nscheduleIntervalMinutes=7\nlanguage=xx\n", file);
        std::fclose(file);
    }
    Settings fixed = Settings::load(path);
    c.expect(fixed.muse.pairing.empty(), "損毀的通知設定不得在啟動時自動傳送");
    c.expect(!fixed.mcp_enabled && !fixed.mcp_images && !fixed.mcp_callsigns, "錯誤的 MCP 設定不能授權存取");
    c.expect(fixed.claude_days == 90, "無效的 Claude 授權期限改用 90 天");
    c.expect(fixed.claude_cache_minutes == 10, "無效的 Claude 收圖範圍改用 10 分鐘");
    c.expect(fixed.setup_prompt_handled && fixed.setup_model == -1 && !fixed.setup_network &&
             fixed.setup_network_host.empty() && fixed.setup_network_port.empty(), "舊版設定應沿用，仍可從設定開啟網路電台精靈");
    c.expect(fixed.voice_layout == VoiceLayout::hf_split_v2, "舊設定檔的短波疊加（overlay）要換成短波分頻 V2");
    c.expect(voice::layout_from_key("overlay-v2") == VoiceLayout::hf_split_v2 && voice::layout_from_key("沒有這種") == VoiceLayout::standard,
             "舊設定檔的短波疊加 V2 要換成短波分頻 V2，不認得的版面用標準");
    c.expect(fixed.voice_source == VoiceSource::microphone, "舊設定檔的語音來源要使用麥克風");
    fixed.loop_video = !fixed.loop_video;
    fixed.save();
    std::vector<std::uint8_t> saved;
    c.expect(nbtv::tools::read_file(path, saved) && !contains(std::string(saved.begin(), saved.end()), "overlayV2VoiceGainDb"),
             "重新儲存時應移除舊版的短波 V2 功率比設定");
    c.expect(contains(std::string(saved.begin(), saved.end()), "voiceLayout=hf-split-v2"), "重新儲存時版面要寫成短波分頻 V2");
    c.expect(fixed.callsign == "BX4ACP/P", "呼號要整理成大寫、去掉不能用的字元，得到「" + fixed.callsign + "」");
    c.expect(fixed.output_level_db == 0 && fixed.serial_baud == 0 && fixed.tx_mode_id == modes::default_id() && fixed.schedule_interval_minutes == schedule::kDefaultInterval && fixed.language.empty(),
             "不合理的值要改回預設");
    // 壞掉的設定檔（寫到一半、被別的程式蓋掉、被人改過）裡什麼都有可能：不是數字的、大到放不進整數的、不像話的視窗大小
    // 都不用，照預設；不可以讓 nan 變成輸出音量（送出去的每一個取樣都會是 nan）
    const auto corrupt = [&path](const std::string& text) {
        if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
            std::fwrite(text.data(), 1, text.size(), file);
            std::fclose(file);
        }
        return Settings::load(path);
    };
    c.expect(!corrupt("reporterEnabled=1\n").hamdv_enabled && !corrupt("hamdvEnabled=1\n").reporter_enabled,
             "舊版設定和兩個通報開關均不隱含授權其他服務");
    const auto old_claude = corrupt("mcpEnabled=1\nmcpClaudeDays=365\n");
    c.expect(old_claude.mcp_enabled && old_claude.claude_days == 365 && old_claude.claude_cache_minutes == 10,
             "升級時保留原有授權期限，不延長收圖範圍");
    c.expect(corrupt("mcpClaudeCacheMinutes=1441\n").claude_cache_minutes == 10, "超過一天的收圖範圍改用 10 分鐘");
    for (int enabled : {0, 1}) {
        const auto legacy = corrupt("voiceLayout=voice-only-v1\ntxModeID=10\nvoiceEnabled=" + std::to_string(enabled) + "\n");
        c.expect(legacy.receive_mode == ReceiveMode::automatic, "舊版的純語音選擇不限制自動接收");
        c.expect(legacy.voice_only_enabled == (enabled != 0) && legacy.voice_only_layout == VoiceLayout::voice_only_v1 &&
                     !legacy.voice_enabled && !voice_only(legacy.voice_layout), "升級沿用純語音版本和開關，切回影像時預設不疊加語音");
    }
    for (const auto& tx : kNoraModes) {
        for (const auto& rx : kNoraModes) {
            auto prefs = corrupt(std::string("voiceOnly=1\nvoiceOnlyLayout=") + tx.key + "\nreceiveMode=" + rx.key + "\nvoiceLayout=narrow\n");
            prefs.save();
            const auto saved = Settings::load(path);
            c.expect(saved.voice_only_enabled && saved.voice_only_layout == tx.layout && saved.voice_layout == VoiceLayout::narrow &&
                         saved.receive_mode == rx.rx && voice::receive_layout(saved.receive_mode) == rx.layout,
                     std::string("分別記住純語音發射 ") + tx.key + "、接收 " + rx.key + " 與影像版面");
        }
    }
    const auto invalid = corrupt("voiceOnly=xxx\nvoiceOnlyLayout=narrow\nreceiveMode=xxx\n");
    c.expect(invalid.receive_mode == ReceiveMode::automatic, "接收模式設定無效時使用自動辨識");
    c.expect(!invalid.voice_only_enabled && invalid.voice_only_layout == VoiceLayout::voice_only_v2, "純語音選項無效時回到預設值");
    const Settings wild = corrupt("outputLevelDb=nan\nrigModel=1e300\nserialBaud=-1e300\ntxModeID=1e99\nhqGroups=inf\nscheduleIntervalMinutes=nan\n"
                                  "windowWidth=1e300\nwindowHeight=-1e300\nhfSplitGroups=nan\n");
    c.expect(wild.output_level_db == -6 && std::isfinite(wild.output_gain()), "設定檔裡的輸出音量是 nan：要照預設（−6 dB），得到 " + std::to_string(wild.output_level_db));
    c.expect(wild.rig_model == 0 && wild.serial_baud == 0 && wild.tx_mode_id == modes::default_id() && wild.hq_groups == 11 &&
                 wild.schedule_interval_minutes == schedule::kDefaultInterval && wild.hf_split_groups == 2,
             "設定檔裡放不進整數的數字（1e300、inf、nan）要照預設");
    c.expect(wild.window_width == 0 && wild.window_height == 0, "設定檔裡的視窗大小放不進整數：照預設的大小開");
    const Settings loud = corrupt("outputLevelDb=inf\n");
    c.expect(loud.output_level_db == -6, "設定檔裡的輸出音量是 inf：要照預設，得到 " + std::to_string(loud.output_level_db));
    for (const char* size : {"windowWidth=1\nwindowHeight=1\n", "windowWidth=2147483647\nwindowHeight=2147483647\n", "windowWidth=-5\nwindowHeight=900\n", "windowWidth=1400\n"}) {
        const Settings odd = corrupt(size);
        c.expect(odd.window_width == 0 && odd.window_height == 0, std::string("不像話的視窗大小要照預設的大小開：") + size);
    }
    const Settings legacyNetwork = corrupt("callsign=BX4ACP\npttMode=rigctld\nrigHost=receiver.local\nrigPort=4533\n");
    c.expect(legacyNetwork.setup_network && !legacyNetwork.setup_icom_network && legacyNetwork.setup_icom_model == 0 && legacyNetwork.setup_icom_host.empty() &&
             legacyNetwork.rig_host == "receiver.local" && legacyNetwork.rig_port == "4533",
             "舊版使用 rigctld 的電台應預選網路連線並保留控制地址");
    c.expect(!corrupt("pttMode=rigctld\nsetupNetwork=0\n").setup_network, "明確儲存 USB 接線時沿用使用者的選擇");
    const Settings sane = corrupt("windowWidth=672\nwindowHeight=480\n");
    c.expect(sane.window_width == 672 && sane.window_height == 480, "小螢幕上存下來的視窗大小（672×480）要留著");
    // 整個檔案是亂的：空的、全是 0、沒有換行的一長串、亂數——都當成沒有設定
    std::string noise(200000, '\0');
    demo::Random random(20261204);
    for (char& byte : noise) byte = static_cast<char>(random.next() >> 24);
    for (const std::string& text : {std::string(), std::string(100000, '\0'), "callsign" + std::string(100000, '='), noise}) {
        const Settings junk = corrupt(text);
        c.expect(std::isfinite(junk.output_level_db) && junk.output_level_db <= 0 && junk.output_level_db >= -40 && modes::find(junk.tx_mode_id) != nullptr &&
                     junk.window_width == 0 && junk.ptt_mode == PTTMode::none,
                 "整個設定檔是亂的時候要當成沒有設定（" + std::to_string(text.size()) + " 個位元組）");
    }
}

void test_schedule(Check& c) {
    const double t = snapshot::time_today(14, 32, 7);
    c.expect(schedule::next_fire(t, 15) == snapshot::time_today(14, 45, 0), "14:32:07 之後每 15 分鐘的下一次是 14:45");
    c.expect(schedule::next_fire(snapshot::time_today(14, 45, 0), 15) == snapshot::time_today(15, 0, 0), "剛好在整點上：下一次是再下一個");
    c.expect(schedule::next_fire(t, 60) == snapshot::time_today(15, 0, 0) && schedule::next_fire(t, 5) == snapshot::time_today(14, 35, 0), "每 60、每 5 分鐘");
    c.expect(schedule::clock_text(snapshot::time_today(9, 5, 0)) == "09:05" && schedule::time_text(t) == "14:32:07", "時刻的文字");
    c.expect(contains(schedule::minutes_text(15), "00") && contains(schedule::minutes_text(15), "45") && contains(schedule::minutes_text(5), "55"), "每小時的哪幾分：" + schedule::minutes_text(15));
    // 開關與下一次的時刻（不發射）
    Settings settings = Settings::load("");
    App app(settings, false);
    app.clock = [t] { return t; };
    c.expect(!app.schedule_armed && app.schedule_summary() == L("定時發射"), "一開始是關的");
    app.set_schedule_armed(true);
    c.expect(app.schedule_armed && app.schedule_next_fire && *app.schedule_next_fire == snapshot::time_today(14, 45, 0), "打開後下一次是 14:45");
    c.expect(app.schedule_problem().has_value(), "沒有呼號、沒有影片時要說得出原因");
    app.settings.schedule_interval_minutes = 5;
    app.schedule_interval_changed();
    c.expect(app.schedule_next_fire && *app.schedule_next_fire == snapshot::time_today(14, 35, 0), "改成每 5 分鐘：下一次是 14:35");
    app.set_schedule_armed(false);
    c.expect(!app.schedule_next_fire, "關掉後沒有下一次");
}

void test_models(Check& c) {
    const auto joined = [](const std::vector<int>& ids) {
        std::string text;
        for (const int id : ids) text += std::to_string(id) + " ";
        return text.empty() ? std::string("（沒有）") : text;
    };
    const auto ids_of = [](const std::vector<ModeInfo>& list) {
        std::vector<int> ids;
        for (const ModeInfo& mode : list) ids.push_back(mode.id);
        return ids;
    };
    // 有幾個模式以核心的模式表為準，這裡不寫死：表裡的每一個都要有模型。之後表裡多了模式而這裡沒有它的權重檔，這一項就會指出來
    const std::vector<int> missing = modes::without_model();
    c.expect(missing.empty() && static_cast<int>(modes::all().size()) == nbtv_mode_count(),
             "核心的模式表有 " + std::to_string(nbtv_mode_count()) + " 個模式，這裡有模型的是 " + joined(ids_of(modes::all())) + "；沒有模型的：" + joined(missing) +
                 "（權重檔要在 models/ 裡，哪個模式用哪一份寫在 tools/model_file.hpp）");
    for (const int id : {11, 12, 13, 14, 8, 9, 10, 15, 3, 4, 5, 6, 7}) c.expect(modes::find(id) != nullptr, "少了模式 " + std::to_string(id));
    c.expect(modes::default_id() == 11, "預設是模式 11");
    // 選單的順序與分組：只看現在這十三個模式之間的先後與各自在哪一組。之後模式表多了別的模式，夾在裡面不影響這幾條
    const auto known = [&ids_of](const std::vector<ModeInfo>& list) {
        std::vector<int> ids;
        for (const int id : ids_of(list)) {
            for (const int wanted : {11, 12, 13, 14, 8, 9, 10, 15, 3, 4, 5, 6, 7}) {
                if (id == wanted) ids.push_back(id);
            }
        }
        return ids;
    };
    const std::vector<int> order = known(modes::menu_order());
    c.expect(order == std::vector<int>({14, 12, 11, 13, 8, 9, 10, 3, 15, 4, 5, 6, 7}), "選單的順序應該是 14 12 11 13 8 9 10 3 15 4 5 6 7，得到 " + joined(order));
    // 選單的四組：每個模式剛好在其中一組，接起來就是選單的順序；分組只看畫面的大小與有沒有導頻
    const modes::MenuGroups groups = modes::menu_groups();
    std::vector<int> grouped = ids_of(groups.standard);
    for (const int id : ids_of(groups.quick)) grouped.push_back(id);
    for (const int id : ids_of(groups.large)) grouped.push_back(id);
    for (const int id : ids_of(groups.pilot_free)) grouped.push_back(id);
    c.expect(grouped == ids_of(modes::menu_order()), "四組接起來是 " + joined(grouped) + "，選單的順序是 " + joined(ids_of(modes::menu_order())));
    for (const ModeInfo& mode : groups.standard) c.expect(!mode.fm() && !mode.pilot_free(), "模式 " + std::to_string(mode.id) + " 不該在短波模式裡");
    for (const ModeInfo& mode : groups.quick) c.expect(!mode.large_picture() && mode.pilot_free(), "模式 " + std::to_string(mode.id) + " 不該在「FM 快速」那一組");
    for (const ModeInfo& mode : groups.large) c.expect(mode.large_picture() && !mode.pilot_free(), "模式 " + std::to_string(mode.id) + " 不該在「FM 大畫面」那一組");
    for (const ModeInfo& mode : groups.pilot_free) c.expect(mode.large_picture() && mode.pilot_free(), "模式 " + std::to_string(mode.id) + " 不該在「沒有導頻」那一組");
    c.expect(known(groups.standard) == std::vector<int>({14, 12, 11, 13, 8, 9, 10}) && known(groups.quick) == std::vector<int>({3}) && known(groups.large) == std::vector<int>({15}) &&
                 known(groups.pilot_free) == std::vector<int>({4, 5, 6, 7}),
             "四組應該是 14 12 11 13 8 9 10｜3｜15｜4 5 6 7，得到 " + joined(ids_of(groups.standard)) + "｜" + joined(ids_of(groups.quick)) + "｜" + joined(ids_of(groups.large)) + "｜" +
                 joined(ids_of(groups.pilot_free)));
    std::vector<std::string> used;
    for (const ModeInfo& mode : modes::all()) {
        c.expect(mode.frame_seconds > 0.3 && mode.frame_seconds < 10 && !mode.model_name.empty() && !mode.label().empty() && !mode.summary().empty() && !mode.content_text().empty() &&
                     !mode.menu_detail().empty() && mode.picture.width > 0 && mode.picture.width <= NBTV_IMAGE_MAX_WIDTH && mode.picture.height > 0 && mode.picture.height <= NBTV_IMAGE_MAX_HEIGHT,
                 "模式 " + std::to_string(mode.id) + " 的資料不完整");
        // 這個模式用的模型：實數個數、寬度、畫面大小三樣都和模式的相同
        const LoadedModel* model = Models::shared().find(mode.id);
        c.expect(model != nullptr && model->name == mode.model_name && nbtv_model_image_width(model->handle) == mode.picture.width && nbtv_model_image_height(model->handle) == mode.picture.height,
                 "模式 " + std::to_string(mode.id) + " 配到的模型不對");
        if (std::find(used.begin(), used.end(), mode.model_name) == used.end()) used.push_back(mode.model_name);
        // 「合併最近幾幀」用的權重：命令列工具的那一份對照（tools/model_file.hpp）說這個模式有配的，就要載入而且配得上這個模型；
        // 沒有配的不能有。現在是模式 11–14 各配一份，192×144 的大畫面沒有
        const bool expects_merge = !nbtv::tools::default_merge_path(mode.id).empty() ||
                                   (model != nullptr && nbtv_model_has_progressive_merge(model->handle) != 0);
        if (mode.id >= 11 && mode.id <= 14) c.expect(expects_merge, "模式 " + std::to_string(mode.id) + " 應該配有合併用的權重");
        if (mode.id == 15 || (mode.id >= 5 && mode.id <= 7) || mode.progressive()) c.expect(!expects_merge, "模式 " + std::to_string(mode.id) + " 不應該配有合併用的權重");
        if (model != nullptr) {
            c.expect(Models::shared().merge_covers(nbtv_model_id(model->handle)) == expects_merge,
                     "模式 " + std::to_string(mode.id) + (expects_merge ? " 的模型沒有配到合併用的權重" : " 的模型不應該配到合併用的權重"));
        }
    }
    const std::array<std::uint32_t, 3> single_ids{NBTV_MODE8_SINGLE_MODEL_ID, NBTV_MODE9_SINGLE_MODEL_ID, NBTV_MODE10_SINGLE_MODEL_ID};
    for (int id : {8, 9, 10}) {
        const LoadedModel* single = Models::shared().find(id, 1);
        c.expect(single && nbtv_model_id(single->handle) == single_ids[id - 8] && single->name == "261202-" + std::to_string(id - 7),
                 "模式 " + std::to_string(id) + " 需要分頻單組微調權重");
        if (single) used.push_back(single->name);
    }
    c.expect(used.size() == Models::shared().models().size() && used.size() >= 7,
             "載入了 " + std::to_string(Models::shared().models().size()) + " 份模型，用到的有 " + std::to_string(used.size()) + " 種（現在的八個模式用七份）");
    c.expect(Models::shared().merges().size() >= 4, "合併用的權重載入了 " + std::to_string(Models::shared().merges().size()) + " 份（模式 11–14 各一份）");
    std::string names;
    for (const LoadedModel& model : Models::shared().models()) names += (names.empty() ? "" : "、") + model.name;
    c.info("模型 " + names);
    c.expect(normalize_callsign(" bx4acp/p ") == "BX4ACP/P" && normalize_callsign("abcdefghijkl").size() == 9, "呼號的整理");
}

void test_loopback(Check& c) {
    // 畫面的編碼、解碼用的是哪一種寫法、幾條執行緒（下面的毫秒數跟著它變；環境變數 NBTV_KERNEL、NBTV_THREADS 可以改）
    const std::string kernel = nbtv_inference_kernel();
    c.expect((kernel == "avx2" || kernel == "neon4x4" || kernel == "generic") && nbtv_inference_threads() >= 1, "推論的設定讀不到");
    c.info(std::string("推論：") + kernel + "，最多 " + std::to_string(nbtv_inference_threads()) + " 條執行緒");
    for (const ModeInfo& mode : modes::menu_order()) {
        c.expect(voice::supports(&mode, VoiceLayout::hf_split_v2) == !mode.fm(), "短波分頻 V2 適用短波模式 8–14");
        c.expect(voice::supports(&mode, VoiceLayout::hf_split_nora_v2) == !mode.fm() &&
                 voice::supports(&mode, VoiceLayout::standard_nora_v2) == mode.fm() &&
                 voice::supports(&mode, VoiceLayout::narrow_nora_v2) == mode.fm(), "NORA V2 的分頻版面與電台模式相符");
        // 畫面的大小跟著模式：測試圖是 96×72，畫面比較大的模式每個像素重複放大
        const Picture coffee = picture_or_gray("coffee", mode.picture);
        CoreTransmitter tx;
        c.expect(tx.set_mode(mode.id) && tx.picture_size() == mode.picture, "模式 " + std::to_string(mode.id) + " 設定不了");
        const int groups = mode.id == 8 ? 2 : mode.progressive() ? 4 : 1;
        std::unique_ptr<App> history;
        if (mode.progressive()) {
            history = std::make_unique<App>(Settings{}, false);
            const PictureSize expected_pic = mode.id == 8 ? PictureSize{192, 144} : PictureSize{288, 216};
            const char* expected_model = mode.id == 8 ? "261201-1" : (mode.id == 9 ? "261201-2" : "261201-3");
            c.expect(mode.picture == expected_pic && mode.model_name == expected_model &&
                         voice::supports(&mode, VoiceLayout::hf_split_v2) && !voice::supports(&mode, VoiceLayout::standard),
                     "短波 HQ 的模型、解析度或語音版面不對");
            if (mode.id == 9) c.expect(mode.picture_seconds(11) == 10.0 && tx.frame_samples() == 10 * kSampleRate, "模式 9 固定十秒");
            c.expect(tx.set_hq_groups(mode.id == 10 ? groups : 4) && !tx.set_hq_groups(3) && !tx.set_hq_groups(12), "HQ 的組數應在 4–11 之間");
        }
        tx.set_callsign("BX4ACP");
        const double encode_began = uptime_seconds();
        const std::optional<EncodedFrame> first = tx.encode(coffee), second = tx.encode(coffee);
        const double encode_seconds = (uptime_seconds() - encode_began) / 2;
        if (!first || !second) {
            c.expect(false, "模式 " + std::to_string(mode.id) + " 編碼失敗");
            continue;
        }
        c.expect(std::fabs(static_cast<double>(first->samples.size()) / kSampleRate - mode.picture_seconds(groups)) < 0.05, "模式 " + std::to_string(mode.id) + " 一幀的長度不對");
        std::vector<float> audio = demo::silence(0.4);
        audio.insert(audio.end(), first->samples.begin(), first->samples.end());
        audio.insert(audio.end(), second->samples.begin(), second->samples.end());
        const std::vector<float> tail = tx.finish();
        audio.insert(audio.end(), tail.begin(), tail.end());
        const double receive_began = uptime_seconds();
        const std::vector<DecodedFrame> frames = decode(audio);
        const double receive_seconds = (uptime_seconds() - receive_began) / 2;
        if (mode.id == 8 && frames.size() == 4) {
            DecodedFrame recovered = frames[1];
            recovered.header_ok = false;
            recovered.callsign.clear();
            recovered.sequence = -1;
            App delayed(Settings{}, false), skipped(Settings{}, false);
            delayed.add(frames[0], 0);
            const auto* preview = delayed.displayed_frame();
            const auto original_id = preview ? preview->id : 0;
            delayed.add(recovered, 120);
            skipped.add(recovered, 120);
            for (const App* app : {&delayed, &skipped}) {
                const auto* shown = app->displayed_frame();
                c.expect(app->history.size() == 1 && shown && shown->callsign == "BX4ACP" && shown->sequence == 0 &&
                             shown->hq_received == 2 && shown->picture == recovered.picture, "回補的尾組應歸入已驗證的原圖，包括首組未顯示時");
            }
            c.expect(original_id && delayed.displayed_frame() && delayed.displayed_frame()->id == original_id, "HQ 回補應保留原本的歷史項目");
            c.expect(frames[0].hq_id.reception_id != 0 && frames[0].hq_id.reception_id == recovered.hq_id.reception_id &&
                         frames[2].hq_id.reception_id != recovered.hq_id.reception_id, "不同 HQ 畫面應有不同接收識別碼");
        }
        c.expect(static_cast<int>(frames.size()) == 2 * groups, "模式 " + std::to_string(mode.id) + "：送兩張畫面的空中幀數不對，收到 " + std::to_string(frames.size()));
        c.expect(first->preview != nullptr && first->preview->size == mode.picture, "模式 " + std::to_string(mode.id) + "：發射端的預覽不是 " + mode.picture.text());
        for (std::size_t i = 0; i < frames.size(); ++i) {
            const DecodedFrame& frame = frames[i];
            const int index = static_cast<int>(i);
            const int seq = mode.progressive() ? (index / groups) * 16 + index % groups : index;
            if (history) {
                c.expect(frame.hq_groups == groups && frame.hq_received == index % groups + 1, "HQ 漸進組數不對");
                history->add(frame, i * mode.frame_seconds);
                const auto* shown = history->displayed_frame();
                c.expect(history->history.size() == i / groups + 1 && shown && shown->sequence == index / groups && shown->picture == frame.picture &&
                             shown->hq_received == index % groups + 1, "HQ 追加組應該更新同一張圖與歷史記錄");
            }
            c.expect(frame.decoded && frame.picture != nullptr && frame.header_ok && frame.callsign == "BX4ACP" && frame.mode_id == mode.id && frame.sequence == seq,
                     "模式 " + std::to_string(mode.id) + " 第 " + std::to_string(i + 1) + " 幀的內容不對");
            if (frame.picture) {
                c.expect(frame.picture->size == mode.picture, "模式 " + std::to_string(mode.id) + "：收到的畫面是 " + frame.picture->size.text() + "，應該是 " + mode.picture.text());
                const double same = demo::psnr(*frame.picture, *first->preview), like = demo::psnr(*frame.picture, coffee);
                if (!mode.progressive() || frame.hq_received == groups) c.expect(same > 30, "模式 " + std::to_string(mode.id) + "：沒有雜訊時收到的應該和發射端的預覽幾乎一樣，PSNR " + number(same, 1));
                // 每一幀要算多久也印出來（這台電腦上）：發射端是編碼加上算預覽，接收端是解調加上解碼。
                // 算一幀的時間比一幀的長度還長的話，連續發射時會接不上、接收會愈落愈後
                if (i == static_cast<std::size_t>(groups - 1)) {
                    c.info("模式 " + std::to_string(mode.id) + "（" + mode.picture.text() + "，每張 " + number(mode.picture_seconds(groups)) + " 秒）：和預覽 " + number(same, 1) + " dB，和原圖 " + number(like, 1) +
                           " dB；發射端算一幀 " + number(encode_seconds * 1000, 0) + " 毫秒，接收端 " + number(receive_seconds * 1000, 0) + " 毫秒");
                }
            }
        }
    }
}

std::vector<float> speech_like(double seconds);

void test_channel(Check& c) {
    const Picture rocket = picture_or_gray("rocket");
    const auto with_silence = [](const std::vector<float>& signal, double lead = 0.5, double trail = 0.6) {
        std::vector<float> out = demo::silence(lead);
        out.insert(out.end(), signal.begin(), signal.end());
        const std::vector<float> pad = demo::silence(trail);
        out.insert(out.end(), pad.begin(), pad.end());
        return out;
    };
    const auto encode_frames = [](int mode_id, const Picture& picture, int count, int groups = 0, std::optional<VoiceLayout> duplex = std::nullopt) {
        CoreTransmitter tx;
        tx.set_mode(mode_id);
        if (groups > 0) tx.set_hq_groups(groups);
        tx.set_callsign("N0CALL");
        if (duplex) tx.set_duplex(*duplex);
        std::vector<float> signal;
        for (int i = 0; i < count; ++i) {
            const std::optional<EncodedFrame> f = tx.encode(picture);
            if (!f) return std::vector<float>{};
            signal.insert(signal.end(), f->samples.begin(), f->samples.end());
        }
        const std::vector<float> tail = tx.finish();
        signal.insert(signal.end(), tail.begin(), tail.end());
        return signal;
    };

    // 1. 基本白雜訊與頻偏，以及純雜訊不誤觸發
    const std::vector<float> single = encode_frames(11, rocket, 1);
    if (single.empty()) return c.expect(false, "編碼失敗");
    const std::vector<float> received = demo::radio_channel(with_silence(single, 0.6, 0.6), demo::power(single), 14.0, 12.0, -32, -18.0);
    const std::vector<DecodedFrame> frames = decode(received);
    c.expect(frames.size() == 1 && frames[0].decoded && frames[0].callsign == "N0CALL", "有雜訊、有頻偏時應該解得出一幀，解出 " + std::to_string(frames.size()));
    if (frames.size() == 1) {
        c.expect(std::fabs(frames[0].snr_db - 14) < 3 && std::fabs(frames[0].offset_hz - 12) < 3, "量到的訊雜比 " + number(frames[0].snr_db, 1) + " dB、頻偏 " + number(frames[0].offset_hz, 1) + " Hz");
        c.info("AWGN：訊雜比 " + number(frames[0].snr_db, 1) + " dB，頻偏 " + number(frames[0].offset_hz, 1) + " Hz");
    }
    const std::vector<float> noise = demo::radio_channel(demo::silence(6), 0, std::nullopt, 0, -32, std::nullopt, 7);
    c.expect(decode(noise).empty(), "只有雜訊時不應該解出任何一幀");

    // 2. MPP 雙路徑天波衰落（2 ms／1 Hz）＋線性頻率漂移＋功放 Hilbert 削波＋脈衝雜訊＋窄通帶 SSB（300–2600 Hz）
    demo::HfChannelSpec mpp = demo::HfChannelSpec::mpp(12.0);
    mpp.offset_hz = -14.0;
    mpp.drift_hz_s = 0.25;
    mpp.clip_db = 4.5;
    mpp.impulse_rate = 1.5;
    mpp.impulse_db = 18.0;
    mpp.impulse_ms = 12.0;
    mpp.passband_low_hz = 300.0;
    mpp.passband_high_hz = 2600.0;
    mpp.seed = 202601;
    const std::vector<float> m11_four = encode_frames(11, rocket, 4);
    const std::vector<DecodedFrame> mpp_frames = decode(demo::hf_channel(with_silence(m11_four), demo::power(m11_four), mpp));
    int mpp_good = 0;
    for (const DecodedFrame& f : mpp_frames) mpp_good += (f.decoded && f.header_ok && f.callsign == "N0CALL" && f.picture != nullptr) ? 1 : 0;
    c.expect(mpp_good >= 3, "MPP 複合短波失真下模式 11 應至少解出 3/4 幀完整標頭與畫面，實際 " + std::to_string(mpp_good) + "/4");
    if (!mpp_frames.empty() && mpp_frames.back().picture) {
        const double q = demo::psnr(*mpp_frames.back().picture, rocket);
        c.expect(q > 19.5, "MPP 複合短波失真下模式 11 的畫面品質過低：" + number(q, 1) + " dB");
        c.info("MPP 複合失真（2 ms／1 Hz、漂移 +0.25 Hz/s、削波 4.5 dB、脈衝雜訊、300–2600 Hz）：模式 11 解出 " + std::to_string(mpp_good) + "/4 張、PSNR " + number(q, 1) + " dB");
    }

    if (const ModeInfo* m8 = modes::find(8)) {
        const Picture rocket_192 = picture_or_gray("rocket", m8->picture);
        const std::vector<float> m8_pic = encode_frames(8, rocket_192, 1, 2);
        demo::HfChannelSpec mpp8 = mpp;
        mpp8.seed = 202608;
        const std::vector<DecodedFrame> m8_frames = decode(demo::hf_channel(with_silence(m8_pic), demo::power(m8_pic), mpp8));
        c.expect(m8_frames.size() == 2 && m8_frames.back().decoded && m8_frames.back().hq_received == 2 && m8_frames.back().picture != nullptr,
                 "MPP 複合短波失真下模式 8 應收齊 2/2 組，實際收到 " + std::to_string(m8_frames.size()) + " 幀");
        if (!m8_frames.empty() && m8_frames.back().picture) {
            const double q8 = demo::psnr(*m8_frames.back().picture, rocket_192);
            c.expect(q8 > 19.0, "MPP 複合短波失真下模式 8 的畫面品質過低：" + number(q8, 1) + " dB");
            c.info("MPP 複合失真：模式 8（192×144 漸進 2/2 組）PSNR " + number(q8, 1) + " dB");
        }
    }

    // 3. MPD 劇烈擾動電離層（4 ms 多路徑延遲、2 Hz 都卜勒擴散，接近符號保護區間上限）
    demo::HfChannelSpec mpd = demo::HfChannelSpec::mpd(14.0);
    mpd.offset_hz = 19.0;
    mpd.drift_hz_s = -0.2;
    mpd.seed = 202602;
    const std::vector<DecodedFrame> mpd_frames = decode(demo::hf_channel(with_silence(m11_four), demo::power(m11_four), mpd));
    int mpd_good = 0;
    for (const DecodedFrame& f : mpd_frames) mpd_good += (f.decoded && f.header_ok && f.picture != nullptr) ? 1 : 0;
    c.expect(mpd_good >= 3, "MPD（4 ms／2 Hz）劇烈電離層擾動下模式 11 應至少解出 3/4 幀，實際 " + std::to_string(mpd_good) + "/4");
    if (!mpd_frames.empty() && mpd_frames.back().picture) {
        const double q_mpd = demo::psnr(*mpd_frames.back().picture, rocket);
        c.expect(q_mpd > 18.5, "MPD（4 ms／2 Hz）下模式 11 畫面品質過低：" + number(q_mpd, 1) + " dB");
        c.info("MPD（4 ms／2 Hz、漂移 −0.20 Hz/s）：模式 11 解出 " + std::to_string(mpd_good) + "/4 張、PSNR " + number(q_mpd, 1) + " dB");
    }

    // 4. 多路徑衰落下的靜態多幀合併：連續 6 張在 MPP 8 dB 下，合併後第 4–6 張應優於單幀獨立解碼
    demo::HfChannelSpec mpp_weak = demo::HfChannelSpec::mpp(8.0);
    mpp_weak.offset_hz = 8.0;
    mpp_weak.seed = 202603;
    const std::vector<float> m11_six = encode_frames(11, rocket, 6);
    const std::vector<float> faded_six = demo::hf_channel(with_silence(m11_six), demo::power(m11_six), mpp_weak);
    const auto decode_merging = [&faded_six](bool merging) {
        CoreReceiver rx;
        rx.set_merging(merging);
        std::vector<DecodedFrame> out;
        for (std::size_t at = 0; at < faded_six.size(); at += 960) {
            rx.push(faded_six.data() + at, static_cast<int>(std::min<std::size_t>(960, faded_six.size() - at)));
            while (std::optional<DecodedFrame> f = rx.poll_frame()) {
                if (f->decoded && f->picture) out.push_back(std::move(*f));
            }
        }
        return out;
    };
    const std::vector<DecodedFrame> plain_six = decode_merging(false), merged_six = decode_merging(true);
    c.expect(plain_six.size() == 6 && merged_six.size() == 6,
             "MPP 8 dB 下連續 6 幀應全部解出，單幀 " + std::to_string(plain_six.size()) + "、合併 " + std::to_string(merged_six.size()));
    if (plain_six.size() == 6 && merged_six.size() == 6) {
        c.expect(plain_six[0].picture->rgb == merged_six[0].picture->rgb, "多路徑下第一幀無前幀可合，結果應完全相同");
        double plain_tail = 0, merged_tail = 0;
        for (std::size_t i = 3; i < 6; ++i) {
            plain_tail += demo::psnr(*plain_six[i].picture, rocket) / 3.0;
            merged_tail += demo::psnr(*merged_six[i].picture, rocket) / 3.0;
        }
        c.expect(merged_tail > plain_tail + 0.25,
                 "MPP 衰落下合併最近幾幀應提升畫質：單幀 " + number(plain_tail, 2) + " dB、合併 " + number(merged_tail, 2) + " dB");
        c.info("MPP 8 dB 多幀合併：第 4–6 張平均 PSNR 由 " + number(plain_tail, 2) + " dB 提升至 " + number(merged_tail, 2) + " dB");
    }

}

void test_scale(Check& c) {
    // 2×：每 2×2 個像素平均成一個
    SourceFrame doubled;
    doubled.width = kImageWidth * 2;
    doubled.height = kImageHeight * 2;
    doubled.rgb.resize(static_cast<std::size_t>(doubled.width) * doubled.height * 3);
    const Picture cat = picture_or_gray("cat");
    for (int y = 0; y < doubled.height; ++y) {
        for (int x = 0; x < doubled.width; ++x) {
            for (int k = 0; k < 3; ++k) doubled.rgb[(static_cast<std::size_t>(y) * doubled.width + x) * 3 + k] = cat.rgb[(static_cast<std::size_t>(y / 2) * kImageWidth + x / 2) * 3 + k];
        }
    }
    c.expect(demo::psnr(scale_frame(doubled, ScaleMode::fill), cat) > 45 && demo::psnr(scale_frame(doubled, ScaleMode::fit), cat) > 45, "放大兩倍的圖縮回來應該和原圖一樣");
    // 16:9 的白色畫面：填滿時整張都是白的，完整時上下補黑
    SourceFrame wide;
    wide.width = 320;
    wide.height = 180;
    wide.rgb.assign(static_cast<std::size_t>(wide.width) * wide.height * 3, 255);
    const Picture filled = scale_frame(wide, ScaleMode::fill), fitted = scale_frame(wide, ScaleMode::fit);
    const auto pixel = [](const Picture& picture, int x, int y) { return picture.rgb[(static_cast<std::size_t>(y) * kImageWidth + x) * 3]; };
    c.expect(pixel(filled, 48, 0) == 255 && pixel(filled, 48, 71) == 255 && pixel(filled, 0, 36) == 255, "填滿：16:9 的畫面要蓋滿整張");
    c.expect(pixel(fitted, 48, 0) == 0 && pixel(fitted, 48, 71) == 0 && pixel(fitted, 48, 36) == 255 && pixel(fitted, 0, 36) == 255, "完整：16:9 的畫面上下補黑、左右到邊");
    // 直的畫面：完整時左右補黑
    SourceFrame tall;
    tall.width = 180;
    tall.height = 320;
    tall.rgb.assign(static_cast<std::size_t>(tall.width) * tall.height * 3, 255);
    const Picture tall_fit = scale_frame(tall, ScaleMode::fit);
    c.expect(pixel(tall_fit, 0, 36) == 0 && pixel(tall_fit, 95, 36) == 0 && pixel(tall_fit, 48, 0) == 255 && pixel(tall_fit, 48, 71) == 255, "完整：直的畫面左右補黑、上下到邊");
}

void test_png(Check& c, const std::string& work) {
    const Picture coffee = picture_or_gray("coffee");
    const std::string path = work + "/咖啡 coffee.png";
    c.expect(write_png(path, coffee.rgb.data(), kImageWidth, kImageHeight, 3), "PNG 寫不出來");
    const SourceFramePtr loaded = load_image_file(path);
    c.expect(loaded != nullptr && loaded->width == kImageWidth && loaded->height == kImageHeight, "PNG 讀不回來");
    if (loaded && loaded->rgb.size() == coffee.rgb.size()) c.expect(std::equal(coffee.rgb.begin(), coffee.rgb.end(), loaded->rgb.begin()), "PNG 讀回來的像素和寫進去的不一樣");
    const std::vector<std::uint8_t> bytes = encode_png(coffee.rgb.data(), kImageWidth, kImageHeight, 3);
    c.expect(bytes.size() > 8 && bytes[0] == 0x89 && bytes[1] == 'P' && bytes[2] == 'N' && bytes[3] == 'G', "PNG 的檔頭");
    c.expect(load_image_file(work + "/沒有這個檔.png") == nullptr, "不存在的檔案要回傳空的");
}

void test_fonts(Check& c) {
    for (const std::string& language : i18n::languages()) {
        const FontSet fonts = find_fonts(language);
        const auto first = [](const std::vector<FontFile>& list) { return list.empty() ? std::string("（沒有）") : list.front().path; };
        c.info(language + "：一般 " + first(fonts.regular) + (fonts.regular.size() > 1 ? "＋" + fonts.regular[1].path : "") + "，等寬 " + first(fonts.mono) + "，中日文 " + (fonts.has_cjk ? "有" : "沒有"));
        if (fonts.regular.empty()) c.skip("找不到任何字型檔（介面會用 Dear ImGui 內附的英文字型）", "fonts");
        else if (!fonts.has_cjk) c.skip("找不到中文、日文的字型（介面會改用英文顯示）", "cjk");
        for (const FontFile& file : fonts.regular) c.expect(file_size(file.path, nullptr), "字型檔不存在：" + file.path);
    }
}

void test_canvas(Check& c) {
    CanvasLayer::set_fonts(find_fonts(i18n::language()).bold);
    if (!CanvasLayer::has_fonts()) return c.skip("找不到字型，畫布印不了字", "fonts");
    const Picture gray(kStandardPicture, 120);
    const std::shared_ptr<const CanvasLayer> top = CanvasLayer::make(CanvasStyle{"CQ BX4ACP", CanvasPosition::top});
    c.expect(top != nullptr, "畫布的圖層做不出來");
    if (!top) return;
    c.expect(top->lines().size() == 1 && top->lines()[0] == "CQ BX4ACP", "短的字排成一行");
    c.expect(top->first_row() == 0 && top->last_row() > 8 && top->last_row() < 36 && top->font_size() >= CanvasLayer::kWrapBelowFontSize, "字帶在上緣，高度合理");
    const Picture stamped = top->apply(gray);
    bool outside_untouched = true, inside_changed = false;
    for (int y = 0; y < kImageHeight; ++y) {
        for (int x = 0; x < kImageWidth * 3; ++x) {
            const bool changed = stamped.rgb[static_cast<std::size_t>(y) * kImageWidth * 3 + x] != 120;
            if (y >= top->first_row() && y < top->last_row()) inside_changed = inside_changed || changed;
            else if (changed) outside_untouched = false;
        }
    }
    c.expect(inside_changed && outside_untouched, "字帶裡面要有字，字帶外面一個位元組都不能動");
    const std::shared_ptr<const CanvasLayer> bottom = CanvasLayer::make(CanvasStyle{"CQ BX4ACP", CanvasPosition::bottom});
    c.expect(bottom && bottom->last_row() == kImageHeight && bottom->first_row() > 36, "印在下緣");
    const std::shared_ptr<const CanvasLayer> wrapped = CanvasLayer::make(CanvasStyle{"CQ CQ DE BX4ACP K", CanvasPosition::top});
    c.expect(wrapped && wrapped->lines().size() == 2 && wrapped->font_size() <= CanvasLayer::kWrapBelowFontSize && wrapped->last_row() > top->last_row(), "一行放不下的字拆成兩行");
    for (const std::string& sample : {std::string("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"), std::string("這是短波測試這是短波測試這是短波測試這是短波測試這是短波測試")}) {
        for (PictureSize picture : {kStandardPicture, PictureSize{192, 144}, PictureSize{288, 216}}) {
            const auto layer = CanvasLayer::make({sample, CanvasPosition::bottom}, picture);
            std::string visible;
            if (layer) for (const auto& line : layer->lines()) visible += line;
            c.expect(layer && layer->lines().size() > 1 && visible == sample && layer->last_row() == picture.height,
                     "沒有空白的文字也要完整換行：" + picture.text());
        }
    }
    c.expect(CanvasLayer::make(CanvasStyle{"   ", CanvasPosition::top}) == nullptr, "沒有字就沒有圖層");
    c.info("「CQ BX4ACP」字級 " + number(top->font_size(), 1) + "，字帶第 " + std::to_string(top->first_row()) + "–" + std::to_string(top->last_row() - 1) + " 列");
}

void test_waterfall(Check& c) {
    WaterfallStore store;
    c.expect(store.pixels().size() == static_cast<std::size_t>(WaterfallStore::kWidth) * WaterfallStore::kHeight, "瀑布圖的大小");
    const std::uint64_t before = store.version();
    const std::vector<float> noise = demo::radio_channel(demo::silence(2), 0, std::nullopt, 0, -32, std::nullopt, 3);
    const auto rows = demo::monitor_rows(noise);
    c.expect(rows.size() > 30, "兩秒的聲音應該有幾十列頻譜，得到 " + std::to_string(rows.size()));
    for (const auto& row : rows) store.append(row, WaterfallStore::Reference::noise);
    c.expect(store.version() >= before + rows.size() / WaterfallStore::kRowsPerLine - 1, "每湊滿兩列畫一列");
    // 通帶裡（1500 Hz）要比通帶外（100 Hz）亮
    const auto brightness = [&store](double hz) {
        const std::uint32_t pixel = store.pixels()[static_cast<std::size_t>(hz / kSpectrumMaxHz * (WaterfallStore::kWidth - 1))];
        const std::uint8_t* bytes = reinterpret_cast<const std::uint8_t*>(&pixel);
        return static_cast<int>(bytes[0]) + bytes[1] + bytes[2];
    };
    c.expect(brightness(1500) > brightness(100), "通帶裡的雜訊要比通帶外亮");
}

void test_audio_output(Check& c) {
    AudioOutput output(2.0);
    output.simulated = true;
    std::mutex mutex;
    std::vector<float> got;
    output.simulated_sink = [&](const std::vector<float>& block) {
        std::lock_guard<std::mutex> lock(mutex);
        got.insert(got.end(), block.begin(), block.end());
    };
    output.gain = 0.5f;
    std::string error;
    c.expect(output.start(0, &error) && output.running(), "模擬的輸出開不起來");
    std::vector<float> ramp(14400);
    for (std::size_t i = 0; i < ramp.size(); ++i) ramp[i] = static_cast<float>(i + 1) / 14400.0f;
    c.expect(output.enqueue(ramp), "排不進佇列");
    c.expect(!output.enqueue(std::vector<float>(3 * kSampleRate, 0.0f)), "超過佇列長度的要拒絕");
    // 接著排一段、馬上拿掉：不應該播出來
    const std::int64_t mark = static_cast<std::int64_t>(ramp.size());
    c.expect(output.enqueue(std::vector<float>(9600, 0.9f)) && output.discard_queued(mark) && output.queued_samples() <= mark, "排進去還沒播的要拿得掉");
    c.expect(demo::wait_until(nullptr, 3, [&] { return output.played_samples() >= mark && output.silent_frames() > 2000; }), "取樣沒有照時間被取走");
    c.expect(!output.discard_queued(100), "已經播過的位置不能再拿掉");
    output.stop();
    c.expect(!output.running(), "停不下來");
    std::lock_guard<std::mutex> lock(mutex);
    bool exact = got.size() >= ramp.size();
    for (std::size_t i = 0; exact && i < ramp.size(); ++i) exact = std::fabs(got[i] - 0.5f * ramp[i]) < 1e-6f;
    bool silent_after = true;
    for (std::size_t i = ramp.size(); i < got.size(); ++i) silent_after = silent_after && got[i] == 0.0f;
    c.expect(exact, "取走的取樣要和排進去的一樣（乘上音量）");
    c.expect(silent_after, "佇列空了之後給的是靜音，拿掉的那一段不能出現");
    c.expect(output.underruns() == 0 || output.underruns() == 1, "佇列取空的次數");

    // 裝置卡住：過了 0.2 秒就不再來取
    AudioOutput stalled(2.0);
    stalled.simulated = true;
    stalled.simulated_stall_after = 0.2;
    stalled.start(0, &error);
    std::this_thread::sleep_for(std::chrono::milliseconds(450));
    const std::int64_t first = stalled.rendered_frames();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    c.expect(first > 0 && first < 14000 && stalled.rendered_frames() == first, "卡住之後取的格數不再增加（" + std::to_string(first) + "）");
    stalled.stop();

    // 平常的語音積滿兩秒時，收尾仍要完整保留，包括最後一批交給裝置後的 20 毫秒。
    const std::vector<float> ending(100, -0.5f);
    AudioOutput full(2.0);
    const std::vector<float> backlog(2 * kSampleRate, 0.25f);
    full.enqueue_voice(backlog.data(), backlog.size());
    full.finish_voice(ending);
    c.expect(full.voice_queued_samples() == static_cast<std::int64_t>(backlog.size() + ending.size() + kSampleRate / 50),
             "即時語音積滿時，尾端的結束標記與保護靜音仍要全部送出");

    // 圖片已經播完，語音佇列也剛好耗盡。從同一個輸出回呼補進很短的結尾，
    // 它應在第一個對齊 V1 數據幀的時刻繼續播，毋須再等麥克風湊滿起播量。
    AudioOutput ending_output(2.0);
    ending_output.simulated = true;
    ending_output.voice_gap_step = 5760;
    const std::vector<float> first_voice(2 * ending_output.voice_gap_step, 0.5f);
    ending_output.voice_start_level = first_voice.size();
    std::vector<float> captured;
    bool started_voice = false, queued_end = false;
    std::size_t expected_start = 0;
    std::atomic<bool> drained{false};
    ending_output.simulated_sink = [&](const std::vector<float>& block) {
        captured.insert(captured.end(), block.begin(), block.end());
        if (!started_voice) {
            started_voice = true;
            expected_start = captured.size() + first_voice.size();
            ending_output.enqueue_voice(first_voice.data(), first_voice.size());
        } else if (!queued_end && captured.size() > expected_start) {
            const std::size_t gap = captured.size() - expected_start;
            const std::size_t step = ending_output.voice_gap_step;
            expected_start += ((gap + step - 1) / step) * step;
            queued_end = true;
            ending_output.finish_voice(ending);
        } else if (queued_end && ending_output.voice_queued_samples() == 0) {
            drained.store(true);
        }
    };
    c.expect(ending_output.start(0, &error) && demo::wait_until(nullptr, 3, [&] { return drained.load(); }), "收尾的語音沒有播完");
    ending_output.stop();
    const auto first_tail = std::find(captured.begin(), captured.end(), ending.front());
    c.expect(first_tail != captured.end() && static_cast<std::size_t>(first_tail - captured.begin()) == expected_start &&
                 std::count(captured.begin(), captured.end(), ending.front()) == static_cast<std::ptrdiff_t>(ending.size()),
             "停止補音後，短尾端應在下一個合法幀邊界完整播出");
}

void test_net(Check& c) {
    {
        net::LineServer server([](const std::string& line) { return line == "T 1" ? std::string("RPRT 0\n") : std::string("RPRT -1\n"); });
        c.expect(server.port() > 0, "測試用的伺服器開不起來");
        const net::Reply ok = net::request("127.0.0.1", std::to_string(server.port()), "T 1\n", 2);
        c.expect(ok.ok() && ok.text == "RPRT 0\n", "送一行、收一行");
        const net::Reply other = net::request("localhost", std::to_string(server.port()), "X\n", 2);
        c.expect(other.ok() && other.text == "RPRT -1\n", "用主機名稱 localhost 連線");
        const std::vector<std::string> lines = server.received();
        c.expect(lines.size() == 2 && lines[0] == "T 1" && lines[1] == "X", "伺服器收到的指令");
        c.expect(net::can_connect_local(server.port()), "連得上");
    }
    const int free_port = net::free_local_port();
    c.expect(free_port > 0 && !net::can_connect_local(free_port), "沒有人聽的連接埠連不上");
    const net::Reply refused = net::request("127.0.0.1", std::to_string(free_port), "T 1\n", 1);
    c.expect(refused.failure == net::Reply::Failure::connect, "連不上要回報「連不上」");
    net::LineServer mute([](const std::string&) { return std::string(); });
    const net::Reply dropped = net::request("127.0.0.1", std::to_string(mute.port()), "T 1\n", 2);
    c.expect(dropped.failure == net::Reply::Failure::no_reply && !dropped.timed_out, "對方不回覆就掛斷：沒有回覆，但不是逾時");
}

void test_rigctld(Check& c) {
    // 模擬會在控制連線關閉時自動放開 PTT 的橋接程式。
    {
        std::atomic_bool keyed{false}, lost{false};
        std::atomic<int> closed{0};
        net::LineServer server([&](const std::string& cmd) {
            keyed = cmd == "T 1";
            return "RPRT 0\r\n";
        }, [&] {
            if (keyed.exchange(false)) lost = true;
            ++closed;
        });
        RigctldPTT ptt("127.0.0.1", std::to_string(server.port()));
        c.expect(!ptt.key(true) && ptt.guarded(), "SmartSDR 連線按下 PTT");
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        c.expect(keyed && !lost && !closed, "T 1 成功後必須維持原連線");
        c.expect(!ptt.key(false) && !ptt.guarded(), "原連線放開並收掉看門程序");
        c.expect(demo::wait_until(nullptr, 1, [&] { return closed > 0; }) && closed == 1 && !lost && !keyed &&
                 server.received() == std::vector<std::string>{"T 1", "T 0"}, "同一條連線先送 T 0 才可關閉");
    }
    // T 1 已送出卻沒有回覆，仍要保留看門程序。僅允許 T 0 在新連線補救。
    {
        net::LineServer server([](const auto& cmd) { return cmd == "T 1" ? "" : "RPRT 0\n"; });
        RigctldPTT ptt("127.0.0.1", std::to_string(server.port()));
        c.expect(ptt.key(true).has_value() && ptt.guarded(), "T 1 後斷線要保留看門程序");
        c.expect(!ptt.key(false) && !ptt.guarded() && server.received() == std::vector<std::string>{"T 1", "T 0"},
                 "T 1 沒有回覆時不可重新按下");
    }
    // 一條連線只接受一個指令的舊服務，仍須重新連線放開。
    {
        net::LineServer server([](const std::string&) { return std::string("RPRT 0\n"); });
        RigctldPTT ptt("127.0.0.1", std::to_string(server.port()));
        c.expect(!ptt.key(true) && !ptt.key(false), "rigctld 回覆 RPRT 0 就是成功");
        const std::vector<std::string> lines = server.received();
        c.expect(lines.size() == 2 && lines[0] == "T 1" && lines[1] == "T 0", "按下送「T 1」，放開送「T 0」");
    }
    {
        net::LineServer server([](const std::string&) { return std::string("RPRT -9\n"); });
        RigctldPTT ptt("127.0.0.1", std::to_string(server.port()));
        const PTTResult error = ptt.key(true);
        c.expect(error.has_value() && contains(error->message, "RPRT -9"), "rigctld 回報錯誤時要失敗，並帶著它的回覆");
    }
    RigctldPTT nobody("127.0.0.1", std::to_string(net::free_local_port()), 1);
    const PTTResult error = nobody.key(true);
    c.expect(error.has_value() && !error->timed_out && !error->may_be_keyed, "連不上 rigctld：失敗，指令沒有送到所以不可能按著");
    c.expect(!nobody.guarded(), "指令沒有送到的時候，看門的程序不必留著");

    // 看門的程序（這個 app 當掉或被強制結束時替我們放開 PTT）：按下之前啟動，成功放開之後收掉
    const auto always_ok = [](const std::string&) { return std::string("RPRT 0\n"); };
    {
        net::LineServer server(always_ok);
        RigctldPTT ptt("127.0.0.1", std::to_string(server.port()));
        c.expect(!ptt.guarded(), "還沒按下的時候沒有看門的程序");
        c.expect(!ptt.key(true) && ptt.guarded(), "按下之後要有看門的程序看著");
        c.expect(!ptt.key(false) && !ptt.guarded(), "成功放開之後看門的程序要收掉");
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        c.expect(server.received() == std::vector<std::string>({"T 1", "T 0"}), "正常收尾的時候，看門的程序不可以自己再送指令");
    }
    // app 突然不在了（用放掉管線來代替）：看門的程序要替我們對 rigctld 送「T 0」
    {
        net::LineServer server(always_ok);
        RigctldPTT ptt("127.0.0.1", std::to_string(server.port()));
        c.expect(!ptt.key(true), "再按一次");
        ptt.debug_abandon();
        c.expect(demo::wait_until(nullptr, 8, [&] { return server.received().size() >= 2; }) && server.received()[1] == "T 0", "app 不在之後，看門的程序要對 rigctld 送「T 0」");
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        c.expect(server.received().size() == 2, "rigctld 回了 RPRT 0，看門的程序不必再送");
    }
    // 放開沒有成功：看門的程序留著，這個驅動不用了的時候由它再送（頭一次又失敗的話它會再試）
    {
        net::LineServer server([failures = 2](const std::string& command) mutable {
            if (command == "T 0" && failures > 0) {
                --failures;
                return std::string("RPRT -5\n");
            }
            return std::string("RPRT 0\n");
        });
        {
            RigctldPTT ptt("127.0.0.1", std::to_string(server.port()));
            c.expect(!ptt.key(true), "按下");
            c.expect(ptt.key(false).has_value() && ptt.guarded(), "放開失敗的時候，看門的程序要留著");
        }
        c.expect(demo::wait_until(nullptr, 10, [&] { return server.received().size() >= 4; }), "驅動不用了之後，看門的程序要接著送「T 0」，送到 rigctld 回報成功為止（最多三次）");
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        const std::vector<std::string> lines = server.received();
        c.expect(lines == std::vector<std::string>({"T 1", "T 0", "T 0", "T 0"}), "應該是按下、app 放開（失敗）、看門的放開（失敗）、看門的放開（成功）；實際 " + std::to_string(lines.size()) + " 行");
    }
    // 看門的程序啟動不了：不按 PTT（指令不可以送出去）
    {
        net::LineServer server(always_ok);
        RigctldPTT ptt("127.0.0.1", std::to_string(server.port()));
        debug_ptt_watchdog_unavailable = true;
        const PTTResult refused = ptt.key(true);
        debug_ptt_watchdog_unavailable = false;
        c.expect(refused.has_value() && !refused->may_be_keyed && server.received().empty(), "看門的程序啟動不了的時候不可以按 PTT");
    }
    // 設定裡的四種 PTT 各做得出驅動
    Settings settings = Settings::load("");
    for (const PTTMode mode : {PTTMode::none, PTTMode::serial, PTTMode::cat, PTTMode::rigctld}) {
        settings.ptt_mode = mode;
        c.expect(settings.make_ptt_driver() != nullptr && !settings.ptt_summary().empty(), std::string("PTT 驅動：") + to_string(mode));
        c.expect(ptt_mode_from(to_string(mode)) == mode, "PTT 模式的名稱要轉得回來");
    }
    settings.ptt_mode = PTTMode::serial;
    settings.serial_port.clear();
    const PTTResult no_port = settings.make_ptt_driver()->key(true);
    c.expect(no_port.has_value(), "沒有選序列埠時按 PTT 要失敗（不能默默當成成功）");
}

void test_hamlib_parse(Check& c) {
    std::string listing = " Rig #  Mfg                    Model                   Version         Status      Macro\n";
    const auto row = [&listing](int id, const char* mfg, const char* model, const char* macro) {
        char line[200];
        std::snprintf(line, sizeof line, "%6d  %-23s%-24s%-16s%-12s%s\n", id, mfg, model, "20240101.0", "Stable", macro);
        listing += line;
    };
    row(1, "Hamlib", "Dummy", "RIG_MODEL_DUMMY");
    row(2, "Hamlib", "NET rigctl", "RIG_MODEL_NETRIGCTL");
    row(6, "Hamlib", "Dummy No VFO", "RIG_MODEL_DUMMY_NOVFO");
    row(3073, "Icom", "IC-7300", "RIG_MODEL_IC7300");
    row(3085, "Icom", "IC-705", "RIG_MODEL_IC705");
    row(1035, "Yaesu", "FT-991", "RIG_MODEL_FT991");
    const std::vector<hamlib::Model> models = hamlib::parse_models(listing);
    c.expect(models.size() == 6, "清單應該有 6 個型號，得到 " + std::to_string(models.size()));
    for (const hamlib::Model& model : models) {
        if (model.id == 2) c.expect(model.manufacturer == "Hamlib" && model.name == "NET rigctl", "名稱裡有空白的型號：「" + model.name + "」");
        if (model.id == 6) c.expect(model.name == "Dummy No VFO", "名稱裡有兩個空白的型號：「" + model.name + "」");
        if (model.id == 3073) c.expect(model.title() == "Icom IC-7300", "廠牌加型號：「" + model.title() + "」");
    }
    c.expect(hamlib::parse_models("rigctl: command not found\n").empty(), "不是清單的文字解不出型號");
    const std::optional<hamlib::SerialCaps> plain = hamlib::parse_serial_caps("Model name:\tIC-7300\nSerial speed: 4800..115200 baud, 8N1, ctrl=NONE\n");
    c.expect(plain && plain->min_baud == 4800 && plain->max_baud == 115200 && !plain->hardware_handshake, "序列埠規格");
    const std::optional<hamlib::SerialCaps> hard = hamlib::parse_serial_caps("Serial speed: 4800..38400 baud, 8N2, ctrl=Hardware\n");
    c.expect(hard && hard->hardware_handshake, "要用 RTS／CTS 流量控制的型號");
    c.expect(!hamlib::parse_serial_caps("Model name:\tDummy\n"), "不走序列埠的型號沒有規格");
    const std::vector<std::string> args = HamlibPTT::arguments(3073, "/dev/ttyUSB0", 19200, 4533, plain);
    const std::vector<std::string> wanted = {"-m", "3073", "-T", "127.0.0.1", "-t", "4533", "-r", "/dev/ttyUSB0", "-s", "19200", "-C", "rts_state=OFF,dtr_state=OFF"};
    c.expect(args == wanted, "rigctld 的參數");
    const std::vector<std::string> hard_args = HamlibPTT::arguments(1035, "COM5", 0, 4533, hard);
    c.expect(hard_args.back() == "dtr_state=OFF" && std::find(hard_args.begin(), hard_args.end(), "-s") == hard_args.end(), "硬體流量控制的型號只管 DTR；沒有指定速率就不帶 -s");
    c.expect(HamlibPTT::arguments(1, "", 0, 4533, std::nullopt).size() == 6, "不走序列埠的型號不帶序列埠的參數");
    const std::optional<std::string> reason = HamlibPTT::open_failure_reason("rig_open: error = IO error\nserial_open: Unable to open /dev/ttyUSB9 - No such file or directory\nrig_open returning(-6) IO error\n");
    c.expect(reason && contains(*reason, "Unable to open /dev/ttyUSB9"), "開不了電台的原因");
    c.expect(!HamlibPTT::open_failure_reason("Opened rig model 1, 'Dummy'\n"), "沒有出錯的訊息不算");
    c.expect(hamlib::baud_rates().size() >= 6, "可以選的速率");
}

void test_process(Check& c, const Options& options) {
    if (options.executable.empty()) return c.expect(false, "查不出這個執行檔自己的路徑");
    const std::optional<std::string> version = run_and_capture({options.executable, "--version"}, 20);
    c.expect(version && contains(*version, "nbtv-gui"), "另外啟動一個自己、讀它印的字：「" + version.value_or("（沒有）") + "」");
    c.expect(find_program("no-such-program-nbtv-selftest").empty(), "不存在的程式找不到");
    // 管線：握著它的標準輸入，放掉時它就該動作（看門的程序就是靠這個）。假的 rigctld 會收到「T 0」，另外那個行程會被結束
    net::LineServer server([](const std::string&) { return std::string("RPRT 0\n"); });
    Process::Options victim_options;
    victim_options.args = {options.executable, "--sleep", "60"};
    std::string error;
    std::unique_ptr<Process> victim = Process::spawn(victim_options, &error);
    if (!victim) return c.expect(false, "啟動不了另一個自己：" + error);
    Process::Options dog_options;
    dog_options.args = {options.executable, "--ptt-watchdog", "127.0.0.1", std::to_string(server.port()), std::to_string(victim->pid())};
    dog_options.pipe_stdin = true;
    std::unique_ptr<Process> dog = Process::spawn(dog_options, &error);
    if (!dog) return c.expect(false, "啟動不了看門的程序：" + error);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    c.expect(!dog->exited() && !victim->exited() && server.received().empty(), "管線還握著的時候看門的程序什麼都不做");
    dog->close_stdin();
    int code = -1;
    c.expect(dog->wait(8, &code) && code == 0, "管線放掉後看門的程序要做完事結束");
    const std::vector<std::string> lines = server.received();
    c.expect(!lines.empty() && lines[0] == "T 0", "看門的程序要對 rigctld 送「T 0」");
    c.expect(victim->wait(5), "看門的程序要把那個行程結束掉");
    // 真的把「按著 PTT 的 app」強制結束：另外啟動一個自己，讓它用「自己另外開的 rigctld」那一種驅動按下 PTT 之後停著
    // （--hold-ptt），再把它強制結束（POSIX 是 SIGKILL，Windows 是 TerminateProcess）。它帶著的看門程序要替它送「T 0」。
    // 那一個自己按下之後還啟動了一個會多活十幾秒的行程（像發射中的 ffmpeg）：「T 0」要在那個行程還活著的時候就送出來，
    // 也就是後來啟動的行程沒有連帶握著看門程序的管線。
    {
        net::LineServer rig([](const std::string&) { return std::string("RPRT 0\n"); });
        Process::Options holder_options;
        holder_options.args = {options.executable, "--hold-ptt", "rigctld", "127.0.0.1", std::to_string(rig.port())};
        holder_options.pipe_stdout = true;
        std::unique_ptr<Process> holder = Process::spawn(holder_options, &error);
        if (!holder) {
            c.expect(false, "啟動不了按著 PTT 的那一個自己：" + error);
        } else {
            c.expect(demo::wait_until(nullptr, 15, [&] { return !rig.received().empty(); }) && rig.received()[0] == "T 1", "另一個自己要對 rigctld 按下 PTT");
            char line[6] = {};
            c.expect(read_exact(holder->out(), line, sizeof line), "另一個自己按下之後要再啟動一個行程，然後印一行");
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            c.expect(!holder->exited() && rig.received().size() == 1, "按著的時候看門的程序什麼都不做");
            holder->kill(true);
            c.expect(holder->wait(5), "把按著 PTT 的那一個強制結束");
            c.expect(demo::wait_until(nullptr, 8, [&] { return rig.received().size() >= 2; }) && rig.received()[1] == "T 0",
                     "按著 PTT 的 app 被強制結束之後，看門的程序要對 rigctld 送「T 0」");
            std::this_thread::sleep_for(std::chrono::milliseconds(700));
            c.expect(rig.received().size() == 2, "rigctld 回了 RPRT 0，看門的程序不必再送");
        }
    }
    // 等不到的行程：時間到了回傳 false，然後強制結束
    Process::Options sleeper_options;
    sleeper_options.args = {options.executable, "--sleep", "60"};
    std::unique_ptr<Process> sleeper = Process::spawn(sleeper_options, &error);
    if (sleeper) {
        c.expect(!sleeper->wait(0.3) && !sleeper->exited(), "還在跑的行程等不到");
        sleeper->kill(true);
        c.expect(sleeper->wait(5), "強制結束");
    }
}

void test_hamlib_ptt(Check& c, const Options& options) {
    if (!hamlib::installed()) return c.skip("這台電腦沒有裝 Hamlib（rigctld、rigctl）", "hamlib");
    const std::vector<hamlib::Model> models = hamlib::models();
    c.expect(models.size() > 100, "「rigctl -l」應該列出幾百個型號，得到 " + std::to_string(models.size()));
    c.expect(!hamlib::models_by_manufacturer().empty(), "依廠牌分組");
    // 型號 1 是 Hamlib 內建的假電台，不碰任何硬體；rigctld 只聽本機的一個臨時連接埠
    {
        HamlibPTT ptt(1, "", 0);
        const PTTResult pressed = ptt.key(true);
        c.expect(!pressed, "用假電台按下 PTT：" + (pressed ? pressed->message : std::string()));
        const std::optional<int> port = ptt.tcp_port();
        c.expect(port.has_value(), "按下之後 rigctld 應該在執行");
        if (port) {
            std::string reply;
            RigctldPTT query("127.0.0.1", std::to_string(*port));
            c.expect(!query.send("t\n", reply) && reply.rfind("1", 0) == 0, "問 rigctld：PTT 應該是按著的，它回「" + reply + "」");
            c.expect(!ptt.key(false), "放開 PTT");
            c.expect(!ptt.tcp_port().has_value() && demo::wait_until(nullptr, 3, [&] { return !net::can_connect_local(*port); }), "放開之後 rigctld 要結束");
        }
    }
    // app 突然不在了：看門的程序要替我們放開 PTT、結束 rigctld
    {
        HamlibPTT ptt(1, "", 0);
        c.expect(!ptt.key(true), "再按一次");
        const std::optional<int> port = ptt.tcp_port();
        if (port) {
            ptt.debug_abandon();
            c.expect(demo::wait_until(nullptr, 8, [&] { return !net::can_connect_local(*port); }), "app 不在之後，看門的程序要把 rigctld 結束掉");
        }
    }
    // 真的把按著 PTT 的 app 強制結束（另外啟動一個自己，--hold-ptt cat 1；見 test_process 裡 rigctld 的那一種）：
    // 強制結束之前問得到「按著」，之後它開的 rigctld 要被看門的程序結束掉
    {
        Process::Options holder_options;
        holder_options.args = {options.executable, "--hold-ptt", "cat", "1"};
        holder_options.pipe_stdout = true;
        std::string error;
        std::unique_ptr<Process> holder = Process::spawn(holder_options, &error);
        char line[6] = {};
        if (!holder || !read_exact(holder->out(), line, sizeof line)) {
            c.expect(false, "另一個自己用假電台按不下 PTT：" + error);
        } else {
            const int port = std::atoi(std::string(line, 5).c_str());
            std::string reply;
            RigctldPTT query("127.0.0.1", std::to_string(port));
            c.expect(port > 0 && !query.send("t\n", reply) && reply.rfind("1", 0) == 0, "另一個自己按著 PTT：問它開的 rigctld，回「" + reply + "」");
            holder->kill(true);
            c.expect(holder->wait(5), "把按著 PTT 的那一個強制結束");
            c.expect(demo::wait_until(nullptr, 10, [&] { return !net::can_connect_local(port); }), "按著 PTT 的 app 被強制結束之後，看門的程序要把它開的 rigctld 結束掉");
        }
    }
    // 看門的程序啟動不了：不按 PTT，rigctld 也不留著
    {
        HamlibPTT ptt(1, "", 0);
        debug_ptt_watchdog_unavailable = true;
        const PTTResult refused = ptt.key(true);
        debug_ptt_watchdog_unavailable = false;
        c.expect(refused.has_value() && !refused->may_be_keyed && !ptt.tcp_port().has_value(), "看門的程序啟動不了的時候不可以按 PTT，rigctld 要收掉");
    }
    c.info("Hamlib 的型號 " + std::to_string(models.size()) + " 個");
}

void test_cat_pulse(Check& c) {
    for (const std::string scenario : {"success", "press-error", "release-error", "retry", "shutdown"}) {
        net::LineServer server([scenario, first_release = true](const std::string& cmd) mutable {
            if (scenario == "retry" && cmd == "T 0" && first_release) {
                first_release = false;
                return "RPRT -5\n";
            }
            return (scenario == "press-error" && cmd == "T 1") || (scenario == "release-error" && cmd == "T 0") ? "RPRT -5\n" : "RPRT 0\n";
        });
        c.expect(server.port() > 0, "假電台開在本機");
        if (server.port() <= 0) return;
        Settings settings = Settings::load("");
        settings.callsign = "N0CALL";
        settings.rig_host = "127.0.0.1";
        settings.rig_port = std::to_string(server.port());
        settings.ptt_mode = PTTMode::none;
        App app(std::move(settings), true);
        app.test_ptt();
        c.expect(!app.ptt_testing, "VOX 不啟動 CAT 測試");
        app.settings.ptt_mode = PTTMode::rigctld;
        app.set_schedule_armed(true);
        app.test_ptt();
        c.expect(!app.ptt_testing, "定時發射已開時不啟動測試");
        app.set_schedule_armed(false);
        const double began = uptime_seconds();
        if (scenario == "success") {
            constexpr int width = 1280, height = 1100;
            OffscreenUI screen(app, width, height, 1.0f);
            if (!screen.ok()) return c.expect(false, screen.error());
            screen.ui().show_settings = true;
            screen.frames();
            // HamDV 通報說明的換行數取決於字型。按鈕在對話框外也會登記座標，先捲到視窗中央區域。
            screen.move_mouse(width / 2, height / 2);
            for (int step = 0; step < 12; ++step) {
                const auto button = screen.ui().rect_of("##testcatptt");
                if (!button || button->y + button->h <= height * 0.75f) break;
                screen.scroll(-2);
            }
            c.expect(screen.click("##testcatptt") && app.ptt_testing, "按設定內的 CAT 測試按鈕");
        } else {
            app.test_ptt();
        }
        app.test_ptt();
        app.start_transmit();
        c.expect(app.ptt_testing && app.tx_phase == App::TxPhase::idle, "測試中不允許重按或發射");
        if (scenario == "shutdown") {
            c.expect(demo::wait_until(&app, 2, [&] { return !server.received().empty(); }), "結束之前已按下");
            app.shutdown();
            c.expect(server.received() == std::vector<std::string>{"T 1", "T 0"}, "結束時等放開");
        }
        c.expect(demo::wait_until(&app, 3, [&] { return !app.ptt_testing; }), "短測應該結束");
        std::vector<std::string> commands{"T 1", "T 0"};
        if (scenario == "release-error" || scenario == "retry") commands.emplace_back("T 0");
        // 放開兩次都失敗：看門的程序留著，驅動不用了之後由它接著送，最多再三次（見 RigctldPTT）
        if (scenario == "release-error") {
            commands.insert(commands.end(), 3, "T 0");
            c.expect(demo::wait_until(&app, 10, [&] { return server.received().size() >= commands.size(); }), "放開失敗之後，看門的程序要接著再送「T 0」");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(scenario == "release-error" ? 700 : 300));
        c.expect(server.received() == commands, scenario + "：按下及放開的順序");
        if (scenario == "success" || scenario == "retry") {
            c.expect(app.ptt_test_status == L("CAT PTT 測試成功，已放開") && uptime_seconds() - began >= 0.49, "半秒後放開並回報成功");
        } else if (scenario == "shutdown") {
            c.expect(app.ptt_test_status == L("測試已取消"), "結束時回報取消");
        } else {
            c.expect(app.ptt_test_status && app.ptt_test_status->find("RPRT -5") != std::string::npos, "顯示電台錯誤");
            c.expect(app.ptt_warning.has_value() == (scenario == "release-error"), "放開失敗才警告");
        }
    }
    if (hamlib::installed()) {
        Settings settings = Settings::load("");
        settings.ptt_mode = PTTMode::cat;
        settings.rig_model = 1;   // Hamlib Dummy，無序列埠
        settings.serial_port.clear();
        App app(std::move(settings), true);
        app.test_ptt();
        c.expect(demo::wait_until(&app, 10, [&] { return !app.ptt_testing; })
                 && app.ptt_test_status == L("CAT PTT 測試成功，已放開"), "CAT 序列埠模式以 Hamlib 內建假電台完成測試");
    }
}

void test_serial(Check& c) {
    const std::vector<std::string> ports = serial_ports();   // 只列出來，不開啟任何一個
    c.info("序列埠 " + std::to_string(ports.size()) + " 個");
    SerialPort port;
    std::string error;
    c.expect(!port.open("/definitely/not/a/serial/port", &error) && !port.is_open() && !error.empty(), "不存在的序列埠開不起來，而且有原因");
}

void test_hq_transmit(Check& c) {
    const ModeInfo* mode = modes::find(10);
    if (!mode) return c.expect(false, "欠缺 HQ 模型");
    constexpr int groups = 9;
    Rig rig(mode->id);
    rig.app->settings.hq_groups = groups;
    rig.set_still(picture_or_gray("rocket", mode->picture));
    rig.app->start_transmit();
    if (!rig.wait(10, [&] { return rig.app->tx_phase == App::TxPhase::transmitting && rig.app->tx_preview && rig.app->tx_elapsed > 0.2; }))
        return c.expect(false, "HQ 第一張沒有進入模擬輸出：" + rig.app->notice.value_or(""));
    const PicturePtr preview = rig.app->tx_preview;
    rig.app->stop_transmit();
    c.expect(rig.wait_idle(mode->picture_seconds(groups) + 8), "送出完整一張之後應回到待機");
    const auto frames = decode(rig.sink->take());
    c.expect(frames.size() == groups && rig.app->tx_frames_sent == 1 && rig.ptt->keys() == std::vector<bool>({true, false}), "模擬輸出應完整送出一張九組圖");
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto& frame = frames[i];
        c.expect(frame.decoded && frame.header_ok && frame.mode_id == mode->id && frame.callsign == "BX4ACP" &&
                     frame.hq_groups == groups && frame.hq_received == static_cast<int>(i + 1), "HQ 模擬輸出的組數或標頭不對");
    }
    if (!frames.empty() && frames.back().picture)
        c.expect(demo::psnr(*preview, *frames.back().picture) > 30, "整張送完時的顯示應接近發射預覽");
    c.info("模擬音訊收到 " + std::to_string(frames.size()) + "/9 組，時長 " + number(mode->picture_seconds(groups)) + " 秒");
}

void test_transmit(Check& c) {
    const Picture coffee = picture_or_gray("coffee");
    Rig rig(12);
    c.expect(!rig.app->can_transmit(), "還沒有來源畫面時不能發射");
    rig.set_still(coffee);
    c.expect(rig.app->can_transmit(), "有來源畫面就可以發射");
    rig.app->start_transmit();
    c.expect(rig.app->tx_phase == App::TxPhase::starting, "按下發射後先是「準備發射」");
    c.expect(rig.wait(40, [&] { return rig.app->tx_frames_sent >= 2; }), "30 秒內應該送出兩張");
    c.expect(rig.app->is_on_air() && rig.app->tx_preview != nullptr && rig.app->tx_elapsed > 1.5, "發射中：有預覽、有已發射的時間");
    rig.app->stop_transmit();
    c.expect(rig.app->tx_phase == App::TxPhase::stopping, "按停止後先送完目前這張");
    c.expect(rig.wait_idle(20), "送完之後要回到待機");
    const int sent = rig.app->tx_frames_sent;
    const std::vector<bool> keys = rig.ptt->keys();
    c.expect(keys == std::vector<bool>({true, false}), "PTT 要剛好按下一次、放開一次（實際 " + std::to_string(keys.size()) + " 次動作）");
    c.expect(!rig.app->notice.has_value() && !rig.app->ptt_warning.has_value(), "正常結束不應該有訊息：" + rig.app->notice.value_or(""));
    const std::vector<float> audio = rig.sink->take();
    std::size_t first_sound = audio.size();
    for (std::size_t i = 0; i < audio.size(); ++i) {
        if (audio[i] != 0.0f) {
            first_sound = i;
            break;
        }
    }
    c.expect(first_sound >= 14000 && first_sound < 16000, "開頭要有 0.3 秒的靜音（第一個有聲音的取樣在 " + std::to_string(first_sound) + "）");
    {
        std::lock_guard<std::mutex> lock(rig.ptt->mutex);
        c.expect(!rig.ptt->events.empty() && rig.ptt->events[0].second <= rig.sink->first_call, "要先按下 PTT 才開始送聲音");
    }
    const std::vector<DecodedFrame> frames = decode(audio);
    // 按停止時正在送的那一張會送完；它是第二張還是第三張看機器多快
    c.expect(static_cast<int>(frames.size()) == sent && sent >= 2, "送出 " + std::to_string(sent) + " 張，從送出的聲音解出 " + std::to_string(frames.size()) + " 張");
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const DecodedFrame& frame = frames[i];
        c.expect(frame.decoded && frame.header_ok && frame.callsign == "BX4ACP" && frame.mode_id == 12 && frame.sequence == static_cast<int>(i), "第 " + std::to_string(i + 1) + " 張的標頭不對");
        if (frame.picture) c.expect(demo::psnr(*frame.picture, coffee) > 15, "第 " + std::to_string(i + 1) + " 張的畫面不像送出去的那一張（PSNR " + number(demo::psnr(*frame.picture, coffee), 1) + "）");
    }
    c.info("送出 " + std::to_string(sent) + " 張，共 " + number(static_cast<double>(audio.size()) / kSampleRate, 1) + " 秒的聲音");
    // 沒有呼號不能發射
    Rig nameless(12);
    nameless.app->settings.callsign.clear();
    nameless.set_still(coffee);
    nameless.app->start_transmit();
    c.expect(nameless.app->tx_phase == App::TxPhase::idle && nameless.app->notice.has_value() && nameless.ptt->keys().empty(), "沒有呼號時不能發射，PTT 不能動");
}

void test_transmit_canvas(Check& c) {
    CanvasLayer::set_fonts(find_fonts(i18n::language()).bold);
    if (!CanvasLayer::has_fonts()) return c.skip("找不到字型，畫布印不了字", "fonts");
    const Picture cat = picture_or_gray("cat");
    Rig rig(11);
    rig.app->settings.canvas_text = "CQ TEST";
    rig.app->set_canvas_enabled(true);
    rig.set_still(cat);
    c.expect(rig.wait(5, [&] { return rig.app->source_preview != nullptr; }), "預覽沒有出來");
    const Picture stamped = rig.app->apply_canvas(cat);
    c.expect(demo::psnr(stamped, cat) < 40, "畫布打開時送出的畫面上要有字");
    if (rig.app->source_preview) c.expect(demo::psnr(*rig.app->source_preview, stamped) > 45, "預覽就是印好字、會送出去的樣子");
    rig.app->start_transmit();
    c.expect(rig.wait(40, [&] { return rig.app->tx_frames_sent >= 1; }), "應該送出一張");
    rig.app->stop_transmit();
    c.expect(rig.wait_idle(20), "要回到待機");
    const std::vector<DecodedFrame> frames = decode(rig.sink->take());
    c.expect(!frames.empty() && frames[0].picture != nullptr, "解不出送出去的畫面");
    if (!frames.empty() && frames[0].picture) {
        const double with_text = demo::psnr(*frames[0].picture, stamped), without = demo::psnr(*frames[0].picture, cat);
        c.expect(with_text > without, "收到的畫面應該比較像印了字的那一張（" + number(with_text, 1) + " 對 " + number(without, 1) + " dB）");
    }
    rig.app->set_canvas_enabled(false);
    c.expect(demo::psnr(rig.app->apply_canvas(cat), cat) > 90, "畫布關掉後畫面原樣送出");
}

void test_transmit_abort(Check& c) {
    Rig rig(11);
    rig.set_still(picture_or_gray("rocket"));
    rig.app->start_transmit();
    c.expect(rig.wait(40, [&] { return rig.app->tx_phase == App::TxPhase::transmitting && rig.app->tx_elapsed > 0.2; }), "應該開始送了");
    rig.app->toggle_transmit();
    c.expect(rig.app->tx_phase == App::TxPhase::stopping, "按一次：送完這張就停");
    rig.app->toggle_transmit();
    c.expect(rig.app->tx_phase == App::TxPhase::stopping, "馬上再按一次不算（防止連按兩下）");
    demo::spin(rig.app.get(), App::kAbortGuardSeconds + 0.1);
    c.expect(rig.app->tx_phase == App::TxPhase::stopping, "模式 11 一張 2.72 秒，這時候應該還沒送完");
    rig.app->toggle_transmit();
    c.expect(rig.app->tx_phase == App::TxPhase::idle, "過了半秒再按一次：立刻停止");
    c.expect(rig.wait_idle(5) && rig.ptt->keys() == std::vector<bool>({true, false}), "立刻停止也要放開 PTT");
    const std::vector<DecodedFrame> cut_short = decode(rig.sink->take());
    c.expect(cut_short.empty(), "沒送完的那一張對方解不出來（解出 " + std::to_string(cut_short.size()) + " 張）");
    // 還沒開始送就取消
    Rig early(13);
    early.set_still(picture_or_gray("rocket"));
    early.app->start_transmit();
    early.app->stop_transmit();
    c.expect(early.app->tx_phase == App::TxPhase::idle && early.wait_idle(10), "還在準備時按停止：直接取消");
    demo::spin(early.app.get(), 1.0);
    const std::vector<bool> keys = early.ptt->keys();
    c.expect(keys.empty() || keys == std::vector<bool>({true, false}), "取消之後 PTT 不能留在按著");
    c.expect(early.sink->take().empty(), "取消之後不應該送出任何聲音");
}

void test_transmit_failures(Check& c) {
    // PTT 按不下去，而且說不準電台有沒有按下
    {
        Rig rig(12, std::nullopt, true, true);
        rig.set_still(picture_or_gray("cat"));
        rig.app->start_transmit();
        c.expect(rig.wait(40, [&] { return rig.app->tx_phase == App::TxPhase::idle && rig.app->notice.has_value(); }), "PTT 失敗後要回到待機並說明原因");
        c.expect(rig.wait(3, [&] { return rig.ptt->keys().size() == 2; }) && rig.ptt->keys() == std::vector<bool>({true, false}), "按不成功也要放開一次");
        c.expect(rig.app->ptt_warning.has_value(), "說不準電台有沒有按下時，要在主視窗上警告");
        c.expect(rig.sink->take().empty(), "PTT 失敗就不能送出聲音");
    }
    // 輸出裝置送到一半不回應了
    {
        const double original = App::output_stall_seconds;
        App::output_stall_seconds = 0.6;
        Rig rig(11, 0.5);
        rig.set_still(picture_or_gray("cat"));
        rig.app->start_transmit();
        c.expect(rig.wait(40, [&] { return rig.app->tx_phase == App::TxPhase::transmitting; }), "應該開始送了");
        c.expect(rig.wait(10, [&] { return rig.app->tx_phase == App::TxPhase::idle; }), "輸出裝置不回應時要自己停下來");
        c.expect(rig.wait(3, [&] { return rig.ptt->keys().size() == 2; }) && rig.ptt->keys() == std::vector<bool>({true, false}), "輸出裝置不回應時要放開 PTT");
        c.expect(rig.app->notice.has_value(), "要說明為什麼停了");
        App::output_stall_seconds = original;
    }
}

void test_file_sources(Check& c, const std::string& work) {
    const Picture rocket = picture_or_gray("rocket"), cat = picture_or_gray("cat");
    // 圖片：自己讀，不需要 ffmpeg
    {
        const std::string path = work + "/火箭 rocket.png";
        c.expect(demo::write_picture_png(rocket, path, 4), "測試用的圖片寫不出來");
        Rig rig(12);
        std::optional<bool> opened;
        rig.app->open_video(path, true, std::nullopt, [&opened](bool ok) { opened = ok; });
        c.expect(rig.wait(10, [&] { return opened.has_value(); }) && opened.value_or(false), "圖片開不起來：" + rig.app->source_message.value_or(""));
        c.expect(rig.app->video_is_image && rig.app->video_name == std::optional<std::string>("火箭 rocket.png") && rig.app->settings.video_path == path, "圖片的名稱、記下來的路徑");
        c.expect(rig.wait(5, [&] { return rig.app->source_preview != nullptr && rig.app->can_transmit(); }), "圖片的預覽沒有出來");
        c.expect(rig.app->source_size == std::optional<std::pair<int, int>>(std::make_pair(kImageWidth * 4, kImageHeight * 4)), "圖片的大小");
        if (rig.app->source_preview) c.expect(demo::psnr(*rig.app->source_preview, rocket) > 45, "圖片縮成 96×72 應該和原圖一樣");
        c.expect(!rig.app->video_plays_once(), "圖片沒有「播完」");
        // 開不起來的檔案
        std::optional<bool> bad;
        rig.app->open_video(work + "/不存在.mp4", false, std::nullopt, [&bad](bool ok) { bad = ok; });
        c.expect(rig.wait(15, [&] { return bad.has_value(); }) && !bad.value_or(true) && rig.app->source_message.has_value(), "不存在的檔案要說明開不起來");
    }
    if (!FileSource::ffmpeg_available()) return c.skip("這台電腦沒有 ffmpeg，影片檔的部分沒有測", "ffmpeg");
    const std::string clip = work + "/貓 clip.mp4";
    // 16:9 的影片：4:3 的圖放大後上下多出來的部分用來移動，每一格都不一樣
    if (!demo::make_video(clip, cat, 3, 5, 320, 180)) return c.expect(false, "測試用的影片做不出來（ffmpeg 在 " + FileSource::ffmpeg_path() + "）");
    Rig rig(12);
    rig.app->settings.loop_video = false;
    std::optional<bool> opened;
    rig.app->open_video(clip, false, std::nullopt, [&opened](bool ok) { opened = ok; });
    c.expect(rig.wait(30, [&] { return opened.has_value(); }) && opened.value_or(false), "影片開不起來：" + rig.app->source_message.value_or(""));
    if (!opened.value_or(false)) return;
    c.expect(!rig.app->video_is_image && rig.app->video_duration > 2.4 && rig.app->video_duration < 3.7, "影片的長度應該是 3 秒，得到 " + number(rig.app->video_duration));
    c.expect(rig.wait(5, [&] { return rig.app->source_preview != nullptr && rig.app->can_transmit(); }), "影片開頭那一格的預覽沒有出來");
    c.expect(rig.app->source_size == std::optional<std::pair<int, int>>(std::make_pair(320, 180)),
             "影片原本的大小應該是 320×180，得到 " + (rig.app->source_size ? std::to_string(rig.app->source_size->first) + "×" + std::to_string(rig.app->source_size->second) : std::string("—")));
    c.expect(!rig.app->video_playing && rig.app->video_plays_once(), "沒有勾循環播放：開了先不播，按下發射才開始");
    rig.app->settings.voice_source = VoiceSource::video;
    c.expect(rig.app->video_voice_problem() == L("這部影片沒有音軌，這次只送畫面"), "無音軌的影片應該提示只送畫面");
    rig.app->settings.voice_source = VoiceSource::microphone;
    // 移動位置
    rig.app->scrub_video(1.5, false);
    c.expect(rig.wait(10, [&] { return std::fabs(rig.app->video_position - 1.5) < 0.3; }), "移到 1.5 秒");
    // 發射：影片從目前的位置播到完，自動停止
    rig.app->start_transmit(true);   // 從頭
    c.expect(rig.wait(40, [&] { return rig.app->is_on_air(); }), "應該開始送了");
    c.expect(rig.wait(5, [&] { return rig.app->video_playing; }), "開始送的同時影片要開始播");
    c.expect(rig.wait_idle(40), "影片播完要自動停止發射");
    c.expect(rig.app->tx_frames_sent >= 3, "3 秒的影片用 1.04 秒一張的模式，至少送 3 張，實際 " + std::to_string(rig.app->tx_frames_sent));
    c.expect(rig.ptt->keys() == std::vector<bool>({true, false}) && !rig.app->notice.has_value(), "播完自動停止是正常結束：" + rig.app->notice.value_or(""));
    c.expect(!rig.app->video_playing, "停止後影片也停著");
    const std::vector<DecodedFrame> frames = decode(rig.sink->take());
    c.expect(static_cast<int>(frames.size()) == rig.app->tx_frames_sent, "送出的每一張都要解得出來：" + std::to_string(frames.size()) + "／" + std::to_string(rig.app->tx_frames_sent));
    if (frames.size() >= 2 && frames.front().picture && frames.back().picture) {
        c.expect(demo::psnr(*frames.front().picture, *frames.back().picture) < 40, "影片在動：頭尾兩張不應該一樣");
    }
    c.info("3 秒的影片送出 " + std::to_string(rig.app->tx_frames_sent) + " 張");
    // 循環播放：開了就播，播完從頭再來
    Rig looping(12);
    std::optional<bool> again;
    looping.app->open_video(clip, false, std::nullopt, [&again](bool ok) { again = ok; });
    c.expect(looping.wait(30, [&] { return again.has_value(); }) && again.value_or(false), "影片再開一次");
    c.expect(looping.wait(5, [&] { return looping.app->video_playing; }), "勾了循環播放：開了就播");
    if (voice::available()) {
        auto& app = *looping.app;
        c.expect(looping.wait(5, [&] { return app.video_position > 0.3; }), "來源影片開始往前播放");
        app.select_pure_voice(true);
        const auto paused = app.video_position;
        const auto until = uptime_seconds() + 0.4;
        looping.wait(1, [&] { return uptime_seconds() >= until; });
        app.select_pure_voice(false);
        c.expect(!app.video_playing && paused > 0 && std::fabs(app.video_position - paused) < 0.02 && looping.ptt->keys().empty(),
                 "快切純語音再回到影像應停在同一位置，期間不按 PTT");
        app.toggle_video_playback();
    }
    looping.app->toggle_video_playback();
    c.expect(!looping.app->video_playing, "暫停");
    looping.app->shutdown();
}

std::vector<float> decoded_movie_audio(const std::string& path) {
    const auto raw = run_and_capture({FileSource::ffmpeg_path(), "-nostdin", "-v", "error", "-i", path, "-map", "0:a:0", "-vn",
                                      "-ac", "1", "-ar", "16000", "-c:a", "pcm_f32le", "-f", "f32le", "-"}, 30);
    std::vector<float> samples(raw ? raw->size() / sizeof(float) : 0);
    if (!samples.empty()) std::memcpy(samples.data(), raw->data(), samples.size() * sizeof(float));
    return samples;
}

// Exercise the exported AAC itself, including a page boundary, unreceived intervals,
// future samples written after picture delivery, and manual cuts between RX sessions.
void test_received_soundtrack(Check& c, App& app, const App::ReceivedFrame& original, const std::string& work) {
    SpeechTrack track(false);
    constexpr double start = 29.6;
    auto picture = original;
    picture.mode_id = 14;
    picture.hq_groups = 0;
    picture.air_time_factor = 1.5;  // exactly one second/picture
    picture.rx_session = 123;
    picture.air_start = start;
    picture.speech = std::make_shared<SpeechWindow>(track.window(start, 11));
    auto last = picture;
    last.id++;
    last.air_start = start + 2;
    last.speech = std::make_shared<SpeechWindow>(track.window(start + 2, 11));
    auto tone = [&](double at, double hz) {
        std::vector<float> samples(kSampleRate * 3 / 4);
        for (std::size_t i = 0; i < samples.size(); ++i) samples[i] = static_cast<float>(0.4 * std::sin(6.283185307179586 * hz * i / kSampleRate));
        track.end_of_speech();
        track.append(samples, std::llround((start + at + 0.75) * kSampleRate), 0);
    };
    tone(0, 400); tone(1.1, 600); tone(2.1, 800);
    track.advance(300 * kSampleRate);  // history references retain only these windows
    track.finish();
    auto export_audio = [&](const std::vector<App::ReceivedFrame>& frames, bool manual, const std::string& name) {
        const auto path = work + "/" + name + ".mp4";
        c.expect(SDL_SaveFile(path.c_str(), "old", 3), "預先建立同名影片以測試取代");
        std::optional<bool> done;
        app.export_sequence(frames, path, [&](bool ok) { done = ok; }, manual);
        if (!demo::wait_until(&app, 60, [&] { return done.has_value(); }) || !done.value_or(false)) return std::vector<float>{};
        return decoded_movie_audio(path);
    };
    auto level = [](const std::vector<float>& samples, double seconds, double hz) {
        const auto begin = static_cast<std::size_t>(std::llround(seconds * SpeechTrack::kRate));
        constexpr int n = 1600;
        if (begin + n > samples.size()) return -1.0;
        double re = 0, im = 0;
        for (int i = 0; i < n; ++i) {
            const auto phase = 6.283185307179586 * hz * i / SpeechTrack::kRate;
            re += samples[begin + i] * std::cos(phase); im += samples[begin + i] * std::sin(phase);
        }
        return 2 * std::hypot(re, im) / n;
    };
    const auto full = export_audio({picture, last}, false, "received-continuous");
    c.expect(level(full, .2, 400) > .2 && level(full, 1.3, 600) > .2 && level(full, 2.3, 800) > .2,
             "自動匯出要保留兩張之間的語音，跨音訊頁也要還原");
    c.expect(level(full, .85, 400) >= 0 && level(full, .85, 400) < .02, "語音空檔要補靜音");
    last.rx_session++;
    last.air_start = 0.0;
    c.expect(App::sequence(picture.id, {last, picture}).size() == 1, "不同接收時段要分段");
    const auto selected = export_audio({picture, last}, true, "Vídeo selección");
    c.expect(level(selected, .2, 400) > .2 && level(selected, 1.3, 800) > .2 && level(selected, 1.3, 600) < .02,
             "手選跨時段只匯出各自所選的一張，不帶中間那段語音");
    auto gap = track.window(0, 1);
    c.expect(!gap.has_audio(16000), "沒有收到語音的區間不可建立 AAC 音軌");
    const auto previous = work + "/previous.mp4";
    c.expect(SDL_SaveFile(previous.c_str(), "original", 8), "預先寫入原始檔案");
    std::optional<bool> failed;
    app.export_sequence({App::ReceivedFrame{}}, previous, [&](bool ok) { failed = !ok; });
    c.expect(demo::wait_until(&app, 60, [&] { return failed.has_value(); }) && failed.value_or(false), "沒有畫面可寫時匯出要回報失敗");
    std::size_t bytes = 0;
    void* contents = SDL_LoadFile(previous.c_str(), &bytes);
    c.expect(contents && bytes == 8 && std::memcmp(contents, "original", 8) == 0, "匯出失敗必須完整保留原檔");
    SDL_free(contents);
}

// 不打開憑證庫、網路或藍牙。模擬後端只在操作後回傳事件，方便檢查閒置、取消與未確認送達。
void test_muse(Check& c, const std::string& work) {
    struct Mock final : MuseNotifier::Client {
        int stored = MUSE_UNPAIRED;
        std::string tag = std::string(64, 'a');
        bool accepted = false;
        int reads = 0, polls = 0, cancels = 0, attempts = 0;
        int reply = MUSE_SENT;
        std::deque<int> events;
        std::vector<std::string> messages;
        std::vector<std::uint8_t> last_png;
        void inspect() override { ++reads; accepted = stored == MUSE_PAIRED; events.push_back(stored); }
        void accept() override { accepted = true; events.push_back(MUSE_ACCEPTED); }
        void pair(const char*) override {
            ++attempts;
            if (!accepted) return events.push_back(MUSE_ERR_CANCELLED);
            events = {MUSE_ADVERTISING, MUSE_CONNECTED, MUSE_DEVICE_INFO, MUSE_HANDSHAKE, MUSE_APPROVAL};
        }
        void approve() override { stored = MUSE_PAIRED; events = {MUSE_ALLOWED, MUSE_VERIFYING, stored}; }
        void cancel() override { ++cancels; events.clear(); }
        void unpair() override { stored = MUSE_UNPAIRED; events.push_back(stored); }
        void send(const std::string& message, const std::vector<std::uint8_t>& png) override {
            messages.push_back(message);
            last_png = png;
            if (reply) events.push_back(reply);
        }
        int poll(std::string& device, std::string& pairing_tag) override {
            ++polls;
            if (events.empty()) return MUSE_NONE;
            device = "MuseGadgetABCDEF";
            const int code = events.front();
            events.pop_front();
            if (code == MUSE_PAIRED || code == MUSE_REVIEW) pairing_tag = tag;
            return code;
        }
    };
    const std::string path = work + "/muse-settings.txt";
    SDL_RemovePath(path.c_str());
    App app(Settings::load(path), false);
    auto& muse = app.muse;
    auto simulated = std::make_unique<Mock>();
    auto& service = *simulated;
    muse.start(app.settings, std::move(simulated));
    muse.enable(true);
    muse.pair("test");
    muse.send_test();
    c.expect(!muse.enabled() && !muse.paired() && !muse.accepted() && !service.attempts && service.messages.empty(),
             "未檢視條款前不可配對、啟用或傳送 TEST");
    OffscreenUI screen(app, 1280, 840, 1);
    if (!screen.ok()) return c.expect(false, screen.error());
    screen.frames();
    screen.click("##settings");
    screen.frames();
    screen.move_mouse(640, 520);
    screen.scroll(-30);
    c.expect(!service.reads, "一般設定不應讀取 Muse 憑證");
    if (!screen.click("##muse") || !screen.ui().rect_of("##museaccept"))
        return c.expect(false, "首次使用應先說明條款與資料傳送");
    screen.frames();
    keep_screen(screen, "muse-terms");
    c.expect(!screen.ui().rect_of("##musetoken") && screen.click("##museclose") && !muse.accepted(), "取消不得顯示或啟用權杖輸入");
    screen.frames();
    screen.click("##muse");
    screen.frames();
    c.expect(screen.click("##museaccept") && muse.accepted() && !muse.enabled() && !muse.paired(), "同意後仍須另行配對");
    screen.frames();
    keep_screen(screen, "muse-setup");
    if (!screen.click("##musetoken")) return c.expect(false, "找不到安全權杖欄位");
    screen.type_text("offline-test");
    c.expect(screen.click("##musepair") && muse.confirming() && !muse.paired(), "傳給手機前須經確認");
    screen.frames();
    keep_screen(screen, "muse-approval");
    c.expect(screen.click("##musereject") && !muse.pairing() && !muse.paired() && service.cancels == 1, "可拒絕陌生手機");
    screen.frames();
    c.expect(muse.accepted() && service.accepted, "拒絕手機後保留本次條款同意");
    screen.frames();
    screen.click("##musetoken");
    screen.type_text("offline-test");
    screen.click("##musepair");
    screen.frames();
    if (!screen.click("##museapprove") || !muse.paired()) return c.expect(false, "確認後完成模擬配對");
    screen.frames();
    c.expect(!muse.enabled() && !muse.images() && !muse.callsigns() && muse.signal() && muse.wait_for_hq() && muse.interval() == 30,
             "首次配對後仍應關閉，附圖與呼號各自預設關閉");
    c.expect(screen.click("##museenabled") && muse.enabled(), "手動勾選才開始通知");
    c.expect(Settings::load(path).muse.pairing == service.tag, "勾選立即保存這次配對的通知設定");
    screen.frames();
    keep_screen(screen, "muse-enabled");
    const int before = service.polls;
    for (int i = 0; i <= 65; ++i) muse.tick(i);
    c.expect(service.polls == before && service.messages.empty(), "模擬閒置 65 秒，不輪詢或傳送");
    c.expect(screen.click("##musetest") && service.messages.size() == 1 && contains(service.messages.back(), "NBeeTV TEST") &&
             service.last_png.empty() && app.tx_phase == App::TxPhase::idle, "TEST 不附圖、不發射");
    screen.click("##museclose");

    RxUpdate update;
    update.has_status = true;
    update.frames.resize(1);
    auto& frame = update.frames.front();
    frame.picture = std::make_shared<Picture>(PictureSize{288, 216}, 117);
    frame.mode_id = 10;
    frame.snr_db = -6.25;
    frame.header_ok = true;
    frame.callsign = "bx4acp";
    app.apply(update); // 未解出
    frame.decoded = true;
    update.recording = true;
    app.apply(update);
    update.recording = false;
    frame.skipped = true;
    app.apply(update);
    frame.skipped = false;
    frame.hq_id.reception_id = 42;
    frame.hq_groups = 4;
    frame.hq_received = 1;
    app.apply(update);
    c.expect(service.messages.size() == 1, "未解出、錄音回放、略過與 HQ 中途更新不通知");
    frame.hq_received = 4;
    app.apply(update);
    app.apply(update);
    muse.tick(uptime_seconds());
    c.expect(service.messages.size() == 2 && contains(service.messages.back(), "RX ×1") &&
             contains(service.messages.back(), "Mode 10") && contains(service.messages.back(), "SNR -6.") &&
             !contains(service.messages.back(), "Call") && service.last_png.empty(), "HQ 完成只送一次，預設只含張數、模式與訊雜比");

    frame.hq_id = {};
    frame.hq_groups = frame.hq_received = 0;
    frame.picture = std::make_shared<Picture>(kStandardPicture, 117);
    frame.mode_id = 11;
    app.apply(update);
    muse.share(true, true, true);
    app.apply(update);
    const auto second = app.history.front().id;
    frame.mode_id = 14;
    app.apply(update);
    app.clear_recent({second});
    c.expect(service.messages.size() == 2, "30 秒內合併連續收圖");
    const double later = uptime_seconds() + 31;
    muse.tick(later);
    const auto wait = [&] { return demo::wait_until(&app, 3, [&] { return !muse.busy(); }); };
    c.expect(wait() && service.messages.size() == 3 && contains(service.messages.back(), "RX ×2") &&
             contains(service.messages.back(), "Mode 14") && contains(service.messages.back(), "Call BX4ACP") &&
             service.last_png == encode_png(frame.picture->rgb.data(), frame.picture->width(), frame.picture->height()),
             "已清除圖片不列入合併數量，只附最新圖片與大寫呼號");
    muse.send_test();
    c.expect(wait() && service.last_png.size() > 24 && service.last_png[19] == 192 && service.last_png[23] == 144,
             "附圖 TEST 只產生 192×144 測試色條");
    app.apply(update);
    muse.share(false, true, false);
    muse.tick(later + 60);
    c.expect(service.messages.size() == 4, "撤銷權限清除尚未送出的附圖");
    muse.set_interval(0);
    frame.mode_id = 9;
    frame.picture = std::make_shared<Picture>(PictureSize{288, 216}, 115);
    frame.callsign = "IGNORE ME";
    frame.hq_id.reception_id = 77;
    std::copy(frame.callsign.begin(), frame.callsign.end(), frame.hq_id.callsign);
    frame.hq_received = 1;
    frame.hq_groups = 4;
    muse.set_wait_for_hq(false);
    app.apply(update);
    frame.hq_received = 4;
    app.apply(update);
    muse.tick(later + 60);
    c.expect(service.messages.size() == 5 && !contains(service.messages.back(), "IGNORE") && !contains(service.messages.back(), "Mode") &&
             !contains(service.messages.back(), "SNR") && service.last_png.empty(), "HQ 首張通知與去重，拒絕夾雜指令的呼號");
    service.reply = MUSE_ERR_UNCERTAIN;
    muse.send_test();
    muse.tick(later + 61);
    muse.tick(later + 600);
    c.expect(muse.failed() && !muse.busy() && service.messages.size() == 6, "未確認送達不可自動重送");
    // Use the actual decoded picture size of each HQ mode. The PNG IHDR
    // uses four bytes per dimension (288 cannot fit into a single byte).
    service.reply = MUSE_SENT;
    muse.share(true, false, true);
    muse.set_wait_for_hq(true);
    for (const auto& mode : modes::menu_order()) {
        if (mode.id != 8 && mode.id != 9 && mode.id != 10) continue;
        frame.mode_id = mode.id;
        frame.picture = std::make_shared<Picture>(mode.picture, 125);
        frame.hq_id.reception_id = 100 + mode.id;
        frame.hq_groups = mode.id == 8 ? 2 : 4;
        frame.hq_received = frame.hq_groups;
        const auto count = service.messages.size();
        app.apply(update);
        app.apply(update);
        const auto& png = service.last_png;
        c.expect(wait() && service.messages.size() == count + 1 && png.size() >= 24 &&
                 png[18] * 256 + png[19] == mode.picture.width && png[22] * 256 + png[23] == mode.picture.height &&
                 png == encode_png(frame.picture->rgb.data(), mode.picture.width, mode.picture.height),
                 "HQ 模式 " + std::to_string(mode.id) + " 應傳一張原尺寸 " + mode.picture.text() + " PNG");
    }
    muse.share(false, false, true);
    service.reply = MUSE_NONE;
    frame.hq_id = {};
    app.apply(update);
    const int cancels = service.cancels;
    app.clear_recent({app.history.front().id});
    c.expect(service.cancels == cancels + 1 && !muse.busy(), "清除正在送出的圖片時也要取消傳送");
    app.apply(update);
    muse.share(true, true, false);
    muse.set_wait_for_hq(false);
    muse.set_interval(300);
    screen.ui().suspend_muse();
    c.expect(!muse.enabled() && !muse.busy() && !muse.images() && !muse.callsigns(), "切換使用者時停用並清除分享權限");
    const auto restart = [&](int stored, char tag = 'a') -> Mock& {
        muse.stop();
        app.settings = Settings::load(path);
        auto saved = std::make_unique<Mock>();
        auto& backend = *saved;
        backend.stored = stored;
        backend.tag.assign(64, tag);
        muse.start(app.settings, std::move(saved));
        return backend;
    };
    auto& restored = restart(MUSE_PAIRED);
    c.expect(!muse.enabled() && restored.reads == 1, "啟動時只讀本機配對，確認之前不啟用");
    muse.tick(later);
    c.expect(muse.paired() && muse.accepted() && muse.enabled() && !muse.images() && !muse.callsigns() &&
             !muse.signal() && !muse.wait_for_hq() && muse.interval() == 300, "同一配對重啟沿用通知設定，圖片和呼號另行授權");
    const int polls = restored.polls;
    muse.tick(later + 600);
    c.expect(restored.messages.empty() && restored.polls == polls, "自動恢復不傳送、不輪詢");
    app.apply(update);
    muse.tick(later + 601);
    c.expect(restored.messages.size() == 1 && restored.last_png.empty() && !contains(restored.messages.back(), "Mode") &&
             !contains(restored.messages.back(), "SNR") && !contains(restored.messages.back(), "Call"), "重啟後無須開設定，首張新圖只送已授權資訊");
    muse.enable(false);
    auto& off = restart(MUSE_PAIRED);
    c.expect(!off.reads && !muse.enabled() && app.settings.muse.pairing.empty(), "手動停用重啟後不再讀憑證或發送通知");
    muse.inspect();
    muse.tick(later);
    c.expect(muse.paired() && muse.accepted() && !muse.enabled(), "手動停用保留配對");
    muse.enable(true);
    restart(MUSE_PAIRED);
    muse.suspend();
    muse.tick(later);
    c.expect(!muse.enabled(), "切換使用者後遲到的配對回覆不能啟用通知");
    restart(MUSE_PAIRED, 'b');
    muse.tick(later);
    c.expect(muse.paired() && !muse.enabled() && Settings::load(path).muse.pairing.empty(), "新配對不得沿用同名裝置的通知授權");
    muse.enable(true);
    muse.unpair();
    muse.tick(later);
    c.expect(!muse.accepted() && !muse.paired() && !muse.enabled() && Settings::load(path).muse.pairing.empty(),
             "解除配對時一併清除同意紀錄及通知設定");
    app.settings.muse.pairing.assign(64, 'a');
    app.settings.save();
    auto& vault = restart(MUSE_ERR_STORAGE);
    muse.tick(later);
    muse.accept();
    muse.tick(later + 10);
    c.expect(!muse.inspected() && !muse.accepted() && muse.failed() && vault.reads == 1,
             "本機憑證庫失敗時不可開始配對，也不自行重試");
    vault.stored = MUSE_REVIEW;
    muse.inspect();
    muse.tick(later);
    muse.enable(true);
    c.expect(!muse.enabled() && !muse.accepted() && muse.paired(), "有舊配對但未審閱新條款時不可啟用");
    muse.accept();
    muse.tick(later);
    c.expect(!muse.enabled() && Settings::load(path).muse.pairing.empty(), "新條款同意後仍須再勾選一次通知");
    muse.enable(true);
    c.expect(muse.enabled() && vault.reads == 2, "手動重試後，可再次審閱並啟用已有的配對");
    if (c.failures().empty()) c.info("Muse：通過　首次使用、確認與拒絕、閒置、TEST、即時收圖、錄音隔離、HQ 去重、合併、重啟保留通知選項、分享權限重設與解除配對");
}

void test_history(Check& c, const std::string& work) {
    App app(Settings::load(""), false);
    const Picture coffee = picture_or_gray("coffee");
    const double base = snapshot::time_today(10, 0, 0);
    const auto add = [&](double time, const char* call, int mode = 11) {
        DecodedFrame frame;
        frame.mode_id = mode;
        frame.decoded = true;
        frame.header_ok = call[0] != '\0';
        frame.callsign = call;
        frame.sequence = 0;
        frame.snr_db = 12.5;
        frame.picture = std::make_shared<Picture>(coffee);
        app.add(frame, time);
    };
    const double frame = modes::find(11) != nullptr ? modes::find(11)->frame_seconds : 2.72;
    // 第一段：N0CALL 連續三張；隔 30 秒；第二段：BX4ACP 兩張緊接著 JA1XYZ 一張
    add(base, "N0CALL");
    add(base + frame, "N0CALL");
    add(base + 2 * frame, "");   // 標頭沒解出來：跟著前面那一段
    add(base + 2 * frame + 30, "BX4ACP");
    add(base + 3 * frame + 30, "BX4ACP");
    add(base + 4 * frame + 30, "JA1XYZ");
    c.expect(app.history.size() == 6 && app.displayed_frame() == &app.history.front(), "新的在前，主畫面是最新的那一張");
    const auto size_of = [&](std::size_t index) { return App::sequence(app.history[index].id, app.history).size(); };
    c.expect(size_of(5) == 3 && size_of(4) == 3 && size_of(3) == 3, "第一段三張（含標頭沒解出來的那張）");
    c.expect(size_of(2) == 2 && size_of(1) == 2 && size_of(0) == 1, "呼號不同就是另一段");
    const std::vector<App::ReceivedFrame> first = App::sequence(app.history[4].id, app.history);
    c.expect(first.size() == 3 && first.front().time < first.back().time, "一段裡由舊到新");
    app.select(app.history[4]);
    c.expect(app.is_displayed(app.history[4]) && app.displayed_sequence().size() == 3, "點選縮圖：主畫面換成那一張");
    add(base + 5 * frame + 30, "JA1XYZ");
    c.expect(app.displayed_frame() == &app.history.front(), "有新的畫面進來，主畫面換成它");
    c.expect(contains(App::export_file_name(app.history.front()), "NBTV-JA1XYZ-") && contains(App::video_file_name(first), "NBTV-N0CALL-"), "存檔的檔名");
    // 存圖片
    const std::string png = work + "/收到 received.png";
    app.select(app.history[1]);
    app.save_displayed_frame(png);
    const SourceFramePtr saved = load_image_file(png);
    c.expect(saved && saved->width == kImageWidth && saved->height == kImageHeight && std::equal(coffee.rgb.begin(), coffee.rgb.end(), saved->rgb.begin()), "存出來的 PNG 要和收到的畫面一模一樣");
    // 解碼失敗、模型不符：不進清單，只改「上一張」
    DecodedFrame failed;
    failed.mode_id = 11;
    app.add(failed, base + 100);
    c.expect(app.history.size() == 7 && app.last_result == App::LastResult::failed, "解碼失敗");
    failed.model_missing = true;
    app.add(failed, base + 101);
    c.expect(app.last_result == App::LastResult::model_missing, "模型不符");
    std::set<std::uint64_t> pending;
    for (const auto& item : app.history) pending.insert(item.id);
    add(base + 102, "K1ABC");
    app.select(app.history[1]);
    app.selecting_video_frames = true;
    app.video_frame_ids.insert(app.history[1].id);
    app.clear_recent(pending);
    c.expect(app.history.size() == 1 && app.displayed_frame() && app.displayed_frame()->callsign == "K1ABC" &&
             !app.selected_id && !app.selecting_video_frames && app.video_frame_ids.empty(),
             "清除最近收到時保留等待確認時收到的新圖，重設影片選取");
    c.expect(load_image_file(png) != nullptr, "清除不影響已存檔的圖片");
    // 存影片
    if (!FileSource::ffmpeg_available()) return c.skip("這台電腦沒有 ffmpeg，存影片的部分沒有測", "ffmpeg");
    const std::string movie = work + "/收到 received.mp4";
    std::optional<bool> done;
    app.export_sequence(first, movie, [&done](bool ok) { done = ok; });
    c.expect(app.exporting_video, "存影片的時候要標示「儲存中」");
    c.expect(demo::wait_until(&app, 60, [&] { return done.has_value(); }) && done.value_or(false), "影片存不出來：" + app.notice.value_or(""));
    std::uint64_t size = 0;
    c.expect(file_size(movie, &size) && size > 1000 && !app.exporting_video, "存出來的影片檔");
    FileSource source;
    const std::optional<std::string> error = source.open(movie);
    const double expected = 2 * frame + std::max(1.0, frame);
    c.expect(!error && std::fabs(source.duration() - expected) < 0.6, "三張的影片應該長 " + number(expected) + " 秒，得到 " + number(source.duration()) + (error ? "（" + *error + "）" : ""));
    const SourceFramePtr still = source.current_frame();
    c.expect(still && still->shown_width() == 960 && still->shown_height() == 720, "影片的大小是 960×720");
    c.expect(!source.has_audio(), "純圖片的 MP4 不應建立音軌");
    test_received_soundtrack(c, app, first.front(), work);
}

// ---------------------------------------------------------------- 存成影片時印上訊雜比

/// 兩塊同樣大小（寬 width）的 RGB 在 (x, y) 起 w×h 那個範圍裡平均每個值差多少。
double region_difference(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, int width, int x, int y, int w, int h) {
    if (a.size() != b.size() || width <= 0 || a.size() % (static_cast<std::size_t>(width) * 3) != 0) return 255;
    const int height = static_cast<int>(a.size() / (static_cast<std::size_t>(width) * 3));
    const int x0 = std::max(0, x), x1 = std::min(width, x + w), y0 = std::max(0, y), y1 = std::min(height, y + h);
    if (x1 <= x0 || y1 <= y0) return 255;
    long long total = 0;
    for (int row = y0; row < y1; ++row) {
        for (std::size_t i = (static_cast<std::size_t>(row) * width + x0) * 3; i < (static_cast<std::size_t>(row) * width + x1) * 3; ++i) total += std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
    }
    return static_cast<double>(total) / (static_cast<double>(x1 - x0) * (y1 - y0) * 3);
}

/// 一張 width×height 的 RGB 左上角 w×h 那一塊。
std::vector<std::uint8_t> top_left(const std::vector<std::uint8_t>& rgb, int width, int w, int h) {
    std::vector<std::uint8_t> block(static_cast<std::size_t>(w) * h * 3);
    for (int y = 0; y < h; ++y) std::copy_n(rgb.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(y) * width * 3), w * 3, block.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(y) * w * 3));
    return block;
}

/// 用 ffmpeg 把影片在第 seconds 秒顯示的那一格解出來，經過 filter 之後是 width×height 的 RGB。讀不回來是空的。
std::vector<std::uint8_t> video_frame_at(const std::string& path, double seconds, const std::string& filter, int width, int height) {
    const std::optional<std::string> raw = run_and_capture({FileSource::ffmpeg_path(), "-nostdin", "-hide_banner", "-loglevel", "error", "-ss", number(seconds, 4), "-i", path,
                                                           "-frames:v", "1", "-vf", filter, "-f", "rawvideo", "-pix_fmt", "rgb24", "-"}, 60);
    if (!raw || raw->size() != static_cast<std::size_t>(width) * height * 3) return {};
    return std::vector<std::uint8_t>(raw->begin(), raw->end());
}

/// 存成影片時「在每一張的左上角印上訊雜比」：
///   * 要印的字是那一張自己的訊雜比（「SNR 12.3 dB」，負的用數學的減號）；沒勾的時候時間軸裡沒有字
///   * 那一塊在左上角、不大；畫出來是半透明的黑底加白字，那一塊以外一個位元組都不動
///   * 影片實際寫出來再讀回：勾了，每一張的左上角是它自己的訊雜比（和預期的樣子比，而且比「印上別張的訊雜比」像得多），
///     那一塊以外的畫面不受影響；沒勾，左上角就是原來的畫面
///   * 找不到字型時影片照存，並說明沒有印
void test_video_stamp(Check& c, const std::string& work) {
    const std::vector<Picture> pictures = {picture_or_gray("coffee"), picture_or_gray("rocket"), picture_or_gray("cat")};
    // 三張各隔一秒收到，訊雜比都不一樣（有一張是負的）
    const double levels[3] = {12.3, -4.7, 28.0};
    std::tm local{};
    local.tm_year = 2026 - 1900;
    local.tm_mon = 11;
    local.tm_mday = 31;
    local.tm_hour = 23;
    local.tm_min = local.tm_sec = 59;
    local.tm_isdst = -1;
    const double base = static_cast<double>(std::mktime(&local));
    std::vector<App::ReceivedFrame> frames;
    for (int i = 0; i < 3; ++i) {
        App::ReceivedFrame frame;
        frame.id = static_cast<std::uint64_t>(i + 1);
        frame.picture = std::make_shared<Picture>(pictures[static_cast<std::size_t>(i)]);
        frame.mode_id = std::array{10, 9, 12}[static_cast<std::size_t>(i)];
        frame.hq_groups = i < 2 ? 4 : 0;
        frame.callsign = "N0CALL";
        frame.sequence = i;
        frame.time = base + i;
        frame.snr_db = levels[i];
        if (i == 0) frame.voice_snr_db = -3.74;
        if (i == 2) frame.voice_snr_db = 0;
        frames.push_back(frame);
    }
    std::vector<std::string> labels;
    for (const App::VideoPicture& picture : App::video_timeline(frames, true).pictures) labels.push_back(picture.label);
    c.expect(labels == std::vector<std::string>({"2026-12-31 · SNR 12.3 dB · 261201-3 · RADE V2 SNR −3.7 dB", "2027-01-01 · SNR −4.7 dB · 261201-2", "2027-01-01 · SNR 28.0 dB · 261122-3 · RADE V2 SNR 0.0 dB"}), "要印的字是 " + (labels.size() == 3 ? labels[0] + "、" + labels[1] + "、" + labels[2] : std::string("（張數不對）")));
    c.expect(App::frame_stamp(frames[0]) == "SNR 12.3 dB · 261201-3", "收圖畫面上的標籤應保留原樣");
    auto nonconsecutive = frames;
    nonconsecutive[2].time += 86400.0;
    const auto selected_timeline = App::video_timeline(nonconsecutive, true, true);
    c.expect(selected_timeline.pictures.size() == 3 && selected_timeline.pictures[1].start == 1.0 &&
                 selected_timeline.pictures[2].start == 11.0 && selected_timeline.pictures[2].label == "2027-01-02 · SNR 28.0 dB · 261122-3 · RADE V2 SNR 0.0 dB",
             "手選跨日片段照模式 9 的十秒片長銜接");
    bool any_label = false;
    for (const App::VideoPicture& picture : App::video_timeline(frames).pictures) any_label = any_label || !picture.label.empty();
    const App::VideoTimeline timeline = App::video_timeline(frames);
    c.expect(!any_label && timeline.pictures.size() == 3 && timeline.pictures[2].start == 2.0 && timeline.last_hold >= 1.0, "沒有要印的時候時間軸裡不能有字；每一張從它收到的時刻開始");
    c.expect(!Settings::load("").stamp_video_snr, "預設不印訊雜比");
    if (labels.size() != 3) return;

    // 找不到字型：印不了，畫面原樣
    const Picture gray(kStandardPicture, 120);
    const std::vector<std::uint8_t> plain_gray = sequence_video::frame_image(gray, "");
    VideoStamp::set_fonts({});
    c.expect(!VideoStamp::has_fonts() && VideoStamp::rect_for(labels[0]).width == 0 && sequence_video::frame_image(gray, labels[0]) == plain_gray, "沒有字型時不能動到畫面");
    VideoStamp::set_fonts(find_fonts(i18n::language()).mono_bold);
    if (!VideoStamp::has_fonts()) return c.skip("找不到字型，訊雜比印不出來", "fonts");

    // ---- 那一塊的位置與樣子
    const int corner_w = sequence_video::kWidth, corner_h = 100;
    std::vector<VideoStamp::Rect> rects;
    for (const std::string& label : labels) {
        const VideoStamp::Rect rect = VideoStamp::rect_for(label);
        rects.push_back(rect);
        const double max_area = label.find("RADE") == std::string::npos ? 0.06 : 0.08;
        c.expect(rect.x >= 4 && rect.y >= 4 && rect.x + rect.width <= corner_w && rect.y + rect.height <= corner_h && rect.width * rect.height <= max_area * sequence_video::kWidth * sequence_video::kHeight,
                 "「" + label + "」那一塊的位置是 " + std::to_string(rect.x) + "," + std::to_string(rect.y) + " 起 " + std::to_string(rect.width) + "×" + std::to_string(rect.height));
    }
    c.expect(plain_gray.size() == static_cast<std::size_t>(sequence_video::kWidth) * sequence_video::kHeight * 3 && sequence_video::kWidth == 960 && sequence_video::kHeight == 720, "影片的一格是 960×720");
    {
        // 沒有字的那一格就是 96×72 的畫面每個像素放大成 10×10
        const std::vector<std::uint8_t> plain = sequence_video::frame_image(pictures[0], "");
        bool exact = true;
        for (int y = 0; y < sequence_video::kHeight && exact; y += 7) {
            for (int x = 0; x < sequence_video::kWidth && exact; x += 3) {
                exact = std::equal(plain.begin() + (static_cast<std::ptrdiff_t>(y) * sequence_video::kWidth + x) * 3, plain.begin() + (static_cast<std::ptrdiff_t>(y) * sequence_video::kWidth + x) * 3 + 3,
                                   pictures[0].rgb.begin() + (static_cast<std::ptrdiff_t>(y / 10) * kImageWidth + x / 10) * 3);
            }
        }
        c.expect(exact, "沒有字的那一格應該就是每個像素放大成 10×10");
    }
    {
        // 灰色的畫面上印字：方塊裡沒有字的地方是壓暗的灰（120 的 38%），字是白的，圓角的最外面那一點不動，方塊以外一個位元組都不動
        const std::vector<std::uint8_t> stamped = sequence_video::frame_image(gray, labels[0]);
        const VideoStamp::Rect rect = rects[0];
        const auto at = [&stamped](int x, int y) { return static_cast<int>(stamped[(static_cast<std::size_t>(y) * sequence_video::kWidth + static_cast<std::size_t>(x)) * 3 + 1]); };
        bool outside_untouched = true;
        int brightest = 0;
        for (int y = 0; y < sequence_video::kHeight; ++y) {
            for (int x = 0; x < sequence_video::kWidth; ++x) {
                const bool inside = x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
                if (inside) brightest = std::max(brightest, at(x, y));
                else if (at(x, y) != 120) outside_untouched = false;
            }
        }
        const int padding = at(rect.x + 4, rect.y + rect.height / 2);
        c.expect(outside_untouched, "那一塊以外的畫面被動到了");
        c.expect(std::abs(padding - 46) <= 1 && brightest >= 250 && at(rect.x, rect.y) == 120 && at(rect.x + rect.width - 1, rect.y + rect.height - 1) == 120,
                 "那一塊的樣子不對：黑底的地方是 " + std::to_string(padding) + "（預期 46），最亮 " + std::to_string(brightest) + "，角落 " + std::to_string(at(rect.x, rect.y)));
        c.expect(sequence_video::frame_image(gray, labels[2]) != stamped && sequence_video::frame_image(gray, labels[0]) == stamped, "不同的字印出來要不一樣，同樣的字每次都一樣");
        c.info("「" + labels[0] + "」那一塊在 " + std::to_string(rect.x) + "," + std::to_string(rect.y) + "，大小 " + std::to_string(rect.width) + "×" + std::to_string(rect.height));
    }

    // ---- 影片實際寫出來再讀回
    if (!FileSource::ffmpeg_available()) return c.skip("這台電腦沒有 ffmpeg，寫成影片檔的部分沒有測", "ffmpeg");
    App app(Settings::load(""), false);
    /// 照設定存一次影片；回傳存成了沒有
    const auto save = [&](bool stamp, const std::string& path) {
        app.settings.stamp_video_snr = stamp;
        app.notice.reset();
        std::optional<bool> done;
        app.export_sequence(frames, path, [&done](bool ok) { done = ok; });
        return demo::wait_until(&app, 60, [&] { return done.has_value(); }) && done.value_or(false);
    };
    const std::string stamped_path = work + "/印訊雜比 stamped.mp4", plain_path = work + "/不印 plain.mp4";
    if (!save(true, stamped_path) || !save(false, plain_path)) return c.expect(false, "影片存不出來：" + app.notice.value_or(""));
    c.expect(app.notice && contains(*app.notice, "不印 plain.mp4") && contains(*app.notice, "3"), "存完要在底列寫出檔名與張數：" + app.notice.value_or(""));
    {
        // 勾不勾，影片的大小與長度都一樣
        FileSource stamped_file, plain_file;
        const std::optional<std::string> error_a = stamped_file.open(stamped_path), error_b = plain_file.open(plain_path);
        const SourceFramePtr still = stamped_file.current_frame();
        c.expect(!error_a && !error_b && still && still->shown_width() == 960 && still->shown_height() == 720, "印了訊雜比的影片也是 960×720");
        c.expect(std::fabs(stamped_file.duration() - plain_file.duration()) < 0.05 && std::fabs(stamped_file.duration() - 3.04) < 0.3,
                 "三張各隔一秒的影片應該長 3 秒左右，得到 " + number(stamped_file.duration()) + " 與 " + number(plain_file.duration()));
    }
    std::string details;
    for (int index = 0; index < 3; ++index) {
        const double when = index + 0.5;   // 這一張顯示到一半的時候
        const std::string corner_filter = "crop=" + std::to_string(corner_w) + ":" + std::to_string(corner_h) + ":0:0", small_filter = "scale=" + std::to_string(kImageWidth) + ":" + std::to_string(kImageHeight) + ":flags=neighbor";
        const std::vector<std::uint8_t> stamped_corner = video_frame_at(stamped_path, when, corner_filter, corner_w, corner_h), plain_corner = video_frame_at(plain_path, when, corner_filter, corner_w, corner_h);
        const std::vector<std::uint8_t> stamped_small = video_frame_at(stamped_path, when, small_filter, kImageWidth, kImageHeight), plain_small = video_frame_at(plain_path, when, small_filter, kImageWidth, kImageHeight);
        if (stamped_corner.empty() || plain_corner.empty() || stamped_small.empty() || plain_small.empty()) {
            c.expect(false, "第 " + std::to_string(index + 1) + " 張的那一格讀不回來");
            continue;
        }
        const Picture& picture = pictures[static_cast<std::size_t>(index)];
        const auto expected = [&](const std::string& label) { return top_left(sequence_video::frame_image(picture, label), sequence_video::kWidth, corner_w, corner_h); };
        const std::vector<std::uint8_t> own = expected(labels[static_cast<std::size_t>(index)]), bare = expected("");
        const VideoStamp::Rect rect = rects[static_cast<std::size_t>(index)];
        const double match = region_difference(stamped_corner, own, corner_w, rect.x, rect.y, rect.width, rect.height);
        const double unstamped = region_difference(stamped_corner, bare, corner_w, rect.x, rect.y, rect.width, rect.height);
        // 固定原圖與 SNR，只換模型名或日期；在能區分兩份字樣的像素上核對實際 MP4。
        double confused = 255;
        for (int other = 0; other < 3; ++other) {
            auto wrong_frame = frames[static_cast<std::size_t>(index)];
            if (other == index) wrong_frame.time += 2 * 86400;
            else wrong_frame.mode_id = frames[static_cast<std::size_t>(other)].mode_id;
            const auto wrong = expected(App::frame_stamp(wrong_frame, true));
            int delta = 0, count = 0;
            for (std::size_t j = 0; j < own.size(); ++j) {
                if (std::abs(own[j] - wrong[j]) < 32) continue;
                delta += std::abs(stamped_corner[j] - wrong[j]) - std::abs(stamped_corner[j] - own[j]);
                ++count;
            }
            confused = std::min(confused, count ? static_cast<double>(delta) / count : 0.0);
        }
        c.expect(match <= 12 && unstamped >= 20 && confused >= 20,
                 "第 " + std::to_string(index + 1) + " 張左上角不是「" + labels[static_cast<std::size_t>(index)] + "」（和預期的平均差 " + number(match, 1) + "、和沒印字的差 " + number(unstamped, 1) + "、印成別張的話多差 " + number(confused, 1) + "）");
        // 沒勾的那一份：左上角是原來的畫面
        const double clean = region_difference(plain_corner, bare, corner_w, rect.x, rect.y, rect.width, rect.height);
        c.expect(clean <= 12, "沒有勾的時候第 " + std::to_string(index + 1) + " 張的左上角也被改了（和原來的畫面平均差 " + number(clean, 1) + "）");
        // 那一塊以外：和原圖一樣，勾不勾沒有差別（那一塊在 96×72 的畫面裡不超過最上面 8 列）
        const std::vector<std::uint8_t> original(picture.rgb.begin(), picture.rgb.end());
        const double rest = region_difference(stamped_small, original, kImageWidth, 0, 8, kImageWidth, kImageHeight - 8);
        const double same = region_difference(stamped_small, plain_small, kImageWidth, 0, 8, kImageWidth, kImageHeight - 8);
        c.expect(rest <= 8 && same <= 3, "第 " + std::to_string(index + 1) + " 張印字以外的地方變了（和原圖平均差 " + number(rest, 1) + "、和沒勾的差 " + number(same, 1) + "）");
        details += (details.empty() ? "" : "；") + std::string("第 ") + std::to_string(index + 1) + " 張「" + labels[static_cast<std::size_t>(index)] + "」和預期的平均差 " + number(match, 1) + "／255（沒印字的話 " + number(unstamped, 0) + "）";
    }
    if (!details.empty()) c.info(details);

    // 找不到字型時：影片照存，底列說明沒有印
    VideoStamp::set_fonts({});
    const std::string fontless = work + "/沒有字型 nofont.mp4";
    c.expect(save(true, fontless) && file_size(fontless, nullptr), "找不到字型時影片也要存得出來");
    c.expect(app.notice == std::optional<std::string>(LF("影片已存成「%@」，但找不到字型，沒有印上訊雜比", {"沒有字型 nofont.mp4"})), "找不到字型時要說明沒有印：" + app.notice.value_or(""));
    VideoStamp::set_fonts(find_fonts(i18n::language()).mono_bold);
}

void test_schedule_run(Check& c, const std::string& work) {
    const std::string path = work + "/定時 still.png";
    if (!demo::write_picture_png(picture_or_gray("coffee"), path, 2)) return c.expect(false, "測試用的圖片寫不出來");
    const double original = App::still_schedule_seconds;
    App::still_schedule_seconds = 1.4;
    Rig rig(12);
    std::optional<bool> opened;
    rig.app->open_video(path, false, std::nullopt, [&opened](bool ok) { opened = ok; });
    c.expect(rig.wait(10, [&] { return opened.has_value(); }) && opened.value_or(false), "圖片開不起來");
    c.expect(rig.wait(5, [&] { return rig.app->can_transmit(); }), "來源畫面沒有出來");
    // 假的時鐘：現在是整點前 0.8 秒
    const double fire = schedule::next_fire(schedule::now() + 120, 5), began = uptime_seconds();
    rig.app->clock = [fire, began] { return fire - 0.8 + (uptime_seconds() - began); };
    rig.app->settings.schedule_interval_minutes = 5;
    rig.app->set_schedule_armed(true);
    rig.app->select_pure_voice(true);
    c.expect(rig.app->schedule_next_fire && *rig.app->schedule_next_fire == fire && !rig.app->schedule_problem(), "下一次的時刻");
    c.expect(rig.wait(1, [&] { return rig.app->schedule_countdown.has_value(); }), "最後一分鐘裡要倒數");
    c.expect(rig.wait(5, [&] { return rig.app->scheduled_run; }), "到了時間要自己開始發射");
    c.expect(rig.wait(40, [&] { return rig.app->is_on_air(); }), "應該開始送了");
    c.expect(!rig.app->voice_with_transmit() && !rig.app->voice_tx_on, "即使已切到純語音，定時發射也不開麥克風");
    c.expect(rig.wait_idle(40), "圖片送滿指定的時間後要自己停止");
    c.expect(rig.app->pure_voice_selected() == voice::available(), "定時發射不改變手動選擇的模式");
    c.expect(!rig.app->scheduled_run && rig.app->schedule_last_event.has_value() && rig.app->tx_frames_sent >= 2, "要記下這一次的結果，送出 " + std::to_string(rig.app->tx_frames_sent) + " 張");
    c.expect(rig.ptt->keys() == std::vector<bool>({true, false}), "定時發射結束要放開 PTT");
    c.expect(rig.app->schedule_armed && rig.app->schedule_next_fire && *rig.app->schedule_next_fire > fire, "開關還開著，排好了下一次");
    if (rig.app->schedule_last_event) c.info("上一次：" + *rig.app->schedule_last_event);
    // 正在收別人的畫面：那一次不發射
    Rig busy(12);
    std::optional<bool> again;
    busy.app->open_video(path, false, std::nullopt, [&again](bool ok) { again = ok; });
    c.expect(busy.wait(10, [&] { return again.has_value(); }), "圖片再開一次");
    const double began2 = uptime_seconds();
    busy.app->clock = [fire, began2] { return fire - 0.5 + (uptime_seconds() - began2); };
    busy.app->settings.schedule_interval_minutes = 5;
    busy.app->set_schedule_armed(true);
    busy.app->synced = true;
    c.expect(busy.wait(5, [&] { return busy.app->schedule_last_event.has_value(); }), "到了時間要留下紀錄");
    c.expect(busy.app->tx_phase == App::TxPhase::idle && busy.ptt->keys().empty() && busy.app->notice.has_value(), "正在收別人的畫面時不發射，PTT 不動");
    busy.app->set_schedule_armed(false);
    rig.app->set_schedule_armed(false);
    // 來源是圖片序列時到了時間：和鏡頭一樣先換成影片檔，送完再換回圖片序列（那一批圖片與位置都留著），送出去的是影片檔那一邊的畫面
    {
        const std::string folder = work + "/定時 pictures";
        SDL_CreateDirectory(folder.c_str());
        const Picture rocket = picture_or_gray("rocket"), cat = picture_or_gray("cat"), coffee = picture_or_gray("coffee");
        demo::write_picture_png(rocket, folder + "/p1.png", 2);
        demo::write_picture_png(cat, folder + "/p2.png", 2);
        demo::write_picture_png(rocket, folder + "/p3.png", 2);
        Rig sequence(12);
        App& app = *sequence.app;
        app.set_source_kind(SourceKind::images);
        c.expect(app.open_images({folder}, false) == 3, "圖片序列選不起來");
        app.select_image(1);
        std::optional<bool> third;
        app.open_video(path, false, std::nullopt, [&third](bool ok) { third = ok; });
        c.expect(sequence.wait(10, [&] { return third.has_value(); }) && third.value_or(false), "圖片（定時發射要送的）開不起來");
        c.expect(app.settings.source_kind == SourceKind::images && sequence.wait(5, [&] { return app.can_transmit() && app.source_preview != nullptr; }) && demo::psnr(*app.source_preview, cat) > 45,
                 "開了定時發射要用的檔案之後，來源還是圖片序列，預覽是下一張要送的那一張");
        const double began3 = uptime_seconds();
        app.clock = [fire, began3] { return fire - 0.5 + (uptime_seconds() - began3); };
        app.settings.schedule_interval_minutes = 5;
        app.set_schedule_armed(true);
        c.expect(sequence.wait(5, [&] { return app.scheduled_run; }) && app.settings.source_kind == SourceKind::video, "到了時間：來源先換成影片檔");
        c.expect(sequence.wait_idle(40), "定時發射要自己停止");
        c.expect(app.settings.source_kind == SourceKind::images && app.image_files.size() == 3 && app.image_index == 1, "送完要換回圖片序列，那一批圖片與位置都留著（位置在第 " + std::to_string(app.image_index + 1) + " 張）");
        c.expect(sequence.wait(5, [&] { return app.can_transmit() && app.source_preview != nullptr && demo::psnr(*app.source_preview, cat) > 45; }), "換回圖片序列之後，預覽要再出來");
        const std::vector<DecodedFrame> frames = decode(sequence.sink->take());
        bool from_video = !frames.empty();
        for (const DecodedFrame& frame : frames) from_video = from_video && frame.picture && demo::psnr(*frame.picture, coffee) > std::max(demo::psnr(*frame.picture, cat), demo::psnr(*frame.picture, rocket));
        c.expect(from_video && app.tx_frames_sent >= 1, "定時發射送的應該是影片檔那一邊的畫面，不是圖片序列的（送出 " + std::to_string(app.tx_frames_sent) + " 張）");
        app.set_schedule_armed(false);
    }
    App::still_schedule_seconds = original;
}

// ---------------------------------------------------------------- 圖片序列

std::string file_part(const std::string& path) {
    const std::size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

/// 幾個檔名接成一句（出問題時說明用）
std::string listed(const std::vector<std::string>& paths) {
    std::string text;
    for (const std::string& path : paths) text += (text.empty() ? "" : "、") + file_part(path);
    return text.empty() ? "（沒有）" : text;
}

/// 把一段文字寫成檔案（做「不是圖片」「壞掉的圖片」用）。
void write_text(const std::string& path, const std::string& text) {
    if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
        std::fwrite(text.data(), 1, text.size(), file);
        std::fclose(file);
    }
}

/// 四個角各有一塊不同顏色的畫面（其餘是灰的）：左上紅、右上綠、左下藍、右下白。看一張圖被轉成什麼方向用。
const std::uint8_t kCornerColors[4][3] = {{230, 30, 30}, {30, 200, 30}, {40, 60, 230}, {240, 240, 240}};
Picture corner_marks() {
    Picture picture(kStandardPicture, 128);
    const int block_w = kImageWidth / 4, block_h = kImageHeight / 4;
    for (int corner = 0; corner < 4; ++corner) {
        const int x0 = corner % 2 == 0 ? 0 : kImageWidth - block_w, y0 = corner < 2 ? 0 : kImageHeight - block_h;
        for (int y = y0; y < y0 + block_h; ++y) {
            for (int x = x0; x < x0 + block_w; ++x) std::copy_n(kCornerColors[corner], 3, picture.rgb.begin() + (static_cast<std::ptrdiff_t>(y) * kImageWidth + x) * 3);
        }
    }
    return picture;
}

/// 一張畫面的左上、右上、左下、右下各是 corner_marks 的哪一塊（0 紅、1 綠、2 藍、3 白）；認不出來是 -1。
std::array<int, 4> corner_colors(const SourceFrame& frame) {
    std::array<int, 4> found{};
    for (int corner = 0; corner < 4; ++corner) {
        // 每一塊佔寬高各四分之一：取它正中間的那一點
        const int x = corner % 2 == 0 ? frame.width / 8 : frame.width - 1 - frame.width / 8, y = corner < 2 ? frame.height / 8 : frame.height - 1 - frame.height / 8;
        const std::uint8_t* pixel = frame.rgb.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(frame.width) + static_cast<std::size_t>(x)) * 3;
        found[static_cast<std::size_t>(corner)] = -1;
        for (int color = 0; color < 4; ++color) {
            int distance = 0;
            for (int k = 0; k < 3; ++k) distance += std::abs(static_cast<int>(pixel[k]) - kCornerColors[color][k]);
            if (distance < 90) found[static_cast<std::size_t>(corner)] = color;   // JPEG 會讓顏色差一點
        }
    }
    return found;
}

/// 八條直的彩條（96×72）：和內附的三張測試圖都不像，當第四張圖用。
Picture color_bars() {
    const std::uint8_t colors[8][3] = {{255, 255, 255}, {255, 255, 0}, {0, 255, 255}, {0, 255, 0}, {255, 0, 255}, {255, 0, 0}, {0, 0, 255}, {0, 0, 0}};
    Picture picture;
    for (int y = 0; y < kImageHeight; ++y) {
        for (int x = 0; x < kImageWidth; ++x) std::copy_n(colors[x * 8 / kImageWidth], 3, picture.rgb.begin() + (static_cast<std::ptrdiff_t>(y) * kImageWidth + x) * 3);
    }
    return picture;
}

/// 圖片序列的檔案：選到的資料夾換成它裡面的圖片、照檔名排（數字照大小、不分大小寫）、不是圖片的與隱藏的略過、
/// 不往子資料夾裡找、同一個檔案只算一次；讀圖時照相片記載的方向轉正，大圖縮到夠用的大小，壞掉的檔案讀不進來。
void test_image_files(Check& c, const std::string& work) {
    const Picture coffee = picture_or_gray("coffee");
    const std::string folder = work + "/圖片 images", inner = folder + "/sub";
    SDL_CreateDirectory(folder.c_str());
    SDL_CreateDirectory(inner.c_str());
    SDL_CreateDirectory((folder + "/folder.png").c_str());   // 名字像圖片的資料夾：不算
    for (const char* name : {"10.png", "2.png", "1.png", ".hidden.png", "sub/inner.png"}) c.expect(demo::write_picture_png(coffee, folder + "/" + name, 1), std::string("寫不出 ") + name);
    for (const char* name : {"b.JPG", "A.jpg"}) c.expect(demo::write_picture_jpeg(coffee, folder + "/" + name, 1), std::string("寫不出 ") + name);
    write_text(folder + "/notes.txt", "不是圖片");
    write_text(folder + "/vector.svg", "<svg xmlns=\"http://www.w3.org/2000/svg\"/>");
    write_text(folder + "/clip.mp4", "不是影片");

    // ---- 哪些檔案、怎麼排
    const auto names = [](const std::vector<std::string>& selection) {
        std::vector<std::string> result;
        for (const std::string& path : ImageSequence::files(selection)) result.push_back(file_part(path));
        return result;
    };
    const std::vector<std::string> expected = {"1.png", "2.png", "10.png", "A.jpg", "b.JPG"};
    const std::vector<std::string> whole = names({folder});
    c.expect(whole == expected, "選資料夾：得到 " + listed(whole) + "，預期 " + listed(expected));
    // 一個一個點檔案、順序亂的、同一個檔案又隨資料夾再選到一次、夾著不是圖片的與不存在的：結果一樣
    const std::vector<std::string> mixed = names({folder + "/10.png", folder + "/notes.txt", folder, folder + "/2.png", folder + "/不存在.png"});
    c.expect(mixed == expected, "混著選：得到 " + listed(mixed));
    const std::vector<std::string> picked = names({folder + "/b.JPG", folder + "/10.png", folder + "/2.png"});
    c.expect(picked == std::vector<std::string>({"2.png", "10.png", "b.JPG"}), "只選三個檔案：得到 " + listed(picked));
    c.expect(names({inner}) == std::vector<std::string>({"inner.png"}), "選子資料夾：得到 " + listed(names({inner})));
    c.expect(names({folder + "/notes.txt", folder + "/vector.svg", folder + "/clip.mp4", folder + "/folder.png"}).empty(), "不是圖片（或讀不進來的類型）的檔案被當成圖片");
    c.expect(names({folder + "/.hidden.png"}) == std::vector<std::string>({".hidden.png"}), "隱藏的檔案自己點了它就算（只有從資料夾裡找的時候才略過）");
    // 同一個檔案的幾種寫法只算一次
    c.expect(ImageSequence::files({folder + "/2.png", folder + "/./2.png", folder + "//2.png", inner + "/../2.png"}).size() == 1, "同一個檔案寫法不同時被算了好幾次");
    c.expect(ImageSequence::files({}).empty() && ImageSequence::files({work + "/沒有這個資料夾"}).empty(), "什麼都沒選、選到不存在的東西：沒有圖片");
    // 檔名的順序
    const auto before = [](const char* a, const char* b) { return ImageSequence::natural_less(a, b) && !ImageSequence::natural_less(b, a); };
    c.expect(before("2.jpg", "10.jpg") && before("pic9.png", "pic10.png") && before("IMG_0002.JPG", "img_0010.jpg") && before("a2b", "a10a"), "數字要照大小排（2 在 10 前面）");
    c.expect(before("A.jpg", "b.JPG") && before("a.jpg", "B.jpg") && before("apple", "Banana"), "不分大小寫");
    c.expect(before("pic", "pic1") && before("1.png", "a.png") && before("x007", "x8") && before("x7", "x08"), "短的在前、數字在字母前、前面的 0 不影響大小");
    c.expect(!ImageSequence::natural_less("same.png", "same.png") && (ImageSequence::natural_less("x07", "x7") != ImageSequence::natural_less("x7", "x07")), "一樣的不分先後；只差在前面的 0 時順序要固定");
    c.expect(ImageSequence::is_image("photo.JPEG") && ImageSequence::is_image("C:\\照片\\a.b.Png") && !ImageSequence::is_image("jpg") && !ImageSequence::is_image("dir.png/file") &&
                 !ImageSequence::is_image("photo.heic") && !ImageSequence::is_image("photo."),
             "只看副檔名認圖片");
    c.info("資料夾裡 " + std::to_string(whole.size()) + " 張：" + listed(whole));

    // ---- 記載的方向：存進去的像素不動，另外記「看的時候要怎麼轉」。讀進來之後，四個角落的顏色要落在該在的地方
    const Picture marks = corner_marks();
    // 轉正之後的左上、右上、左下、右下，各是存檔裡的哪一個角落（0 左上、1 右上、2 左下、3 右下）
    const std::array<int, 4> upright[9] = {{0, 1, 2, 3}, {0, 1, 2, 3}, {1, 0, 3, 2}, {3, 2, 1, 0}, {2, 3, 0, 1}, {0, 2, 1, 3}, {2, 0, 3, 1}, {3, 1, 2, 0}, {1, 3, 0, 2}};
    std::string turned;
    for (int orientation = 0; orientation <= 8; ++orientation) {
        // 0：檔案裡沒有記方向。EXIF 的兩種位元組順序、兩種位置輪流用
        const std::string path = inner + "/turn" + std::to_string(orientation) + ".jpg";
        if (!demo::write_picture_jpeg(marks, path, 10, orientation, orientation % 2 == 0, orientation % 3 == 0)) {
            c.expect(false, "寫不出 " + file_part(path));
            continue;
        }
        const SourceFramePtr loaded = ImageSequence::load(path), full = load_image_file(path);
        if (!loaded || !full) {
            c.expect(false, file_part(path) + " 讀不進來");
            continue;
        }
        const bool sideways = orientation >= 5;
        const int width = (sideways ? kImageHeight : kImageWidth) * 10, height = (sideways ? kImageWidth : kImageHeight) * 10;
        const std::array<int, 4> corners = corner_colors(*loaded);
        const auto text = [](const std::array<int, 4>& value) { return std::to_string(value[0]) + std::to_string(value[1]) + std::to_string(value[2]) + std::to_string(value[3]); };
        c.expect(corners == upright[orientation] && corner_colors(*full) == upright[orientation],
                 "方向 " + std::to_string(orientation) + "：四個角落是 " + text(corners) + "，預期 " + text(upright[orientation]));
        c.expect(loaded->shown_width() == width && loaded->shown_height() == height && full->width == width && full->height == height,
                 "方向 " + std::to_string(orientation) + "：大小 " + std::to_string(loaded->shown_width()) + "×" + std::to_string(loaded->shown_height()) + "，預期 " + std::to_string(width) + "×" + std::to_string(height));
        // 960×720 的圖不整張留著：短邊留 384 像素（輸出的四倍）就夠
        c.expect(std::min(loaded->width, loaded->height) == ImageSequence::kShortSidePixels && std::max(loaded->width, loaded->height) == 512,
                 "方向 " + std::to_string(orientation) + "：讀進來是 " + std::to_string(loaded->width) + "×" + std::to_string(loaded->height) + "，短邊預期 384");
        if (orientation == 6) turned = "直拍的相片（方向 6）960×720 → " + std::to_string(loaded->shown_width()) + "×" + std::to_string(loaded->shown_height());
    }
    if (!turned.empty()) c.info(turned + "；方向 1–8 與沒有記方向的都對");
    // 手機直拍的相片那麼大的圖（4032×3024、記著方向 6）：讀進來對不對，要多久（解開、轉正、縮小）
    {
        const std::string path = inner + "/phone.jpg";
        if (demo::write_picture_jpeg(marks, path, 42, 6)) {
            const double began = uptime_seconds();
            const SourceFramePtr photo = ImageSequence::load(path);
            const double spent = uptime_seconds() - began;
            c.expect(photo && photo->shown_width() == 3024 && photo->shown_height() == 4032 && photo->width == 384 && photo->height == 512 && corner_colors(*photo) == upright[6],
                     "4032×3024 的直拍相片讀進來不對" + (photo ? "（" + std::to_string(photo->width) + "×" + std::to_string(photo->height) + "）" : std::string("（讀不進來）")));
            c.info("4032×3024、記著方向 6 的測試圖讀進來（解開、轉正、縮小成 384×512）花了 " + number(spent * 1000, 0) + " 毫秒");
        } else {
            c.expect(false, "寫不出 phone.jpg");
        }
    }
    // EXIF 那一段的幾種情形：前面先有別的 APP1（XMP）、資料被截斷、根本不是 JPEG
    {
        std::vector<std::uint8_t> bytes;
        nbtv::tools::read_file(inner + "/turn6.jpg", bytes);
        c.expect(bytes.size() > 100 && jpeg_orientation(bytes.data(), bytes.size()) == 6, "從位元組讀方向");
        std::vector<std::uint8_t> with_xmp(bytes.begin(), bytes.begin() + 2);
        const std::uint8_t other[] = {0xFF, 0xE1, 0x00, 0x0A, 'h', 't', 't', 'p', ':', '/', '/', 'n'};   // 一段 APP1，內容不是 EXIF
        with_xmp.insert(with_xmp.end(), std::begin(other), std::end(other));
        with_xmp.insert(with_xmp.end(), bytes.begin() + 2, bytes.end());
        c.expect(jpeg_orientation(with_xmp.data(), with_xmp.size()) == 6, "EXIF 前面先有另一段 APP1（XMP）時也要找得到");
        c.expect(jpeg_orientation(with_xmp.data(), 24) == 1 && jpeg_orientation(bytes.data(), 3) == 1 && jpeg_orientation(nullptr, 0) == 1, "資料被截斷時當成沒有記方向，不能出事");
        const std::uint8_t png[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 0};
        c.expect(jpeg_orientation(png, sizeof png) == 1, "不是 JPEG 的檔案沒有方向");
    }

    // ---- 大小：小圖不放大；大圖縮小之後內容還是那一張；很扁的圖照短邊算
    if (const SourceFramePtr small = ImageSequence::load(folder + "/1.png")) {
        c.expect(small->width == kImageWidth && small->height == kImageHeight && small->shown_width() == kImageWidth, "96×72 的小圖讀進來變成 " + std::to_string(small->width) + "×" + std::to_string(small->height));
        c.expect(demo::psnr(scale_frame(*small, ScaleMode::fill), coffee) > 60, "96×72 的圖讀進來再縮成 96×72，應該和原圖一模一樣");
    } else {
        c.expect(false, "1.png 讀不進來");
    }
    c.expect(demo::write_picture_png(coffee, inner + "/large.png", 10), "寫不出 large.png");
    if (const SourceFramePtr large = ImageSequence::load(inner + "/large.png")) {
        const double same = demo::psnr(scale_frame(*large, ScaleMode::fill), coffee);
        c.expect(large->width == 512 && large->height == 384 && large->shown_width() == 960 && large->shown_height() == 720, "960×720 的圖讀進來應該縮成 512×384");
        c.expect(same > 30, "大圖縮小之後再縮成 96×72，應該還是原來那一張（PSNR " + number(same, 1) + " dB）");
        c.info("960×720 的圖縮成 " + std::to_string(large->width) + "×" + std::to_string(large->height) + "，再縮成 96×72 和原圖差 " + number(same, 1) + " dB");
    } else {
        c.expect(false, "large.png 讀不進來");
    }
    {
        // 4000×500 的橫幅：由左到右從黑到白。縮成 3072×384 之後，每一點還是該有的亮度
        const int width = 4000, height = 500;
        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 3);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) std::fill_n(pixels.begin() + (static_cast<std::ptrdiff_t>(y) * width + x) * 3, 3, static_cast<std::uint8_t>(x * 255 / (width - 1)));
        }
        const std::string path = inner + "/wide.png";
        c.expect(write_png(path, pixels.data(), width, height, 3), "寫不出 wide.png");
        const SourceFramePtr wide = ImageSequence::load(path);
        c.expect(wide && wide->width == 3072 && wide->height == 384 && wide->shown_width() == width && wide->shown_height() == height,
                 "4000×500 的圖應該縮成 3072×384，得到 " + (wide ? std::to_string(wide->width) + "×" + std::to_string(wide->height) : std::string("讀不進來")));
        if (wide && wide->width == 3072) {
            bool smooth = true;
            for (const int x : {0, 1, 700, 1536, 2500, 3070, 3071}) {
                for (const int y : {0, 191, 383}) {
                    const double wanted = (x + 0.5) * width / 3072.0 * 255.0 / (width - 1);
                    const int got = wide->rgb[(static_cast<std::size_t>(y) * 3072 + static_cast<std::size_t>(x)) * 3 + 1];
                    smooth = smooth && std::fabs(got - wanted) <= 2.0;
                }
            }
            c.expect(smooth, "縮小之後的亮度不對（每一點應該是它蓋到的那一塊的平均）");
        }
        // 短邊不到 384 的扁圖不放大
        std::vector<std::uint8_t> strip(static_cast<std::size_t>(2000) * 100 * 3, 90);
        c.expect(write_png(inner + "/strip.png", strip.data(), 2000, 100, 3), "寫不出 strip.png");
        const SourceFramePtr thin = ImageSequence::load(inner + "/strip.png");
        c.expect(thin && thin->width == 2000 && thin->height == 100, "短邊不到 384 的圖不應該放大");
    }
    // 壞掉的檔案（副檔名是圖片、內容不是）讀不進來
    write_text(folder + "/broken.png", "這不是 PNG");
    c.expect(ImageSequence::is_image(folder + "/broken.png") && ImageSequence::load(folder + "/broken.png") == nullptr, "壞掉的圖片檔沒有被認出來");
    // 最近讀過的幾張直接給；換一批之後要重讀
    ImageSequence cache;
    const SourceFramePtr first = cache.picture(folder + "/1.png");
    c.expect(first != nullptr && cache.picture(folder + "/1.png") == first, "剛讀過的那一張應該直接給同一份");
    cache.picture(folder + "/2.png");
    cache.picture(folder + "/10.png");
    c.expect(cache.picture(folder + "/1.png") == first, "留三張：第一張還在");
    cache.picture(folder + "/A.jpg");
    cache.picture(folder + "/b.JPG");
    c.expect(cache.picture(folder + "/2.png") != nullptr && cache.picture(folder + "/1.png") != first, "超過三張之後最舊的要丟掉、重讀");
    cache.forget();
    c.expect(cache.picture(folder + "/不存在.png") == nullptr, "讀不到的檔案回傳空的");
}

/// 用圖片序列當來源的整個發射流程。用 app 真正的狀態物件，音訊輸出換成模擬的、PTT 換成記錄用的：
///   * 選了資料夾，預覽是第一張；按下發射，照檔名的順序一張一張送，每張送一次，送完自動停止、放開 PTT，位置回到第一張
///   * 送到一半按停止：這一張送完就停；已經取走、還沒送出去的那一張退回去，再按發射從它接著送到最後一張（沒有哪一張被跳過或重複）
///   * 立刻停止（最後一張被切掉）：被切掉的那一張下一次重送
///   * 還沒開始送就取消：第一張沒有被跳過
///   * 勾了循環播放：送完最後一張再從第一張來，不會自己停
///   * 只有一張：送一張就停
///   * 讀不到的檔案從序列裡拿掉、在底列說明，其餘的照送；都讀不到就不發射
///   * 上次選的那一批（設定裡記的路徑）啟動時自動帶回來，不見了的檔案略過
///   * 把檔案、資料夾拖進視窗
void test_image_transmit(Check& c, const std::string& work) {
    const std::string folder = work + "/序列 sequence";
    SDL_CreateDirectory(folder.c_str());
    // 檔名故意讓「照字元排」和「數字照大小排」的結果不同：正確的順序是 2、3、10、11
    const std::vector<std::string> file_names = {"pic2.png", "pic3.png", "pic10.png", "pic11.png"};
    const std::vector<Picture> pictures = {picture_or_gray("coffee"), picture_or_gray("rocket"), picture_or_gray("cat"), color_bars()};
    std::vector<Picture> references;
    for (std::size_t i = 0; i < file_names.size(); ++i) {
        const std::string path = folder + "/" + file_names[i];
        const SourceFramePtr loaded = demo::write_picture_png(pictures[i], path, 4) ? ImageSequence::load(path) : nullptr;
        if (!loaded) return c.expect(false, "測試用的圖片檔做不出來：" + file_names[i]);
        references.push_back(scale_frame(*loaded, ScaleMode::fill));
    }
    /// 一張收到的畫面最像哪一張圖片（0 起算）
    const auto nearest = [&references](const Picture& picture) {
        int best = 0;
        for (int i = 1; i < static_cast<int>(references.size()); ++i) {
            if (demo::psnr(picture, references[static_cast<std::size_t>(i)]) > demo::psnr(picture, references[static_cast<std::size_t>(best)])) best = i;
        }
        return best;
    };
    const auto text = [](const std::vector<int>& order) {
        std::string joined;
        for (const int index : order) joined += (joined.empty() ? "" : "、") + std::to_string(index + 1);
        return joined.empty() ? std::string("沒有") : joined;
    };
    /// from、from+1、…、to−1
    const auto counted = [](int from, int to) {
        std::vector<int> list;
        for (int i = from; i < to; ++i) list.push_back(i);
        return list;
    };

    Rig rig(12);   // 模式 12：每張 1.04 秒
    App& app = *rig.app;
    std::vector<std::string> traces;
    const std::function<void(const std::string&)> previous_trace = App::trace;
    App::trace = [&traces](const std::string& line) { traces.push_back(line); };
    const auto traced = [&traces](const char* part) {
        for (const std::string& line : traces) {
            if (contains(line, part)) return true;
        }
        return false;
    };
    const auto preview_is = [&](std::size_t index) { return app.source_preview != nullptr && demo::psnr(*app.source_preview, references[index]) > 45; };

    app.set_source_kind(SourceKind::images);
    c.expect(app.source_message.has_value() && !app.can_transmit(), "還沒選圖片時不能發射，預覽的地方要有說明");
    c.expect(app.open_images({folder}, false) == 4 && listed(app.image_files) == listed(file_names), "選資料夾之後的順序是 " + listed(app.image_files));
    if (!rig.wait(10, [&] { return app.can_transmit() && app.source_preview != nullptr; })) {
        App::trace = previous_trace;
        return c.expect(false, "選了圖片之後一直沒有來源畫面");
    }
    c.expect(app.image_index == 0 && preview_is(0) && app.source_size == std::optional<std::pair<int, int>>(std::make_pair(kImageWidth * 4, kImageHeight * 4)) && !app.source_message.has_value(),
             "選了圖片之後，預覽不是第一張");
    c.expect(app.images_play_once() && !app.video_plays_once(), "沒有勾循環播放：送完會自動停止");
    // 位置移到第三張：預覽跟著換（預覽是「下一張要送的」）
    app.select_image(2);
    c.expect(rig.wait(5, [&] { return preview_is(2); }) && app.next_image() == std::optional<std::string>(app.image_files[2]), "位置移到第三張，預覽沒有跟著換");
    app.select_image(99);
    c.expect(app.image_index == 3, "位置超出範圍時沒有停在最後一張");
    app.select_image(-5);
    c.expect(app.image_index == 0, "位置是負的時候沒有停在第一張");

    /// 等這一次發射結束，回傳解回來的每一張各是第幾張圖片；label 用在出問題時的說明。
    /// expect_notice：這一次底列本來就該有訊息；cut_short：最後一張是被切掉的，收到解不出來的殘幀不算問題。
    const auto finish = [&](const std::string& label, bool expect_notice = false, bool cut_short = false, bool check_continuity = false) {
        if (!rig.wait(25, [&] { return app.tx_phase == App::TxPhase::idle; })) {
            c.expect(false, label + "：發射沒有結束");
            app.abort_transmit();
            rig.wait(10, [&] { return app.tx_phase == App::TxPhase::idle; });
        }
        rig.wait(3, [&] { return rig.ptt->keys().size() % 2 == 0; });   // PTT 的放開在另一條執行緒上做
        const std::vector<bool> keyed = rig.ptt->take();
        c.expect(keyed.empty() || keyed == std::vector<bool>({true, false}), label + "：PTT 不是「按下一次、放開一次」");
        if (!expect_notice) c.expect(!app.notice.has_value(), label + "：" + app.notice.value_or(""));
        std::vector<int> order;
        int good = 0, total = 0;
        std::optional<int> previous_sequence;
        std::vector<float> audio = rig.sink->drain();
        if (check_continuity) {
            c.expect(keyed == std::vector<bool>({true, false}), "連續送圖應共用一次 PTT");
            // 掃描兩個非靜音取樣之間的最長空檔，排除 PTT 開頭和收尾的靜音。
            std::size_t previous = 0, gap = 0;
            bool heard = false;
            for (std::size_t i = 0; i < audio.size(); ++i) {
                if (std::fabs(audio[i]) <= 1e-6f) continue;
                if (heard) gap = std::max(gap, i - previous - 1);
                previous = i;
                heard = true;
            }
            const std::string quiet = std::to_string(gap) + " 個取樣";
            c.expect(heard && gap < kSampleRate / 1000, "換圖時的發射音訊出現靜音：" + quiet);
            c.info(label + "：圖與圖之間最長連續靜音 " + quiet + "（48 kHz）");
        }
        for (const DecodedFrame& frame : decode(std::move(audio))) {
            ++total;
            if (!frame.decoded || !frame.header_ok || frame.callsign != "BX4ACP" || !frame.picture) continue;
            if (check_continuity && previous_sequence) c.expect(frame.sequence == ((*previous_sequence + 1) & 255), label + "：空中幀序號不連續");
            previous_sequence = frame.sequence;
            ++good;
            order.push_back(nearest(*frame.picture));
        }
        if (!cut_short) c.expect(good == total, label + "：收到 " + std::to_string(total) + " 張，其中解得出來的只有 " + std::to_string(good) + " 張");
        return order;
    };
    const auto begin = [&] {
        rig.sink->drain();
        rig.ptt->take();
        traces.clear();
        app.start_transmit();
    };
    const auto how_dropped = [&] { return traced("已經排進佇列但還沒開始播") ? "已經排進佇列" : traced("剛編好：不送") ? "還在編碼" : "不明"; };

    // 1. 從頭送到尾：四張各一次，送完自己停，位置回到第一張
    app.settings.tx_mode_id = 11;  // 每張 2.72 秒；主執行緒停頓的這段時間會跨過第一張的結尾。
    begin();
    c.expect(rig.wait(10, [&] { return app.tx_frame_progress > 1.3; }), "圖片序列沒有開始播放第一張");
    std::this_thread::sleep_for(std::chrono::milliseconds(1650));
    std::vector<int> order = finish("從頭送到尾", false, false, true);
    c.expect(order == std::vector<int>({0, 1, 2, 3}) && app.tx_frames_sent == 4, "從頭送到尾：送出 " + std::to_string(app.tx_frames_sent) + " 張，解回來的是第 " + text(order) + " 張，預期 1、2、3、4");
    c.expect(app.image_index == 0, "送完之後位置沒有回到第一張（在第 " + std::to_string(app.image_index + 1) + " 張）");
    c.expect(traced("圖片序列送完"), "送完最後一張應該自己收尾");
    c.info("四張照檔名的順序各送一次、自動停止");

    // 第二張已在佇列，還有充足時間時換成第四張，空中序號和波形仍然要接續。
    begin();
    c.expect(rig.wait(10, [&] { return app.tx_frame_progress > 0.7 && app.image_index == 2; }), "第二張未預排");
    app.select_image(3);
    c.expect(finish("預排後改位置", false, false, true) == std::vector<int>({0, 3}), "手動選的第四張沒有緊接第一張");

    // 在邊界前剩不到 0.3 秒換一批：保留將要播的第二張，第三個位置接上新序列。
    begin();
    c.expect(rig.wait(10, [&] { return app.tx_frame_progress > 2.42; }), "沒有播到快換圖的位置");
    app.open_images({folder + "/" + file_names[3]}, false);
    c.expect(finish("臨近邊界換一批", false, false, true) == std::vector<int>({0, 1, 3}), "換一批時已排好的一張與新序列未接續");
    app.open_images({folder}, false);
    app.settings.tx_mode_id = 12;

    // 預先準備最後一張之後，正在播的倒數第二張仍然可以正常按停止。
    app.select_image(2);
    begin();
    c.expect(rig.wait(10, [&] { return app.tx_frame_progress > 0.5 && app.image_index == 0; }), "播放倒數第二張時尚未預取最後一張");
    app.stop_transmit();
    c.expect(finish("最後一張還沒輪到就按停止") == std::vector<int>{2} && app.image_index == 3, "尚未開始播放的最後一張應留待下次發射");
    app.select_image(0);

    // 2. 第二張送到後半才按停止：第三張這時已經取走（編好排進佇列，或還在編），不會送出去，要退回去
    begin();
    if (rig.wait(15, [&] { return app.tx_phase == App::TxPhase::transmitting && app.image_index == 3; })) {
        demo::spin(&app, 0.25);
        app.stop_transmit();
        const int rolled_back = app.image_index;
        order = finish("送到一半按停止");
        const std::string how = how_dropped();
        // 平常這時候正在送第二張：送出的是 1、2，第三張退回去。編碼很慢的機器上下一張準備得早，按停止時可能還在送第一張
        // （那就只送出 1，後面取走的都退回去）。不管哪一種：送出去的是從頭數起連著的幾張，位置停在第一張還沒送的
        const int sent = static_cast<int>(order.size());
        c.expect(sent >= 1 && sent <= 2 && order == counted(0, sent), "送到一半按停止：解回來的是第 " + text(order) + " 張，預期 1、2");
        c.expect(rolled_back == sent && app.image_index == sent,
                 "送到一半按停止：取走卻沒送出去的那一張沒有退回去（送出 " + std::to_string(sent) + " 張，按停止之後位置在第 " + std::to_string(rolled_back + 1) + " 張，結束時在第 " + std::to_string(app.image_index + 1) + " 張）");
        // 預覽也跟著回到那一張
        c.expect(sent < 4 && rig.wait(5, [&] { return preview_is(static_cast<std::size_t>(std::min(sent, 3))); }), "送到一半按停止：預覽沒有回到下一張要送的那一張");
        // 再按一次：從那一張接著送到最後一張
        begin();
        const std::vector<int> rest = finish("停下之後再按一次");
        c.expect(rest == counted(sent, 4) && app.image_index == 0, "停下之後再按一次：解回來的是第 " + text(rest) + " 張，預期 " + text(counted(sent, 4)));
        c.info("第二張送到後半按停止（下一張" + how + "）→ 只送出 " + text(order) + "，再按一次接著送 " + text(rest));
    } else {
        c.expect(false, "送到一半按停止：一直沒有送到第二張");
        app.abort_transmit();
        finish("送到一半按停止", true, true);
    }

    // 3. 第二張才剛取走就按停止（多半還在編碼）：第一張送完就停，第二張退回去
    app.notice.reset();
    app.select_image(0);
    begin();
    if (rig.wait(15, [&] { return app.tx_phase == App::TxPhase::transmitting && app.image_index == 2; })) {
        app.stop_transmit();
        const int rolled_back = app.image_index;
        order = finish("剛取走下一張就按停止");
        const std::string how = how_dropped();
        // 平常第一張正在送：只送出 1，第二張退回去。很慢的機器上第一張可能還沒開始播就被拿掉，那就一張都沒送、位置回到第一張
        const int sent = static_cast<int>(order.size());
        c.expect(sent <= 1 && order == counted(0, sent) && rolled_back == sent && app.image_index == sent,
                 "剛取走下一張就按停止：解回來的是第 " + text(order) + " 張（預期 1），位置在第 " + std::to_string(app.image_index + 1) + " 張（預期 " + std::to_string(sent + 1) + "）");
        c.info("剛取走第二張就按停止（第二張" + how + "）→ 只送出 " + text(order) + "，位置回到 " + std::to_string(app.image_index + 1));
    } else {
        c.expect(false, "剛取走下一張就按停止：一直沒有取到第二張");
        app.abort_transmit();
        finish("剛取走下一張就按停止", true, true);
    }

    // 4. 立刻停止：正在送的第二張被切掉，對方解不出來；下一次從它重送
    app.notice.reset();
    app.select_image(0);
    begin();
    if (rig.wait(15, [&] { return app.tx_phase == App::TxPhase::transmitting && app.tx_frame_number == 2; })) {
        app.abort_transmit();
        const int rolled_back = app.image_index;
        order = finish("立刻停止", true, true);
        c.expect(order == std::vector<int>({0}) && rolled_back == 1, "立刻停止：解回來的是第 " + text(order) + " 張（預期 1），位置在第 " + std::to_string(rolled_back + 1) + " 張（預期 2）");
        c.info("第二張送到一半立刻停止 → 位置回到 2");
    } else {
        c.expect(false, "立刻停止：一直沒有送到第二張");
        app.abort_transmit();
        finish("立刻停止", true, true);
    }
    app.notice.reset();

    // 5. 還沒開始送就取消。先是按下發射馬上又按停止；再來讓 PTT 慢一點，等第一張已經取走（位置移到第二張）、還在等 PTT 時取消
    app.select_image(0);
    begin();
    app.stop_transmit();
    demo::spin(&app, 0.5);
    c.expect(app.tx_phase == App::TxPhase::idle && app.image_index == 0, "按下發射馬上取消：位置跑到第 " + std::to_string(app.image_index + 1) + " 張");
    rig.ptt->press_delay = 0.6;
    begin();
    if (rig.wait(10, [&] { return app.tx_phase == App::TxPhase::starting && app.image_index == 1; })) {
        app.stop_transmit();
        c.expect(app.tx_phase == App::TxPhase::idle && app.image_index == 0, "等 PTT 的時候取消：取走的第一張沒有退回去（位置在第 " + std::to_string(app.image_index + 1) + " 張）");
    } else {
        c.expect(false, "等 PTT 的時候取消：沒有等到「第一張已經取走、PTT 還沒按好」的時刻");
    }
    rig.ptt->press_delay = 0.0;
    rig.wait(10, [&] { return app.tx_phase == App::TxPhase::idle; });
    demo::spin(&app, 1.0);   // 等那一次慢的 PTT 按下、放開都做完
    {
        const std::vector<bool> keyed = rig.ptt->take();
        c.expect(keyed.empty() || !keyed.back(), "還沒開始送就取消：PTT 還按著");
    }
    c.expect(rig.sink->drain().empty(), "還沒開始送就取消：不應該送出任何聲音");
    app.notice.reset();
    c.info("還沒開始送就取消，第一張沒有被跳過");

    // 6. 循環播放：送完第四張再從第一張來，不會自己停
    app.settings.loop_images = true;
    c.expect(!app.images_play_once(), "勾了循環播放：不會自己停");
    app.select_image(0);
    begin();
    if (rig.wait(20, [&] { return app.tx_phase == App::TxPhase::idle || app.tx_frames_sent >= 5; }) && app.tx_phase == App::TxPhase::transmitting) {
        app.stop_transmit();
        order = finish("循環播放");
        c.expect(order.size() >= 5 && std::vector<int>(order.begin(), order.begin() + 5) == std::vector<int>({0, 1, 2, 3, 0}), "循環播放：解回來的是第 " + text(order) + " 張，預期 1、2、3、4、1…");
        c.info("循環播放時送了第 " + text(order) + " 張，按停止才結束");
    } else {
        c.expect(false, "循環播放：送不到五張就停了");
        finish("循環播放", true, true);
    }
    app.settings.loop_images = false;
    app.notice.reset();

    // 7. 只選一張：送一張就停
    if (app.open_images({folder + "/" + file_names[1]}, false) != 1 || !rig.wait(10, [&] { return app.can_transmit() && preview_is(1); })) {
        c.expect(false, "只選一張：沒有來源畫面");
    } else {
        begin();
        order = finish("只選一張");
        c.expect(order == std::vector<int>({1}) && app.tx_frames_sent == 1, "只選一張：送出 " + std::to_string(app.tx_frames_sent) + " 張，解回來的是第 " + text(order) + " 張");
        c.info("只有一張時送一張就停");
    }

    // 8. 讀不到的檔案：排在最前面的在預覽時就拿掉；排在中間的在輪到它時拿掉，其餘的照送
    const std::string mixed = folder + "/mixed";
    SDL_CreateDirectory(mixed.c_str());
    write_text(mixed + "/a-broken.png", "壞掉的圖片");
    write_text(mixed + "/c-broken.png", "壞掉的圖片");
    demo::write_picture_png(pictures[0], mixed + "/b.png", 4);
    demo::write_picture_png(pictures[3], mixed + "/d.png", 4);
    app.notice.reset();
    c.expect(app.open_images({mixed}, false) == 4, "讀不到的檔案：一開始不是四個檔案");
    if (rig.wait(10, [&] { return app.can_transmit() && app.image_files.size() == 3; }) && app.notice && contains(*app.notice, "a-broken.png")) {
        app.notice.reset();
        begin();
        order = finish("讀不到的檔案", true);
        c.expect(order == std::vector<int>({0, 3}) && listed(app.image_files) == "b.png、d.png" && app.notice && contains(*app.notice, "c-broken.png"),
                 "讀不到的檔案：解回來的是第 " + text(order) + " 張（預期 1、4），序列剩 " + listed(app.image_files) + "，訊息「" + app.notice.value_or("無") + "」");
        c.info("讀不到的兩個檔案從序列裡拿掉，其餘兩張照送");
    } else {
        c.expect(false, "讀不到的檔案：排在最前面的壞檔沒有在預覽時被拿掉（序列 " + std::to_string(app.image_files.size()) + " 個，訊息「" + app.notice.value_or("無") + "」）");
    }
    // 都讀不到：序列變成空的、預覽的地方說明、不能發射；硬要發射也不會按下 PTT
    const std::string broken = folder + "/broken";
    SDL_CreateDirectory(broken.c_str());
    write_text(broken + "/x.png", "壞掉的圖片");
    write_text(broken + "/y.jpg", "壞掉的圖片");
    app.notice.reset();
    c.expect(app.open_images({broken}, false) == 2, "都讀不到：一開始不是兩個檔案");
    c.expect(rig.wait(10, [&] { return app.image_files.empty(); }) && app.source_message.has_value() && !app.can_transmit() && app.notice.has_value(), "都讀不到：序列應該變成空的，並說明原因");
    rig.ptt->take();
    app.start_transmit();
    c.expect(rig.wait(10, [&] { return app.tx_phase == App::TxPhase::idle; }) && rig.ptt->take().empty() && rig.sink->drain().empty(), "沒有圖片可以送的時候不能按下 PTT、不能送出聲音");
    // 選的東西裡沒有圖片：維持原來那一批，在底列說明
    app.notice.reset();
    c.expect(app.open_images({folder}, false) == 4 && app.open_images({broken + "/沒有.txt"}, false) == 0 && app.image_files.size() == 4 && app.notice.has_value(), "選的東西裡沒有圖片：要維持原來那一批並說明");
    app.notice.reset();
    App::trace = previous_trace;

    // 9. 上次選的那一批：設定裡記著路徑，下次啟動時自動帶回來（已經不在的檔案略過）。
    //    NBTV_NO_DEVICES：照平常的方式啟動，但不開音訊輸入與鏡頭
    {
        const bool had = std::getenv("NBTV_NO_DEVICES") != nullptr;
        SDL_setenv_unsafe("NBTV_NO_DEVICES", "1", 1);
        Settings remembered = Settings::load("");
        remembered.source_kind = SourceKind::images;
        for (const std::string& name : file_names) remembered.image_paths.push_back(folder + "/" + name);
        remembered.image_paths.push_back(folder + "/不見了.png");
        App again(std::move(remembered), true);
        again.start();
        c.expect(listed(again.image_files) == listed(file_names) && demo::wait_until(&again, 10, [&] { return again.can_transmit(); }),
                 "啟動時沒有把上次選的圖片帶回來（" + std::to_string(again.image_files.size()) + " 張）");
        again.shutdown();
        if (!had) SDL_unsetenv_unsafe("NBTV_NO_DEVICES");
        // 自己選的那一批會記進設定；程式自己帶回來的、測試給的不會
        Rig chooser(12);
        chooser.app->open_images({folder}, true);
        c.expect(chooser.app->settings.image_paths.size() == 4 && file_part(chooser.app->settings.image_paths[2]) == "pic10.png", "選的那一批應該記進設定");
        c.info("上次選的四張啟動時自動帶回來");
    }

    // 10. 拖進視窗的檔案：資料夾或好幾張圖片是圖片序列；一張圖片照舊當成在「影片檔」那裡選了它，來源已經是圖片序列時才算序列
    {
        Rig drop(12);
        App& target = *drop.app;
        target.open_dropped({folder});
        c.expect(target.settings.source_kind == SourceKind::images && target.image_files.size() == 4 && target.settings.image_paths.size() == 4, "拖進資料夾：應該變成圖片序列");
        target.open_dropped({folder + "/" + file_names[3]});
        c.expect(target.settings.source_kind == SourceKind::images && listed(target.image_files) == "pic11.png", "來源是圖片序列時拖進一張圖片：序列換成那一張");
        target.set_source_kind(SourceKind::camera);
        target.open_dropped({folder + "/" + file_names[2], folder + "/" + file_names[0]});
        c.expect(target.settings.source_kind == SourceKind::images && listed(target.image_files) == "pic2.png、pic10.png", "拖進兩張圖片：應該變成圖片序列，順序照檔名");
        target.set_source_kind(SourceKind::camera);
        target.open_dropped({folder + "/" + file_names[1]});
        c.expect(target.settings.source_kind == SourceKind::video && drop.wait(10, [&] { return target.video_name.has_value(); }) && target.video_is_image && target.video_name == std::optional<std::string>("pic3.png"),
                 "來源不是圖片序列時拖進一張圖片：照舊當成在「影片檔」那裡選了它");
        c.expect(listed(target.image_files) == "pic2.png、pic10.png", "換成影片檔之後，原來那一批圖片還在");
        // 拖進一個沒有圖片的資料夾：來源不動，在底列說明
        const std::string empty = folder + "/empty";
        SDL_CreateDirectory(empty.c_str());
        target.notice.reset();
        target.open_dropped({empty});
        c.expect(target.settings.source_kind == SourceKind::video && target.notice.has_value() && target.video_name == std::optional<std::string>("pic3.png") && target.image_files.size() == 2,
                 "拖進沒有圖片的資料夾：來源與原來選的東西都不應該動，並說明原因");
        target.shutdown();
    }
}

// ---------------------------------------------------------------- 給 FM 用的大畫面（192×144）

/// 一張灰底（128）的畫面印上畫布的字之後，字帶裡的字有多少：墨量（每個像素被白字蓋住幾成，全部加起來）
/// 與最左、最右有墨的那一行。字帶裡沒有字的地方是壓暗的灰（49），字是白的。
struct Ink {
    double amount = 0;
    int left = -1, right = -1;
};
Ink canvas_ink(const Picture& stamped, int first_row, int last_row) {
    Ink ink;
    const int dark = 49;   // 128 ×（1 − 0.62）
    for (int y = std::max(0, first_row); y < std::min(stamped.height(), last_row); ++y) {
        for (int x = 0; x < stamped.width(); ++x) {
            const int value = stamped.rgb[(static_cast<std::size_t>(y) * static_cast<std::size_t>(stamped.width()) + static_cast<std::size_t>(x)) * 3];
            if (value <= dark) continue;
            ink.amount += static_cast<double>(value - dark) / (255 - dark);
            if (value > dark + 60) {
                ink.left = ink.left < 0 ? x : std::min(ink.left, x);
                ink.right = std::max(ink.right, x);
            }
        }
    }
    return ink;
}

/// 一張相鄰的像素都不一樣的畫面：每隔一個像素調暗。內附的測試圖放大兩倍之後每 2×2 個像素是同一個顏色，
/// 看不出一張 192×144 的畫面有沒有被當成 96×72 處理；加上這層格紋就看得出來。
Picture checkered(const Picture& picture) {
    Picture out = picture;
    for (int y = 0; y < out.height(); ++y) {
        for (int x = (y + 1) % 2; x < out.width(); x += 2) {
            std::uint8_t* pixel = out.rgb.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(out.width()) + static_cast<std::size_t>(x)) * 3;
            for (int k = 0; k < 3; ++k) pixel[k] = static_cast<std::uint8_t>(pixel[k] * 5 / 8);
        }
    }
    return out;
}

/// 模式 15：給 VHF／UHF 的 FM 語音通道用的大畫面（192×144）。畫面的大小跟著模式走的每一段都要對：
///   * 模式表：模式 15 的畫面是 192×144，模式 11–14 是 96×72；它的幀和模式 11 相同，用的卻是另一個模型（只差在畫面的大小）
///   * 編碼器只收目前這個模式的大小
///   * 來源畫面縮成 192×144；兩種大小之間互換
///   * 字印在 192×144 的畫面上：字帶佔的比例和 96×72 的相同，字是照兩倍的字級重新畫的
///   * 收到的 192×144 畫面進了「最近收到」，存成圖檔也是 192×144、像素相同
///   * 整個發射流程（app 的狀態物件、模擬的音訊輸出、記錄用的 PTT）：選了模式 15，預覽就是 192×144；
///     送出去的幀解回來是模式 15、192×144，而且就是預覽的樣子；換回模式 11，預覽變回 96×72
void test_large_picture(Check& c, const std::string& work) {
    const ModeInfo* mode = modes::find(15);
    if (mode == nullptr) return c.expect(false, "app 裡沒有模式 15（少了它的權重檔）");
    const PictureSize large = mode->picture;
    c.expect(large == PictureSize{192, 144} && mode->large_picture() && !mode->pilot_free(), "模式 15 的畫面是 " + large.text());
    for (const int id : {11, 12, 13, 14}) {
        const ModeInfo* standard = modes::find(id);
        c.expect(standard != nullptr && standard->picture == kStandardPicture && !standard->large_picture() && !standard->pilot_free(), "模式 " + std::to_string(id) + " 的畫面應該是 96×72、有導頻");
    }
    c.expect(mode->label() == "模式 15 · FM 大畫面" && mode->menu_detail() == "FM 大畫面" && mode->content_text() == "192×144" && contains(mode->summary(), "192×144") && contains(mode->summary(), mode->model_name),
             "說明是「" + mode->label() + "」「" + mode->content_text() + "」「" + mode->summary() + "」");
    if (const ModeInfo* eleven = modes::find(11)) {
        c.expect(eleven->learned_values == mode->learned_values && eleven->learned_width == mode->learned_width && std::fabs(eleven->frame_seconds - mode->frame_seconds) < 1e-9 &&
                     eleven->model_name != mode->model_name,
                 "模式 15 的幀應該和模式 11 相同、模型不同（模式 11 用 " + eleven->model_name + "，模式 15 用 " + mode->model_name + "）");
    }
    const Picture small = picture_or_gray("coffee"), big = picture_or_gray("coffee", large);
    const Picture other = picture_or_gray("rocket"), other_big = picture_or_gray("rocket", large);
    bool doubled = big.size == large && big.rgb.size() == static_cast<std::size_t>(large.rgb_bytes());
    for (int y = 0; y < large.height && doubled; y += 7) {
        for (int x = 0; x < large.width && doubled; x += 5) {
            doubled = std::equal(big.rgb.begin() + (static_cast<std::ptrdiff_t>(y) * large.width + x) * 3, big.rgb.begin() + (static_cast<std::ptrdiff_t>(y) * large.width + x) * 3 + 3,
                                 small.rgb.begin() + (static_cast<std::ptrdiff_t>(y / 2) * kImageWidth + x / 2) * 3);
        }
    }
    c.expect(doubled, "測試圖放大成 192×144 應該是每個像素重複 2×2");

    // ---- 編碼器只收目前這個模式的大小
    {
        CoreTransmitter tx;
        tx.set_callsign("N0CALL");
        c.expect(tx.set_mode(15) && tx.picture_size() == large && !tx.encode(small).has_value(), "模式 15 收下了 96×72 的畫面");
        c.expect(tx.set_mode(11) && tx.picture_size() == kStandardPicture && !tx.encode(big).has_value(), "模式 11 收下了 192×144 的畫面");
        c.expect(!tx.set_mode(99) && tx.picture_size() == kStandardPicture, "換到不存在的模式之後，畫面的大小變了");
        // 大小不對而被拒絕的那幾次不算數：接著編出來的還是第 0 幀
        const std::optional<EncodedFrame> first = tx.encode(small);
        c.expect(first && first->sequence == 0 && first->mode_id == 11 && first->preview && first->preview->size == kStandardPicture, "被拒絕的畫面不應該動到發射機的狀態");
    }

    // ---- 縮放：任意大小 → 192×144；兩種大小之間互換
    {
        const auto pixel = [](const Picture& picture, int x, int y) { return picture.rgb[(static_cast<std::size_t>(y) * static_cast<std::size_t>(picture.width()) + static_cast<std::size_t>(x)) * 3]; };
        SourceFrame same;   // 來源剛好是 192×144：原樣
        same.width = large.width;
        same.height = large.height;
        same.rgb = big.rgb;
        c.expect(demo::psnr(scale_frame(same, ScaleMode::fill, large), big) > 60 && demo::psnr(scale_frame(same, ScaleMode::fit, large), big) > 60, "192×144 的來源縮成 192×144 應該原樣");
        // 來源是 384×288（測試圖每個像素重複 4×4）：縮成 192×144 是放大兩倍的那一張，縮成 96×72 是原來那一張
        const Picture quad = replicate_picture(small, PictureSize{kImageWidth * 4, kImageHeight * 4});
        SourceFrame four;
        four.width = quad.width();
        four.height = quad.height();
        four.rgb = quad.rgb;
        const Picture to_large = scale_frame(four, ScaleMode::fill, large), to_small = scale_frame(four, ScaleMode::fill);
        c.expect(to_large.size == large && demo::psnr(to_large, big) > 60 && to_small.size == kStandardPicture && demo::psnr(to_small, small) > 60, "384×288 的來源縮成兩種大小，應該各自就是那個大小的測試圖");
        // 16:9 的白色畫面：填滿時整張都是白的，完整時上下補黑（192×144 裡上下各 18 列）
        SourceFrame wide;
        wide.width = 320;
        wide.height = 180;
        wide.rgb.assign(static_cast<std::size_t>(wide.width) * wide.height * 3, 255);
        const Picture filled = scale_frame(wide, ScaleMode::fill, large), fitted = scale_frame(wide, ScaleMode::fit, large);
        c.expect(filled.size == large && pixel(filled, 96, 0) == 255 && pixel(filled, 96, 143) == 255 && pixel(filled, 0, 72) == 255 && pixel(filled, 191, 72) == 255, "192×144 填滿：16:9 的畫面要蓋滿整張");
        c.expect(pixel(fitted, 96, 0) == 0 && pixel(fitted, 96, 17) == 0 && pixel(fitted, 96, 18) == 255 && pixel(fitted, 96, 125) == 255 && pixel(fitted, 96, 126) == 0 && pixel(fitted, 96, 143) == 0 &&
                     pixel(fitted, 0, 72) == 255 && pixel(fitted, 191, 72) == 255,
                 "192×144 完整：16:9 的畫面上下各補 18 列黑、左右到邊");
        const Picture up = resize_picture(small, large), down = resize_picture(big, kStandardPicture);
        c.expect(up.size == large && down.size == kStandardPicture && demo::psnr(down, small) > 60, "192×144 的畫面換成 96×72 應該就是原來那一張（PSNR " + number(demo::psnr(down, small), 1) + "）");
        // 96×72 放大成 192×144 是內插的，縮回來不會逐位元相同（量到約 29 dB）；換成別張圖的話差得很遠（約 9 dB）
        const double back = demo::psnr(resize_picture(up, kStandardPicture), small), wrong = demo::psnr(resize_picture(up, kStandardPicture), other);
        c.expect(back > 25 && back > wrong + 10, "96×72 放大成 192×144 再縮回來：和原圖 " + number(back, 1) + " dB，和另一張圖 " + number(wrong, 1) + " dB");
        c.expect(resize_picture(small, kStandardPicture).rgb == small.rgb && resize_picture(big, large).rgb == big.rgb, "已經是那個大小的畫面要原樣回傳");
        c.expect(demo::psnr(small, big) == 0, "大小不一樣的兩張畫面不能拿來比");
    }

    // ---- 畫布：192×144 的字帶是 96×72 的兩倍高（佔畫面的比例相同），字帶以外一個位元組都不動
    CanvasLayer::set_fonts(find_fonts(i18n::language()).bold);
    const bool fonts = CanvasLayer::has_fonts();
    if (fonts) {
        const CanvasStyle style{"CQ N0CALL", CanvasPosition::bottom};
        const std::shared_ptr<const CanvasLayer> small_layer = CanvasLayer::make(style), layer = CanvasLayer::make(style, large);
        c.expect(small_layer != nullptr && layer != nullptr, "做不出 192×144 的圖層");
        if (small_layer && layer) {
            c.expect(layer->size() == large && small_layer->size() == kStandardPicture && layer->lines() == small_layer->lines() && layer->font_size() == small_layer->font_size() &&
                         layer->first_row() == 2 * small_layer->first_row() && layer->last_row() == 2 * small_layer->last_row() && layer->last_row() == large.height,
                     "192×144 的字帶在第 " + std::to_string(layer->first_row()) + "–" + std::to_string(layer->last_row() - 1) + " 列（96×72 的是 " + std::to_string(small_layer->first_row()) + "–" +
                         std::to_string(small_layer->last_row() - 1) + "）");
            const Picture gray(large, 128), small_gray(kStandardPicture, 128);
            const Picture stamped = layer->apply(gray), small_stamped = small_layer->apply(small_gray);
            bool outside_untouched = stamped.size == large;
            for (std::size_t i = 0; outside_untouched && i < static_cast<std::size_t>(layer->first_row()) * static_cast<std::size_t>(large.width) * 3; ++i) outside_untouched = stamped.rgb[i] == 128;
            c.expect(outside_untouched, "192×144：字帶以外的畫面被改了");
            // 字是照兩倍的字級重新畫的（不是把 96×72 的點陣放大，也不是照原來的字級畫在角落）：墨量大約四倍，左右的範圍是兩倍
            const Ink ink = canvas_ink(stamped, layer->first_row(), layer->last_row()), small_ink = canvas_ink(small_stamped, small_layer->first_row(), small_layer->last_row());
            const double ratio = small_ink.amount > 0 ? ink.amount / small_ink.amount : 0;
            c.expect(small_ink.amount > 60 && ratio > 3.4 && ratio < 4.6, "192×144 的字的墨量是 96×72 的 " + number(ratio, 2) + " 倍（預期約 4 倍；96×72 的是 " + number(small_ink.amount, 0) + "）");
            c.expect(small_ink.left >= 0 && std::abs(ink.left - 2 * small_ink.left) <= 4 && std::abs(ink.right - 2 * small_ink.right) <= 4,
                     "192×144 的字在第 " + std::to_string(ink.left) + "–" + std::to_string(ink.right) + " 行，96×72 的在第 " + std::to_string(small_ink.left) + "–" + std::to_string(small_ink.right) + " 行（應該是兩倍）");
            // 大小不對的畫面原樣回傳，不會印歪
            c.expect(layer->apply(small).rgb == small.rgb && small_layer->apply(big).rgb == big.rgb, "圖層印到了大小不對的畫面上");
            c.info("畫布：192×144 的字帶 " + std::to_string(layer->last_row() - layer->first_row()) + " 列（96×72 的是 " + std::to_string(small_layer->last_row() - small_layer->first_row()) + " 列），墨量 " +
                   number(ratio, 2) + " 倍");
        }
        const std::shared_ptr<const CanvasLayer> top = CanvasLayer::make(CanvasStyle{"CQ N0CALL", CanvasPosition::top}, large);
        c.expect(top && top->first_row() == 0 && top->last_row() > 16 && top->last_row() < large.height / 2, "192×144：印在上緣");
        c.expect(CanvasLayer::make(style, PictureSize{100, 80}) == nullptr && CanvasLayer::make(style, PictureSize{192, 100}) == nullptr, "不是 96×72 整數倍的畫面不能印字");
    } else {
        c.info("找不到字型，畫布的部分沒有測");
    }

    // ---- 收到的 192×144 畫面：進「最近收到」，存成圖檔也是 192×144、像素相同
    {
        CoreTransmitter tx;
        tx.set_mode(15);
        tx.set_callsign("N0CALL");
        std::vector<float> audio = demo::silence(0.3);
        const std::optional<EncodedFrame> frame = tx.encode(big);
        if (frame) audio.insert(audio.end(), frame->samples.begin(), frame->samples.end());
        const std::vector<float> tail = tx.finish();
        audio.insert(audio.end(), tail.begin(), tail.end());
        App history(Settings::load(""), false);
        for (const DecodedFrame& decoded : decode(audio)) history.add(decoded, snapshot::time_today(10, 0, 0));
        const App::ReceivedFrame* shown = history.displayed_frame();
        c.expect(shown != nullptr && shown->mode_id == 15 && shown->callsign == "N0CALL" && shown->picture && shown->picture->size == large && history.last_result == App::LastResult::ok,
                 "模式 15 的幀沒有進「最近收到」，或大小不是 192×144");
        if (shown != nullptr && shown->picture) {
            if (frame && frame->preview) c.expect(demo::psnr(*shown->picture, *frame->preview) > 30, "收到的 192×144 畫面應該和發射端的預覽幾乎一樣");
            const std::string png = work + "/大畫面 large.png";
            history.save_displayed_frame(png);
            const SourceFramePtr saved = load_image_file(png);
            c.expect(saved && saved->width == large.width && saved->height == large.height && saved->rgb == shown->picture->rgb && !history.notice.has_value(),
                     "存出來的 PNG 應該是 192×144，而且和收到的畫面一模一樣" + (saved ? "（存成 " + std::to_string(saved->width) + "×" + std::to_string(saved->height) + "）" : std::string("（讀不回來）")));
        }
    }

    // ---- 整個發射流程
    Rig rig(15);
    App& app = *rig.app;
    // 來源是 384×288（測試圖每個像素重複 4×4）：縮成 192×144 剛好是放大兩倍的那一張，縮成 96×72 是原來那一張
    rig.set_still(replicate_picture(other, PictureSize{kImageWidth * 4, kImageHeight * 4}));
    c.expect(rig.wait(5, [&] { return app.source_preview != nullptr && app.source_preview->size == large && app.can_transmit(); }), "選了模式 15，預覽卻不是 192×144");
    c.expect(app.tx_picture_size() == large, "送出的大小是 " + app.tx_picture_size().text());
    if (app.source_preview) c.expect(demo::psnr(*app.source_preview, other_big) > 45, "預覽應該是來源縮成 192×144 的樣子");
    Picture expected = other_big;
    if (fonts) {
        // 畫布開著：預覽上的字是照 192×144 印的
        app.settings.canvas_text = "CQ TEST";
        app.set_canvas_enabled(true);
        expected = app.apply_canvas(other_big);
        c.expect(expected.size == large && demo::psnr(expected, other_big) < 40, "畫布打開時 192×144 的畫面上要有字");
        c.expect(rig.wait(5, [&] { return app.source_preview != nullptr && app.source_preview->size == large && demo::psnr(*app.source_preview, expected) > 45; }), "打開畫布之後，預覽不是印好字的 192×144");
    }
    app.start_transmit();
    c.expect(rig.wait(40, [&] { return app.tx_frames_sent >= 1 || app.tx_phase == App::TxPhase::idle; }) && app.tx_phase != App::TxPhase::idle, "模式 15 沒有送出畫面：" + app.notice.value_or(""));
    c.expect(app.tx_preview != nullptr && app.tx_preview->size == large && app.tx_mode_id == 15 && app.tx_picture_size() == large, "發射中的預覽不是 192×144");
    app.stop_transmit();
    c.expect(rig.wait_idle(20), "要回到待機");
    c.expect(rig.ptt->keys() == std::vector<bool>({true, false}) && !app.notice.has_value(), "模式 15 的發射要正常結束：" + app.notice.value_or(""));
    const std::vector<DecodedFrame> frames = decode(rig.sink->take());
    c.expect(!frames.empty() && static_cast<int>(frames.size()) == app.tx_frames_sent, "送出 " + std::to_string(app.tx_frames_sent) + " 張，解回來 " + std::to_string(frames.size()) + " 張");
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const DecodedFrame& frame = frames[i];
        c.expect(frame.decoded && frame.header_ok && frame.callsign == "BX4ACP" && frame.mode_id == 15 && frame.picture && frame.picture->size == large,
                 "送出去的第 " + std::to_string(i + 1) + " 張不是模式 15、192×144" + (frame.picture ? "（" + frame.picture->size.text() + "）" : std::string()));
    }
    if (!frames.empty() && frames[0].picture) {
        // 編碼有損失，和預覽不會完全一樣；但要比沒印字的、比另一張圖都像
        const double own = demo::psnr(*frames[0].picture, expected), plain = demo::psnr(*frames[0].picture, other_big), wrong = demo::psnr(*frames[0].picture, big);
        c.expect(own > 20 && own > wrong + 5 && (!fonts || own > plain), "送出去的第一張解回來：和預覽 " + number(own, 1) + " dB、和沒印字的 " + number(plain, 1) + " dB、和另一張圖 " + number(wrong, 1) + " dB");
        c.info("發射：送出 " + std::to_string(frames.size()) + " 張都是模式 15、192×144，第一張解回來和預覽 " + number(own, 1) + " dB（和沒印字的 " + number(plain, 1) + " dB）");
    }
    // 換回模式 11：預覽變回 96×72，字也照 96×72 重新印
    app.settings.tx_mode_id = 11;
    c.expect(rig.wait(5, [&] { return app.source_preview != nullptr && app.source_preview->size == kStandardPicture; }) && app.tx_picture_size() == kStandardPicture, "換回模式 11 之後預覽沒有變回 96×72");
    c.expect(rig.wait(5, [&] { return app.source_preview != nullptr && demo::psnr(*app.source_preview, app.apply_canvas(other)) > 45; }), "換回模式 11 之後，預覽應該是來源縮成 96×72、字照 96×72 印的樣子");
}

/// 模式 5、6、7：給 FM 用的大畫面，幀裡沒有導頻（同樣的時間多送 2 成的資料）。
///   * 模式表：三個都是 192×144、沒有導頻，每張 2.29、2.88、4.43 秒；模式 5 和 15 用的是同一個模型
///   * 選單：排在模式 15 後面自成一組，由快到慢；各處的說明寫得出它是哪一種
///   * 一幀接一幀地送，中間換模式（15 → 5 → 7，最後換回畫面是 96×72 的模式 12）：每一幀都要收到，模式與畫面都對
///     （核心的收發在「每個模式的收發」那一項每個模式各跑過一次；這裡看的是連續發射中換成另一種幀、另一種畫面大小）
///   * 收到的這一串進了「最近收到」，是同一段（存成影片時一起存），裡面的畫面大小不只一種
void test_pilot_free(Check& c) {
    struct Expected {
        int id;
        double seconds;
        const char* tier;
    };
    const Expected expected[] = {{4, 1.013, "快速"}, {5, 2.293, "標準"}, {6, 2.880, "較細"}, {7, 4.427, "細緻"}};
    const PictureSize large{192, 144};
    bool complete = true;
    std::string details;
    for (const Expected& item : expected) {
        const ModeInfo* mode = modes::find(item.id);
        if (mode == nullptr) {
            c.expect(false, "app 裡沒有模式 " + std::to_string(item.id) + "（少了它的權重檔）");
            complete = false;
            continue;
        }
        c.expect(mode->pilot_free() && mode->large_picture() && mode->picture == large, "模式 " + std::to_string(item.id) + " 不是沒有導頻的大畫面");
        c.expect(std::fabs(mode->frame_seconds - item.seconds) < 0.001, "模式 " + std::to_string(item.id) + " 每張 " + number(mode->frame_seconds, 3) + " 秒，預期 " + number(item.seconds, 3));
        c.expect(mode->label() == "模式 " + std::to_string(item.id) + " · FM 無導頻" && mode->menu_detail() == item.tier && mode->content_text() == "192×144" && contains(mode->summary(), "沒有導頻") &&
                     contains(mode->summary(), "192×144") && contains(mode->summary(), mode->model_name),
                 "模式 " + std::to_string(item.id) + " 的說明是「" + mode->label() + "」「" + mode->menu_detail() + "」「" + mode->content_text() + "」「" + mode->summary() + "」");
        details += (details.empty() ? "" : "；") + mode->label() + "：" + mode->seconds_text() + "、" + mode->menu_detail() + "、模型 " + mode->model_name;
    }
    // 有導頻的模式都不能被當成這一類
    for (const int id : {8, 9, 10, 11, 12, 13, 14, 15}) {
        if (const ModeInfo* mode = modes::find(id)) c.expect(!mode->pilot_free(), "模式 " + std::to_string(id) + " 被當成沒有導頻的");
    }
    const ModeInfo* five = modes::find(5);
    const ModeInfo* fifteen = modes::find(15);
    if (five != nullptr && fifteen != nullptr) {
        c.expect(five->model_name == fifteen->model_name && five->learned_values == fifteen->learned_values, "模式 5 和 15 用的應該是同一個模型（" + five->model_name + "、" + fifteen->model_name + "）");
        c.expect(five->frame_seconds < fifteen->frame_seconds, "模式 5 應該比模式 15 快");
    }
    if (!complete || fifteen == nullptr || modes::find(12) == nullptr) return;
    c.info(details);

    // 連續發射中換模式：15（有導頻）→ 5 → 7（都沒有導頻）→ 12（有導頻，畫面是 96×72），各兩幀，中間沒有空檔
    CoreTransmitter tx;
    tx.set_callsign("n0call");
    std::vector<float> audio = demo::silence(0.3);
    struct Sent {
        int mode_id;
        PicturePtr preview;
    };
    std::vector<Sent> sent;
    for (const int id : {15, 5, 7, 12}) {
        const ModeInfo* mode = modes::find(id);
        c.expect(tx.set_mode(id) && tx.picture_size() == mode->picture, "模式 " + std::to_string(id) + " 設定不了");
        for (const char* name : {"coffee", "rocket"}) {
            const std::optional<EncodedFrame> frame = tx.encode(picture_or_gray(name, mode->picture));
            if (!frame) {
                c.expect(false, "模式 " + std::to_string(id) + " 編碼失敗");
                continue;
            }
            audio.insert(audio.end(), frame->samples.begin(), frame->samples.end());
            sent.push_back({id, frame->preview});
        }
    }
    const std::vector<float> tail = tx.finish();
    audio.insert(audio.end(), tail.begin(), tail.end());
    const std::vector<DecodedFrame> got = decode(audio);
    std::string sent_ids, got_ids;
    for (const Sent& frame : sent) sent_ids += std::to_string(frame.mode_id) + " ";
    for (const DecodedFrame& frame : got) got_ids += std::to_string(frame.mode_id) + (frame.decoded ? " " : "✗ ");
    c.expect(got.size() == sent.size() && got_ids == sent_ids, "送的是模式 " + sent_ids + "，收到的是 " + got_ids);
    double worst = 99;
    for (std::size_t i = 0; i < got.size() && i < sent.size(); ++i) {
        const DecodedFrame& frame = got[i];
        const ModeInfo* mode = modes::find(sent[i].mode_id);
        const bool ok = frame.decoded && frame.header_ok && frame.callsign == "N0CALL" && frame.mode_id == sent[i].mode_id && frame.sequence == static_cast<int>(i) && frame.picture &&
                        frame.picture->size == mode->picture;
        c.expect(ok, "第 " + std::to_string(i + 1) + " 幀（模式 " + std::to_string(sent[i].mode_id) + "）的內容不對" + (frame.picture ? "：畫面 " + frame.picture->size.text() : std::string("：沒有畫面")) +
                         "、幀序號 " + std::to_string(frame.sequence));
        if (ok && sent[i].preview) {
            const double same = demo::psnr(*frame.picture, *sent[i].preview);
            worst = std::min(worst, same);
            c.expect(same > 30, "第 " + std::to_string(i + 1) + " 幀（模式 " + std::to_string(sent[i].mode_id) + "）：收到的應該和發射端的預覽幾乎一樣，PSNR " + number(same, 1));
        }
    }
    c.info("連續送模式 " + sent_ids + "：收到 " + std::to_string(got.size()) + "/" + std::to_string(sent.size()) + " 張，和各自的預覽最少 " + number(worst, 1) + " dB");

    // 收到的這一串進了「最近收到」：一張接一張、同一個呼號，是同一段；裡面有兩種畫面大小
    App app(Settings::load(""), false);
    double time = snapshot::time_today(10, 0, 0);
    for (const DecodedFrame& frame : got) {
        const ModeInfo* mode = modes::find(frame.mode_id);
        time += mode != nullptr ? mode->frame_seconds : 1.0;
        app.add(frame, time);
    }
    const std::vector<App::ReceivedFrame> sequence = app.displayed_sequence();
    bool has_large = false, has_standard = false;
    for (const App::ReceivedFrame& frame : sequence) {
        if (!frame.picture) continue;
        has_large = has_large || frame.picture->size == large;
        has_standard = has_standard || frame.picture->size == kStandardPicture;
    }
    c.expect(app.history.size() == sent.size() && sequence.size() == sent.size() && has_large && has_standard, "換了模式的這一串應該是同一段（" + std::to_string(sequence.size()) + "／" + std::to_string(sent.size()) + " 張），裡面有兩種畫面大小");
    const App::VideoTimeline timeline = App::video_timeline(sequence, true);
    const ModeInfo* last = modes::find(12);
    c.expect(timeline.pictures.size() == sequence.size() && std::fabs(timeline.last_hold - std::max(1.0, last->frame_seconds)) < 1e-6, "影片的時間軸：最後一張停留它那個模式一張的長度");
}

/// 模式 3、4：沒有導頻的幀裡快的兩個，用的都是加寬的模型。
///   * 模式表與說明：模式 3 的畫面是 96×72、每張 0.667 秒（和模式 14 一樣長）；模式 4 是 192×144、每張 1.013 秒
///   * 預覽另外解：只有模式 4 要（解一張比半幀還久）。另外解出來的和編碼時順便解的逐位元組相同
///   * 一幀接一幀地送，中間換模式與畫面大小（14 → 3 → 4 → 3）：每一幀都要收到，模式與大小都對
///   * 整個發射流程用模式 4（模擬的輸出照實際的時間取走取樣、記錄用的 PTT）：連續送幾張，聲音中途不能斷
///     （準備一張要比一幀快：預覽的解碼不能擋住編碼）；發射中看得到 192×144 的預覽，而且就是其中一張解回來的樣子。
///     這台電腦光是編一張就超過一幀的六成時（很慢的電腦、CI 的虛擬機、開著偵錯工具的版本），連續發射本來就可能接不上：
///     那就只看流程走得完、畫面解得回來，不檢查聲音有沒有斷
/// 整項把推論限制成一條執行緒（核心平常會分給幾條執行緒一起算）：等於一台核心少的電腦。
/// 開發用的 Mac 上八條執行緒算一張模式 4 只要 0.2 秒，預覽分不分開都接得上，那樣就測不出這一項要看的東西。
void test_fast_fm(Check& c) {
    const ModeInfo* three = modes::find(3);
    const ModeInfo* four = modes::find(4);
    const ModeInfo* fourteen = modes::find(14);
    if (three == nullptr || four == nullptr || fourteen == nullptr) {
        c.expect(false, "app 裡沒有模式 3、4 或 14（少了權重檔）");
        return;
    }
    nbtv_set_inference_threads(1);
    struct RestoreThreads {
        ~RestoreThreads() { nbtv_set_inference_threads(0); }   // 0：回到預設
    } restore_threads;
    const PictureSize large{192, 144};
    // 模式表與說明
    c.expect(three->pilot_free() && !three->large_picture() && three->picture == kStandardPicture, "模式 3 不是 96×72、沒有導頻的");
    c.expect(std::fabs(three->frame_seconds - 0.667) < 0.001 && three->frame_symbols == fourteen->frame_symbols,
             "模式 3 每張 " + number(three->frame_seconds, 3) + " 秒、" + std::to_string(three->frame_symbols) + " 個符號（模式 14 是 " + std::to_string(fourteen->frame_symbols) + " 個）");
    c.expect(three->learned_values == 1728 && three->large_model, "模式 3 的模型是 " + std::to_string(three->learned_values) + " 個值" + (three->large_model ? "" : "、不是加寬的"));
    c.expect(three->label() == "模式 3 · FM 無導頻" && three->menu_detail() == "快速" && three->content_text() == "大型網路" && contains(three->summary(), "沒有導頻") &&
                 !contains(three->summary(), "大畫面") && contains(three->summary(), three->model_name),
             "模式 3 的說明是「" + three->label() + "」「" + three->menu_detail() + "」「" + three->content_text() + "」「" + three->summary() + "」");
    c.expect(four->pilot_free() && four->picture == large && std::fabs(four->frame_seconds - 1.013) < 0.001 && four->learned_values == 3024 && four->large_model,
             "模式 4 是 " + four->picture.text() + "、每張 " + number(four->frame_seconds, 3) + " 秒、" + std::to_string(four->learned_values) + " 個值");
    c.expect(three->model_name != four->model_name && three->model_name != fourteen->model_name, "模式 3、4、14 用的模型有重複的");
    std::string apart;
    for (const ModeInfo& mode : modes::all()) {
        if (mode.preview_apart()) apart += std::to_string(mode.id) + " ";
    }
    c.expect(apart == "4 2 ", "預覽另外解的模式是「" + apart + "」，應該是模式 4 與 2");
    c.info(three->label() + "：" + three->seconds_text() + "、模型 " + three->model_name + "；" + four->label() + "：" + four->seconds_text() + "、模型 " + four->model_name);

    // 連續發射中換模式與畫面大小；模式 4 的預覽另外解
    double encode_seconds = 0;   // 這台電腦編一張模式 4 要多久
    {
        CoreTransmitter tx, reference;
        tx.set_callsign("n0call");
        reference.set_callsign("n0call");
        std::vector<float> audio = demo::silence(0.3);
        std::vector<int> sent;
        for (const int id : {14, 3, 4, 3}) {
            const ModeInfo* mode = modes::find(id);
            c.expect(tx.set_mode(id) && tx.picture_size() == mode->picture, "模式 " + std::to_string(id) + " 設定不了");
            const Picture picture = picture_or_gray("coffee", mode->picture);
            const double began = uptime_seconds();
            const std::optional<EncodedFrame> frame = tx.encode(picture, id == 4);
            if (!frame) {
                c.expect(false, "模式 " + std::to_string(id) + " 編碼失敗");
                continue;
            }
            if (id == 4) encode_seconds = uptime_seconds() - began;
            audio.insert(audio.end(), frame->samples.begin(), frame->samples.end());
            sent.push_back(id);
            if (id == 4) {
                c.expect(frame->preview == nullptr && static_cast<int>(frame->values.size()) == four->learned_values, "模式 4 編碼時還是解了預覽，或沒有給通道值");
                reference.set_mode(4);
                const std::optional<EncodedFrame> together = reference.encode(picture);
                const PicturePtr alone = preview_from_values(frame->values, 4);
                c.expect(alone && together && together->preview && alone->size == large && alone->rgb == together->preview->rgb, "模式 4 另外解的預覽和編碼時順便解的不一樣");
                std::vector<float> fewer = frame->values;
                fewer.pop_back();
                c.expect(preview_from_values(fewer, 4) == nullptr && preview_from_values(frame->values, 5) == nullptr, "通道值的個數對不上，還是解出了預覽");
            } else {
                c.expect(frame->preview != nullptr && frame->preview->size == mode->picture && frame->values.empty(), "模式 " + std::to_string(id) + " 的預覽不對");
            }
        }
        const std::vector<float> tail = tx.finish();
        audio.insert(audio.end(), tail.begin(), tail.end());
        const std::vector<DecodedFrame> got = decode(audio);
        std::string sent_ids, got_ids;
        for (const int id : sent) sent_ids += std::to_string(id) + " ";
        for (const DecodedFrame& frame : got) got_ids += std::to_string(frame.mode_id) + (frame.decoded ? " " : "✗ ");
        c.expect(got.size() == sent.size() && got_ids == sent_ids, "送的是模式 " + sent_ids + "，收到的是 " + got_ids);
        for (std::size_t i = 0; i < got.size() && i < sent.size(); ++i) {
            const ModeInfo* mode = modes::find(sent[i]);
            c.expect(got[i].decoded && got[i].header_ok && got[i].callsign == "N0CALL" && got[i].picture && got[i].picture->size == mode->picture,
                     "第 " + std::to_string(i + 1) + " 幀（模式 " + std::to_string(sent[i]) + "）的內容不對");
        }
        c.info("連續送模式 " + sent_ids + "：收到 " + std::to_string(got.size()) + "/" + std::to_string(sent.size()) + " 張，大小都對");
    }

    // 整個發射流程：模式 4
    std::vector<std::string> traces;
    const auto previous_trace = App::trace;
    App::trace = [&traces](const std::string& line) { traces.push_back(line); };
    // 夠快的電腦送 4 張（每張 1.013 秒）、檢查中途沒有斷；太慢的只送 2 張、只看流程
    const bool fast_enough = encode_seconds < 0.6 * four->frame_seconds;
    const int wanted = fast_enough ? 4 : 2;
    Rig rig(4);
    rig.set_still(picture_or_gray("rocket", large));
    rig.app->start_transmit();
    PicturePtr on_air;
    const bool sent_enough = rig.wait(fast_enough ? 60 : 240, [&] {
        if (rig.app->tx_preview && rig.app->tx_preview->size == large) on_air = rig.app->tx_preview;
        // 太慢的電腦上另外解的預覽要好幾秒，可能比第 2 張送完還晚（CI 的 Windows arm64 上編一張要 3 秒）：
        // 那就繼續送，等到看見預覽為止。夠快的電腦照原來的要求：送完 4 張之前就要看見
        return (rig.app->tx_frames_sent >= wanted && (fast_enough || on_air != nullptr)) || rig.app->tx_phase == App::TxPhase::idle;
    });
    c.expect(sent_enough && rig.app->is_on_air(), "模式 4 沒有連續送出 " + std::to_string(wanted) + " 張：" + rig.app->notice.value_or(""));
    c.expect(on_air != nullptr, "模式 4 發射中一直沒有預覽");
    rig.app->stop_transmit();
    c.expect(rig.wait_idle(fast_enough ? 20 : 120), "送完之後要回到待機");
    App::trace = previous_trace;
    const std::vector<float> audio = rig.sink->take();
    const std::vector<DecodedFrame> frames = decode(audio);
    bool all_four = static_cast<int>(frames.size()) >= wanted;
    double closest = 0;
    for (const DecodedFrame& frame : frames) {
        all_four = all_four && frame.decoded && frame.mode_id == 4 && frame.picture && frame.picture->size == large;
        if (on_air && frame.picture && frame.picture->size == large) closest = std::max(closest, demo::psnr(*frame.picture, *on_air));
    }
    c.expect(all_four, "模式 4 送出去的幀解回來 " + std::to_string(frames.size()) + " 張，其中有不是模式 4 的");
    // 預覽是某一張「沒有雜訊時對方看到的樣子」：和解回來的其中一張幾乎相同
    if (on_air) c.expect(closest > 30, "發射中的預覽和解回來的每一張都差很多（最接近的 PSNR " + number(closest, 1) + " dB）");
    // 聲音中途沒有斷：第一個有聲音的取樣到最後一個之間，沒有超過 10 毫秒的靜音（輸出佇列空掉時送出去的就是靜音）
    std::size_t first = audio.size(), last = 0;
    for (std::size_t i = 0; i < audio.size(); ++i) {
        if (audio[i] == 0.0f) continue;
        if (first == audio.size()) first = i;
        last = i;
    }
    std::size_t longest = 0, run = 0;
    for (std::size_t i = first; i < last; ++i) {
        run = audio[i] == 0.0f ? run + 1 : 0;
        longest = std::max(longest, run);
    }
    if (fast_enough) {
        c.expect(first < last && longest < static_cast<std::size_t>(kSampleRate / 100),
                 "模式 4 發射時聲音中途斷了 " + number(1000.0 * static_cast<double>(longest) / kSampleRate, 0) + " 毫秒（準備一張比一幀還久？）");
    } else {
        c.info("這台電腦編一張模式 4 要 " + number(encode_seconds, 2) + " 秒（一幀 " + number(four->frame_seconds, 2) + " 秒），太慢：只看流程走得完，沒有檢查聲音有沒有斷");
    }
    int apart_count = 0;
    for (const std::string& line : traces) apart_count += contains(line, "的預覽另外解好了") ? 1 : 0;
    c.expect(apart_count > 0, "模式 4 的預覽不是另外解的");
    c.info("模式 4 發射：解回來 " + std::to_string(frames.size()) + " 張，預覽和其中一張 " + number(closest, 1) + " dB；聲音中途最長的靜音 " +
           number(1000.0 * static_cast<double>(longest) / kSampleRate, 1) + " 毫秒；預覽另外解了 " + std::to_string(apart_count) + " 張");
}

/// 圖片序列與「存成影片時印上訊雜比」配上畫面是 192×144 的模式（用模式 5）：這兩樣原本是照 96×72 寫的，
/// 這裡確認它們跟著模式的畫面大小。
///   * 預覽：模式 12 時是那張圖縮成 96×72 的樣子；換成模式 5，重算成 192×144；移到下一張也是
///   * 發射：兩張依序各送一次、自動停止；解回來是模式 5、192×144，各自就是那一張圖縮成 192×144 的樣子
///   * 影片的一格：192×144 的畫面一樣是 960×720（每個像素放大五倍），字印在同一個位置、一樣大，那一塊以外不受影響
///   * 影片實際寫出來再讀回：一段裡有 96×72 也有 192×144 的畫面時，每一張都是它自己放大的樣子，192×144 的細節還在；
///     左上角是各自的訊雜比；沒勾的時候左上角是原來的畫面
void test_large_image_sequence(Check& c, const std::string& work) {
    const ModeInfo* mode = modes::find(5);
    if (mode == nullptr || !mode->large_picture()) return c.expect(false, "app 裡沒有模式 5（少了它的權重檔）");
    const PictureSize large = mode->picture;
    const std::string folder = work + "/大畫面 sequence-fm";
    SDL_CreateDirectory(folder.c_str());
    const std::vector<Picture> pictures = {picture_or_gray("coffee"), picture_or_gray("rocket")};
    std::vector<Picture> references, small;   // 各張圖縮成 192×144、縮成 96×72 的樣子
    for (std::size_t i = 0; i < pictures.size(); ++i) {
        const std::string path = folder + "/pic" + std::to_string(i + 1) + ".png";
        const SourceFramePtr loaded = demo::write_picture_png(pictures[i], path, 4) ? ImageSequence::load(path) : nullptr;
        if (!loaded) return c.expect(false, "測試用的圖片檔做不出來");
        references.push_back(scale_frame(*loaded, ScaleMode::fill, large));
        small.push_back(scale_frame(*loaded, ScaleMode::fill));
    }
    c.expect(references[0].size == large && small[0].size == kStandardPicture, "兩種大小的對照圖");

    Rig rig(12);   // 先用畫面是 96×72 的模式
    App& app = *rig.app;
    app.set_source_kind(SourceKind::images);
    c.expect(app.open_images({folder}, false) == 2, "選資料夾之後有 " + std::to_string(app.image_files.size()) + " 張");
    const auto preview_is = [&app](const Picture& wanted) { return app.source_preview != nullptr && app.source_preview->size == wanted.size && demo::psnr(*app.source_preview, wanted) > 45; };
    c.expect(rig.wait(10, [&] { return preview_is(small[0]) && app.can_transmit(); }), "模式 12：預覽不是第一張縮成 96×72 的樣子");
    // 換成畫面是 192×144 的模式：預覽重算成那個大小
    app.settings.tx_mode_id = mode->id;
    c.expect(rig.wait(10, [&] { return preview_is(references[0]); }), "換成模式 5 之後，預覽沒有變成第一張縮成 192×144 的樣子");
    c.expect(app.tx_picture_size() == large, "送出的大小是 " + app.tx_picture_size().text());
    app.select_image(1);
    c.expect(rig.wait(10, [&] { return preview_is(references[1]); }), "位置移到第二張，預覽不是第二張縮成 192×144 的樣子");
    app.select_image(0);
    c.expect(rig.wait(10, [&] { return preview_is(references[0]); }), "位置移回第一張，預覽沒有跟著換");

    // 兩張依序各送一次，送完自己停
    app.start_transmit();
    c.expect(app.tx_phase != App::TxPhase::idle && rig.wait(40, [&] { return app.tx_phase == App::TxPhase::idle; }), "發射沒有結束：" + app.notice.value_or(""));
    if (app.tx_phase != App::TxPhase::idle) {
        app.abort_transmit();
        rig.wait(10, [&] { return app.tx_phase == App::TxPhase::idle; });
    }
    c.expect(rig.wait(3, [&] { return rig.ptt->keys().size() == 2; }) && rig.ptt->keys() == std::vector<bool>({true, false}), "PTT 不是「按下一次、放開一次」");
    c.expect(!app.notice.has_value(), "正常結束不應該有訊息：" + app.notice.value_or(""));
    const std::vector<DecodedFrame> frames = decode(rig.sink->take());
    int good = 0;
    for (const DecodedFrame& frame : frames) {
        if (frame.decoded && frame.header_ok && frame.callsign == "BX4ACP" && frame.mode_id == mode->id && frame.picture && frame.picture->size == large) ++good;
    }
    c.expect(good == 2 && frames.size() == 2 && app.tx_frames_sent == 2,
             "送出 " + std::to_string(app.tx_frames_sent) + " 張，收到 " + std::to_string(frames.size()) + " 張，其中是模式 5、192×144 而且解得出來的有 " + std::to_string(good) + " 張，預期都是 2");
    if (good == 2 && frames.size() == 2) {
        double worst = 99;
        for (std::size_t i = 0; i < 2; ++i) {
            // 編碼有損失，和原圖不會完全一樣；但要比另一張像得多
            const double own = demo::psnr(*frames[i].picture, references[i]), wrong = demo::psnr(*frames[i].picture, references[1 - i]);
            worst = std::min(worst, own);
            c.expect(own > 20 && own > wrong + 5, "第 " + std::to_string(i + 1) + " 張解回來和自己那張圖 " + number(own, 1) + " dB、和另一張 " + number(wrong, 1) + " dB");
        }
        c.info("兩張依序送出、自動停止，解回來是模式 5、192×144，和原圖最少 " + number(worst, 1) + " dB");
    }
    c.expect(app.image_index == 0, "送完之後位置沒有回到第一張（在第 " + std::to_string(app.image_index + 1) + " 張）");

    // ---- 影片的一格：192×144 的畫面
    const Picture fine = checkered(references[1]);   // 相鄰的像素都不一樣：看得出細節有沒有留著
    const int video_w = sequence_video::kWidth, video_h = sequence_video::kHeight;
    const std::vector<std::uint8_t> bare = sequence_video::frame_image(fine, "");
    {
        bool exact = bare.size() == static_cast<std::size_t>(video_w) * video_h * 3;
        for (int y = 0; y < video_h && exact; y += 3) {
            for (int x = 0; x < video_w && exact; x += 2) {
                exact = std::equal(bare.begin() + (static_cast<std::ptrdiff_t>(y) * video_w + x) * 3, bare.begin() + (static_cast<std::ptrdiff_t>(y) * video_w + x) * 3 + 3,
                                   fine.rgb.begin() + (static_cast<std::ptrdiff_t>(y / 5) * large.width + x / 5) * 3);
            }
        }
        c.expect(exact, "192×144 的畫面在影片的一格裡應該是每個像素放大成 5×5");
    }
    VideoStamp::set_fonts(find_fonts(i18n::language()).mono_bold);
    if (!VideoStamp::has_fonts()) return c.skip("找不到字型，訊雜比印不出來，存影片印字的部分沒有測", "fonts");
    {
        const std::string label = "SNR 12.3 dB";
        const VideoStamp::Rect rect = VideoStamp::rect_for(label);
        const std::vector<std::uint8_t> stamped = sequence_video::frame_image(fine, label), standard = sequence_video::frame_image(pictures[1], label);
        // 那一塊裡有字；那一塊以外和沒印的一模一樣；白字落在哪些點，和印在 96×72 的畫面上完全相同（字的位置與大小不跟著畫面的大小變）
        bool outside_same = stamped.size() == bare.size(), same_glyphs = stamped.size() == standard.size();
        int white = 0;
        for (int y = 0; y < video_h && (outside_same || same_glyphs); ++y) {
            for (int x = 0; x < video_w; ++x) {
                const std::size_t at = (static_cast<std::size_t>(y) * video_w + static_cast<std::size_t>(x)) * 3;
                const bool inside = x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
                if (!inside) {
                    outside_same = outside_same && std::equal(stamped.begin() + static_cast<std::ptrdiff_t>(at), stamped.begin() + static_cast<std::ptrdiff_t>(at) + 3, bare.begin() + static_cast<std::ptrdiff_t>(at));
                    continue;
                }
                // 方塊裡沒有字的地方最亮也只有 255 × 0.38，所以夠亮的一定是字
                const bool here = stamped[at + 1] >= 250, there = standard[at + 1] >= 250;
                same_glyphs = same_glyphs && here == there;
                white += here ? 1 : 0;
            }
        }
        const double inside = region_difference(stamped, bare, video_w, rect.x, rect.y, rect.width, rect.height);
        c.expect(outside_same && inside >= 20, "192×144 的畫面印字：那一塊和沒印的平均差 " + number(inside, 1) + "，那一塊以外" + (outside_same ? "沒有動" : "被動到了"));
        c.expect(same_glyphs && white > 300, "字的位置或大小跟著畫面的大小變了（白字 " + std::to_string(white) + " 點）");
        c.info("影片的一格 " + std::to_string(video_w) + "×" + std::to_string(video_h) + "，192×144 的畫面放大 5 倍，印字的那一塊和沒印的平均差 " + number(inside, 0) + "／255");
    }

    // ---- 影片實際寫出來再讀回：一段裡畫面大小不一樣（中途換了模式）
    if (!FileSource::ffmpeg_available()) return c.skip("這台電腦沒有 ffmpeg，寫成影片檔的部分沒有測", "ffmpeg");
    const std::vector<Picture> shots = {picture_or_gray("cat"), fine, references[0]};   // 96×72、192×144（有格紋）、192×144
    const int shot_modes[3] = {12, 5, 15};
    const double levels[3] = {12.3, -4.7, 28.0};
    const double base = snapshot::time_today(10, 0, 0);
    std::vector<App::ReceivedFrame> received;
    for (int i = 0; i < 3; ++i) {
        App::ReceivedFrame frame;
        frame.id = static_cast<std::uint64_t>(i + 1);
        frame.picture = std::make_shared<Picture>(shots[static_cast<std::size_t>(i)]);
        frame.mode_id = shot_modes[i];
        frame.callsign = "N0CALL";
        frame.sequence = i;
        frame.time = base + i;
        frame.snr_db = levels[i];
        received.push_back(frame);
    }
    std::vector<std::string> labels;
    const App::VideoTimeline timeline = App::video_timeline(received, true);
    for (const App::VideoPicture& picture : timeline.pictures) labels.push_back(picture.label);
    if (labels.size() != 3) return c.expect(false, "時間軸的張數不對");
    // 三張各隔一秒，最後一張停留它那個模式（模式 15）一張的長度
    const double expected_seconds = 2.0 + timeline.last_hold;
    App exporter(Settings::load(""), false);
    const auto save = [&](bool stamp, const std::string& path) {
        exporter.settings.stamp_video_snr = stamp;
        exporter.notice.reset();
        std::optional<bool> done;
        exporter.export_sequence(received, path, [&done](bool ok) { done = ok; });
        return demo::wait_until(&exporter, 60, [&] { return done.has_value(); }) && done.value_or(false);
    };
    const std::string stamped_path = work + "/大畫面 印訊雜比 stamped.mp4", plain_path = work + "/大畫面 不印 plain.mp4";
    if (!save(true, stamped_path) || !save(false, plain_path)) return c.expect(false, "影片存不出來：" + exporter.notice.value_or(""));
    {
        FileSource file;
        const std::optional<std::string> error = file.open(stamped_path);
        const SourceFramePtr still = file.current_frame();
        c.expect(!error && still && still->shown_width() == video_w && still->shown_height() == video_h && std::fabs(file.duration() - expected_seconds) < 0.3,
                 "有 192×144 畫面的影片也應該是 960×720、長 " + number(expected_seconds) + " 秒，得到 " +
                     (still ? std::to_string(still->shown_width()) + "×" + std::to_string(still->shown_height()) : std::string("—")) + "、" + number(file.duration()) + " 秒");
    }
    const int corner_w = sequence_video::kWidth, corner_h = 100;
    const std::string corner_filter = "crop=" + std::to_string(corner_w) + ":" + std::to_string(corner_h) + ":0:0";
    const std::string small_filter = "scale=" + std::to_string(large.width) + ":" + std::to_string(large.height) + ":flags=neighbor";
    std::string summary;
    for (int index = 0; index < 3; ++index) {
        const double when = index + 0.5;   // 這一張顯示到一半的時候
        const std::vector<std::uint8_t> stamped_corner = video_frame_at(stamped_path, when, corner_filter, corner_w, corner_h), plain_corner = video_frame_at(plain_path, when, corner_filter, corner_w, corner_h);
        const std::vector<std::uint8_t> stamped_small = video_frame_at(stamped_path, when, small_filter, large.width, large.height), plain_small = video_frame_at(plain_path, when, small_filter, large.width, large.height);
        if (stamped_corner.empty() || plain_corner.empty() || stamped_small.empty() || plain_small.empty()) {
            c.expect(false, "第 " + std::to_string(index + 1) + " 張的那一格讀不回來");
            continue;
        }
        const Picture& shot = shots[static_cast<std::size_t>(index)];
        const std::string what = "第 " + std::to_string(index + 1) + " 張（" + shot.size.text() + "）";
        // 影片的一格縮回 192×144（每 5×5 取一點）：就是那一張畫面；96×72 的那一張是每個像素重複 2×2。
        // 印字的那一塊在 192×144 裡不超過最上面 14 列
        const std::vector<std::uint8_t> wanted = replicate_picture(shot, large).rgb;
        const double rest = region_difference(stamped_small, wanted, large.width, 0, 16, large.width, large.height - 16);
        const double whole = region_difference(plain_small, wanted, large.width, 0, 0, large.width, large.height);
        const double same = region_difference(stamped_small, plain_small, large.width, 0, 16, large.width, large.height - 16);
        c.expect(rest <= 10 && whole <= 10 && same <= 3, what + "在影片裡不是它自己放大的樣子（印字的那一份和原圖平均差 " + number(rest, 1) + "、沒印的差 " + number(whole, 1) + "、兩份之間差 " + number(same, 1) + "）");
        // 左上角：它自己的訊雜比；沒勾的那一份是原來的畫面
        const std::vector<std::uint8_t> own = top_left(sequence_video::frame_image(shot, labels[static_cast<std::size_t>(index)]), video_w, corner_w, corner_h);
        const std::vector<std::uint8_t> clean = top_left(sequence_video::frame_image(shot, ""), video_w, corner_w, corner_h);
        const VideoStamp::Rect rect = VideoStamp::rect_for(labels[static_cast<std::size_t>(index)]);
        const double match = region_difference(stamped_corner, own, corner_w, rect.x, rect.y, rect.width, rect.height);
        const double unstamped = region_difference(stamped_corner, clean, corner_w, rect.x, rect.y, rect.width, rect.height);
        const double untouched = region_difference(plain_corner, clean, corner_w, rect.x, rect.y, rect.width, rect.height);
        c.expect(match <= 12 && unstamped >= 20 && untouched <= 12,
                 what + "左上角不是「" + labels[static_cast<std::size_t>(index)] + "」（和預期的平均差 " + number(match, 1) + "、和沒印字的差 " + number(unstamped, 1) + "；沒勾的那一份和原來的畫面差 " + number(untouched, 1) + "）");
        if (index == 1) {
            // 有格紋的那一張：192×144 的細節要留著。要是畫面先被縮成 96×72 才放大，格紋會被抹平，和沒有格紋的那一張一樣
            const double smoothed = region_difference(plain_small, references[1].rgb, large.width, 0, 0, large.width, large.height);
            c.expect(smoothed >= whole + 6, "192×144 的細節在影片裡不見了（和有格紋的原圖平均差 " + number(whole, 1) + "，和沒有格紋的差 " + number(smoothed, 1) + "）");
            summary += "；有格紋的那一張和原圖平均差 " + number(whole, 1) + "／255（和抹平的差 " + number(smoothed, 1) + "）";
        }
        summary += (index == 0 ? "" : "；") + std::string() + what + "左上角和預期的平均差 " + number(match, 1);
    }
    if (!summary.empty()) c.info("一段裡有 96×72 與 192×144 的畫面存成影片：" + summary);
}

void test_ui_render(Check& c, const std::string& work) {
    const std::string original = i18n::language();
    const std::unique_ptr<App> receiving = snapshot::make_receiving_app(true);
    const std::unique_ptr<App> images = snapshot::make_images_app(work);   // 待機，來源是圖片序列（三張，下一張要送的是第二張）
    c.expect(images->image_files.size() == 3 && images->image_index == 1 && images->source_preview != nullptr, "示範用的圖片序列沒有準備好");
    // 給 FM 用的大畫面：收到的五張與右側欄的預覽都是 192×144，選的發射模式是幀裡沒有導頻的那一種
    const std::unique_ptr<App> fm = snapshot::make_fm_app(0, true);
    c.expect(fm != nullptr && fm->history.size() == 5 && fm->history.front().picture && fm->history.front().picture->size == PictureSize{192, 144} && fm->source_preview != nullptr &&
                 fm->source_preview->size == PictureSize{192, 144} && fm->tx_picture_size() == PictureSize{192, 144},
             "示範用的 FM 大畫面沒有準備好");
    // 選單剛開時能讀兩句說明。視窗較矮時用滑鼠捲輪往下，確認每個模式都到得了。
    const auto menu_rows_inside = [&c](OffscreenUI& screen, int width, int height, const std::string& where) {
        screen.ui().open_mode_menu();
        screen.frames(3);
        const auto view = screen.ui().rect_of("##modeview");
        c.expect(view && view->x >= 0 && view->y >= 0 && view->x + view->w <= width && view->y + view->h <= height, where + "：選單應在視窗內");
        if (!view) return;
        for (const char* id : {"##mode", "##transmit"}) {
            const auto button = screen.ui().rect_of(id);
            c.expect(button && (view->x + view->w <= button->x || view->x >= button->x + button->w ||
                                view->y + view->h <= button->y || view->y >= button->y + button->h), where + "：選單遮住側欄的按鈕");
        }
        const auto visible = [&](const std::string& id) {
            const auto row = screen.ui().rect_of(id);
            return row && row->x >= view->x && row->x + row->w <= view->x + view->w + 1 &&
                   row->y >= view->y && row->y + row->h <= view->y + view->h + 1;
        };
        c.expect(visible("##modehelp"), where + "：選單剛打開時應看到完整的發射與接收說明");
        keep_screen(screen, "mode-menu-" + where);
        screen.move_mouse(view->x + view->w / 2, view->y + view->h / 2);
        std::set<int> reached;
        for (int step = 0; step < 12; ++step) {
            for (const ModeInfo& mode : modes::all()) {
                if (visible("##moderow/" + std::to_string(mode.id))) reached.insert(mode.id);
            }
            if (reached.size() == modes::all().size()) break;
            screen.scroll(-2);
        }
        for (const ModeInfo& mode : modes::all()) c.expect(reached.count(mode.id) != 0, where + "：捲動後仍無法選取模式 " + std::to_string(mode.id));
        screen.press_escape();
        screen.frames(2);
        screen.ui().open_mode_menu();
        screen.frames(3);
        c.expect(visible("##modehelp"), where + "：捲動後重開選單也應從頂端說明開始");
        screen.press_escape();
        screen.frames(2);
    };
    {
        OffscreenUI screen(*receiving, 1280, 840, 1.0f);
        if (!screen.ok()) return c.expect(false, "離屏繪圖起不來：" + screen.error());
        screen.frames(3);
        c.expect(screen.distinct_colors() > 30, "畫面不應該是一片空白（顏色 " + std::to_string(screen.distinct_colors()) + " 種）");
        if (!screen.ui().has_any_font()) c.skip("找不到任何字型檔", "fonts");
        else if (!screen.ui().has_cjk_fonts()) c.skip("找不到中文、日文的字型", "cjk");
        c.expect(screen.ui().rect_of("##transmit").has_value() && screen.ui().rect_of("##settings").has_value() && screen.ui().rect_of("##thumb/5").has_value(), "按鈕、縮圖應該都畫出來了");
        // 五種語言、各個面板都畫一次
        for (const std::string& language : i18n::languages()) {
            i18n::use(language);
            screen.reload_fonts();
            screen.frames(2);
            screen.ui().show_settings = true;
            screen.frames(3);
            c.expect(screen.ui().rect_of("##closesettings").has_value() && screen.ui().rect_of("##pttmode/serial").has_value(), language + "：設定沒有畫出來");
            screen.ui().show_settings = false;
            screen.frames(2);
            menu_rows_inside(screen, 1280, 840, language + "-1280x840");
            {
                // 小螢幕的可用高度低於預設最小視窗時仍能操作選單。
                OffscreenUI compact(*receiving, 960, 540, 1.0f);
                compact.frames(3);
                menu_rows_inside(compact, 960, 540, language + "-960x540");
            }
            screen.ui().open_schedule_menu();
            screen.frames(3);
            c.expect(screen.ui().rect_of("##armed").has_value(), language + "：定時發射的面板沒有畫出來");
            screen.press_escape();
            // 按了「儲存影片」之後的那一小塊：選項與「儲存…」鈕都要在視窗裡面
            screen.ui().open_save_video_menu();
            screen.frames(3);
            const std::optional<UI::HitRect> option = screen.ui().rect_of("##stampsnr"), go = screen.ui().rect_of("##savevideogo");
            c.expect(option && go && option->x >= 0 && option->x + option->w <= 1280 && go->x + go->w <= 1280 && go->y + go->h <= 840, language + "：存影片的選項沒有畫出來，或跑出視窗");
            screen.press_escape();
            // 來源是圖片序列時的右側欄：三個來源排成一列，預覽下面有上一張、下一張、滑桿，還有循環播放的勾。視窗縮到最小也都放得下
            for (const int width : {1280, 1040}) {
                const int height = width == 1280 ? 840 : 700;
                OffscreenUI side(*images, width, height, 1.0f);
                side.frames(3);
                const std::optional<UI::HitRect> third = side.ui().rect_of("##source/2"), previous = side.ui().rect_of("##previmage"), next = side.ui().rect_of("##nextimage"),
                                                 slider = side.ui().rect_of("##imageposition"), loop = side.ui().rect_of("##loopimages"), choose = side.ui().rect_of("##chooseimages"),
                                                 button = side.ui().rect_of("##transmit"), level = side.ui().rect_of("##level"), scale = side.ui().rect_of("##scale/0");
                const std::string where = language + "（" + std::to_string(width) + "×" + std::to_string(height) + "）";
                c.expect(third && previous && next && slider && loop && choose && button && level && scale, where + "：圖片序列的控制元件沒有畫出來");
                if (!(third && previous && next && slider && loop && choose && button && level && scale)) continue;
                c.expect(third->x + third->w <= static_cast<float>(width) && choose->x + choose->w <= static_cast<float>(width) && slider->w > 40 && slider->x > next->x + next->w,
                         where + "：圖片序列的那幾列太擠或跑出視窗");
                c.expect(previous->y + previous->h <= loop->y && loop->y + loop->h <= level->y && loop->x + loop->w <= scale->x && level->y + level->h <= button->y + 1 && button->y + button->h < static_cast<float>(height),
                         where + "：右側欄的東西疊在一起或跑出視窗");
                if (voice::available()) {
                    const auto voice_box = side.ui().rect_of("##voice");
                    c.expect(voice_box && voice_box->y + voice_box->h + 4 <= level->y, where + "：影像疊加語音與輸出音量需要分開");
                }
                // 視窗縮到最小也要能看到所有模式
                if (width == 1040) {
                    menu_rows_inside(side, width, height, language + "-1040x700");
                    if (voice::available()) {
                        const int original_mode = images->settings.tx_mode_id;
                        const auto original_layout = images->settings.voice_layout;
                        const bool original_voice = images->settings.voice_enabled;
                        images->choose_mode(10);
                        images->settings.voice_enabled = true;
                        images->settings.voice_layout = VoiceLayout::standard;
                        side.frames(3);
                        const auto menu = side.ui().rect_of("##voicelayout");
                        const auto toggle = side.ui().rect_of("##voice");
                        c.expect(menu && toggle && toggle->x + toggle->w < menu->x && menu->x + menu->w <= width &&
                                 images->voice_with_transmit() && images->compatible_picture_voice_layout() == VoiceLayout::hf_split_v2,
                                 where + "：短波顯示語音選單，預設 RADE V2 且不與勾選框重疊");
                        const auto voice_box = side.ui().rect_of("##voice"), note = side.ui().rect_of("##voicenote"), level = side.ui().rect_of("##level");
                        const auto pic_tab = side.ui().rect_of("##picturemode"), v1_tab = side.ui().rect_of("##purevoice/v1"), v2_tab = side.ui().rect_of("##purevoice/v2");
                        const auto tag = side.ui().rect_of("##tagcq");
                        c.expect(voice_box && note && level && pic_tab && v1_tab && v2_tab && tag &&
                                     pic_tab->x + pic_tab->w <= v1_tab->x + 1 && v1_tab->x + v1_tab->w <= v2_tab->x + 1 &&
                                     v2_tab->x + v2_tab->w <= static_cast<float>(width) &&
                                     voice_box->y + voice_box->h <= note->y && note->y + note->h + 4 <= tag->y &&
                                     tag->y + tag->h <= level->y && side.ui().rect_of("##hqgroups"),
                                 where + "：頂部三段快切與顯示 HQ 組數及語音說明時都能操作標記和音量");
                        if (const auto source = side.ui().rect_of("##sourcearea")) {
                            c.expect(pic_tab && pic_tab->y + pic_tab->h <= source->y, where + "：頂部三段快切位於來源捲動區上方");
                            side.move_mouse(source->x + source->w / 2, source->y + source->h / 2);
                            side.scroll(-5);
                            const auto canvas = side.ui().rect_of("##canvas"), picker = side.ui().rect_of("##receivemode");
                            c.expect(canvas && picker && canvas->y >= source->y && canvas->y + canvas->h <= source->y + source->h &&
                                         picker->y + picker->h <= source->y, where + "：來源區捲到底可以調畫布，接收選單仍在頂部");
                        }
                        keep_screen(side, "hq-voice-" + language + "-1040x700");
                        images->speaker_warning = L("喇叭和送去電台的輸出裝置是同一個，收到的語音不會播出來：請到設定裡另外選喇叭");
                        images->voice_rx_synced = true;
                        images->voice_rx_snr_db = 12;
                        images->voice_rx_tuning = nbtv_voice_tuning{60, 1, 0};
                        const bool reporter = images->settings.reporter_enabled;
                        images->settings.reporter_enabled = true;
                        side.frames(3);
                        const auto tuning = side.ui().rect_of("##voicenote"), warning = side.ui().rect_of("##speakerwarning"),
                                   message = side.ui().rect_of("##reporterupdate"), record = side.ui().rect_of("##signalrecord");
                        c.expect(tuning && tag && tuning->y + tuning->h <= tag->y && warning && message && record &&
                                     message->y + message->h <= warning->y && warning->y + warning->h <= record->y,
                                 where + "：語音頻偏與喇叭問題不應遮住標記、通報訊息或音訊控制");
                        keep_screen(side, "voice-tuning-" + language + "-1040x700");
                        images->settings.reporter_enabled = reporter;
                        images->voice_rx_synced = false;
                        images->voice_rx_snr_db.reset();
                        images->voice_rx_tuning.reset();
                        images->speaker_warning.reset();
                        images->settings.voice_layout = VoiceLayout::standard;
                        images->choose_mode(8);
                        side.frames(2);
                        c.expect(side.click("##voicelayout") && side.click("##voicelayout/hf-split-nora-v2") &&
                                 images->voice_with_transmit() && images->compatible_picture_voice_layout() == VoiceLayout::hf_split_nora_v2,
                                 where + "：模式 8 可透過下拉選單選取分頻 NORA V2");
                        for (int id : {8, 9, 10}) {
                            images->choose_mode(id);
                            const int multi = images->settings.picture_groups(id, false);
                            side.frames(2);
                            c.expect(side.click("##hqgroups") && side.click("##hqgroups/1") && images->settings.picture_groups(id, true) == 1,
                                     where + "：模式 " + std::to_string(id) + " 可選微調單組");
                            side.frames(2);
                            c.expect(side.click("##hqgroups") && side.click("##hqgroups/" + std::to_string(multi)) && images->settings.picture_groups(id, true) == multi,
                                     where + "：可切回原版多組");
                        }
                        images->choose_mode(14);
                        side.frames(2);
                        c.expect(images->voice_with_transmit() && !side.ui().rect_of("##hqgroups"),
                                 where + "：模式 14 在短波分頻 V2 下直接發射且不顯示 HQ 組數");
                        images->settings.voice_enabled = original_voice;
                        images->settings.voice_layout = original_layout;
                        images->choose_mode(original_mode);
                    }
                }
            }
        }
        i18n::use(original);
        screen.reload_fonts();
    }
    // 發射中、待機，以及比較小、比較大的視窗
    const std::unique_ptr<App> transmitting = snapshot::make_transmitting_app(receiving->history);
    const std::unique_ptr<App> idle = snapshot::make_idle_app("");
    idle->ptt_warning = "測試用的警告：PTT 可能還按著";
    idle->notice = "測試用的訊息";
    struct Size {
        int width, height;
        float density;
    };
    // 發射中的大畫面：正在送出的那一張是 192×144
    const std::unique_ptr<App> fm_transmitting = fm ? snapshot::make_transmitting_app(fm->history, fm->settings.tx_mode_id) : nullptr;
    if (fm_transmitting) c.expect(fm_transmitting->tx_preview != nullptr && fm_transmitting->tx_preview->size == PictureSize{192, 144}, "示範用的「發射中」不是 192×144 的畫面");
    for (const Size size : {Size{1040, 700, 1.0f}, Size{1280, 840, 1.0f}, Size{1920, 1200, 1.5f}}) {
        for (App* app : {transmitting.get(), idle.get(), receiving.get(), images.get(), fm.get(), fm_transmitting.get()}) {
            if (app == nullptr) continue;
            OffscreenUI screen(*app, size.width, size.height, size.density);
            screen.frames(3);
            const std::optional<UI::HitRect> button = screen.ui().rect_of("##transmit"), level = screen.ui().rect_of("##level");
            c.expect(screen.ok() && screen.distinct_colors() > 20, std::to_string(size.width) + "×" + std::to_string(size.height) + " 畫不出來");
            c.expect(button && level && button->y + button->h < static_cast<float>(size.height) && level->y + level->h <= button->y + 1 && level->y > 0,
                     std::to_string(size.width) + "×" + std::to_string(size.height) + "：右側欄的東西疊在一起或跑出視窗");
            const auto scope = screen.ui().rect_of("##receivemode");
            const auto picker = screen.ui().rect_of("##mode");
            c.expect(picker && (!voice::available() || (scope && scope->x + scope->w <= size.width && scope->y + scope->h <= picker->y)),
                     "接收選單應在發射模式上方，發射中也能讀到");
        }
    }
    // 很多張：只畫看得到的那幾列，其餘的捲動時才畫
    for (int i = 0; i < 300; ++i) {
        DecodedFrame frame;
        frame.mode_id = 12;
        frame.decoded = true;
        frame.header_ok = true;
        frame.callsign = "N0CALL";
        frame.sequence = i;
        frame.picture = std::make_shared<Picture>(picture_or_gray("cat"));
        receiving->add(frame, snapshot::time_today(15, 0, 0) + i * 1.04);
    }
    receiving->settings.show_frame_snr = true;
    OffscreenUI crowded(*receiving, 1280, 840, 1.0f);
    crowded.frames(3);
    c.expect(crowded.ui().rect_of("##thumb/0").has_value() && !crowded.ui().rect_of("##thumb/200").has_value(), "306 張時只畫看得到的那幾列");
}

/// 介面上的畫面（主畫面、右側欄的預覽）就是那一張畫面的每個像素原樣放大、不內插：照畫面的每一格在螢幕上的正中間取一點，
/// 要和那個像素一樣。96×72 與 192×144 的畫面都看——貼圖的大小要跟著畫面，不然大畫面畫出來會是錯的。
/// 一般的螢幕（一點一個像素）與高解析度的螢幕（一點兩個像素）各算一次。
///
/// 比的時候容許差一格：不開視窗算圖用的是 SDL 的軟體繪圖，它把貼圖座標在每個頂點上取成整數的像素
/// （SDL_render_sw.c 的 SW_QueueGeometry），圓角的畫面是一圈小三角形拼的，所以有些地方會錯開最多一格。
/// 真的視窗用的是顯示卡的繪圖，座標是小數，沒有這回事。貼圖大小不對時畫出來的是另一回事，差一格救不回來。
void test_ui_pictures(Check& c) {
    const std::unique_ptr<App> standard = snapshot::make_receiving_app(true), fm = snapshot::make_fm_app(0, true);
    struct Shown {
        App* app;
        PictureSize size;
    };
    for (const Shown shown : {Shown{standard.get(), kStandardPicture}, Shown{fm.get(), PictureSize{192, 144}}}) {
        if (shown.app == nullptr) {
            c.expect(false, "示範用的 " + shown.size.text() + " 畫面沒有準備好");
            continue;
        }
        App& app = *shown.app;
        app.settings.show_frame_snr = false;   // 主畫面左上角不要疊訊雜比的標示
        const App::ReceivedFrame* frame = app.displayed_frame();
        c.expect(frame != nullptr && frame->picture && frame->picture->size == shown.size && app.source_preview && app.source_preview->size == shown.size, "示範的畫面不是 " + shown.size.text());
        if (frame == nullptr || !frame->picture || !app.source_preview) continue;
        for (const float density : {1.0f, 2.0f}) {
            OffscreenUI screen(app, 1280, 840, density);
            if (!screen.ok()) return c.expect(false, "離屏繪圖起不來：" + screen.error());
            screen.frames(3);
            const std::vector<std::uint8_t> pixels = screen.pixels();
            const int screen_w = screen.pixel_width(), screen_h = screen.pixel_height();
            /// 畫在 id 那一塊的畫面和 picture 平均每個值差多少；那一塊沒有畫出來是 255
            const auto difference = [&](const char* id, const Picture& picture) {
                const std::optional<UI::HitRect> rect = screen.ui().rect_of(id);
                if (!rect || pixels.size() != static_cast<std::size_t>(screen_w) * static_cast<std::size_t>(screen_h) * 3) return 255.0;
                long long total = 0;
                int count = 0;
                // 每隔幾格取一格；離邊緣近的不取（四個角是圓的）
                for (int py = 6; py < picture.height() - 6; py += 3) {
                    for (int px = 6; px < picture.width() - 6; px += 3) {
                        const int sx = static_cast<int>((rect->x + (static_cast<float>(px) + 0.5f) * rect->w / static_cast<float>(picture.width())) * density);
                        const int sy = static_cast<int>((rect->y + (static_cast<float>(py) + 0.5f) * rect->h / static_cast<float>(picture.height())) * density);
                        if (sx < 0 || sy < 0 || sx >= screen_w || sy >= screen_h) return 255.0;
                        const std::uint8_t* got = pixels.data() + (static_cast<std::size_t>(sy) * static_cast<std::size_t>(screen_w) + static_cast<std::size_t>(sx)) * 3;
                        // 這一格或它旁邊的八格裡最像的那一格
                        int best = 3 * 255;
                        for (int dy = -1; dy <= 1; ++dy) {
                            for (int dx = -1; dx <= 1; ++dx) {
                                const std::uint8_t* want = picture.rgb.data() + (static_cast<std::size_t>(py + dy) * static_cast<std::size_t>(picture.width()) + static_cast<std::size_t>(px + dx)) * 3;
                                best = std::min(best, std::abs(static_cast<int>(got[0]) - want[0]) + std::abs(static_cast<int>(got[1]) - want[1]) + std::abs(static_cast<int>(got[2]) - want[2]));
                            }
                        }
                        total += best;
                        ++count;
                    }
                }
                return count > 0 ? static_cast<double>(total) / (count * 3.0) : 255.0;
            };
            const double main_picture = difference("##picture", *frame->picture), preview = difference("##preview", *app.source_preview);
            // 換一張別的畫面來比，差得很遠：確認比的真的是畫面的內容
            const double other = difference("##picture", *app.source_preview);
            const std::string where = shown.size.text() + "、一點 " + number(density, 0) + " 個像素";
            c.expect(main_picture < 2.0 && preview < 2.0, where + "：畫出來的不是那一張畫面原樣放大（主畫面平均差 " + number(main_picture, 1) + "、預覽差 " + number(preview, 1) + "）");
            c.expect(other > 20.0, where + "：拿另一張畫面來比也對得上（差 " + number(other, 1) + "），這個檢查沒有在看內容");
            if (density == 1.0f) c.info(shown.size.text() + "：主畫面和那一張畫面平均差 " + number(main_picture, 2) + "／255、預覽差 " + number(preview, 2) + "（換成別張的話差 " + number(other, 0) + "）");
        }
    }
}

/// Windows 與 X11 上視窗的座標就是像素，高解析度的螢幕靠「放大倍率」把整個介面放大（筆電預設常是 125%、150%）；
/// macOS 與 CI 的機器都是 1 倍，其他的介面測試也都是 1 倍。這一項照幾種常見的螢幕與倍率算出 app 真的會開多大的視窗，
/// 在那個大小、那個倍率下用滑鼠把最基本的事走一遍：按模式的鈕、選單要開在視窗裡、每個模式都捲得到也選得到、設定開得起來。
void test_ui_scale(Check& c) {
    const std::string original = i18n::language();
    struct Display {
        int width, height;      // 螢幕的像素
        float scale;            // 系統的放大倍率
        const char* what;
        const char* language;
        bool every_mode;        // 每一個模式都選一次（其他的只選選單裡最前面、中間、最後面的三個）
    };
    // 工作列高 40 點；視窗開多大照 main.cpp：預設 1280×840 點，最多到「螢幕可用的範圍減 16、減 48」。
    // 西班牙文的句子最長；第一個是換算回「點」之後最矮的視窗（1080×536），每一個模式都選一次
    const Display displays[] = {
        {1366, 768, 1.25f, "1366×768、125%", "es", true},
        {1920, 1080, 1.5f, "1920×1080、150%", "es", false},
        {1024, 768, 1.0f, "1024×768、100%", "es", false},
        {1920, 1200, 1.75f, "1920×1200、175%", "es", false},
        {1920, 1080, 1.5f, "1920×1080、150%", "zh-Hant", false},
    };
    const std::unique_ptr<App> app = snapshot::make_receiving_app(true);
    const std::vector<ModeInfo> order = modes::menu_order();
    for (const Display& display : displays) {
        const std::string language = display.language;
        i18n::use(language);
        const int usable_h = display.height - static_cast<int>(std::lround(40 * display.scale));
        const int width = std::min(static_cast<int>(std::lround(1280 * display.scale)), display.width - 16);
        const int height = std::min(static_cast<int>(std::lround(840 * display.scale)), usable_h - 48);
        const std::string where = language + "、" + display.what + "（視窗 " + std::to_string(width) + "×" + std::to_string(height) + "）";
        OffscreenUI screen(*app, width, height, 1.0f);
        if (!screen.ok()) return c.expect(false, "離屏繪圖起不來：" + screen.error());
        screen.ui().set_scale(display.scale);
        screen.frames(3);
        const auto inside = [&](const std::string& id) {
            const auto rect = screen.ui().rect_of(id);
            return rect && rect->x >= 0 && rect->y >= 0 && rect->x + rect->w <= width + 0.5f && rect->y + rect->h <= height + 0.5f;
        };
        c.expect(inside("##mode") && inside("##transmit") && inside("##settings"), where + "：模式的鈕、發射鈕或設定鈕不在視窗裡");
        // 按模式的鈕打開選單，用滾輪捲到那一列，按下去，選到的要是它
        for (std::size_t index = 0; index < order.size(); ++index) {
            if (!display.every_mode && index != 0 && index != order.size() / 2 && index + 1 != order.size()) continue;
            const ModeInfo& mode = order[index];
            const std::string row_id = "##moderow/" + std::to_string(mode.id);
            if (!screen.click("##mode")) {
                c.expect(false, where + "：畫面上沒有模式的鈕");
                break;
            }
            screen.frames(3);
            const auto view = screen.ui().rect_of("##modeview");
            if (!view) {
                c.expect(false, where + "：按了模式的鈕，選單沒有打開");
                keep_screen(screen, "scale-menu-closed-" + std::to_string(width) + "x" + std::to_string(height));
                break;
            }
            c.expect(view->x >= 0 && view->y >= 0 && view->x + view->w <= width + 0.5f && view->y + view->h <= height + 0.5f,
                     where + "：選單超出視窗（" + number(view->x, 0) + "," + number(view->y, 0) + " " + number(view->w, 0) + "×" + number(view->h, 0) + "）");
            const auto fully_visible = [&] {
                const auto row = screen.ui().rect_of(row_id);
                return row && row->y >= view->y && row->y + row->h <= view->y + view->h + 1;
            };
            screen.move_mouse(view->x + view->w / 2, view->y + view->h / 2);
            for (int step = 0; step < 40 && !fully_visible(); ++step) screen.scroll(-1);
            if (index + 1 == order.size()) keep_screen(screen, "scale-menu-" + language + "-" + std::to_string(width) + "x" + std::to_string(height));
            const bool reached = fully_visible();
            const bool chosen = reached && screen.click(row_id) && app->settings.tx_mode_id == mode.id;
            c.expect(chosen, where + "：模式 " + std::to_string(mode.id) + (reached ? " 按了沒有選到（選到的是模式 " + std::to_string(app->settings.tx_mode_id) + "）" : " 那一列捲不到"));
            screen.frames(2);
            if (screen.ui().rect_of("##modeview")) {
                c.expect(!chosen, where + "：選了模式 " + std::to_string(mode.id) + " 之後選單沒有關掉");
                screen.press_escape();
                screen.frames(2);
            }
            if (!chosen) break;   // 一個模式選不到就夠說明問題了，不必每個都報一次
        }
        // 設定：開得起來、關得掉，關掉的鈕在視窗裡
        c.expect(screen.click("##settings") && screen.ui().show_settings, where + "：按設定鈕沒有打開設定");
        screen.frames(3);
        c.expect(inside("##closesettings"), where + "：設定的關閉鈕不在視窗裡");
        if (display.every_mode) keep_screen(screen, "scale-settings-" + language);
        c.expect(screen.click("##closesettings") && !screen.ui().show_settings, where + "：設定關不掉");
        screen.frames(2);
    }
    i18n::use(original);
}

/// 找不到任何權重檔的時候（最常見的原因：下載的壓縮檔沒有整個解開——只把 nbtv-gui 拿出來，或直接從壓縮檔裡面開啟）：
/// app 要開得起來，而且畫面上要說清楚少了什麼、該怎麼辦、去哪裡找過。模式的鈕這時候是灰的、按不開，
/// 沒有說明的話看起來像是程式壞了（有人就是這樣回報「0.5.3 不能開啟、選擇模式」的）。
/// 平常這一項略過（找得到權重檔）。要測它：把 nbtv-gui 單獨複製到一個空的資料夾再執行，建置時專案的 models/ 也要不在
/// （CI 解開下載包檢查時就是這樣跑的）；設 NBTV_SELFTEST_SCREENS 可以把五種語言的畫面各留一張。
void test_ui_no_models(Check& c) {
    if (!modes::all().empty()) return c.skip("這裡找得到權重檔（要測這一項：把 nbtv-gui 單獨複製到一個空的資料夾再執行）", "no-models");
    const std::string folder = modes::model_folder();
    c.expect(folder.size() > 6 && folder.compare(folder.size() - 6, 6, "models") == 0, "說明裡「找過的位置」不是執行檔旁邊的 models：" + folder);
    const std::string original = i18n::language();
    const int width = 1280, height = 840;
    for (const std::string& language : i18n::languages()) {
        i18n::use(language);
        App app(Settings::load(""), false);
        OffscreenUI screen(app, width, height, 1.0f);
        if (!screen.ok()) return c.expect(false, "離屏繪圖起不來：" + screen.error());
        screen.frames(3);
        keep_screen(screen, "no-models-" + language);
        c.expect(screen.distinct_colors() > 10, language + "：沒有權重檔時畫面是空的");
        // 主視窗上方那一條說明：有畫出來、整條在視窗裡、高度放得下標題、兩三行說明與路徑
        const auto banner = screen.ui().rect_of("##modelsmissing");
        c.expect(banner.has_value(), language + "：沒有權重檔時畫面上沒有說明");
        if (banner) {
            c.expect(banner->x >= 0 && banner->y >= 0 && banner->x + banner->w <= width && banner->y + banner->h <= height && banner->w > 400 && banner->h >= 70 && banner->h < 260,
                     language + "：說明的位置或大小不對（" + number(banner->x, 0) + "," + number(banner->y, 0) + " " + number(banner->w, 0) + "×" + number(banner->h, 0) + "）");
        }
        // 模式的鈕還在，按了不會打開選單（沒有東西可以選）；說明還留著
        c.expect(screen.ui().rect_of("##mode").has_value(), language + "：沒有權重檔時模式的鈕不見了");
        screen.click("##mode");
        screen.frames(3);
        c.expect(!screen.ui().rect_of("##modeview"), language + "：沒有權重檔時模式的選單打開了");
        c.expect(screen.ui().rect_of("##modelsmissing").has_value(), language + "：按了模式的鈕之後說明不見了");
        // 設定照樣打得開、關得掉（填呼號、選裝置不需要模型）
        c.expect(screen.click("##settings") && screen.ui().show_settings, language + "：沒有權重檔時設定打不開");
        screen.frames(3);
        if (language == "es") keep_screen(screen, "no-models-settings-" + language);
        c.expect(screen.click("##closesettings") && !screen.ui().show_settings, language + "：沒有權重檔時設定關不掉");
        screen.frames(2);
    }
    i18n::use(original);
}

void test_setup_wizard(Check& c) {
    App app(Settings::load(""), false);
    app.input_devices = {{"USB Audio CODEC", 1}, {"Microphone", 2}};
    app.output_devices = {{"Speakers", 3}, {"USB Audio CODEC", 4}};
    OffscreenUI screen(app, 1160, 740, 1.5f);
    if (!screen.ok()) { c.expect(false, screen.error()); return; }
    auto capture = [&](const char* name) {
        screen.move_mouse(8, 8);
        screen.frames();
        keep_screen(screen, name);
    };
    auto click = [&](const char* action) {
        c.expect(screen.click(std::string("##wizard/") + action), std::string("找不到精靈按鈕 ") + action);
    };
    screen.ui().open_setup_wizard();
    capture("01-welcome");
    click("later");
    c.expect(app.settings.setup_prompt_handled && app.settings.setup_model == -1 && !screen.ui().setup_wizard_active(), "略過精靈只記住已詢問");

    c.expect(screen.click("##settings") && screen.click("##setupwizard"), "從設定重新開啟精靈");
    if (screen.ui().rect_of("##wizard/start")) click("start");
    click("model0");
    capture("02-model");
    click("next");
    capture("03-connect");
    click("manual");
    capture("04-audio");
    click("next");
    capture("06-manual-mode");
    c.expect(!screen.ui().rect_of("##wizard/switch"), "沒有電台回覆時，應顯示用機身操作的指引");
    c.expect(app.settings.input_device.empty() && app.settings.output_device.empty(), "音效卡選擇要到確認儲存後才套用");
    click("finish");
    c.expect(!screen.ui().setup_wizard_active() && app.settings.setup_model == 3073, "完成後記住 IC-7300");
    c.expect(app.settings.input_device == "USB Audio CODEC" && app.settings.output_device == "USB Audio CODEC", "自動選擇唯一相符的收音與送音裝置");
    c.expect(app.settings.serial_port.empty() && app.settings.serial_baud == 0, "略過 CAT 時不能寫入猜測的埠或速率");

    screen.ui().open_setup_wizard();
    screen.frames();
    if (screen.ui().rect_of("##wizard/start")) click("start");
    click("model2");
    click("next");
    capture("07-interface");
    // 同名的接收裝置保留原設定；唯一的送音裝置仍可儲存。
    app.input_devices.push_back({"USB Audio CODEC", 5});
    app.output_devices = {{"Speakers", 3}, {"SignaLink USB", 6}};
    click("manual");
    click("next");
    click("finish");
    c.expect(app.settings.setup_model == 1036 && app.settings.input_device == "USB Audio CODEC" &&
             app.settings.output_device == "SignaLink USB", "外接介面盒可保留重名裝置的原設定，並儲存明確的送音裝置");
}

void test_setup_other(Check& c) {
    App app(Settings::load(""), false);
    OffscreenUI screen(app, 1160, 740, 1.5f);
    if (!screen.ok()) return c.expect(false, screen.error());
    screen.ui().set_setup_test_models({{1042, "Yaesu", "FTDX-10"}, {1040, "Yaesu", "FTDX-101D"}});
    auto hit = [&](const std::string& id) { return screen.ui().rect_of("##wizard/" + id).has_value(); };
    auto click = [&](const std::string& id) {
        const bool found = screen.click("##wizard/" + id);
        c.expect(found, "找不到精靈按鈕 " + id);
        return found;
    };
    auto openOther = [&] {
        screen.ui().open_setup_wizard();
        screen.frames();
        if (hit("start") && !click("start")) return false;
        return hit("search") || click("model3");
    };
    auto inventory = [&](const setup::DeviceInventory& devices) {
        app.serial_ports = devices.ports;
        app.input_devices = devices.inputs;
        app.output_devices = devices.outputs;
    };
    auto capture = [&](const char* name) {
        screen.move_mouse(8, 8);
        screen.frames();
        keep_screen(screen, name);
    };

    // 內建資料和 Hamlib 清單都要能搜到；前者不必安裝 Hamlib。
    if (!openOther() || !click("search")) return;
    screen.type_text("ft891");
    c.expect(hit("rig1036") && !hit("rig1042"), "只列出符合搜尋的內建型號");
    if (!click("rig1036")) return;
    if (!openOther() || !click("search")) return;
    screen.type_text("ftdx10");
    c.expect(hit("rig1042") && !hit("rig1036"), "忽略大小寫及連字號找 Hamlib 型號");
    capture("01-model-search");
    if (!click("rig1042")) return;
    c.expect(hit("builtin") && hit("external") && hit("unsure"), "自訂型號可選三種接線情況");
    capture("02-connection-type");
    if (!click("unsure") || !click("next")) return;

    const setup::DeviceInventory connected{{"/dev/ttyUSB0", "/dev/ttyS0"}, {{"USB Audio CODEC", 1}, {"Microphone", 2}},
                                           {{"Speakers", 3}, {"USB Audio CODEC", 4}}};
    const setup::DeviceInventory unplugged{{"/dev/ttyS0"}, {{"Microphone", 2}}, {{"Speakers", 3}}};
    const setup::DeviceInventory replugged{{"/dev/ttyS0", "/dev/ttyUSB0", "/dev/ttyUSB1"},
                                           {{"Webcam Mic", 5}, {"Microphone", 2}, {"USB Audio CODEC", 6}},
                                           {{"USB Audio CODEC", 7}, {"HDMI", 8}, {"Speakers", 3}}};
    inventory(connected);
    capture("03-connect-first");
    if (!click("identify-start")) return;
    capture("04-unplug");
    if (!click("identify-unplug")) return;
    c.expect(hit("identify-unplug") && !hit("identify-replug"), "裝置沒減少時可再比一次");
    inventory(unplugged);
    if (!click("identify-unplug")) return;
    capture("05-reconnect");
    if (!click("identify-replug")) return;
    c.expect(hit("identify-replug") && !hit("identify-confirm"), "裝置尚未回來時可再比一次");
    inventory(replugged);
    if (!click("identify-replug")) return;
    capture("06-matched-devices");
    const auto candidates = setup::returnedDevices(connected, unplugged, replugged);
    c.expect(candidates.ports == std::vector<std::string>{"/dev/ttyUSB0"} &&
             candidates.inputs == std::vector<std::string>{"USB Audio CODEC"} &&
             candidates.outputs == std::vector<std::string>{"USB Audio CODEC"}, "排除插回時才出現的序列埠、麥克風與 HDMI");
    const setup::DeviceInventory oldPort{{"/dev/ttyUSB0"}, {}, {}, {{"/dev/ttyUSB0", "serial-A"}}};
    const setup::DeviceInventory newPort{{"/dev/ttyUSB0", "/dev/ttyUSB1"}, {}, {},
                                         {{"/dev/ttyUSB0", "serial-B"}, {"/dev/ttyUSB1", "serial-A"}}};
    c.expect(setup::returnedDevices(oldPort, {}, newPort).ports == std::vector<std::string>{"/dev/ttyUSB1"},
             "依 USB 身分找回換了埠號的設備，排除接手舊埠號的另一台裝置");
    if (!click("identify-confirm") || !click("manual") || !click("next")) return;
    c.expect(app.settings.input_device.empty() && app.settings.output_device.empty(), "比對結果在儲存前不改設定");
    if (!click("finish")) return;
    c.expect(app.settings.setup_model == 1042 && app.settings.setup_model_name == "Yaesu FTDX-10" &&
             app.settings.setup_other_unsure && app.settings.setup_device_port == "/dev/ttyUSB0" &&
             app.settings.input_device == "USB Audio CODEC" &&
             app.settings.output_device == "USB Audio CODEC", "確認後記住自訂型號及比對到的聲音裝置");
    c.expect(app.settings.serial_port.empty() && app.settings.serial_baud == 0, "尚未收到 CAT 回覆時不能把比對到的埠和速率當作已驗證");

    // 一個同名輸入仍在，另一個拔掉後插回。名字無法讓 SDL 在下次啟動時區分兩個裝置。
    const setup::DeviceInventory duplicates{{}, {{"Line In", 10}, {"Line In", 11}}, {{"Monitor Out", 12}, {"Radio Out", 13}}};
    const setup::DeviceInventory oneLeft{{}, {{"Line In", 11}}, {}};
    const setup::DeviceInventory returned{{}, {{"Line In", 11}, {"Line In", 15}}, {{"Radio Out", 16}, {"Monitor Out", 17}}};
    const auto difference = setup::returnedDevices(duplicates, oneLeft, returned);
    c.expect(difference.inputs == std::vector<std::string>{"Line In"}, "同名收音裝置只少了又回來一個");
    if (!openOther() || !click("search")) return;
    screen.type_text("IC-202S");
    if (!click("unknown") || !click("manual-name")) return;
    capture("02-manual-model");
    if (!click("unsure") || !click("next")) return;
    inventory(duplicates);
    if (!click("identify-start")) return;
    inventory(oneLeft);
    if (!click("identify-unplug")) return;
    inventory(returned);
    if (!click("identify-replug") || !click("identify-retry")) return;
    if (!click("identify-start")) return;
    inventory(oneLeft);
    if (!click("identify-unplug")) return;
    inventory(returned);
    if (!click("identify-replug")) return;
    c.expect(!hit("identify-confirm"), "數個候選裝置不能自行猜一個");
    if (!click("identify-output") || !click("pick-output-1") || !click("identify-confirm") ||
        !click("manual") || !click("next") || !click("finish")) return;
    c.expect(app.settings.setup_model == 0 && app.settings.setup_model_name == "IC-202S" &&
             app.settings.input_device == "USB Audio CODEC" &&
             app.settings.output_device == "Radio Out", "未知型號只儲存可確定的送音裝置，保留先前的接收設定");
}

struct WizardActions {
    OffscreenUI& screen;
    Check& check;

    bool has(const std::string& id) const { return screen.ui().rect_of("##wizard/" + id).has_value(); }
    bool click(const std::string& id) {
        const bool found = screen.click("##wizard/" + id);
        check.expect(found, "找不到精靈按鈕 " + id);
        return found;
    }
    bool field(const std::string& id, const std::string& text) {
        if (!click(id)) return false;
        auto& io = ImGui::GetIO();
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        io.AddKeyEvent(ImGuiKey_A, true);
        screen.frames(1);
        io.AddKeyEvent(ImGuiKey_A, false);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        screen.frames(1);
        screen.type_text(text);
        return true;
    }
    void capture(const char* name) {
        if (!std::getenv("NBTV_SELFTEST_SCREENS")) return;
        screen.move_mouse(8, 8);
        screen.frames();
        keep_screen(screen, name);
    }
    bool waitFor(const std::string& id) {
        const bool ready = demo::wait_until(nullptr, 15, [&] { screen.frames(1); return has(id); });
        check.expect(ready, "等待精靈的連線結果時未到達預期畫面 " + id);
        return ready;
    }
    bool open() {
        screen.ui().open_setup_wizard();
        screen.frames();
        return !has("start") || click("start");
    }
    bool nextAudio() { return click(has("audio-later") ? "audio-later" : "next"); }
};

void test_setup_network(Check& c) {
    // 每條 TCP 連線照 rigctld 的 extended response protocol 回覆。測試可以讓遠端電台下線或改變能力。
    std::atomic<bool> online = false, dataModeSupported = true, modeWritten = false;
    net::LineServer server([&](const std::string& command) -> std::string {
        if (!online) return "RPRT -8\n";
        if (command == "+f") return "get_freq:\nFrequency: 14074000\nRPRT 0\n";
        if (command == "+1") {
            std::string modes = dataModeSupported ? "USB PKTUSB" : "USB LSB";
            return "dump_caps:\nCaps dump for model: 3085\nMode list: " + modes + "\nCan get Mode:\tY\nCan set Mode:\tY\nRPRT 0\n";
        }
        if (command == "+M PKTUSB 0" && dataModeSupported) {
            modeWritten = true;
            return "set_mode: PKTUSB 0\nRPRT 0\n";
        }
        if (command == "+m") return std::string("get_mode:\nMode: ") + (modeWritten ? "PKTUSB" : "USB") + "\nPassband: 2400\nRPRT 0\n";
        return "RPRT -1\n";
    });
    if (!server.port()) return c.expect(false, "測試電台伺服器開不起來");

    auto original = Settings::load("");
    original.ptt_mode = PTTMode::serial;
    original.serial_port = "COM7";
    original.serial_baud = 19200;
    original.rig_host = "previous.example";
    original.rig_port = "4529";
    original.setup_network_host = "saved-radio.example";
    original.setup_network_port = "4581";
    original.input_device = "Old input";
    original.output_device = "Old output";
    App app(original, false);
    app.input_devices = {{"wfview RX", 1}, {"Microphone", 2}};
    app.output_devices = {{"Speakers", 3}, {"wfview TX", 4}};
    const bool screenshots = std::getenv("NBTV_SELFTEST_SCREENS") != nullptr;
    OffscreenUI screen(app, 1160, 740, screenshots ? 1.5f : 1.f);
    if (!screen.ok()) return c.expect(false, screen.error());
    const auto port = std::to_string(server.port());
    screen.ui().set_setup_test_network_port(port);
    WizardActions wizard{screen, c};
    auto networkRoute = [&] {
        if (!wizard.click(wizard.has("network") ? "network" : "next")) return false;
        return wizard.has("network-wfview") || wizard.click("network-bridge");
    };
    if (!wizard.open() || !wizard.click("model1")) return;
    wizard.capture("01-radio");
    if (!networkRoute() || !wizard.click("network-wfview")) return;
    wizard.capture("02-wfview");
    if (!wizard.field("network-port", port) || !wizard.click("network-test") || !wizard.waitFor("network-test")) return;
    const auto failedCommands = server.received();
    c.expect(!wizard.has("network-ptt") && !failedCommands.empty() && failedCommands.front() == "+f", "電台無回覆不能確認連線");
    wizard.capture("03-retry");
    online = true;
    if (!wizard.click("network-test") || !wizard.waitFor("network-ptt")) return;
    wizard.capture("04-connected");
    // 確認成功之後又改地址，舊電台的回覆不能授權寫入這個新地址。
    if (!wizard.field("network-port", "65536")) return;
    c.expect(!wizard.has("network-ptt"), "改連接埠要清除上次成功的狀態");
    if (!wizard.click("network-skip")) return;
    if (!wizard.nextAudio() || !wizard.click("finish")) return;
    c.expect(app.settings.rig_port == original.rig_port && app.settings.rig_host == original.rig_host &&
             app.settings.setup_network_host == original.setup_network_host && app.settings.setup_network_port == original.setup_network_port &&
             app.settings.ptt_mode == original.ptt_mode && app.settings.input_device == original.input_device &&
             app.settings.output_device == original.output_device, "略過連線和聲音時保留先前的控制和音效設定");

    if (!wizard.open() || !wizard.click("model1") || !networkRoute() || !wizard.click("network-wfview") ||
        !wizard.field("network-port", port) || !wizard.click("network-test") || !wizard.waitFor("network-ptt") || !wizard.click("next")) return;
    if (!wizard.click("input") || !wizard.click("pick-input-0") || !wizard.click("output") || !wizard.click("pick-output-1")) return;
    wizard.capture("05-audio");
    if (!wizard.click("next") || !wizard.click("switch") || !wizard.waitFor("finish")) return;
    c.expect(!wizard.has("switch"), "無線電回報成功後不能再顯示切換按鈕");
    wizard.capture("06-mode");
    if (!wizard.click("finish")) return;
    const auto accepted = server.received();
    const auto write = std::find(accepted.begin(), accepted.end(), "+M PKTUSB 0");
    c.expect(write != accepted.end() && std::find(write, accepted.end(), "+m") != accepted.end(), "切換數據模式後要讀回無線電的模式");
    c.expect(app.settings.setup_network && app.settings.rig_port == port && app.settings.rig_host == "127.0.0.1" &&
             app.settings.ptt_mode == PTTMode::serial && app.settings.serial_port == original.serial_port &&
             app.settings.serial_baud == original.serial_baud, "已確認的網路連線可儲存，未勾選網路 PTT 時保留原序列埠設定");
    c.expect(app.settings.input_device == "wfview RX" && app.settings.output_device == "wfview TX",
             "儲存網路電台的接收與送音裝置");

    // 沒有對應指引的機種也可用網路控制。遠端沒列出 PKTUSB 時留給使用者在機身上調整。
    dataModeSupported = false;
    app.output_devices[1].name = "Radio bridge TX";
    if (!wizard.open() || !wizard.click("model3") || !wizard.click("unknown") || !networkRoute() || !wizard.click("network-wfview") ||
        !wizard.field("network-port", port) || !wizard.click("network-test") || !wizard.waitFor("network-ptt") || !wizard.click("network-ptt") || !wizard.click("next")) return;
    if (!wizard.click("input") || !wizard.click("pick-input-1") || !wizard.click("input") || !wizard.click("pick-input-skip") ||
        !wizard.click("output") || !wizard.click("pick-output-1") || !wizard.click("next")) return;
    c.expect(!wizard.has("switch"), "伺服器沒有數據模式時不顯示 CAT 切換按鈕");
    if (!wizard.click("finish")) return;
    c.expect(app.settings.ptt_mode == PTTMode::rigctld && app.settings.rig_port == port && app.settings.rig_host == "127.0.0.1" &&
             app.settings.input_device == "wfview RX" && app.settings.output_device == "Radio bridge TX",
             "明確勾選後儲存網路 PTT，取消新選的收音裝置時保留原路徑，仍可獨立儲存送音");
    // 已有另一台電台負責 PTT。只驗證新的網路端點不會劫走發射控制。
    app.settings.rig_host = "active-radio.example";
    app.settings.rig_port = "4532";
    if (!wizard.open() || !networkRoute() || !wizard.click("network-wfview") || !wizard.field("network-port", port) ||
        !wizard.click("network-test") || !wizard.waitFor("network-ptt") || !wizard.click("next")) return;
    if (!wizard.nextAudio() || !wizard.click("finish")) return;
    c.expect(app.settings.ptt_mode == PTTMode::rigctld && app.settings.rig_host == "active-radio.example" &&
             app.settings.rig_port == "4532" && app.settings.setup_network_host == "127.0.0.1" &&
             app.settings.setup_network_port == port, "新端點可以留在精靈，但不可取代另一個已在使用的 PTT 端點");
    for (const auto& command : server.received())
        c.expect(command == "+f" || command == "f" || command == "+1" || command == "+m" || command == "+M PKTUSB 0", "設定精靈不應發送這個命令：" + command);
}

// 可搭配 core/tests/test_icom_lan.py --serve 的本機模擬電台，實際登入並經 CI-V 切換模式。
// 沒有指定測試埠時一樣走驗證與手動完成的路徑，完全不使用網路。
void test_setup_direct(Check& c, const std::string& work) {
    const char* environmentPort = std::getenv("NBTV_SELFTEST_ICOM_PORT");
    const bool withPeer = environmentPort && *environmentPort;
    const std::string port = withPeer ? environmentPort : "50001";
    const std::string path = work + "/direct-radio-settings.txt";
    SDL_RemovePath(path.c_str());
    Settings original = Settings::load(path);
    original.serial_port = "COM7";
    original.ptt_mode = PTTMode::serial;
    original.serial_baud = 19200;
    original.rig_host = "existing-bridge.local";
    original.rig_port = "4533";
    original.setup_network_host = original.rig_host;
    original.setup_network_port = original.rig_port;
    original.input_device = "Station input";
    original.output_device = "Station output";
    App app(original, false);
    app.input_devices = {{"Local input", 1}};
    app.output_devices = {{"Local output", 2}};
    OffscreenUI screen(app, 1160, 740, std::getenv("NBTV_SELFTEST_SCREENS") ? 1.5f : 1.f);
    if (!screen.ok()) return c.expect(false, screen.error());
    WizardActions wizard{screen, c};
    if (withPeer) screen.ui().set_setup_test_icom_port(port);
    screen.ui().set_setup_test_models({{3078, "Icom", "IC-7610"}});
    if (!wizard.open() || !wizard.click("model1")) return;
    wizard.capture("01-select-icom");
    if (!wizard.click("network")) return;
    c.expect(wizard.has("icom-host") && !wizard.has("network-wfview") && !wizard.has("icom-test"),
             "初次選 IC-705 的網路連線應直接顯示電台登入，資料不足時不送出");
    if (!wizard.click("network-bridge") || !wizard.click("network-native")) return;
    wizard.capture("02-connect-to-radio");
    if (!wizard.field("icom-host", "127.0.0.1") || !wizard.field("icom-port", "65536") ||
        !wizard.field("icom-user", "wizard") || !wizard.field("icom-password", "WrongLogin1")) return;
    c.expect(!wizard.has("icom-test"), "無效的 UDP 連接埠不能送出登入");
    if (!wizard.field("icom-port", port) || !wizard.click("icom-test") || !wizard.waitFor("icom-test")) return;
    c.expect(!wizard.has("next") && !wizard.has("network-ptt"), "登入未確認時不能取得控制或 PTT 選項");
    if (withPeer) {
        wizard.capture("03-login-retry");
        if (!wizard.field("icom-password", "RadioTest1") || !wizard.click("icom-test") || !wizard.waitFor("next")) return;
        wizard.capture("04-radio-connected");
        if (!wizard.field("icom-port", "65536")) return;
        c.expect(!wizard.has("next"), "修改已驗證的電台地址要重新連線");
        if (!wizard.field("icom-port", port) || !wizard.click("icom-test") || !wizard.waitFor("next") || !wizard.click("next")) return;
    } else if (!wizard.click("network-skip")) return;
    wizard.capture("05-station-audio");
    if (!wizard.nextAudio()) return;
    if (withPeer) {
        if (!wizard.click("switch") || !wizard.waitFor("finish")) return;
        c.expect(!wizard.has("switch"), "要讀回 USB-D 才能顯示電台確認");
        wizard.capture("06-mode-confirmed");
    } else c.expect(!wizard.has("switch"), "未連上電台時留給玩家在機身上操作");
    if (!wizard.click("finish")) return;
    const Settings saved = Settings::load(path);
    c.expect(saved.ptt_mode == original.ptt_mode && saved.serial_port == original.serial_port && saved.serial_baud == original.serial_baud &&
             saved.rig_host == original.rig_host && saved.rig_port == original.rig_port && saved.setup_network_host == original.setup_network_host &&
             saved.setup_network_port == original.setup_network_port && saved.input_device == original.input_device && saved.output_device == original.output_device,
             "直接連線只控制電台，不改動既有的 PTT、轉接服務或略過的音效設定");
    if (withPeer) c.expect(saved.setup_icom_network && saved.setup_icom_model == 3085 && saved.setup_icom_host == "127.0.0.1" && saved.setup_icom_port == port && saved.setup_icom_user == "wizard",
                           "儲存已驗證的電台位址、控制埠與使用者名稱");
    else c.expect(saved.setup_icom_host.empty() && saved.setup_icom_user.empty(), "連線未成功時不能儲存猜測的登入資訊");
    std::vector<std::uint8_t> bytes;
    c.expect(nbtv::tools::read_file(path, bytes), "可以讀回精靈儲存的設定");
    const std::string stored(bytes.begin(), bytes.end());
    c.expect(!contains(stored, "RadioTest1") && !contains(stored, "WrongLogin1"), "成功與失敗時輸入的密碼都不能存到設定檔");

    if (!wizard.open() || !wizard.click("model1") || !wizard.click(wizard.has("network") ? "network" : "next")) return;
    if (wizard.has("network-native") && !wizard.has("icom-host") && !wizard.click("network-native")) return;
    if (!withPeer && (!wizard.field("icom-host", "127.0.0.1") || !wizard.field("icom-port", port) || !wizard.field("icom-user", "wizard"))) return;
    c.expect(!wizard.has("icom-test"), "重開精靈需重新輸入密碼，即使前次登入資料都已填好");
    if (!wizard.field("icom-password", "RadioTest1")) return;
    c.expect(wizard.has("icom-test"), "同一台電台只需要再輸入密碼");
    if (!wizard.click("network-bridge") || !wizard.click("network-native")) return;
    c.expect(!wizard.has("icom-test"), "離開直接連線應清除這次填寫的密碼");
    if (withPeer) {
        if (!wizard.open() || !wizard.click("model3") || !wizard.field("search", "ic7610") ||
            !wizard.click("rig3078") || !wizard.click("network") || !wizard.field("icom-password", "RadioTest1")) return;
        c.expect(!wizard.has("icom-test"), "換另一款電台時不能沿用上一台的帳號和網址");
    }
    if (!wizard.open() || !wizard.click("model0") || !wizard.click(wizard.has("network") ? "network" : "next")) return;
    c.expect(wizard.has("network-wfview") && !wizard.has("icom-host"), "IC-7300 的網路流程使用轉接服務");
}

void test_cat_control(Check& c) {
    net::LineServer radio([hz = 7128000, mode = std::string("FM")](const std::string& cmd) mutable -> std::string {
        if (cmd == "+1") return "dump_caps:\nCaps dump for model: 3073\nCan get Frequency: Y\nCan set Frequency: Y\n"
                                "Can get Mode: Y\nCan set Mode: Y\nMode list: USB LSB FM PKTUSB PKTFM\nCan get PTT: Y\nRPRT 0\n";
        if (cmd == "+f") return "get_freq:\nFrequency: " + std::to_string(hz) + "\nRPRT 0\n";
        if (cmd == "+m") return "get_mode:\nMode: " + mode + "\nPassband: 2700\nRPRT 0\n";
        if (cmd == "+t") return "get_ptt:\nPTT: 0\nRPRT 0\n";
        if (cmd == "+F 7128005" || cmd == "+F 7128007") {
            hz = cmd == "+F 7128005" ? 7128005 : 7128007;
            return "set_freq: " + std::to_string(hz) + "\nRPRT 0\n";
        }
        if (cmd == "+M PKTUSB 0" || cmd == "+M PKTFM 0") {
            mode = cmd == "+M PKTUSB 0" ? "PKTUSB" : "PKTFM";
            return "set_mode: " + mode + " 0\nRPRT 0\n";
        }
        return "RPRT -11\n";
    });
    if (!radio.port()) return c.expect(false, "CAT 模擬電台無法啟動");
    Rig rig;
    App& app = *rig.app;
    OffscreenUI screen(app, 1120, 720, 1);
    if (!screen.ok()) return c.expect(false, screen.error());
    screen.frames();
    c.expect(!screen.ui().rect_of("##cat") && !app.can_control_cat(), "VOX 隱藏 CAT 按鈕");
    keep_screen(screen, "cat-vox");
    app.settings.ptt_mode = PTTMode::cat;
    screen.frames();
    c.expect(screen.click("##cat") && screen.ui().rect_of("##catsettings") && !screen.ui().rect_of("##catread"),
             "序列埠 CAT 尚未設定完成時可前往設定");
    app.settings.ptt_mode = PTTMode::serial;
    screen.frames();
    c.expect(!screen.ui().rect_of("##cat") && !screen.ui().rect_of("##catsettings") && !app.can_control_cat(),
             "改用 RTS 或 DTR 時關閉 CAT 面板並隱藏按鈕");
    app.settings.ptt_mode = PTTMode::rigctld;
    app.settings.rig_host = "127.0.0.1";
    app.settings.rig_port = std::to_string(radio.port());
    app.settings.reporter_enabled = true;
    app.set_reporter_frequency("7140");
    app.set_schedule_armed(true);
    screen.frames();
    c.expect(screen.click("##cat") && !app.cat_busy && radio.received().empty(), "排程中開啟面板不可連線");
    screen.press_escape();
    app.set_schedule_armed(false);
    app.run_cat(7128005);
    c.expect(!app.cat_busy, "未讀取電台時不能寫入");
    screen.frames();
    c.expect(!screen.ui().rect_of("##catread") && screen.click("##cat"), "切回 rigctld 時只恢復 CAT 按鈕");
    auto finish = [&] {
        if (!rig.wait(6, [&] { return !app.cat_busy; })) return false;
        screen.frames();
        return app.cat_reading() && app.cat_reading()->state.status == NBTV_CAT_OK;
    };
    if (!finish()) return c.expect(false, "開啟 CAT 未自動讀取電台");
    c.expect(app.reporter_uses_cat() && app.reporter_frequency() == "7128.000" && app.settings.reporter_khz == "7140",
             "CAT 讀回頻率可用於通報，不能覆寫手動設定");
    app.set_reporter_frequency("7140.25");
    c.expect(!app.reporter_uses_cat() && app.reporter_frequency() == "7140.25", "手動通報不應調整電台");
    const std::vector<std::string> one_read{"+1", "+f", "+m"};
    c.expect(radio.received() == one_read, "開啟 CAT 只讀取一次，重繪不重送");
    screen.press_escape();
    if (!screen.click("##cat") || !finish()) return c.expect(false, "重開 CAT 應自動更新讀值");
    c.expect(radio.received().size() == 2 * one_read.size(), "重開面板只多讀取一次");
    if (!screen.click("##catread") || !finish()) return c.expect(false, "無法手動更新電台讀值");
    c.expect(radio.received().size() == 3 * one_read.size(), "手動更新只多讀取一次");
    const auto& initial = app.cat_reading()->state;
    c.expect(initial.mode == NBTV_CAT_FM && initial.modes == (NBTV_CAT_PKTUSB | NBTV_CAT_PKTFM) &&
             screen.ui().rect_of("##catkhz") && screen.ui().rect_of("##catmode/0") &&
             screen.ui().rect_of("##catmode/1") && !screen.ui().rect_of("##catmode/2"), "顯示 FM，只能切換 USB-D 和 FM-D");
    for (int read_only : {NBTV_CAT_USB, NBTV_CAT_FM}) {
        app.run_cat(0, read_only);
        c.expect(!app.cat_busy, "USB 和 FM 只能讀取");
    }
    auto edit_frequency = [&](const std::string& value) {
        c.expect(screen.click("##catkhz"), "點選 CAT 頻率欄");
        screen.type_text(value);
    };
    auto enter = [&](ImGuiKey key) {
        ImGui::GetIO().AddKeyEvent(key, true);
        screen.frames(1);
        ImGui::GetIO().AddKeyEvent(key, false);
        screen.frames(2);
    };
    edit_frequency("7128.0005");
    enter(ImGuiKey_Enter);
    c.expect(!app.cat_busy && radio.received().size() == 3 * one_read.size(), "無效的頻率按 Enter 不應調頻");
    edit_frequency("7128.008");
    c.expect(!screen.ui().rect_of("##catapply") && screen.click("##catmode/0"), "點選 USB-D 直接套用");
    app.set_schedule_armed(true);
    c.expect(app.cat_busy && !app.can_test_ptt() && !app.can_transmit() && !app.schedule_armed, "CAT 作業與發射互斥");
    if (!finish()) return c.expect(false, "無法讀回模式");
    c.expect(app.cat_reading()->state.mode == NBTV_CAT_PKTUSB && app.cat_reading()->state.hz == 7128000,
             "點選 USB-D 不送出仍在編輯的頻率");
    const auto after_mode = radio.received();
    c.expect(screen.click("##catmode/0") && !app.cat_busy && radio.received() == after_mode, "再按當前模式不重送");
    edit_frequency("7128.005");
    enter(ImGuiKey_Enter);
    if (!finish()) return c.expect(false, "無法讀回頻率");
    c.expect(app.cat_reading()->state.hz == 7128005, "CAT 頻率應保留到 1 Hz");
    c.expect(app.reporter_uses_cat() && app.reporter_frequency() == "7128.005", "已確認的頻率變更應更新通報");
    app.settings.rig_port = "0";
    c.expect(!app.reporter_uses_cat() && app.reporter_frequency() == "7140.25", "更換電台不能沿用前一台的頻率");
    app.settings.rig_port = std::to_string(radio.port());
    keep_screen(screen, "cat-control");
    edit_frequency("7128.005");
    enter(ImGuiKey_Enter);
    c.expect(!app.cat_busy, "相同頻率按 Enter 不重送");
    edit_frequency("7128.007");
    enter(ImGuiKey_KeypadEnter);
    if (!finish() || app.cat_reading()->state.hz != 7128007) return c.expect(false, "數字鍵盤 Enter 應套用頻率");
    c.expect(screen.click("##catmode/1") && app.cat_busy, "點選 FM-D 直接套用");
    if (!finish()) return c.expect(false, "無法讀回 FM-D");
    c.expect(app.cat_reading()->state.mode == NBTV_CAT_PKTFM, "電台應回報 FM-D");
    edit_frequency("7128.006");
    c.expect(screen.click("##catfreq") && !finish(), "滑鼠設定頻率遇電台拒絕應顯示失敗");
    c.expect(!app.reporter_uses_cat() && app.reporter_frequency() == "7140.25", "變更未確認時回到手動通報頻率");
    screen.frames();
    c.expect(!app.cat_busy && !screen.ui().rect_of("##catkhz") && screen.ui().rect_of("##catread"),
             "失敗只提供手動重讀，不自動重試");
    app.settings.rig_port = "0";
    app.run_cat(7128006);
    c.expect(!app.cat_reading() && !app.cat_busy, "連線設定改變後不能沿用前一台的讀值");
    auto commands = radio.received();
    std::erase_if(commands, [](const std::string& cmd) { return cmd == "+1" || cmd == "+f" || cmd == "+m" || cmd == "+t"; });
    c.expect(commands == std::vector<std::string>{"+M PKTUSB 0", "+F 7128005", "+F 7128007", "+M PKTFM 0", "+F 7128006"} &&
             rig.ptt->keys().empty(),
             "只寫指定的數據模式與頻率，不操作 PTT");

    // SmartSDR for Mac 的精簡規格沒有 Can get／Can set 欄位。
    net::LineServer flex([](const std::string& cmd) -> std::string {
        if (cmd == "+1") return "dump_caps:\nCaps dump for model: 2\nModel name:\tFLEX-6600\n"
                                "Mfg name:\tSmartSDR for Mac — Common Radio Interface\nReceiver:\tA\n"
                                "Mode list:\tAM CW USB LSB RTTY FM PKTLSB PKTUSB PKTFM SAM FMN PKTAM\nRPRT 0\n";
        if (cmd == "+f") return "get_freq:\nFrequency: 14236000\nRPRT 0\n";
        if (cmd == "+m") return "get_mode:\nMode: PKTUSB\nPassband: 3094\nRPRT 0\n";
        if (cmd == "+t") return "get_ptt:\nPTT: 0\nRPRT 0\n";
        return "RPRT -11\n";
    });
    app.settings.rig_port = std::to_string(flex.port());
    screen.frames();
    if (!screen.click("##catread") || !finish()) return c.expect(false, "無法讀取 SmartSDR 模擬電台");
    const auto& slice = app.cat_reading()->state;
    c.expect(slice.receiver == 'A' && slice.hz == 14236000 && slice.mode == NBTV_CAT_PKTUSB && slice.width == 3094,
             "讀回 FLEX-6600 Slice A 的頻率、模式與頻寬");
    c.expect(slice.can_set_freq && slice.modes == (NBTV_CAT_PKTUSB | NBTV_CAT_PKTFM) &&
             screen.ui().rect_of("##catkhz") && screen.ui().rect_of("##catmode/0") &&
             screen.ui().rect_of("##catmode/1") && !screen.ui().rect_of("##catmode/2"),
             "SmartSDR 面板提供調頻、USB-D 和 FM-D");
    const auto queries = flex.received();
    c.expect(std::all_of(queries.begin(), queries.end(), [](const std::string& cmd) {
        return cmd == "+1" || cmd == "+f" || cmd == "+m" || cmd == "+t";
    }) && rig.ptt->keys().empty(), "讀取 SmartSDR 時不寫入、不按 PTT");
    keep_screen(screen, "cat-flex-6600");

    net::LineServer analog([](const std::string& cmd) -> std::string {
        if (cmd == "+1") return "dump_caps:\nCaps dump for model: 1\nCan get Frequency: Y\nCan set Frequency: Y\n"
                                "Can get Mode: Y\nCan set Mode: Y\nMode list: USB FM\nRPRT 0\n";
        if (cmd == "+f") return "get_freq:\nFrequency: 7128005\nRPRT 0\n";
        if (cmd == "+m") return "get_mode:\nMode: USB\nPassband: 2700\nRPRT 0\n";
        return "RPRT -11\n";
    });
    app.settings.rig_port = std::to_string(analog.port());
    screen.frames();
    if (!screen.click("##catread") || !finish()) return c.expect(false, "無法讀取只有 USB、FM 的電台");
    c.expect(app.cat_reading()->state.mode == NBTV_CAT_USB && screen.ui().rect_of("##catkhz") &&
             !screen.ui().rect_of("##catmode/0") && !screen.ui().rect_of("##catapply"), "無數據模式時只提供調頻");
    keep_screen(screen, "cat-frequency-only");
    const auto before = analog.received();
    app.settings.ptt_mode = PTTMode::none;
    screen.frames();
    app.run_cat(7128006);
    c.expect(!screen.ui().rect_of("##cat") && !screen.ui().rect_of("##catkhz") && !app.cat_busy,
             "改用 VOX 時立即隱藏已讀取的 CAT 面板");
    app.settings.ptt_mode = PTTMode::rigctld;
    screen.frames();
    c.expect(!screen.ui().rect_of("##catread") && !app.cat_reading() && analog.received() == before,
             "切回 rigctld 不沿用舊讀值，也不在開啟面板前連線");
    c.expect(screen.click("##cat") && finish() && screen.ui().rect_of("##catkhz") &&
             analog.received().size() == before.size() + one_read.size(), "重新開啟面板後自動讀取一次");
}

void test_mcp_settings(Check& c) {
    App app(Settings::load(""), false);
    OffscreenUI screen(app, 1280, 840, 1.0f);
    if (!screen.ok()) return c.expect(false, screen.error());
    screen.ui().show_settings = true;
    const auto bottom = [&] {
        screen.frames(3);
        screen.move_mouse(640, 520);
        screen.scroll(-40);
    };
    bottom();
    c.expect(screen.ui().rect_of("##aicopy") && screen.click("##aigoal"), "未啟用 MCP 時也可選擇 AI 設定提示詞");
    screen.frames(2);
    c.expect(screen.click("##aigoal/" + std::to_string(NBTV_AI_CLAUDE_FIXED)), "選擇固定網址的提示詞");
    const auto before = screen.ui().rect_of("##muse");
    c.expect(screen.click("##aipreview"), "可預覽 AI 設定提示詞");
    const auto after = screen.ui().rect_of("##muse");
    c.expect(before && after && after->y > before->y && !app.mcp_active() && !app.settings.mcp_enabled &&
             !app.muse.enabled(), "預覽提示詞應展開內容且不啟動服務");
    keep_screen(screen, "ai-setup-preview");
    c.expect(screen.click("##aipreview"), "收起 AI 設定提示詞");
    bottom();
    c.expect(screen.click("##mcp") && app.settings.mcp_enabled && !app.mcp_active(), "設定可開啟 MCP，但離屏介面不可建立服務");
    bottom();
    c.expect(!app.start_mcp_http(8765) && !app.mcp_http_port() && !app.rotate_mcp_http_token() && !app.copy_mcp_http_token(),
             "離屏測試不可建立 HTTP 服務，也不能產生或複製權杖");
    c.expect(!screen.ui().rect_of("##mcphttp") && !screen.ui().rect_of("##mcptoken"), "MCP 尚未啟動時不提供 HTTP 或權杖");
    c.expect(!screen.ui().rect_of("##claude") && !app.start_mcp_claude(8767) && !app.mcp_claude_port() &&
             !app.set_mcp_claude_cache_minutes(1440) && app.settings.claude_cache_minutes == 10 &&
             !app.publish_mcp_claude("https://mcp.example.com") && app.mcp_claude_url().empty() &&
             app.mcp_claude_code().empty() && !app.mcp_claude_connected() && !app.renew_mcp_claude(),
             "離屏測試不得開放 Claude 連接器或產生授權碼");
    app.stop_mcp_claude();
    c.expect(screen.click("##mcpimages") && app.settings.mcp_images && !app.settings.mcp_callsigns, "允許圖片不連帶允許呼號");
    c.expect(screen.click("##mcpcallsigns") && app.settings.mcp_callsigns, "可獨立授權呼號");
    c.expect(screen.click("##mcpnotify") && !app.settings.mcp_notify && !app.mcp_active(), "可停用通知，離屏介面仍未連線");
    c.expect(screen.click("##mcp") && !app.settings.mcp_enabled, "可以關閉 MCP");
    screen.frames(2);
    c.expect(!screen.ui().rect_of("##mcpimages") && !screen.ui().rect_of("##mcptest"), "關閉 MCP 時收起選項");
}

void test_ui_click(Check& c) {
    const std::unique_ptr<App> app = snapshot::make_receiving_app(true);
    OffscreenUI screen(*app, 1280, 840, 1.0f);
    if (!screen.ok()) return c.expect(false, "離屏繪圖起不來：" + screen.error());
    screen.frames(3);
    // 設定：打開、改呼號、選 PTT、關掉
    c.expect(screen.click("##settings") && screen.ui().show_settings, "按設定鈕要打開設定");
    screen.frames(2);
    if (voice::available()) {
        c.expect(screen.click("##microphone"), "從設定的音訊區選人聲麥克風");
        screen.press_escape();
        c.expect(screen.click("##speaker"), "從同一個音訊區選接收語音用的喇叭");
        screen.press_escape();
    }
    c.expect(screen.click("##callsign"), "點呼號的輸入框");
    screen.type_text("x");
    c.expect(app->settings.callsign == "BX4ACPX", "在呼號後面打一個字（自動轉大寫）：「" + app->settings.callsign + "」");
    // 電台卡片包含 HamDV 設定，輸入呼號後先捲到 PTT 區，再往下捲到訊雜比。
    screen.move_mouse(640, 520);
    screen.scroll(-4);
    c.expect(screen.click("##pttmode/rigctld") && app->settings.ptt_mode == PTTMode::rigctld, "選 PTT 的方式");
    c.expect(screen.click("##line/1") && app->settings.serial_line == SerialLine::dtr, "RTS／DTR 的切換");
    screen.move_mouse(640, 520);
    screen.scroll(-6);
    c.expect(screen.click("##snr") && app->settings.show_frame_snr, "勾「標示訊雜比」");
    screen.move_mouse(640, 520);
    screen.scroll(10);
    c.expect(screen.click("##closesettings") && !screen.ui().show_settings, "按叉叉關掉設定");
    screen.frames(2);
    c.expect(screen.click("##settings") && screen.ui().show_settings, "再打開一次");
    screen.frames(2);
    screen.move_mouse(640, 520);
    screen.scroll(-10);
    c.expect(screen.click("##language"), "打開語言的選單");
    screen.press_escape();
    screen.frames(2);
    screen.press_escape();
    c.expect(!screen.ui().show_settings, "按 Esc 關掉設定");
    screen.frames(2);
    // 設定開著的時候底下的按鈕按不到
    screen.ui().show_settings = true;
    screen.frames(3);
    const SourceKind before = app->settings.source_kind;
    if (const std::optional<UI::HitRect> rect = screen.ui().rect_of("##scale/1")) screen.click(rect->x + rect->w / 2, rect->y + rect->h / 2);
    c.expect(app->settings.scale_mode == ScaleMode::fill && app->settings.source_kind == before, "設定開著的時候，底下的東西不能被按到");
    screen.ui().show_settings = false;
    screen.frames(3);
    // 發射模式的選單
    c.expect(screen.click("##mode"), "按發射模式的鈕");
    screen.frames(2);
    c.expect(screen.click("##moderow/12") && app->settings.tx_mode_id == 12, "在選單裡選模式 12");
    screen.frames(2);
    c.expect(!screen.ui().rect_of("##moderow/12").has_value(), "選了之後選單要關掉");
    // 另外兩組（給 FM 用的大畫面、幀裡沒有導頻的）也選得到；選了之後送出的大小跟著變
    c.expect(app->tx_picture_size() == kStandardPicture, "模式 12 送出的是 96×72");
    for (const int id : {15, 7, 5}) {
        if (modes::find(id) == nullptr) continue;   // 少了權重檔：「模型與模式」那一項會指出來
        c.expect(screen.click("##mode"), "再按一次發射模式的鈕");
        screen.frames(2);
        if (id == 15) keep_screen(screen, "mode-menu");
        c.expect(screen.click("##moderow/" + std::to_string(id)) && app->settings.tx_mode_id == id && app->tx_picture_size() == PictureSize{192, 144},
                 "在選單裡選模式 " + std::to_string(id) + "：送出的大小要變成 192×144（選到的是模式 " + std::to_string(app->settings.tx_mode_id) + "，大小 " + app->tx_picture_size().text() + "）");
        screen.frames(2);
        c.expect(!screen.ui().rect_of("##moderow/" + std::to_string(id)).has_value(), "選了之後選單要關掉");
    }
    keep_screen(screen, "mode-chosen-large");
    c.expect(screen.click("##mode"), "選 HQ 發射模式");
    screen.frames(2);
    c.expect(screen.click("##moderow/10") && app->tx_picture_size() == PictureSize{288, 216}, "模式 10 應送出 288×216");
    screen.frames(2);
    c.expect(screen.click("##hqgroups"), "打開每張組數");
    screen.frames(2);
    c.expect(screen.click("##hqgroups/4") && app->settings.hq_groups == 4, "設定 HQ 每張四組");
    screen.frames(2);
    c.expect(screen.click("##mode"), "再按一次發射模式的鈕");
    screen.frames(2);
    c.expect(screen.click("##moderow/9") && app->tx_picture_size() == PictureSize{288, 216}, "選模式 9");
    screen.frames(2);
    c.expect(!screen.ui().rect_of("##hqgroups") && app->settings.hq_groups == 4, "模式 9 固定四組，保留模式 10 的組數");
    c.expect(screen.click("##mode"), "再開啟發射模式選單");
    screen.frames(2);
    c.expect(screen.click("##moderow/12") && app->settings.tx_mode_id == 12 && app->tx_picture_size() == kStandardPicture, "換回模式 12：送出的大小變回 96×72");
    screen.frames(2);
    // 右側欄
    c.expect(screen.click("##scale/1") && app->settings.scale_mode == ScaleMode::fit, "縮放方式：完整");
    c.expect(screen.click("##canvas") && app->settings.canvas_enabled && app->settings.canvas_text == "CQ BX4ACPX", "打開畫布，自動填上「CQ 呼號」：「" + app->settings.canvas_text + "」");
    c.expect(screen.click("##canvaspos/1") && app->settings.canvas_position == CanvasPosition::bottom, "畫布印在下緣");
    c.expect(screen.click("##source/1") && app->settings.source_kind == SourceKind::video, "來源：影片檔");
    c.expect(screen.click("##source/2") && app->settings.source_kind == SourceKind::images, "來源：圖片序列");
    screen.frames(2);
    c.expect(screen.click("##chooseimages"), "圖片序列的「選擇…」鈕");
    screen.frames(2);
    c.expect(screen.ui().rect_of("##imagesmenu/files").has_value() && screen.ui().rect_of("##imagesmenu/folder").has_value(), "按「選擇…」要問是選圖片檔還是選資料夾");
    keep_screen(screen, "images-choose-menu");
    screen.press_escape();
    screen.frames(2);
    c.expect(!screen.ui().rect_of("##imagesmenu/files").has_value() && !screen.ui().rect_of("##previmage").has_value(), "按 Esc 關掉那個選單；還沒選圖片時沒有上一張、下一張");
    c.expect(screen.click("##source/1") && app->settings.source_kind == SourceKind::video, "換回影片檔");
    // 最近收到：點第三張
    c.expect(screen.click("##thumb/2") && app->selected_id == std::optional<std::uint64_t>(app->history[2].id), "點縮圖看那一張");
    c.expect(screen.click("##thumb/0") && !app->selected_id.has_value(), "點最新的那張：回到跟著最新的");
    c.expect(screen.click("##selectrecent") && app->selecting_video_frames, "開啟影片選取");
    screen.frames(2);
    c.expect(screen.click("##thumb/0") && screen.click("##thumb/2"), "可選取兩張不連續的圖");
    const auto selected = app->video_frames();
    c.expect(selected.size() == 2 && selected.front().id == app->history[2].id && selected.back().id == app->history[0].id,
             "所選圖片依接收先後匯出");
    if (FileSource::ffmpeg_available()) {
        c.expect(screen.click("##exportselected"), "從最近收到匯出所選影片");
        screen.frames(2);
        c.expect(screen.ui().rect_of("##savevideogo").has_value(), "手選影片共用儲存選項");
        screen.press_escape();
        screen.frames(2);
    }
    c.expect(screen.click("##bulkframes") && app->video_frame_ids.size() == app->history.size(), "選取全部");
    screen.frames(2);
    c.expect(screen.click("##bulkframes") && app->video_frame_ids.empty(), "清除選取");
    c.expect(screen.click("##selectrecent") && !app->selecting_video_frames, "回到逐張瀏覽");
    screen.frames(2);
    // 定時發射
    c.expect(screen.click("##schedule"), "按定時發射的鈕");
    screen.frames(2);
    c.expect(screen.click("##armed") && app->schedule_armed, "打開定時發射");
    c.expect(screen.click("##interval/4") && app->settings.schedule_interval_minutes == schedule::intervals()[4], "改間隔");
    c.expect(screen.click("##busy") && !app->settings.schedule_skip_when_busy, "「正在收別人的畫面時不發射」的勾");
    screen.press_escape();
    app->set_schedule_armed(false);
    screen.frames(2);
    // 存影片：按了先跳出選項，勾不勾當下就記進設定
    if (FileSource::ffmpeg_available()) c.expect(screen.click("##savevideo"), "按「儲存影片」");
    else screen.ui().open_save_video_menu();   // 沒有 ffmpeg 時那個鈕是灰的，按不下去
    screen.frames(2);
    c.expect(screen.ui().rect_of("##stampsnr").has_value() && screen.ui().rect_of("##savevideogo").has_value(), "按「儲存影片」要先跳出選項與「儲存…」鈕");
    c.expect(!app->settings.stamp_video_snr && screen.click("##stampsnr") && app->settings.stamp_video_snr, "勾「在每一張的左上角印上訊雜比」");
    c.expect(screen.click("##stampsnr") && !app->settings.stamp_video_snr, "再按一次取消");
    c.expect(screen.click("##stampsnr") && app->settings.stamp_video_snr, "再勾起來");
    keep_screen(screen, "save-video-option");
    screen.press_escape();
    screen.frames(2);
    c.expect(!screen.ui().rect_of("##stampsnr").has_value() && app->settings.stamp_video_snr && !app->exporting_video, "按 Esc 關掉：勾的留著，沒有開始存檔");
    if (FileSource::ffmpeg_available()) {
        screen.click("##savevideo");
        screen.frames(2);
        // 沒有視窗的時候開不了系統的存檔對話框：按「儲存…」只會把這一小塊關掉
        c.expect(screen.click("##savevideogo"), "按「儲存…」");
        screen.frames(2);
        c.expect(!screen.ui().rect_of("##stampsnr").has_value() && !app->exporting_video, "按了「儲存…」之後那一小塊要關掉");
    }

    // 清除先詢問。取消與 Esc 都保留原來選看的圖片。
    const auto count = app->history.size();
    c.expect(screen.click("##thumb/2") && app->selected_id.has_value(), "選擇一張舊圖");
    const auto selected_id = app->selected_id;
    c.expect(screen.click("##clearrecent") && app->history.size() == count && screen.ui().rect_of("##confirmclearrecent"),
             "按清除只會開啟確認視窗");
    keep_screen(screen, "clear-recent");
    c.expect(screen.click("##cancelclearrecent") && app->history.size() == count && app->selected_id == selected_id, "取消後保留所有圖片和選取");
    screen.click("##clearrecent");
    screen.press_escape();
    c.expect(!screen.ui().rect_of("##confirmclearrecent") && app->history.size() == count && app->selected_id == selected_id, "Esc 不清除");
    c.expect(screen.click("##clearrecent") && screen.click("##confirmclearrecent") && app->history.empty() && !app->selected_id &&
             !app->displayed_frame() && !screen.ui().rect_of("##clearrecent"), "確認後清空最近收到與主畫面");
}

/// 介面：圖片序列的控制元件（上一張、下一張、滑桿、循環播放）真的有作用，預覽跟著換。
void test_ui_images(Check& c, const std::string& work) {
    const std::string folder = work + "/介面 ui-images";
    SDL_CreateDirectory(folder.c_str());
    const std::vector<Picture> pictures = {picture_or_gray("coffee"), picture_or_gray("rocket"), picture_or_gray("cat"), color_bars(), corner_marks()};
    for (std::size_t i = 0; i < pictures.size(); ++i) {
        if (!demo::write_picture_png(pictures[i], folder + "/shot" + std::to_string(i + 1) + ".png", 4)) return c.expect(false, "測試用的圖片檔寫不出來");
    }
    Rig rig(12);
    App& app = *rig.app;
    app.set_source_kind(SourceKind::images);
    OffscreenUI screen(app, 1280, 840, 1.0f);
    if (!screen.ok()) return c.expect(false, "離屏繪圖起不來：" + screen.error());
    const auto frames_until = [&](double timeout, const std::function<bool()>& condition) {
        const double deadline = uptime_seconds() + timeout;
        while (!condition()) {
            if (uptime_seconds() > deadline) return false;
            screen.frames(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    };
    const auto shows = [&](std::size_t index) { return app.source_preview != nullptr && demo::psnr(*app.source_preview, pictures[index]) > 45; };
    screen.frames(3);
    c.expect(!screen.ui().rect_of("##previmage").has_value() && !screen.ui().rect_of("##loopimages").has_value() && screen.ui().rect_of("##chooseimages").has_value(), "還沒選圖片時只有「選擇…」");
    c.expect(app.open_images({folder}, false) == 5, "選資料夾");
    c.expect(frames_until(10, [&] { return shows(0); }), "預覽應該是第一張");
    screen.frames(2);
    c.expect(screen.ui().rect_of("##previmage").has_value() && screen.ui().rect_of("##nextimage").has_value() && screen.ui().rect_of("##imageposition").has_value(), "選了圖片之後要有上一張、下一張與滑桿");
    c.expect(screen.click("##previmage") && app.image_index == 0, "已經是第一張時，「上一張」按了沒有作用");
    c.expect(screen.click("##nextimage") && app.image_index == 1 && frames_until(5, [&] { return shows(1); }), "按「下一張」：換到第二張，預覽跟著換");
    c.expect(screen.click("##nextimage") && screen.click("##nextimage") && app.image_index == 3, "再按兩次：第四張");
    c.expect(screen.click("##previmage") && app.image_index == 2 && frames_until(5, [&] { return shows(2); }), "按「上一張」：回到第三張");
    if (voice::available()) {
        c.expect(screen.click("##purevoice/v1") && app.pure_voice_selected() && app.settings.voice_only_layout == VoiceLayout::voice_only_v1 &&
                     screen.click("##purevoice/v2") && app.pure_voice_selected() && app.settings.voice_only_layout == VoiceLayout::voice_only_v2 &&
                     screen.click("##picturemode") && !app.pure_voice_selected() && !app.settings.voice_enabled && app.image_index == 2 && shows(2) && rig.ptt->keys().empty(),
                 "無語音的圖片序列快切來回仍停在第三張，不按 PTT");
    }
    // 滑桿：按在最右邊是最後一張，最左邊是第一張，正中間是第三張
    if (const std::optional<UI::HitRect> bar = screen.ui().rect_of("##imageposition")) {
        screen.click(bar->x + bar->w - 1, bar->y + bar->h / 2);
        c.expect(app.image_index == 4 && frames_until(5, [&] { return shows(4); }), "滑桿拉到最右邊：最後一張（在第 " + std::to_string(app.image_index + 1) + " 張）");
        c.expect(screen.click("##nextimage") && app.image_index == 4, "已經是最後一張時，「下一張」按了沒有作用");
        screen.click(bar->x + 1, bar->y + bar->h / 2);
        c.expect(app.image_index == 0, "滑桿拉到最左邊：第一張（在第 " + std::to_string(app.image_index + 1) + " 張）");
        screen.click(bar->x + bar->w / 2, bar->y + bar->h / 2);
        c.expect(app.image_index == 2, "滑桿按在正中間：五張裡的第三張（在第 " + std::to_string(app.image_index + 1) + " 張）");
    }
    // 滑鼠停在檔名的框上：跳出一小塊說明，寫著下一張要送的圖片的完整路徑
    {
        screen.move_mouse(5, 5);
        screen.frames(3);
        const std::vector<std::uint8_t> away = screen.pixels();
        const std::optional<UI::HitRect> choose = screen.ui().rect_of("##chooseimages");
        if (choose) screen.move_mouse(choose->x - 120, choose->y + choose->h / 2);
        screen.frames(30);   // 說明要停一下才出現
        const std::vector<std::uint8_t> hovering = screen.pixels();
        std::size_t changed = 0;
        for (std::size_t i = 0; i + 2 < away.size() && i + 2 < hovering.size(); i += 3) changed += away[i] != hovering[i] || away[i + 1] != hovering[i + 1] || away[i + 2] != hovering[i + 2] ? 1 : 0;
        c.expect(choose && changed > 1500, "滑鼠停在圖片檔名的框上應該跳出說明（畫面上變了 " + std::to_string(changed) + " 個點）");
        keep_screen(screen, "images-name-tooltip");
        screen.move_mouse(5, 5);
        screen.frames(3);
    }
    c.expect(!app.settings.loop_images && screen.click("##loopimages") && app.settings.loop_images && app.settings.loop_video, "勾圖片序列的「循環播放」（和影片檔的是分開的兩個設定）");
    c.expect(screen.click("##loopimages") && !app.settings.loop_images, "再按一次取消");
    // 小視窗的來源區：先捲到滑桿，用它選第四張，再用固定在側欄底部的按鈕發射。
    OffscreenUI compact(app, 960, 540, 1.0f);
    compact.frames(3);
    const auto source_area = compact.ui().rect_of("##sourcearea");
    if (!source_area) return c.expect(false, "高度不足時應可捲動圖片來源");
    compact.move_mouse(source_area->x + source_area->w / 2, source_area->y + source_area->h / 2);
    auto slider = compact.ui().rect_of("##imageposition");
    const auto visible = [&] { return slider && slider->y >= source_area->y && slider->y + slider->h <= source_area->y + source_area->h; };
    for (int step = 0; !visible() && step < 30; ++step) {
        compact.scroll(slider && slider->y < source_area->y ? 0.5f : -0.5f);
        slider = compact.ui().rect_of("##imageposition");
    }
    if (!visible()) return c.expect(false, "小視窗捲動後應能操作圖片滑桿");
    compact.click(slider->x + slider->w * 0.75f, slider->y + slider->h / 2);
    c.expect(app.image_index == 3, "小視窗在圖片滑桿四分之三處選到第四張");
    c.expect(frames_until(5, [&] { return shows(3) && app.can_transmit(); }), "位置移到第四張");
    compact.frames(2);
    const auto ready_slider = compact.ui().rect_of("##imageposition");
    c.expect(ready_slider && std::abs(ready_slider->y - slider->y) < 1, "圖片預覽載入後，滑桿不應移位");
    c.expect(compact.click("##transmit") && app.tx_phase != App::TxPhase::idle, "按「開始發射」");
    if (frames_until(20, [&] { return app.tx_phase == App::TxPhase::transmitting && app.tx_preview != nullptr; })) {
        compact.frames(2);
        keep_screen(compact, "images-transmitting");
    }
    c.expect(frames_until(40, [&] { return app.tx_phase == App::TxPhase::idle; }), "圖片送完要自己停止");
    c.expect(app.tx_frames_sent == 2 && app.image_index == 0, "從第四張開始應該送兩張（送出 " + std::to_string(app.tx_frames_sent) + " 張），位置回到第一張");
    c.expect(rig.wait(3, [&] { return rig.ptt->keys().size() == 2; }) && rig.ptt->keys() == std::vector<bool>({true, false}), "PTT 按下一次、放開一次");
    const std::vector<DecodedFrame> received = decode(rig.sink->take());
    c.expect(received.size() == 2 && received[0].picture && received[1].picture && demo::psnr(*received[0].picture, pictures[3]) > demo::psnr(*received[0].picture, pictures[4]) &&
                 demo::psnr(*received[1].picture, pictures[4]) > demo::psnr(*received[1].picture, pictures[3]),
             "送出去的應該是第四張、第五張");
}

void test_ui_transmit(Check& c) {
    Rig rig(12);
    rig.set_still(picture_or_gray("coffee"));
    OffscreenUI screen(*rig.app, 1280, 840, 1.0f);
    if (!screen.ok()) return c.expect(false, "離屏繪圖起不來：" + screen.error());
    const auto frames_until = [&](double timeout, const std::function<bool()>& condition) {
        const double deadline = uptime_seconds() + timeout;
        while (!condition()) {
            if (uptime_seconds() > deadline) return false;
            screen.frames(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    };
    c.expect(frames_until(5, [&] { return rig.app->can_transmit() && rig.app->source_preview != nullptr; }), "來源的預覽沒有出來");
    screen.frames(2);
    c.expect(screen.click("##transmit") && rig.app->tx_phase != App::TxPhase::idle, "按「開始發射」");
    c.expect(frames_until(40, [&] { return rig.app->tx_frames_sent >= 1; }), "應該送出一張");
    c.expect(!screen.ui().rect_of("##savevideo").has_value(), "發射中主畫面顯示的是送出的畫面，沒有存檔的按鈕");
    c.expect(screen.click("##transmit") && rig.app->tx_phase == App::TxPhase::stopping, "再按一次：送完這張就停");
    c.expect(frames_until(20, [&] { return rig.app->tx_phase == App::TxPhase::idle; }), "要回到待機");
    c.expect(rig.wait(3, [&] { return rig.ptt->keys().size() == 2; }) && rig.ptt->keys() == std::vector<bool>({true, false}), "PTT 按下一次、放開一次");
    c.expect(decode(rig.sink->take()).size() == static_cast<std::size_t>(rig.app->tx_frames_sent), "從介面按出來的發射，送出的每一張都解得出來");
}

// 接收的音訊交給兩條執行緒（app.cpp 的 Engine）：一條算瀑布圖的頻譜，一條做解調與解畫面。
// 這裡不開音訊裝置，把音訊像音訊的執行緒那樣一段一段交進去；用 debug_hold_decoder 讓解畫面的那一條停住，
// 等於一台解一張畫面要很久的電腦——停多久由測試決定，不靠計時，快的慢的電腦上結果都一樣。
// ---------------------------------------------------------------- 同時送語音

/// 像語音的測試聲音（48 kHz）：基頻慢慢起伏的一串諧波，音量一陣一陣的。內容不重要，要的是有東西可以編。
std::vector<float> speech_like(double seconds) {
    const double two_pi = 6.283185307179586;
    std::vector<float> out(static_cast<std::size_t>(seconds * kSampleRate));
    double phase = 0;
    for (std::size_t n = 0; n < out.size(); ++n) {
        const double t = static_cast<double>(n) / kSampleRate;
        phase += (130 + 30 * std::sin(two_pi * 0.7 * t)) / kSampleRate;
        double v = 0;
        for (int harmonic = 1; harmonic <= 12; ++harmonic) v += std::sin(two_pi * harmonic * phase) / harmonic;
        out[n] = static_cast<float>(0.25 * v * (0.55 + 0.45 * std::sin(two_pi * 2.3 * t)));
    }
    return out;
}

void test_video_voice(Check& c, const std::string& work) {
    if (!voice::available()) return c.skip("這份程式沒有語音編解碼器", "voice");
    if (!FileSource::ffmpeg_available()) return c.skip("這台電腦沒有 ffmpeg", "ffmpeg");
    const char* configured = std::getenv("NBTV_VIDEO_VOICE_FIXTURE");
    const std::string path = configured ? configured : "apps/desktop/ffmpeg/samples/voice-track.mp4";
    if (!file_size(path, nullptr)) return c.skip("找不到含交替有聲／靜音的 AAC 影片：" + path, "video-voice-fixture");

    // 浮點音軌的峰值可以超過滿刻度。比較保留與截平這些峰值的兩個版本，驗證 App 依語音來源選擇編碼輸入。
    auto hot = speech_like(0.8);
    for (float& sample : hot) sample *= 7.0f;
    auto clipped = hot;
    for (float& sample : clipped) sample = std::clamp(sample, -1.0f, 1.0f);
    const auto encode = [](VoiceSource source, const std::vector<float>& pcm, double& level_db) {
        auto sender = VoiceSender::create(VoiceLayout::hf_split_v2, 11, source);
        if (!sender) return std::vector<float>{};
        auto air = sender->process(pcm.data(), static_cast<int>(pcm.size()), level_db);
        auto tail = sender->finish();
        air.insert(air.end(), tail.begin(), tail.end());
        return air;
    };
    for (auto source : {VoiceSource::video, VoiceSource::microphone}) {
        double full_level_db = -120, flat_level_db = -120;
        const auto full = encode(source, hot, full_level_db), flat = encode(source, clipped, flat_level_db);
        c.expect(!full.empty() && full.size() == flat.size(), "相同長度的輸入應產生相同長度的發射波形");
        if (source == VoiceSource::video) {
            c.expect(full != flat, "影片音量保護必須保留超出滿刻度的峰形");
            c.expect(full_level_db > -35 && full_level_db <= -27 && flat_level_db > -35 && flat_level_db <= -27,
                     "影片表頭應顯示峰值限制在 −27 dBFS 的編碼器輸入");
        } else {
            c.expect(full == flat, "麥克風應沿用原來的滿刻度範圍");
            c.expect(std::abs(full_level_db - 10 * std::log10(demo::power(hot))) < 0.01,
                     "麥克風表頭應顯示原音的均方根");
        }
    }
    // 這個 400 Hz 音調峰值為 −40 dBFS，低於保護門檻；影片音軌仍應固定再降 5 dB。
    std::vector<float> quiet_tone(kSampleRate);
    for (std::size_t i = 0; i < quiet_tone.size(); ++i)
        quiet_tone[i] = 0.01f * std::sin(2 * std::numbers::pi * 400 * i / kSampleRate);
    double quiet_db = -120;
    encode(VoiceSource::video, quiet_tone, quiet_db);
    c.expect(std::abs(quiet_db + 45) < 0.2, "低音量影片進入編碼器也應衰減 5 dB");

    // 此片從第 5.5 秒開始是靜音，播完後循環回到開頭的有聲段。確定是定位後的音軌，暫停後也不再交出取樣。
    FileSource file;
    if (file.open(path) || !file.has_audio()) return c.expect(false, "影片或 AAC 音軌開不起來");
    Sink pcm;
    file.set_audio_sink([&pcm](std::vector<float> block) {
        std::lock_guard<std::mutex> lock(pcm.mutex);
        pcm.samples.insert(pcm.samples.end(), block.begin(), block.end());
    });
    file.seek(5.5);
    file.play();
    const bool looped = demo::wait_until(nullptr, 6, [&] {
        std::lock_guard<std::mutex> lock(pcm.mutex);
        return pcm.samples.size() >= kSampleRate;
    });
    file.pause();
    const auto recorded = pcm.drain();
    if (looped) {
        const auto quiet = std::vector<float>(recorded.begin(), recorded.begin() + kSampleRate / 3);
        const auto voiced = std::vector<float>(recorded.begin() + kSampleRate * 2 / 3, recorded.begin() + kSampleRate);
        c.expect(demo::power(quiet) < 1e-6 && demo::power(voiced) > 1e-3, "移動位置與循環後，音軌應由靜音切回有聲段");
    } else c.expect(false, "影片循環後一直收不到滿一秒的音軌");
    file.seek(2.2);
    demo::spin(nullptr, 0.2);
    c.expect(pcm.take().empty(), "暫停與拖曳預覽不應播放音軌");
    file.play();
    const bool resumed = demo::wait_until(nullptr, 3, [&] {
        std::lock_guard<std::mutex> lock(pcm.mutex);
        return pcm.samples.size() >= kSampleRate / 4;
    });
    file.pause();
    c.expect(resumed && demo::power(pcm.drain()) > 1e-3, "從 2.2 秒恢復播放應立刻讀到該處的有聲段");
    file.set_audio_sink({});
    file.close();

    // 影片 6 秒，音軌只有前 1.2 秒。定位到第 2 秒後是正常的媒體靜音，即使 ffmpeg 一個 PCM 取樣都沒讀到。
    const auto shorter = work + "/short-audio.mp4";
    run_and_capture({FileSource::ffmpeg_path(), "-y", "-nostdin", "-v", "error", "-i", path, "-t", "1.2", "-i", path,
                     "-map", "0:v:0", "-map", "1:a:0", "-c", "copy", shorter}, 10);
    if (file.open(shorter) || !file.has_audio()) return c.expect(false, "短音軌的測試影片開不起來");
    std::atomic<int> quiet_blocks{0};
    std::atomic<bool> failed{false};
    file.set_audio_sink([&](std::vector<float> samples) {
        if (demo::power(samples) < 1e-10) ++quiet_blocks;
    }, [&](const std::string&, const std::string&) { failed = true; });
    file.seek(2);
    file.play();
    c.expect(demo::wait_until(nullptr, 4, [&] { return quiet_blocks >= 3; }) && !failed, "定位到音軌尾端後應送靜音並繼續播放畫面");
    file.close();
    file.set_audio_sink({});

    const std::pair<int, VoiceLayout> cases[] = {
        {3, VoiceLayout::standard}, {14, VoiceLayout::hf_split_v2}
    };
    for (const auto& [mode_id, layout] : cases) {
        Rig rig(mode_id);
        App& app = *rig.app;
        app.settings.loop_video = false;
        app.settings.voice_enabled = true;
        app.settings.voice_source = VoiceSource::video;
        app.settings.voice_layout = layout;
        std::optional<bool> opened;
        app.open_video(path, false, false, [&](bool ok) { opened = ok; });
        if (!rig.wait(10, [&] { return opened.has_value() && app.can_transmit(); }) || !opened.value_or(false)) {
            c.expect(false, "影片音軌端到端測試開不了影片");
            continue;
        }
        const auto test_case = "模式 " + std::to_string(mode_id) + " " + voice::layout_title(layout);
        c.expect(app.voice_with_transmit(), test_case + " 應可發射影片音軌");
        app.start_transmit();
        double loudest_input_db = -120;
        bool pause_offered = false;
        c.expect(rig.wait(25, [&] {
            pause_offered |= app.can_pause_picture();
            if (app.voice_tx_on) loudest_input_db = std::max(loudest_input_db, app.voice_tx_level_db.value_or(-120));
            return app.tx_phase == App::TxPhase::idle;
        }) && loudest_input_db > -30, "發射期間沒有取得影片裡的音訊");
        c.expect(!pause_offered, "使用影片音軌時不提供影像暫停");
        c.expect(loudest_input_db <= -27, "實際影片發射的表頭峰值應在 −27 dBFS 以內");
        c.expect(rig.wait_idle(3) && rig.ptt->keys() == std::vector<bool>({true, false}), "影片播完後應正常收尾並放開 PTT");
        auto air = rig.sink->drain();
        air.resize(air.size() + kSampleRate, 0.0f);
        auto receiver = VoiceReceiver::create(layout);
        if (!receiver) return c.expect(false, test_case + " 無法開啟語音接收器");
        std::vector<float> heard;
        for (std::size_t at = 0; at < air.size(); at += 960) {
            const auto speech = receiver->process(air.data() + at, static_cast<int>(std::min<std::size_t>(960, air.size() - at)));
            heard.insert(heard.end(), speech.begin(), speech.end());
        }
        // FARGAN 合成後仍應聽得出測試音軌的一秒有聲、一秒靜音。同步時間不是固定值，從前四秒（或已解出的完整兩秒週期）找起點。
        double contrast = 0;
        const int analyze = (static_cast<int>(std::min<std::size_t>(heard.size(), 4 * static_cast<std::size_t>(kSampleRate))) / (2 * kSampleRate)) * (2 * kSampleRate);
        if (analyze >= 2 * kSampleRate) {
            std::array<double, 20> envelope{};
            for (int i = 0; i < analyze; ++i)
                envelope[(i / (kSampleRate / 10)) % 20] += static_cast<double>(heard[i]) * heard[i];
            for (int phase = 0; phase < 20; ++phase) {
                double loud = 0, quiet = 0;
                for (int bin = 2; bin < 8; ++bin) {
                    loud += envelope[(phase + bin) % 20];
                    quiet += envelope[(phase + 10 + bin) % 20];
                }
                contrast = std::max(contrast, loud / std::max(quiet, 1e-10));
            }
        }
        c.expect(contrast > 2 && demo::power(heard) > 1e-7, test_case + " 沒有從發射波形解出影片交替的有聲與靜音");
        c.expect(receiver->status().overs_ended == 1, test_case + " 的 RADE V2 接收器應只解出一次結束標記");
        c.info(test_case + "：影片表頭最高 " + number(loudest_input_db, 0) + " dBFS，AAC 經 RADE 收回 " + number(heard.size() / double(kSampleRate), 1) + " 秒，接收器回報結束標記 " +
               std::to_string(receiver->status().overs_ended) + " 次，有聲／靜音功率差 " + number(10 * std::log10(std::max(contrast, 1e-10)), 1) + " dB");
    }
}

void test_contact_tags(Check& c) {
    c.expect(qsy_frequency_hz(" 7128,005 ") == 7128005 && qsy_frequency_hz("0.001") == 1 &&
             qsy_frequency_hz("18446744073709551.615") == UINT64_MAX &&
             !qsy_frequency_hz("18446744073709551.616") && !qsy_frequency_hz("7.1234") &&
             !qsy_frequency_hz("7.") && !qsy_frequency_hz("-7128") && !qsy_frequency_hz("0"),
             "QSY 的 kHz 應可精確到 1 Hz 並拒絕無效值及溢位");
    Rig rig(14);
    rig.set_still(picture_or_gray("rocket", rig.app->tx_picture_size()));
    App& app = *rig.app;
    OffscreenUI screen(app, 1280, 840, 1.0f);
    screen.frames();
    c.expect(screen.click("##tagcq") && app.tx_contact_tag.id == NBTV_TAG_CQ, "發射前可預選 CQ");
    c.expect(screen.click("##tagcq") && app.tx_contact_tag.id == NBTV_TAG_NONE, "再次點選 CQ 應取消標記");
    c.expect(screen.click("##tag73") && app.tx_contact_tag.id == NBTV_TAG_73, "發射前可預選 73");
    c.expect(screen.click("##tag73") && app.tx_contact_tag.id == NBTV_TAG_NONE, "再次點選 73 應取消標記");
    c.expect(screen.click("##tagcq") && app.tx_contact_tag.id == NBTV_TAG_CQ, "取消後可以重新選擇 CQ");
    app.start_transmit();
    c.expect(rig.wait(20, [&] { return app.tx_frames_sent >= 2; }), "CQ 應持續發射");
    screen.frames();
    c.expect(screen.click("##tagqsy"), "發射中可以打開 QSY 頻率欄");
    screen.frames();
    c.expect(screen.click("##qsyfrequency"), "能點選 QSY kHz 欄");
    screen.type_text("7128.005");
    c.expect(screen.click("##qsyapply") && app.tx_contact_tag.id == NBTV_TAG_QSY && app.tx_contact_tag.frequency_hz == 7128005,
             "發射中應能套用 QSY 7128.005 kHz");
    const int qsy_from = app.tx_frames_sent;
    c.expect(rig.wait(20, [&] { return app.tx_frames_sent >= qsy_from + 4; }), "QSY 應持續發射");
    screen.frames();
    c.expect(screen.click("##tagqsy") && app.tx_contact_tag.id == NBTV_TAG_NONE && app.tx_contact_tag.frequency_hz == 0,
             "再次點選 QSY 應取消標記與目的頻率");
    screen.frames();
    c.expect(!screen.ui().rect_of("##qsyfrequency"), "取消 QSY 不應開啟頻率欄");
    const int plain_from = app.tx_frames_sent;
    c.expect(rig.wait(20, [&] { return app.tx_frames_sent >= plain_from + 4; }), "取消後應繼續發射無標記畫面");
    c.expect(screen.click("##tag73") && app.tx_contact_tag.id == NBTV_TAG_73, "發射中可以改送 73");
    const int bye_from = app.tx_frames_sent;
    c.expect(rig.wait(20, [&] { return app.tx_frames_sent >= bye_from + 4; }), "73 應持續發射");
    app.stop_transmit();
    c.expect(rig.wait_idle(20) && app.tx_contact_tag.id == NBTV_TAG_NONE, "停發應清除標記");
    std::vector<int> changes;
    std::array<int, 4> seen{};
    for (const auto& frame : decode(rig.sink->drain())) {
        if (!frame.decoded) continue;
        const auto tag = frame.contact_tag;
        if (tag.id < NBTV_TAG_NONE || tag.id > NBTV_TAG_73) continue;
        if (tag.id == NBTV_TAG_QSY) c.expect(tag.frequency_hz == 7128005, "QSY 空中頻率應為整數 Hz");
        if (changes.empty() || changes.back() != tag.id) changes.push_back(tag.id);
        ++seen[static_cast<std::size_t>(tag.id)];
    }
    c.expect(changes == std::vector<int>({NBTV_TAG_CQ, NBTV_TAG_QSY, NBTV_TAG_NONE, NBTV_TAG_73}) &&
             std::all_of(seen.begin(), seen.end(), [](int count) { return count >= 2; }),
             "從發射波形解回的標記應依序為 CQ、QSY、無標記、73，各自連續至少兩張");
    app.start_transmit();
    rig.wait(20, [&] { return app.tx_frames_sent >= 1; });
    app.stop_transmit();
    c.expect(rig.wait_idle(20), "第二次發射要能結束");
    const auto plain = decode(rig.sink->drain());
    c.expect(!plain.empty() && std::all_of(plain.begin(), plain.end(), [](const auto& f) { return f.contact_tag.id == NBTV_TAG_NONE; }), "下次發射從第一張起就應沒有標記");
}

/// 同時送語音（程式裡有語音的編解碼器時）。用的是 app 真正的流程，音訊輸出、麥克風、喇叭都是模擬的：
///   * 開關開著、選 FM 用的模式：送出去的是合成的訊號——平常的接收機收不到，照同一種版面收的接收機每一張都收得到，
///     每張的時間是放慢之後的；語音那一路解得出語音，結尾有「結束」的標記；語音在 360–1220 Hz、畫面在 1335 Hz 以上
///   * 把那一段音訊當成收到的交給 app：畫面進了「最近收到」，知道收到了語音，喇叭有聲音
///   * 開關關掉、或版面配不上選的模式：照平常的送
///   * 版面選「短波分頻 V2」、短波的模式 8–14：畫面放慢 1.8 倍，語音與畫面分開——語音解得出來，
///     交給 app 接收時每張畫面只進「最近收到」一次
void test_voice(Check& c) {
    VoiceSnrHistory snr;
    snr.append(120, {true, -8});
    snr.append(150, {false, 77});
    snr.append(60, {true, std::numeric_limits<double>::quiet_NaN()});
    snr.append(60, {true, std::numeric_limits<double>::infinity()});
    snr.append(100, {true, 4});
    c.expect(snr.average(110, 440) == 2.0 && !snr.average(120, 390) && !snr.average(490, 500),
             "每張圖的語音 SNR 應依觀測與畫面重疊的取樣數加權，略過未鎖定與無效讀值");
    c.expect(snr.mostly_synced(0, 239) && !snr.mostly_synced(0, 240) && !snr.mostly_synced(110, 440) &&
             !snr.mostly_synced(120, 390) && !snr.mostly_synced(390, 390) && snr.mostly_synced(391, 490),
             "只計算幀內有效的同步取樣，須嚴格超過半幀，剛好一半或短暫同步仍保留無標頭原速畫面");
    snr.append(120, {true, 14}, VoiceSnrHistory::Band::pure);
    c.expect(snr.average(390, 610) == 4 && !snr.average(490, 610) && snr.mostly_synced(490, 610),
             "純語音同步可排除假畫面但不可混入圖片的分頻語音 SNR");
    snr.append(120, {true, 6}, VoiceSnrHistory::Band::split_nora);
    bool nora = false;
    c.expect(snr.average(490, 730, &nora) == 6 && nora && !snr.average(390, 730),
             "分頻 NORA V2 應保留波形資訊，跨編解碼器的畫面不混合 SNR");
    if (!voice::available()) return c.skip("這份程式沒有把語音的編解碼器編進來（建置時要加 -DNBTV_VOICE=ON）", "voice");
    const ModeInfo* mode = modes::find(3);
    if (mode == nullptr) return c.expect(false, "app 裡沒有模式 3");
    const Picture rocket = picture_or_gray("rocket", mode->picture);
    Rig rig(mode->id);
    rig.app->settings.voice_enabled = true;
    rig.app->settings.voice_layout = VoiceLayout::standard;
    rig.set_still(rocket);
    c.expect(rig.app->voice_on() && rig.app->voice_with_transmit(), "開關開著、選的是模式 3：按下發射應該和語音一起送");

    const std::vector<float> speech = speech_like(40);
    bool voice_seen = false, level_seen = false;
    /// 發射到送出 frames 張為止再按停止，回傳送出去的取樣。一邊發射、一邊當成麥克風照實際的時間在收音。
    /// interrupt_voice：先給一秒語音，等模擬輸出確實播到缺音才繼續。
    /// stall：按了停止、尾巴排進去之後，主執行緒卡住這麼多秒（收尾的那幾步都晚了）；0 是照平常
    const auto transmit = [&](int frames, bool interrupt_voice = false, double stall = 0) {
        rig.sink->drain();
        rig.ptt->take();
        const bool with_voice = rig.app->voice_with_transmit();
        rig.app->start_transmit();
        std::size_t prefix = 0;
        if (interrupt_voice) {
            const bool started = rig.wait(10, [&] { return rig.app->voice_tx_on; });
            c.expect(started, "模擬缺音：語音發射沒有啟動");
            if (started) {
                voice_seen = true;
                prefix = kSampleRate;
                rig.app->debug_speak(std::vector<float>(speech.begin(), speech.begin() + kSampleRate));
                c.expect(rig.wait(10, [&] { return rig.app->debug_voice_starved(); }), "模擬缺音：第一段語音送完後，輸出沒有播到缺音");
            }
        } else if (with_voice) {
            const bool started = rig.wait(10, [&] { return rig.app->voice_tx_on; });
            c.expect(started, "語音發射沒有啟動");
            if (started) {
                voice_seen = true;
                prefix = kSampleRate / 4;
                rig.app->debug_speak(std::vector<float>(speech.begin(), speech.begin() + static_cast<std::ptrdiff_t>(prefix)));
            }
        }
        std::atomic<bool> talking{true};
        std::thread talker([&] {
            std::size_t spoken = prefix;
            const auto began = std::chrono::steady_clock::now();
            while (talking.load()) {
                const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
                const std::size_t due = std::min(speech.size(), prefix + static_cast<std::size_t>(elapsed * kSampleRate));
                if (due > spoken) {
                    rig.app->debug_speak(std::vector<float>(speech.begin() + static_cast<std::ptrdiff_t>(spoken), speech.begin() + static_cast<std::ptrdiff_t>(due)));
                    spoken = due;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        });
        const bool sent = rig.wait(60, [&] {
            voice_seen = voice_seen || rig.app->voice_tx_on;
            level_seen = level_seen || (rig.app->voice_tx_level_db && *rig.app->voice_tx_level_db > -60);
            return rig.app->tx_frames_sent >= frames || rig.app->tx_phase == App::TxPhase::idle;
        });
        c.expect(sent && rig.app->tx_phase != App::TxPhase::idle, "發射沒有送到第 " + std::to_string(frames) + " 張");
        rig.app->stop_transmit();
        if (stall > 0) {
            demo::spin(rig.app.get(), 0.15);   // 讓尾巴排進輸出佇列
            std::this_thread::sleep_for(std::chrono::duration<double>(stall));
        }
        c.expect(rig.wait_idle(30), "送完之後要回到待機");
        talking.store(false);
        talker.join();
        c.expect(rig.ptt->take() == std::vector<bool>({true, false}), "PTT 要剛好按下一次、放開一次");
        return rig.sink->drain();
    };
    /// 把一段送出去的訊號交給語音的接收端：解出來的語音、有沒有同步過、同步時的訊雜比、收到幾次「結束」的標記（−1：接收端建不起來）
    struct Heard {
        std::vector<float> speech;
        bool ever_synced = false;
        double snr_db = 0;
        int overs = -1;
    };
    const auto listen = [](const std::vector<float>& audio, VoiceLayout layout = VoiceLayout::standard) {
        Heard out;
        const std::unique_ptr<VoiceReceiver> listener = VoiceReceiver::create(layout);
        if (!listener) return out;
        for (std::size_t at = 0; at < audio.size(); at += 960) {
            const std::vector<float> speech_out = listener->process(audio.data() + at, static_cast<int>(std::min<std::size_t>(960, audio.size() - at)));
            out.speech.insert(out.speech.end(), speech_out.begin(), speech_out.end());
            const VoiceReceiver::Status status = listener->status();
            if (status.synced) {
                out.ever_synced = true;
                out.snr_db = status.snr_db;   // 同步時的訊雜比（訊號沒了之後的讀數沒有意義）
            }
        }
        out.overs = listener->status().overs_ended;
        return out;
    };
    /// audio 裡 low–high Hz 的功率佔全部的幾成
    const auto share = [](const std::vector<float>& audio, double low, double high) {
        double inside = 0, total = 0;
        for (const std::array<float, kSpectrumBins>& row : demo::monitor_rows(audio)) {
            for (int bin = 0; bin < kSpectrumBins; ++bin) {
                const double power = std::pow(10.0, static_cast<double>(row[static_cast<std::size_t>(bin)]) / 10.0), hz = bin * kSpectrumMaxHz / (kSpectrumBins - 1);
                total += power;
                if (hz >= low && hz <= high) inside += power;
            }
        }
        return total > 0 ? inside / total : 0.0;
    };
    const auto good = [](const std::vector<DecodedFrame>& frames) {
        int count = 0;
        for (const DecodedFrame& frame : frames) count += frame.decoded && frame.header_ok && frame.callsign == "BX4ACP" ? 1 : 0;
        return count;
    };
    const auto padded = [](std::vector<float> audio) {
        const std::vector<float> pad = demo::silence(0.5);
        audio.insert(audio.end(), pad.begin(), pad.end());
        return audio;
    };

    // 1. 開關開著、FM 用的模式：和語音一起送
    const std::vector<float> together = padded(transmit(3));
    const int sent = rig.app->tx_frames_sent;
    c.expect(voice_seen, "發射中應該顯示正在送語音");
    c.expect(level_seen, "發射中應該讀得到麥克風的音量");
    c.expect(good(decode(together)) == 0, "和語音一起送的訊號，平常的接收機不應該收得到");
    std::vector<DecodedFrame> shared;
    {
        CoreReceiver receiver;
        receiver.set_duplex(VoiceLayout::standard);
        for (std::size_t at = 0; at < together.size(); at += 960) {
            receiver.push(together.data() + at, static_cast<int>(std::min<std::size_t>(960, together.size() - at)));
            while (std::optional<DecodedFrame> frame = receiver.poll_frame()) shared.push_back(std::move(*frame));
        }
    }
    c.expect(good(shared) == sent && sent >= 3, "和語音一起送：照同一種版面收到 " + std::to_string(good(shared)) + " 張，app 說送了 " + std::to_string(sent) + " 張");
    // 用影格本身和接收端的幀起點測時間，PTT 前導、等待語音尾標及裝置停機的靜音不屬於畫面。
    const auto check_picture_timing = [&](const std::vector<DecodedFrame>& frames, double factor, const std::string& label) {
        const double expected = mode->frame_seconds * factor;
        const double played = rig.app->tx_frame_progress;
        const auto samples = std::llround(played * kSampleRate);
        const auto expected_samples = std::llround(expected * kSampleRate);
        c.expect(samples == expected_samples, label + "：最後一張播出 " + std::to_string(samples) + " 個取樣，應為 " + std::to_string(expected_samples));
        std::optional<std::int64_t> previous;
        for (const auto& frame : frames) {
            if (!frame.decoded || !frame.header_ok || frame.callsign != "BX4ACP") continue;
            if (previous) {
                const double interval = (frame.frame_start_sample - *previous) * factor / NBTV_DUPLEX_PICTURE_RATE;
                c.expect(std::fabs(interval - expected) < 0.1, label + "：幀起點相隔 " + number(interval) + " 秒，應為 " + number(expected) + " 秒");
            }
            previous = frame.frame_start_sample;
        }
        return played;
    };
    const double per_frame = check_picture_timing(shared, voice::slow_factor(VoiceLayout::standard), "和語音一起送");
    const Heard first = listen(together);
    c.expect(first.overs >= 0, "語音的接收端建不起來");
    const std::vector<float>& heard = first.speech;
    const bool ever_synced = first.ever_synced;
    const double voice_snr = first.snr_db;
    const int overs = std::max(first.overs, 0);
    const double heard_seconds = static_cast<double>(heard.size()) / kSampleRate;
    c.expect(ever_synced && heard_seconds > 1.5, "語音那一路只解出 " + number(heard_seconds, 1) + " 秒的語音");
    c.expect(overs == 1, "語音的結尾收到 " + std::to_string(overs) + " 次「結束」的標記，應該是 1 次");
    c.expect(demo::power(heard) > 1e-6, "解出來的語音是靜音");
    const double voice_share = share(together, 340, 1240), picture_share = share(together, 1320, 2900);
    c.expect(voice_share > 0.25 && picture_share > 0.25 && voice_share + picture_share > 0.97,
             "頻譜不對：語音那一段佔 " + number(voice_share * 100, 0) + "%、畫面那一段佔 " + number(picture_share * 100, 0) + "%");
    c.info("和語音一起送 " + std::to_string(sent) + " 張都收到（每張 " + number(per_frame) + " 秒），平常的接收機收不到；語音解出 " + number(heard_seconds, 1) + " 秒、訊雜比 " +
           number(voice_snr, 0) + " dB、「結束」標記 " + std::to_string(overs) + " 次；功率：語音那一段 " + number(voice_share * 100, 0) + "%、畫面那一段 " +
           number(picture_share * 100, 0) + "%");
    // 這一段訊號在語音結束之前停三個數據幀再接著送：對方不必重新同步，「結束」的標記照樣收到。
    // （輸出在語音的佇列空掉之後，就是等到停的長度是數據幀的整數倍才接回去——見下面的第 7 步。）
    const int frame_samples = voice::gap_samples(VoiceLayout::standard);
    c.expect(frame_samples > 0, "語音的數據幀長度是 " + std::to_string(frame_samples));
    if (frame_samples > 0) {
        std::vector<float> paused = together;
        const std::size_t back = static_cast<std::size_t>((0.5 + voice::kEndSeconds + 0.25) * kSampleRate);
        paused.insert(paused.begin() + static_cast<std::ptrdiff_t>(paused.size() > back ? paused.size() - back : 0), static_cast<std::size_t>(3 * frame_samples), 0.0f);
        const int ends = listen(paused).overs;
        c.expect(ends == 1, "訊號在結尾前停三個數據幀（" + std::to_string(3 * frame_samples) + " 個取樣）：語音的結尾收到 " + std::to_string(ends) + " 次「結束」的標記，應該是 1 次");
    }

    // 2. 把這一段當成收到的交給 app：畫面進「最近收到」、知道收到了語音、喇叭有聲音
    const std::shared_ptr<Sink> speaker = std::make_shared<Sink>();
    rig.app->debug_use_simulated_speaker([speaker](const std::vector<float>& block) {
        std::lock_guard<std::mutex> lock(speaker->mutex);
        speaker->samples.insert(speaker->samples.end(), block.begin(), block.end());
    });
    const std::size_t before = rig.app->history.size();
    rig.app->debug_begin_receiving();
    bool app_heard = false, app_tuned = false;
    std::optional<double> last_hq_offset;
    const auto feed = [&](const std::vector<float>& audio) {
        const std::size_t block = static_cast<std::size_t>(kSampleRate / 5);
        for (std::size_t at = 0; at < audio.size(); at += block) {
            rig.app->debug_feed_input(std::vector<float>(audio.begin() + static_cast<std::ptrdiff_t>(at), audio.begin() + static_cast<std::ptrdiff_t>(std::min(audio.size(), at + block))));
            rig.wait(5, [&] { return rig.app->debug_receive_backlog() < 0.001; });
            demo::spin(rig.app.get(), 0.1);   // 狀態是攢一小段時間才交給介面的
            app_heard = app_heard || rig.app->voice_rx_synced;
            app_tuned = app_tuned || (rig.app->voice_rx_synced && !rig.app->voice_tuning_text().empty());
            if (rig.app->synced && rig.app->rx_mode_id >= 8 && rig.app->rx_mode_id <= 14 && rig.app->offset_hz) last_hq_offset = rig.app->offset_hz;
        }
    };
    feed(together);
    const bool heard_during = app_heard;
    feed(demo::silence(4));   // 訊號沒了：語音那一路要回到「沒有收到」
    const std::size_t received = rig.app->history.size() - before;
    c.expect(static_cast<int>(received) == sent, "交給 app 接收：「最近收到」多了 " + std::to_string(received) + " 張，應該是 " + std::to_string(sent) + " 張");
    c.expect(heard_during, "交給 app 接收：一直不知道收到了語音");
    c.expect(app_tuned && rig.app->voice_tuning_text().empty(), "分頻語音同步時應有語音頻偏，訊號消失後應清除");
    c.expect(!rig.app->voice_rx_synced, "訊號沒了之後還顯示收到語音");
    c.expect(demo::power(speaker->take()) > 1e-7, "交給 app 接收：喇叭沒有聲音");
    rig.app->debug_stop_receiving();
    c.info("app 接收：" + std::to_string(received) + " 張進了「最近收到」、知道收到了語音、喇叭有聲音");

    // 3. 發射中語音一陣一陣地來不及（電腦一時忙不過來）：送出去的語音會停一下再接著送。停的長度是數據幀的整數倍，
    //    對方不必重新同步；語音比平常晚了，仍要等「結束」標記播完才放開 PTT。
    {
        const std::vector<float> choppy = padded(transmit(3, true));
        const int gaps = rig.app->debug_voice_gaps();
        const Heard result = listen(choppy);
        c.expect(gaps >= 1, "語音來不及：語音的佇列應該空掉過，卻沒有");
        c.expect(result.overs == 1, "語音來不及（中途停了 " + std::to_string(gaps) + " 次）：語音的結尾收到 " + std::to_string(result.overs) + " 次「結束」的標記，應該是 1 次");
        c.expect(static_cast<double>(result.speech.size()) / kSampleRate > 1.5, "語音來不及：對方只解出不到 1.5 秒的語音");
        c.info("語音一陣一陣地來不及（中途停了 " + std::to_string(gaps) + " 次再接上）：對方照樣解得出語音、收到「結束」標記");
    }

    // 4. 按了停止、尾巴排進去之後主執行緒卡住兩秒：語音收尾的那一步晚了，「結束」的標記還是要送完才放開 PTT
    {
        const int ends = listen(padded(transmit(2, false, 2.0))).overs;
        c.expect(ends == 1, "收尾時主執行緒卡住兩秒：語音的結尾收到 " + std::to_string(ends) + " 次「結束」的標記，應該是 1 次");
        c.info("收尾時主執行緒卡住兩秒：「結束」標記照樣送完");
    }

    // 5. 開關關掉：照平常的送
    rig.app->settings.voice_enabled = false;
    c.expect(!rig.app->voice_with_transmit(), "開關關掉了不應該算「和語音一起送」");
    const std::vector<float> alone = padded(transmit(2));
    const int alone_sent = rig.app->tx_frames_sent;
    const auto alone_frames = decode(alone);
    c.expect(good(alone_frames) == alone_sent && alone_sent >= 2, "開關關掉之後，平常的接收機應該每一張都收到");
    const double alone_per_frame = check_picture_timing(alone_frames, 1.0, "開關關掉");
    c.info("開關關掉：照平常的送，" + std::to_string(alone_sent) + " 張、每張 " + number(alone_per_frame) + " 秒");

    // 6. 開關開著，切到短波模式（模式 12）：自動改用短波分頻 V2 與語音一起送（不再沿用 FM 標準版面）
    rig.app->settings.voice_enabled = true;
    if (const ModeInfo* hf12 = modes::find(12); hf12 != nullptr) {
        rig.app->settings.tx_mode_id = hf12->id;
        rig.set_still(picture_or_gray("rocket", hf12->picture));
        c.expect(!voice::supports(hf12, VoiceLayout::standard) &&
                     rig.app->compatible_picture_voice_layout() == VoiceLayout::hf_split_v2 && rig.app->voice_with_transmit(),
                 "模式 12 不是 FM 用的，啟用疊加語音時應自動切換為短波分頻 V2 並與語音一起送");
        const std::vector<float> other = padded(transmit(1));
        c.expect(good(decode(other)) == 0, "模式 12 以短波分頻 V2 發射時，平常的非分頻接收機不應解出畫面");
        std::vector<DecodedFrame> hf12_frames;
        {
            CoreReceiver receiver;
            receiver.set_duplex(VoiceLayout::hf_split_v2);
            for (std::size_t at = 0; at < other.size(); at += 960) {
                receiver.push(other.data() + at, static_cast<int>(std::min<std::size_t>(960, other.size() - at)));
                while (std::optional<DecodedFrame> frame = receiver.poll_frame()) hf12_frames.push_back(std::move(*frame));
            }
        }
        const Heard hf12_voice = listen(other, VoiceLayout::hf_split_v2);
        c.expect(good(hf12_frames) >= 1 && hf12_voice.ever_synced && hf12_voice.overs == 1 && demo::power(hf12_voice.speech) > 1e-7,
                 "模式 12 自動切換短波分頻 V2 後，分頻接收機應收到畫面並解出 RADE V2 語音與結束標記");
        c.info("模式 12 啟用疊加語音：自動改用短波分頻 V2，收到 " + std::to_string(good(hf12_frames)) + " 張畫面與 RADE V2 語音");
    }

    // 7. 輸出的語音佇列中途空掉：下一段語音接回去的時候，停的長度是那個單位（RADE V2 的一個數據幀）的整數倍
    //    （直接看輸出，不經過整個發射流程）
    for (const VoiceLayout gap_layout : {VoiceLayout::standard}) {
        const int frame_samples = voice::gap_samples(gap_layout);
        c.expect(frame_samples > 0, "語音中途停的單位是 " + std::to_string(frame_samples));
        if (frame_samples <= 0) continue;
        AudioOutput output(8);
        const std::shared_ptr<Sink> trace = std::make_shared<Sink>();
        output.simulated = true;
        output.simulated_sink = [trace](const std::vector<float>& block) {
            std::lock_guard<std::mutex> lock(trace->mutex);
            trace->samples.insert(trace->samples.end(), block.begin(), block.end());
        };
        output.voice_start_level = static_cast<std::size_t>(voice::kStartSeconds * kSampleRate);
        output.voice_gap_step = static_cast<std::size_t>(frame_samples);
        std::string error;
        if (output.start(0, &error)) {
            const std::vector<float> picture_half(static_cast<std::size_t>(6 * kSampleRate), 0.0f);   // 畫面那一半：內容不重要
            const std::vector<float> first_piece(static_cast<std::size_t>(0.3 * kSampleRate), 0.5f), second_piece(first_piece.size(), -0.5f);
            // 等語音的佇列播完（最多等五秒），再多等一下
            const auto drained = [&output](int extra_ms) {
                const double deadline = uptime_seconds() + 5;
                while (output.voice_queued_samples() > 0 && uptime_seconds() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(10));
                std::this_thread::sleep_for(std::chrono::milliseconds(extra_ms));
            };
            output.enqueue(picture_half);
            output.enqueue_voice(first_piece.data(), first_piece.size());
            drained(200);   // 播完，佇列空了一陣子
            output.enqueue_voice(second_piece.data(), second_piece.size());
            drained(100);
            output.stop();
            const std::vector<float> played = trace->take();
            std::ptrdiff_t last = -1, next = -1;
            for (std::size_t i = 0; i < played.size(); ++i) {
                if (played[i] > 0.25f) last = static_cast<std::ptrdiff_t>(i);
                if (played[i] < -0.25f && next < 0) next = static_cast<std::ptrdiff_t>(i);
            }
            if (last >= 0 && next > last) {
                const std::ptrdiff_t gap = next - last - 1;
                c.expect(gap > 0 && gap % frame_samples == 0, "語音的佇列空掉之後，停了 " + std::to_string(gap) + " 個取樣才接回去，不是那個單位（" + std::to_string(frame_samples) + "）的整數倍");
                c.info("語音的佇列空掉之後停了 " + std::to_string(gap) + " 個取樣（" + std::to_string(gap / frame_samples) + " 個單位，每個 " + std::to_string(frame_samples) + "）才接回去");
            } else {
                c.expect(false, "語音的佇列空掉之後：兩段語音沒有都播出來");
            }
        } else {
            c.expect(false, "模擬的輸出開不起來：" + error);
        }
    }

    // 9. 短波分頻 V2，走 App 的發射、接收與喇叭，檢查整張圖片在空中的時間。
    struct HqCase { int mode, groups; };
    for (const auto [id, groups] : {HqCase{8, 1}, {8, 2}, {9, 1}, {10, 1}, {14, 1}}) {
        const auto layout = VoiceLayout::hf_split_v2;
        const ModeInfo* hf = modes::find(id);
        if (!hf) return c.expect(false, "欠缺短波模型");
        const auto label = hf->name() + " " + voice::layout_title(layout);
        rig.app->settings.voice_layout = layout;
        rig.app->choose_mode(hf->id);
        rig.app->settings.hq_groups = 4;
        rig.app->settings.set_picture_groups(id, true, groups);
        rig.set_still(picture_or_gray("rocket", hf->picture));
        c.expect(rig.app->voice_with_transmit() && !voice::supports(mode, layout), label + " 應支援短波發射");
        c.expect(voice::gap_samples(layout) == 1920, label + " 應使用 V2 時序");
        const auto audio = padded(transmit(1));
        const int sent_hq = rig.app->tx_frames_sent;
        const double seconds = (static_cast<double>(audio.size()) / kSampleRate - 0.5 - App::kPttLeadSeconds - voice::kEndSeconds) / std::max(1, sent_hq);
        const double expected_seconds = hf->picture_seconds(groups) * 1.8;
        c.expect(std::fabs(seconds - expected_seconds) < 0.1, label + " 每張圖片實際送出 " + number(seconds) + " 秒");
        const auto heard = listen(audio, layout);
        c.expect(heard.ever_synced && heard.overs == 1 && demo::power(heard.speech) > 1e-7, label + " 應能同步、合成語音並解出一次結束標記");
        const std::size_t before_hq = rig.app->history.size();
        if (hf->progressive()) {
            rig.app->settings.set_picture_groups(id, true, groups == 1 ? rig.app->settings.picture_groups(id, false) : 1);  // RX 依空中標頭選模型
        }
        speaker->take();
        rig.app->debug_begin_receiving();
        app_heard = false;
        if (id == 8 && modes::find(15)) rig.app->choose_mode(15);  // 發射選擇 FM，仍應收齊短波畫面和 RADE V2
        last_hq_offset.reset();
        feed(demo::radio_channel(audio, demo::power(audio), std::nullopt, 12.0));
        c.expect(last_hq_offset && std::abs(*last_hq_offset - 12.0) < 2.0, label + " 的電台頻偏應為 +12 Hz，量到 " + number(last_hq_offset.value_or(0)) + " Hz");
        feed(demo::silence(2));
        rig.app->debug_stop_receiving();
        c.expect(app_heard && demo::power(speaker->take()) > 1e-7, label + " 應收到語音並播出");
        c.expect(rig.app->history.size() == before_hq + static_cast<std::size_t>(sent_hq), label + " 的圖片應在接收紀錄中每張只留一筆");
        if (rig.app->history.size() > before_hq) {
            const auto& received = rig.app->history.front();
            const int expected_hq = hf->progressive() ? groups : 0;
            c.expect(received.mode_id == hf->id && received.hq_received == expected_hq && received.callsign == "BX4ACP", label + " 應收齊畫面並解出呼號");
            c.expect(received.voice_snr_db.has_value(), label + " 即時收圖應記下這張圖的 RADE V2 SNR");
            c.expect(received.speech && received.speech->has_audio(received.speech->count), label + " 即時接收的分頻畫面應帶著實際解出的語音");
            if (hf->progressive()) {
                c.expect(received.hq_groups == groups && App::frame_stamp(received).find(hf->model_name_for_groups(groups)) != std::string::npos,
                         label + " 接收紀錄應顯示實際發送組數與模型");
            }
            c.expect(std::abs(App::video_timeline({received}).last_hold - std::max(1.0, expected_seconds)) < 1e-6, label + " 匯出影片時長應符合空中時長");
        }
        c.info(label + "：每張 " + number(seconds) + " 秒，語音解出 " + number(heard.speech.size() / double(kSampleRate), 1) +
               " 秒、結束標記 " + std::to_string(heard.overs) + " 次");
    }
}

/// 切到鏡頭或圖片序列時，語音來源換成麥克風（這兩種來源沒有影片音軌）；換回影片檔時不自動換回去。
void test_voice_source_switch(Check& c) {
    Settings settings = Settings::load("");
    settings.source_kind = SourceKind::video;
    settings.voice_source = VoiceSource::video;
    App app(std::move(settings), false);
    app.set_source_kind(SourceKind::camera);
    c.expect(app.settings.voice_source == VoiceSource::microphone, "切到鏡頭之後，語音來源還是影片音軌");
    app.set_source_kind(SourceKind::video);
    c.expect(app.settings.voice_source == VoiceSource::microphone, "切回影片檔時不應該自動換回影片音軌");
    app.settings.voice_source = VoiceSource::video;
    app.set_source_kind(SourceKind::images);
    c.expect(app.settings.voice_source == VoiceSource::microphone, "切到圖片序列之後，語音來源還是影片音軌");
    app.set_source_kind(SourceKind::video);
    app.settings.voice_source = VoiceSource::microphone;
    app.set_source_kind(SourceKind::camera);
    c.expect(app.settings.voice_source == VoiceSource::microphone, "原本就是麥克風：切到鏡頭之後應該還是麥克風");
    // 鏡頭模式固定鎖定為麥克風，即使試圖更改語音來源或重複切到鏡頭也必須維持麥克風
    app.set_voice_source(VoiceSource::video);
    c.expect(app.settings.voice_source == VoiceSource::microphone && app.voice_source_locked_to_microphone(),
             "鏡頭模式下嘗試切換語音來源應鎖定為麥克風");
    app.settings.voice_source = VoiceSource::video;
    app.set_source_kind(SourceKind::camera);
    c.expect(app.settings.voice_source == VoiceSource::microphone && app.effective_voice_source() == VoiceSource::microphone,
             "鏡頭模式下再次設為鏡頭時，語音來源仍須維持麥克風");
}

/// 測試用：48 kHz 的音訊照指定的格式寫成 WAV（取樣率、聲道數、位元數；32 位元寫成浮點）。每個聲道內容相同。
bool write_test_wav(const std::vector<float>& audio, const std::string& path, int rate, int channels, int bits) {
    std::vector<float> pcm = audio;
    if (rate != kSampleRate) {
        const SDL_AudioSpec from{SDL_AUDIO_F32, 1, kSampleRate}, to{SDL_AUDIO_F32, 1, rate};
        SDL_AudioStream* stream = SDL_CreateAudioStream(&from, &to);
        if (stream == nullptr) return false;
        SDL_PutAudioStreamData(stream, audio.data(), static_cast<int>(audio.size() * sizeof(float)));
        SDL_FlushAudioStream(stream);
        pcm.resize(static_cast<std::size_t>(std::max(0, SDL_GetAudioStreamAvailable(stream))) / sizeof(float));
        const int got = SDL_GetAudioStreamData(stream, pcm.data(), static_cast<int>(pcm.size() * sizeof(float)));
        pcm.resize(got > 0 ? static_cast<std::size_t>(got) / sizeof(float) : 0);
        SDL_DestroyAudioStream(stream);
    }
    const int bytes = bits / 8;
    const std::size_t size = pcm.size() * static_cast<std::size_t>(channels * bytes);
    std::vector<std::uint8_t> data;
    data.reserve(44 + size);
    const auto put32 = [&data](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) data.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    };
    const auto put16 = [&data](std::uint16_t v) {
        data.push_back(static_cast<std::uint8_t>(v));
        data.push_back(static_cast<std::uint8_t>(v >> 8));
    };
    const auto tag = [&data](const char* text) { data.insert(data.end(), text, text + 4); };
    tag("RIFF");
    put32(static_cast<std::uint32_t>(36 + size));
    tag("WAVE");
    tag("fmt ");
    put32(16);
    put16(bits == 32 ? 3 : 1);
    put16(static_cast<std::uint16_t>(channels));
    put32(static_cast<std::uint32_t>(rate));
    put32(static_cast<std::uint32_t>(rate * channels * bytes));
    put16(static_cast<std::uint16_t>(channels * bytes));
    put16(static_cast<std::uint16_t>(bits));
    tag("data");
    put32(static_cast<std::uint32_t>(size));
    for (const float x : pcm) {
        const float v = std::clamp(x, -1.0f, 1.0f);
        for (int ch = 0; ch < channels; ++ch) {
            if (bits == 16) {
                put16(static_cast<std::uint16_t>(static_cast<std::int16_t>(std::lround(v * 32767.0f))));
            } else if (bits == 24) {
                const std::int32_t i = static_cast<std::int32_t>(std::lround(v * 8388607.0f));
                for (int k = 0; k < 3; ++k) data.push_back(static_cast<std::uint8_t>(i >> (8 * k)));
            } else {
                std::uint32_t u;
                std::memcpy(&u, &v, 4);
                put32(u);
            }
        }
    }
    SDL_IOStream* out = SDL_IOFromFile(path.c_str(), "wb");
    if (out == nullptr) return false;
    const bool ok = SDL_WriteIO(out, data.data(), data.size()) == data.size();
    return SDL_CloseIO(out) && ok;
}

/// 解錄音檔：錄下來的空中訊號（各種格式的聲音檔、整個資料夾）交給 app，直接解出畫面與語音。
///   * 不同取樣率、聲道數、位元數的 WAV（有 ffmpeg 的話再加一個 FLAC）：每一張都解得出來，進「最近收到」，時間照錄音的時間
///   * 選的發射模式是短波的，FM 的錄音照樣解得出來（解錄音檔時搜尋全部的模式）；資料夾裡不是聲音檔的略過、讀不了的說明原因
///   * 和語音一起送的錄音：開著「同時送語音」時畫面與語音都解得出來（和同一段訊號直接解的一樣多），語音存成 WAV、時間和錄音對得上
///   * 解的時候不能發射；按停止之後排著的不再解；只有錄音檔的資料夾拖進視窗是解碼
void test_reporter_frequency(Check& c) {
    if (!voice::available()) return;
    std::atomic<int> hz{7128005};
    std::atomic_bool slow{false};
    net::LineServer radio([&](const auto& cmd) -> std::string {
        if (cmd != "+f" || !hz) return "RPRT -1\n";
        const int captured = hz.load();
        if (slow) std::this_thread::sleep_for(std::chrono::milliseconds(320));
        return "get_freq:\nFrequency: " + std::to_string(captured) + "\nRPRT 0\n";
    });
    if (!radio.port()) return c.expect(false, "無法建立本機讀頻服務");
    Rig rig(10);
    auto& app = *rig.app;
    auto& s = app.settings;
    s.ptt_mode = PTTMode::rigctld;
    s.rig_host = "127.0.0.1";
    s.rig_port = std::to_string(radio.port());
    s.reporter_enabled = true;
    app.set_reporter_frequency("7140");
    app.debug_reporter_cat_port = radio.port();
    app.reporter_editing = true;
    rig.wait(0.6, [] { return false; });
    c.expect(radio.received().empty(), "輸入設定期間不應查詢電台");
    app.reporter_editing = false;
    if (!rig.wait(2, [&] { return app.reporter_frequency() == "7128.005"; })) return c.expect(false, "未開啟 CAT 也應讀取頻率");
    c.expect(app.reporter_uses_cat() && s.reporter_khz == "7140" && !app.cat_busy && !app.cat_reading() && !app.reporter_settings_open,
             "通報讀頻不應佔用控制面板或改寫手動值");
    hz = 7129000;
    app.reporter_settings_open = true;
    c.expect(rig.wait(3.5, [&] { return app.reporter_frequency() == "7129.000"; }), "開啟設定期間持續更新通報頻率");
    app.reporter_settings_open = false;
    hz = 14236000;
    s.reporter_enabled = false;
    s.hamdv_enabled = true;
    s.voice_only_enabled = true;
    c.expect(rig.wait(1.8, [&] { return app.reporter_frequency() == "14236.000"; }), "單獨開啟 HamDV 也能在啟用語音後立即讀頻");
    s.reporter_enabled = true;
    hz = 14237000;
    c.expect(rig.wait(3.5, [&] { return app.reporter_frequency() == "14237.000"; }), "兩個通報服務共用 CAT 頻率");
    c.expect(radio.received() == std::vector<std::string>(4, "+f"), "只可送出四次讀頻");
    s.hamdv_enabled = false;
    hz = 0;
    c.expect(rig.wait(3.5, [&] { return !app.reporter_uses_cat() && app.reporter_frequency() == "7140"; }),
             "讀取失敗後使用手動頻率");
    const auto count = radio.received().size();
    s.reporter_enabled = false;
    rig.wait(0.3, [] { return false; });
    hz = 7111000;
    s.voice_only_enabled = false;
    app.set_spots_open(true);
    c.expect(rig.wait(2, [&] { return app.reporter_frequency() == "7111.000"; }) &&
             app.reporter_status() == NBTV_REPORTER_OFF && app.reporter_activity(true) == App::ReporterActivity::off,
             "僅開啟 Spots 也能讀取本台頻率，不會啟動公開回報");
    app.set_spots_open(true, App::SpotSource::hamdv);
    hz = 7112000;
    c.expect(rig.wait(3.5, [&] { return app.reporter_frequency() == "7112.000"; }), "兩個電台清單共用讀頻");
    app.set_spots_open(false);
    hz = 7113000;
    c.expect(rig.wait(3.5, [&] { return app.reporter_frequency() == "7113.000"; }) &&
             !s.hamdv_enabled && app.hamdv_status() == NBTV_REPORTER_OFF,
             "單開 HamDV 清單仍跟隨旋鈕，不會啟動公開回報");
    app.set_spots_open(false, App::SpotSource::hamdv);
    rig.wait(0.3, [] { return false; });
    c.expect(!app.reporter_uses_cat() && app.reporter_frequency() == "7140", "關閉兩個清單後不保留上次讀頻結果");
    const auto after_spots = radio.received().size();
    c.expect(after_spots == count + 3, "兩個清單共用通報讀頻，不重複查詢");
    slow = true;
    hz = 7007000;
    s.reporter_enabled = true;
    c.expect(rig.wait(2, [&] { return radio.received().size() > after_spots; }), "重新啟用後再次要求讀頻");
    s.ptt_mode = PTTMode::none;
    rig.wait(0.6, [] { return false; });
    c.expect(!app.reporter_uses_cat() && app.reporter_frequency() == "7140", "切換至 VOX 後忽略舊讀值");
    for (const auto& cmd : radio.received()) c.expect(cmd == "+f" || cmd == "f", "不得寫入頻率、操作 PTT 或查詢其他參數");

    // 已開始讀頻時，按下 PTT 也必須等待該連線結束。用模擬 PTT 確認工作順序，
    // 避免單執行緒測試伺服器本身就把兩條連線排成先後。
    std::atomic_bool pressed_early{false};
    net::LineServer delayed([&](const auto&) {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        pressed_early = !rig.ptt->keys().empty();
        return "get_freq:\nFrequency: 7113333\nRPRT 0\n";
    });
    if (!delayed.port()) return c.expect(false, "無法建立延遲讀頻服務");
    s.ptt_mode = PTTMode::rigctld;
    s.rig_port = std::to_string(delayed.port());
    app.debug_reporter_cat_port = delayed.port();
    s.voice_only_enabled = true;
    if (!rig.wait(2, [&] { return !delayed.received().empty(); })) return c.expect(false, "重新讀頻");
    app.start_transmit();
    c.expect(rig.wait(3, [&] { return app.tx_phase == App::TxPhase::transmitting && app.reporter_frequency() == "7113.333"; }) &&
             !pressed_early && delayed.received() == std::vector<std::string>{"+f"}, "發射前先完成查頻，不取消首讀或重查");
    app.abort_transmit();
    c.expect(rig.wait_idle(3) && rig.ptt->take() == std::vector<bool>{true, false}, "讀頻後發射也能立即放開");
    app.set_reporter_frequency("7140");
    if (!rig.wait(2, [&] { return delayed.received().size() == 2; })) return c.expect(false, "再次讀頻");
    app.start_transmit();
    app.stop_transmit();
    c.expect(rig.wait(2, [&] { return app.reporter_frequency() == "7113.333"; }), "取消發射後完成首讀");
    rig.wait(0.2, [] { return false; });
    c.expect(rig.ptt->keys().empty() && app.tx_phase == App::TxPhase::idle, "等候讀頻期間取消發射不可短按 PTT");
}

void test_ux_transition(Check& c, const std::string& work) {
    // 1. 自訂快捷鍵：解析、合法性、存取、錄製與觸發發射
    {
        const KeyShortcut def = KeyShortcut::default_transmit();
        c.expect(def.is_allowed() && !def.display_text().empty() && !def.encode().empty(), "預設發射快捷鍵應合法且有顯示名稱");
        c.expect(KeyShortcut::decode(def.encode()) == def, "預設快捷鍵編碼與解碼應一致");
        const auto f8 = KeyShortcut::decode("F8");
        const auto alt_t = KeyShortcut::decode("Alt+T");
        c.expect(f8.has_value() && f8->is_allowed() && f8->matches(SDLK_F8, SDL_KMOD_NONE), "功能鍵 F8 應允許單獨作為快捷鍵");
        c.expect(alt_t.has_value() && alt_t->is_allowed() && alt_t->matches(SDLK_T, SDL_KMOD_LALT), "Alt+T 應允許且不分左右 Alt");
        c.expect(!KeyShortcut::decode("T").has_value() && !KeyShortcut::decode("Shift+T").has_value(), "裸按打字鍵與僅 Shift+字母必須拒絕");
        c.expect(!KeyShortcut::decode("Alt+F4").has_value() && !KeyShortcut::decode("Ctrl+C").has_value() && !KeyShortcut::decode("Ctrl+Q").has_value(),
                 "系統保留快捷鍵必須拒絕");
        c.expect(KeyShortcut::parse_key(SDLK_ESCAPE, SDL_KMOD_NONE).action == KeyShortcut::ParseAction::cancel, "單按 Esc 應取消錄製");
        c.expect(KeyShortcut::parse_key(SDLK_BACKSPACE, SDL_KMOD_NONE).action == KeyShortcut::ParseAction::clear, "單按 Backspace 應清除快捷鍵");
        c.expect(KeyShortcut::parse_key(SDLK_LCTRL, SDL_KMOD_LCTRL).action == KeyShortcut::ParseAction::modifier_only, "純修飾鍵不應視為錯誤輸入");
        c.expect(KeyShortcut::parse_key(SDLK_A, SDL_KMOD_NONE).action == KeyShortcut::ParseAction::rejected, "裸按 A 應拒絕");

        // 設定檔持久化：自訂值、明確清除（none）與模型過渡期旗標
        const std::string path = work + "/ux-settings.txt";
        SDL_RemovePath(path.c_str());
        Settings s = Settings::load(path);
        c.expect(s.transmit_hotkey == def && s.model_generation == ModelGeneration::legacy && !s.legacy_model_notice_seen,
                 "初次載入應有預設快捷鍵、舊版模型與未看過過渡說明");
        s.transmit_hotkey = *f8;
        s.model_generation = ModelGeneration::clean_room;
        s.legacy_model_notice_seen = true;
        s.save();
        Settings back = Settings::load(path);
        c.expect(back.transmit_hotkey == *f8, "自訂快捷鍵應存檔後讀回");
        c.expect(back.model_generation == (Models::shared().has_clean_room_models() ? ModelGeneration::clean_room : ModelGeneration::legacy),
                 "模型世代應存檔後讀回");
        c.expect(back.legacy_model_notice_seen, "過渡說明已看過旗標應存檔後讀回");
        back.transmit_hotkey.reset();
        back.save();
        const Settings cleared = Settings::load(path);
        c.expect(!cleared.transmit_hotkey.has_value(), "明確清除快捷鍵後重新載入不得還原為預設值");
    }

    // 快捷鍵錄製 UI 與主視窗觸發／停止發射（忽略重複鍵與輸入中狀態）
    {
        Rig rig(14);
        rig.set_still(picture_or_gray("cat"));
        App& app = *rig.app;
        app.settings.legacy_model_notice_seen = true;
        OffscreenUI screen(app, 1280, 840, 1.0f);
        if (!screen.ok()) return c.expect(false, screen.error());
        screen.frames(3);
        c.expect(screen.click("##settings") && screen.ui().show_settings, "打開設定以錄製快捷鍵");
        screen.frames(3);
        screen.move_mouse(640, 520);
        screen.scroll(-20);
        c.expect(screen.click("##hotkeyrecord") && screen.ui().recording_hotkey(), "點擊錄製按鈕應進入錄製狀態");
        SDL_KeyboardEvent ev{};
        ev.down = true;
        ev.key = SDLK_T;
        ev.mod = SDL_KMOD_NONE;
        c.expect(screen.ui().handle_key_event(ev) && screen.ui().recording_hotkey(), "裸按 T 應被拒絕且維持錄製狀態");
        ev.key = SDLK_F9;
        ev.mod = SDL_KMOD_NONE;
        c.expect(screen.ui().handle_key_event(ev) && !screen.ui().recording_hotkey() &&
                     app.settings.transmit_hotkey == KeyShortcut{SDLK_F9, SDL_KMOD_NONE},
                 "按下 F9 應儲存新快捷鍵並結束錄製");
        screen.frames(2);
        screen.press_escape();
        c.expect(!screen.ui().show_settings, "按 Esc 關閉設定視窗");
        screen.frames(2);
        // 按鍵重複不應觸發
        ev.repeat = true;
        c.expect(!screen.ui().handle_key_event(ev) && app.tx_phase == App::TxPhase::idle, "按鍵長按重複不應觸發發射");
        ev.repeat = false;
        c.expect(screen.ui().handle_key_event(ev), "按下 F9 應觸發開始發射");
        c.expect(rig.wait(4, [&] { return app.tx_phase == App::TxPhase::transmitting; }), "快捷鍵應實際進入發射中");
        c.expect(screen.ui().handle_key_event(ev), "再次按下 F9 應觸發停止發射");
        c.expect(rig.wait_idle(6) && rig.ptt->take() == std::vector<bool>({true, false}), "快捷鍵停止發射後應正常放開 PTT");
    }

    // 2. Spots 右鍵點擊呼號直接開啟 QRZ.com（不干擾左鍵雙擊 CAT 調頻）
    {
        c.expect(App::qrz_url("k1abc") == std::optional<std::string>("https://www.qrz.com/db/K1ABC"), "一般呼號應轉為 QRZ URL");
        c.expect(App::qrz_url(" w1aw/4 ") == std::optional<std::string>("https://www.qrz.com/db/W1AW/4"), "可攜呼號斜線應保留原樣");
        c.expect(!App::qrz_url("").has_value() && !App::qrz_url("/W1AW").has_value() && !App::qrz_url("W1AW/").has_value() &&
                     !App::qrz_url("W1//AW").has_value() && !App::qrz_url("W1AW?x=1").has_value(),
                 "不合法呼號不可產生 QRZ URL");
        if (voice::available()) {
            Rig rig(10);
            App& app = *rig.app;
            app.settings.legacy_model_notice_seen = true;
            app.debug_spots = {{7, 14236125, 0, "W1AW/4", "FN31", "CQ NBeeTV", 0, 0, 0, 0, "", ""}};
            std::vector<std::string> opened;
            const auto saved_opener = App::open_external_url;
            App::open_external_url = [&](const std::string& url) {
                opened.push_back(url);
                return true;
            };
            OffscreenUI screen(app, 1120, 720, 1.0f);
            if (!screen.ok()) {
                App::open_external_url = saved_opener;
                return c.expect(false, screen.error());
            }
            screen.frames(3);
            c.expect(screen.click("##spots"), "開啟 Spots 視窗");
            screen.frames(3);
            c.expect(screen.right_click("##spot/7/call"), "右鍵點擊 Spots 呼號欄");
            App::open_external_url = saved_opener;
            c.expect(opened == std::vector<std::string>{"https://www.qrz.com/db/W1AW/4"}, "右鍵點擊呼號應直接開啟 QRZ.com");
            c.expect(!app.cat_busy, "右鍵點擊呼號不應觸發 CAT 調頻");
        }
    }

    // 3. 鏡頭模式鎖定語音來源為麥克風（UI 與邏輯）
    if (voice::available()) {
        Rig rig(14);
        App& app = *rig.app;
        app.settings.legacy_model_notice_seen = true;
        app.settings.voice_enabled = true;
        app.settings.voice_layout = VoiceLayout::hf_split_v2;
        app.settings.source_kind = SourceKind::video;
        app.set_voice_source(VoiceSource::video);
        OffscreenUI screen(app, 1280, 840, 1.0f);
        if (!screen.ok()) return c.expect(false, screen.error());
        screen.frames(3);
        c.expect(screen.ui().rect_of("##voicesource/0").has_value() && !screen.ui().rect_of("##voicesourcelocked").has_value(),
                 "影片檔模式應可自由切換語音來源");
        app.set_source_kind(SourceKind::camera);
        screen.frames(3);
        c.expect(app.settings.voice_source == VoiceSource::microphone && !app.video_voice_problem().has_value(),
                 "切到鏡頭模式應鎖定為麥克風且不顯示影片音軌警告");
        c.expect(screen.ui().rect_of("##voicesourcelocked").has_value() && !screen.ui().rect_of("##voicesource/0").has_value(),
                 "鏡頭模式下側欄語音來源應顯示鎖定狀態");
    }

    // 4. CAT LSB／LSB-D 模式偵測與主視窗下方提醒列
    {
        std::atomic<int> mode_state{0};   // 0=LSB, 1=PKTLSB, 2=PKTUSB
        net::LineServer radio([&](const std::string& cmd) -> std::string {
            if (cmd == "+f") return "get_freq:\nFrequency: 7128000\nRPRT 0\n";
            if (cmd == "+m") {
                const int st = mode_state.load();
                const char* m = st == 0 ? "LSB" : st == 1 ? "PKTLSB" : "PKTUSB";
                return std::string("get_mode:\nMode: ") + m + "\nPassband: 2700\nRPRT 0\n";
            }
            return "RPRT -11\n";
        });
        if (!radio.port()) return c.expect(false, "LSB 提醒測試無法啟動假電台");
        Rig rig(14);
        App& app = *rig.app;
        app.settings.legacy_model_notice_seen = true;
        app.settings.ptt_mode = PTTMode::rigctld;
        app.settings.rig_host = "127.0.0.1";
        app.settings.rig_port = std::to_string(radio.port());
        OffscreenUI screen(app, 1280, 840, 1.0f);
        if (!screen.ok()) return c.expect(false, screen.error());
        screen.frames(2);
        app.poll_cat_mode_monitor(true);
        c.expect(rig.wait(3, [&] {
                     app.poll_cat_mode_monitor(true);
                     return app.cat_rig_mode == NBTV_CAT_LSB;
                 }),
                 "背景 CAT 監測應偵測到 LSB 模式");
        screen.frames(3);
        const auto bar = screen.ui().rect_of("##lsbwarning");
        c.expect(app.lsb_warning_text().has_value() && bar.has_value() && bar->y > 700,
                 "偵測到 LSB 時主視窗下方應顯示提醒列");
        mode_state = 1;
        app.cat_rig_mode = NBTV_CAT_PKTLSB;
        screen.frames(2);
        c.expect(app.lsb_warning_text().has_value() && contains(*app.lsb_warning_text(), "LSB-D") &&
                     screen.ui().rect_of("##lsbwarning").has_value(),
                 "LSB-D 模式應顯示對應提醒");
        app.cat_rig_mode = NBTV_CAT_PKTUSB;
        screen.frames(2);
        c.expect(!app.lsb_warning_text().has_value() && !screen.ui().rect_of("##lsbwarning").has_value(),
                 "切回 USB-D 後應隱藏 LSB 提醒列");
        app.cat_rig_mode = NBTV_CAT_LSB;
        app.settings.ptt_mode = PTTMode::none;
        screen.frames(2);
        c.expect(!app.lsb_warning_text().has_value() && !screen.ui().rect_of("##lsbwarning").has_value(),
                 "停用 CAT（VOX）時不可顯示 LSB 提醒列");
    }

    // 5. 新舊模型過渡期：38 份雙代模型載入、自動雙代接收、一次性過渡橫幅與設定切換
    {
        c.expect(Models::shared().has_clean_room_models(), "桌面版應載入新版無版權模型（19 份現役定稿）");
        c.expect(Models::shared().clean_models().size() == Models::shared().models().size(),
                 "新版模型數量應與舊版一致（載入 " + std::to_string(Models::shared().clean_models().size()) + " 份）");
        const LoadedModel* m2 = Models::shared().find(2, 0, ModelGeneration::clean_room);
        c.expect(Models::shared().clean_merges().size() == 4 && Models::shared().all_merges().size() == 8 &&
                     m2 != nullptr && Models::shared().merge_covers(nbtv_model_id(m2->handle)),
                 "新舊外掛合併權重各應載入 4 份（共 8 份），模式 2 應具內建 4-phase 合併");
        for (const ModeInfo& mode : modes::all()) {
            const LoadedModel* cm = Models::shared().find(mode.id, 0, ModelGeneration::clean_room);
            c.expect(cm != nullptr && cm->name == nbtv::tools::clean_model_name(mode.id, 0),
                     "模式 " + std::to_string(mode.id) + " 應對應新版模型");
        }
        for (const int id : {8, 9, 10}) {
            const LoadedModel* cm1 = Models::shared().find(id, 1, ModelGeneration::clean_room);
            c.expect(cm1 != nullptr && cm1->name == nbtv::tools::clean_model_name(id, 1),
                     "模式 " + std::to_string(id) + " 單組應對應新版單組模型");
        }

        // 雙代收發端驗證：新版發射、舊版發射，同一個 CoreReceiver 都應自動辨識並解回正確模型名稱
        const Picture cat = picture_or_gray("cat");
        for (const ModelGeneration gen : {ModelGeneration::clean_room, ModelGeneration::legacy}) {
            CoreTransmitter tx(kSampleRate, gen);
            c.expect(tx.set_mode(14), "切到模式 14");
            tx.set_callsign("BX4ACP");
            std::vector<float> audio = demo::silence(0.2);
            for (int i = 0; i < 2; ++i) {
                const auto encoded = tx.encode(cat);
                c.expect(encoded.has_value(), "模式 14 編碼失敗");
                if (encoded) audio.insert(audio.end(), encoded->samples.begin(), encoded->samples.end());
            }
            const auto tail = tx.finish();
            audio.insert(audio.end(), tail.begin(), tail.end());
            const auto frames = decode(std::move(audio));
            const LoadedModel* expected = Models::shared().find(14, 0, gen);
            const std::uint32_t expected_id = expected ? nbtv_model_id(expected->handle) : 0;
            bool matched = false;
            std::string diag;
            for (const DecodedFrame& f : frames) {
                char hex[16];
                std::snprintf(hex, sizeof hex, "%08X", static_cast<unsigned int>(f.decoded_model_id));
                diag += "[m=" + std::to_string(f.mode_id) + ",dec=" + std::to_string(f.decoded) +
                        ",hdr=" + std::to_string(f.header_ok) + ",id=" + hex +
                        ",name=" + Models::shared().name_by_id(f.decoded_model_id) + "]";
                if (f.decoded && f.mode_id == 14 && f.decoded_model_id == expected_id) {
                    App::ReceivedFrame rf;
                    rf.mode_id = f.mode_id;
                    rf.decoded_model_id = f.decoded_model_id;
                    if (App::frame_model_name(rf) == expected->name) matched = true;
                }
            }
            char exp_hex[16];
            std::snprintf(exp_hex, sizeof exp_hex, "%08X", static_cast<unsigned int>(expected_id));
            c.expect(matched, std::string("接收機應自動辨識並解碼") + (gen == ModelGeneration::clean_room ? "新版（261226-25）" : "舊版（261123-4）") +
                                  "模式 14 訊號（期望 " + (expected ? expected->name : "null") + "/" + exp_hex + "，收到 " + std::to_string(frames.size()) + " 幀 " + diag + "）");
        }

        // 一次性過渡橫幅（非阻塞）與按鈕操作
        Rig rig(14);
        App& app = *rig.app;
        app.check_legacy_model_notice();
        OffscreenUI screen(app, 1280, 840, 1.0f);
        if (!screen.ok()) return c.expect(false, screen.error());
        screen.frames(3);
        c.expect(app.show_legacy_model_notice && screen.ui().rect_of("##legacymodelnotice").has_value() &&
                     screen.ui().rect_of("##switchnewmodels").has_value() && screen.ui().rect_of("##dismisslegacynotice").has_value(),
                 "首次使用舊版模型應顯示一次性過渡橫幅與兩個操作按鈕");
        c.expect(screen.click("##dismisslegacynotice"), "按下「知道了」關閉過渡橫幅");
        screen.frames(2);
        c.expect(!app.show_legacy_model_notice && app.settings.legacy_model_notice_seen &&
                     app.settings.model_generation == ModelGeneration::legacy,
                 "關閉後應記住已看過且維持舊版模型");
        app.check_legacy_model_notice();
        c.expect(!app.show_legacy_model_notice, "已看過之後不應重複跳出過渡橫幅");

        // 重設旗標並測試「改用新版模型」與設定頁切換
        app.settings.legacy_model_notice_seen = false;
        app.check_legacy_model_notice();
        screen.frames(2);
        c.expect(screen.click("##switchnewmodels"), "按下「改用新版模型」");
        screen.frames(2);
        c.expect(!app.show_legacy_model_notice && app.settings.legacy_model_notice_seen &&
                     app.settings.model_generation == ModelGeneration::clean_room,
                 "改用新版模型後應切換世代並關閉橫幅");
        c.expect(screen.click("##settings") && screen.ui().show_settings, "開啟設定檢視模型版本切換");
        screen.frames(2);
        screen.move_mouse(640, 520);
        screen.scroll(-20);
        c.expect(screen.click("##modelgeneration/0") && app.settings.model_generation == ModelGeneration::legacy,
                 "設定中應可切回舊版模型");
        c.expect(screen.click("##modelgeneration/1") && app.settings.model_generation == ModelGeneration::clean_room,
                 "設定中應可切到新版模型");
    }
}

net::LineServer spot_test_radio(std::atomic_bool& writable, std::atomic_bool& keyed) {
    return net::LineServer([&writable, &keyed, hz = 7128000](const std::string& cmd) mutable -> std::string {
        if (cmd == "+1") return std::string("dump_caps:\nCaps dump for model: 3073\nCan get Frequency: Y\nCan set Frequency: ") +
            (writable ? "Y" : "N") + "\nCan get PTT: Y\nRPRT 0\n";
        if (cmd == "+f") return "get_freq:\nFrequency: " + std::to_string(hz) + "\nRPRT 0\n";
        if (cmd == "+m") return "get_mode:\nMode: USB\nPassband: 2700\nRPRT 0\n";
        if (cmd == "+t") return std::string("get_ptt:\nPTT: ") + (keyed ? "1" : "0") + "\nRPRT 0\n";
        if (cmd == "+F 14236125") {
            hz = 14236125;
            return "set_freq: 14236125\nRPRT 0\n";
        }
        return "RPRT -11\n";
    });
}

void test_hamdv_spots(Check& c) {
    // 只用本機模擬電台。兩個來源刻意使用相同連線編號，確認不會共用資料或雙擊動作。
    Rig rig(10);
    auto& app = *rig.app;
    app.settings.legacy_model_notice_seen = true;
    app.debug_spots = {{7, 14236125, 1, "K1ABC", "FN31", "CQ NBeeTV", 0, 0, 0, 0, "", ""}};
    app.debug_hamdv_spots = {
        {7, 14236125, 1, "W1AW/4", "EM73", "CQ · 20 m", 0, 0, 0, 0, "NORA V2", ""},
        {8, 14236125, 0, "N0CALL", "EN34", "Listening", 1, 0, 1, -4.5, "NORA V2", "W1AW/4"},
        {9, 7140000, 0, "VK2ABC", "QF56", "CQ DX", 1, 0, 1, 0, "Mondrian", "JA1ABC"},
        {10, 7140000, 0, "JA1ABC", "PM95", "", 0, 0, 1, 7.5, "Mondrian", "VK2ABC"},
        {11, 14240000, 0, "K2ABC", "FN32", "20 m", 0, 0, 0, 0, "RADE V1", ""},
        {12, 7128000, 0, "LU1ABC", "GF05", "Buenos Aires", 0, 0, 0, 0, "NORA V1", ""},
        {13, 0, 0, "VE3ABC", "FN03", "73", 0, 0, 0, 0, "RADE V2", ""}
    };
    constexpr auto source = App::SpotSource::hamdv;
    OffscreenUI screen(app, 1040, 700, 1);
    if (!screen.ok()) return c.expect(false, screen.error());
    screen.frames();
    if (!voice::available()) return c.expect(!screen.ui().rect_of("##hamdvspots"), "未編入語音時隱藏 HamDV");
    std::atomic_bool writable{true}, keyed{false};
    auto radio = spot_test_radio(writable, keyed);
    if (!radio.port()) return c.expect(false, "HamDV 模擬電台無法啟動");
    app.settings.rig_host = "127.0.0.1";
    app.settings.rig_port = std::to_string(radio.port());
    const auto spots = screen.ui().rect_of("##spots"), hamdv = screen.ui().rect_of("##hamdvspots");
    c.expect(spots && hamdv && spots->x + spots->w <= hamdv->x && spots->y == hamdv->y, "HamDV 位於 Spots 旁邊");
    c.expect(app.spot_list(source).rows.empty() && screen.click("##hamdvspots"), "從主畫面開啟 HamDV");
    screen.frames();
    const auto list = app.spot_list(source);
    c.expect(list.rows.size() == 7 && app.spot_list().rows.empty() && !app.settings.reporter_enabled &&
             !app.settings.hamdv_enabled, "公開清單獨立於 Spots 及兩個通報開關");
    c.expect(screen.ui().rect_of("##hamdvspot/7/call") && screen.ui().rect_of("##hamdvspot/13") &&
             !screen.ui().rect_of("##spot/7"), "只顯示 HamDV 清單，包含無頻率的電台");
    const auto snr = [&](std::size_t i) { return App::spot_snr_text(app.debug_hamdv_spots[i], source); };
    c.expect(snr(0) == "—" && snr(1) == "-4.5" && snr(2) == "0" && snr(3) == "7.5" &&
             App::spot_snr_text(app.debug_hamdv_spots[3]) == "—", "HamDV 待機時保留近期 SNR，原有 Spots 維持原判斷");
    const auto click = [&] { return screen.click("##hamdvspot/7/call"); };
    c.expect(click() && click() && !app.cat_busy && radio.received().empty(), "未開啟 CAT 時雙擊 HamDV 不調頻");
    app.settings.ptt_mode = PTTMode::rigctld;
    screen.move_mouse(8, 8);
    screen.frames();
    keep_screen(screen, "hamdv-spots");
    if (std::getenv("NBTV_SELFTEST_SCREENS")) {
        const auto original = i18n::language();
        for (const auto& language : i18n::languages()) {
            i18n::use(language);
            screen.reload_fonts();
            screen.frames();
            keep_screen(screen, "hamdv-spots-" + language);
        }
        i18n::use(original);
        screen.reload_fonts();
        screen.frames();
    }
    std::vector<std::string> opened;
    const auto saved_opener = App::open_external_url;
    App::open_external_url = [&](const std::string& url) { opened.push_back(url); return true; };
    c.expect(screen.right_click("##hamdvspot/7/call") && screen.click("##hamdvreportsmap"), "右鍵查詢呼號及手動開啟地圖");
    App::open_external_url = saved_opener;
    c.expect(opened == std::vector<std::string>{"https://www.qrz.com/db/W1AW/4", "https://hamdv.rfcake.com/"},
             "只使用安全呼號及內建網站網址");
    app.debug_hamdv_spots[2].related = 1;
    screen.frames();
    const auto dot = screen.ui().rect_of("##hamdvspot/9/dot");
    c.expect(dot && !screen.ui().rect_of("##hamdvspot/8/dot"), "只有同頻關聯收訊顯示綠點");
    if (dot) {
        const auto rgb = screen.pixels();
        const auto pos = 3u * static_cast<std::size_t>(static_cast<int>(dot->y + dot->h / 2) * screen.pixel_width() +
                                                       static_cast<int>(dot->x + dot->w / 2));
        c.expect(pos + 2 < rgb.size() && rgb[pos + 1] > rgb[pos] + 80 && rgb[pos + 1] > rgb[pos + 2] + 50,
                 "HamDV 同頻指示應為綠色");
    }
    app.debug_hamdv_spots[2].related = 0;
    c.expect(screen.click("##hamdvspot/13") && screen.click("##hamdvspot/13") && !app.cat_busy &&
             radio.received().empty(), "開啟清單、QRZ、地圖和雙擊無頻率列都不調頻");
    c.expect(click(), "點選 HamDV 呼號");
    std::swap(app.debug_hamdv_spots[0], app.debug_hamdv_spots[1]);
    screen.frames(1);
    c.expect(screen.click("##hamdvspot/8/call") && !app.cat_busy && radio.received().empty(),
             "兩下之間換成同頻另一台不調頻");
    std::swap(app.debug_hamdv_spots[0], app.debug_hamdv_spots[1]);
    screen.frames(10);
    c.expect(click(), "第一次點選 HamDV 呼號");
    app.debug_hamdv_spots[0].hz = 14236130;
    c.expect(click() && !app.cat_busy && radio.received().empty(), "兩下之間頻率改變不調頻");
    app.debug_hamdv_spots[0].hz = 14236125;
    screen.frames(10);
    c.expect(click(), "點選 HamDV 呼號後切換 CAT 目標");
    app.settings.rig_host = "localhost";
    c.expect(click() && !app.cat_busy && radio.received().empty(), "兩下之間變更 CAT 目標不調頻");
    app.settings.rig_host = "127.0.0.1";
    c.expect(screen.click("##spots") && app.spot_list().rows.size() == 1 && app.spot_list(source).rows.size() == 7,
             "兩個清單可同時開啟");
    c.expect(screen.click("##spots") && app.spot_list().rows.empty() && !app.spot_list(source).rows.empty(),
             "關閉 Spots 不影響 HamDV");
    c.expect(screen.click("##hamdvspots") && screen.click("##spots") && screen.click("##hamdvspots"),
             "同時開啟兩個視窗並讓 HamDV 位於最上層");
    screen.click(12, 25);  // 讓主視窗取得焦點，第一下在 HamDV 呼號欄仍須正常選取。
    screen.frames(10);
    const auto done = [&] { return rig.wait(8, [&] { return !app.cat_busy; }); };
    c.expect(click() && !app.cat_busy && radio.received().empty(), "單擊 HamDV 不操作電台");
    if (!click() || !done() || !app.cat_reading()) return c.expect(false, "未完成 HamDV 雙擊呼號調頻");
    c.expect(app.cat_reading()->state.status == NBTV_CAT_OK && app.cat_reading()->state.hz == 14236125 &&
             app.cat_reading()->state.mode == NBTV_CAT_USB && app.spot_notice(source) == L("電台已確認設定。") + " 14236.125 kHz" &&
             app.spot_notice().empty(), "HamDV 精確調頻，模式不變，成功訊息只出現在原視窗");
    screen.move_mouse(8, 8);
    screen.frames();
    keep_screen(screen, "hamdv-spots-tuned");
    const auto before = radio.received();
    const auto tune = [&] { app.tune_spot(9, 7140000, source); };
    app.tx_phase = App::TxPhase::transmitting;
    tune();
    app.tx_phase = App::TxPhase::idle;
    app.schedule_armed = true;
    tune();
    app.schedule_armed = false;
    app.ptt_testing = true;
    tune();
    app.ptt_testing = false;
    app.reporter_suspended = true;
    tune();
    app.reporter_suspended = false;
    app.recording_decode.emplace().current = "sample.wav";
    tune();
    app.recording_decode.reset();
    c.expect(!app.cat_busy && radio.received() == before, "發射、定時、PTT 測試、休眠或離線解檔期間不調頻");
    app.debug_spots[0].id = 9;
    app.debug_spots[0].hz = 7140000;
    tune();
    app.debug_hamdv_spots[2].hz = 7140005;
    c.expect(done() && app.spot_notice(source) == L("電台狀態已變更，請重新選擇。") && app.spot_notice().empty(),
             "調頻前重查 HamDV，不能沿用另一個清單相同編號的頻率");
    app.debug_hamdv_spots[2].hz = 7140000;
    tune();
    app.debug_hamdv_spots[2].id = 109;
    c.expect(done() && app.spot_notice(source) == L("電台狀態已變更，請重新選擇。"), "電台離線不套用舊資料");
    app.debug_hamdv_spots[2].id = 9;
    tune();
    app.set_spots_open(false, source);
    app.set_spots_open(true, source);
    c.expect(done() && app.spot_notice(source).empty(), "關閉再開啟 HamDV 不繼續舊的調頻要求");
    writable = false;
    tune();
    c.expect(done() && app.spot_notice(source) == L("電台不支援這項操作。"), "唯讀電台不調頻");
    writable = true;
    keyed = true;
    tune();
    c.expect(done() && app.cat_reading() && app.cat_reading()->state.status == NBTV_CAT_TRANSMITTING,
             "電台硬體發射期間不調頻");
    const auto commands = radio.received();
    c.expect(std::count(commands.begin(), commands.end(), "+F 14236125") == 1 &&
             std::all_of(commands.begin(), commands.end(), [](const auto& cmd) {
                 return cmd == "+1" || cmd == "+m" || cmd == "+f" || cmd == "+t" || cmd == "+F 14236125";
             }) && rig.ptt->keys().empty() && !app.settings.hamdv_enabled && !app.settings.reporter_enabled,
             "HamDV 只寫一次頻率，不改變模式、按 PTT 或啟用公開回報");
    screen.press_escape();
    screen.frames();
    c.expect(app.spot_list(source).rows.empty() && !screen.ui().rect_of("##hamdvspot/7"), "Esc 關閉 HamDV 並停止讀取");
    c.expect(screen.click("##spots") && app.spot_list().rows.empty(), "關閉原有 Spots");
    app.debug_hamdv_spots.clear();
    c.expect(screen.click("##hamdvspots") && screen.click("##hamdvspots") && app.spot_list(source).status == NBTV_REPORTER_OFF,
             "空清單也可以按同一按鈕關閉");
}

void test_reporter_spots(Check& c) {
    Rig rig(10);
    auto& app = *rig.app;
    OffscreenUI screen(app, 1040, 700, 1);
    if (!screen.ok()) return c.expect(false, screen.error());
    screen.frames();
    if (!voice::available()) return c.expect(!screen.ui().rect_of("##spots"), "未編入語音時隱藏 Spots");
    std::atomic_bool writable{true}, keyed{false};
    auto radio = spot_test_radio(writable, keyed);
    if (!radio.port()) return c.expect(false, "Spots 模擬電台無法啟動");
    app.settings.rig_host = "127.0.0.1";
    app.settings.rig_port = std::to_string(radio.port());
    app.debug_spots = {{7, 14236125, 1, "K1ABC", "FN31", "CQ NBeeTV 台灣", 0, 0, 0, 0, "", ""},
                       {8, 7140000, 0, "N0CALL", "PL05", "100% #Test", 1, 0, 1, -5, "", ""},
                       {9, 0, 0, "W1AW", "FN31", "", 0, 0, 0, 0, "", ""},
                       {10, 7128000, 0, "K2ABC", "EM18", "", 1, 1, 1, 7.5, "", ""},
                       {11, 7128000, 0, "K3ABC", "EM19", "", 1, 1, 1, 0, "", ""},
                       {13, 7140000, 0, "K4ABC", "EM20", "", 1, 0, 0, 0, "", ""}};
    const auto snr = [&](std::size_t i) { return App::spot_snr_text(app.debug_spots[i]); };
    c.expect(snr(0) == "—" && snr(2) == "—" && snr(5) == "—", "發射、待機或沒有回報語音 SNR 時顯示破折號");
    c.expect(snr(1) == "-5" && snr(3) == "7.5" && snr(4) == "0", "一般及同頻收訊都顯示電台回報的語音 SNR，保留零和負值");
    c.expect(!app.settings.reporter_enabled && screen.click("##spots"), "未開啟個人通報也能讀取 Spots");
    screen.frames();
    const auto click = [&] { return screen.click("##spot/7"); };
    c.expect(click() && click() && !app.cat_busy && radio.received().empty(), "VOX 雙擊不調頻");
    app.settings.ptt_mode = PTTMode::rigctld;
    screen.frames();
    keep_screen(screen, "reporter-spots");
    const auto pixels = screen.pixels();
    const auto dot = [&](const std::string& id, bool green) {
        const auto rect = screen.ui().rect_of(id + "/dot");
        if (!rect) return false;
        const int x = static_cast<int>(rect->x + rect->w / 2), y = static_cast<int>(rect->y + rect->h / 2);
        const auto offset = static_cast<std::size_t>(y * screen.pixel_width() + x) * 3;
        if (offset + 2 >= pixels.size()) return false;
        const int r = pixels[offset], g = pixels[offset + 1], b = pixels[offset + 2];
        return green ? (g > r + 80 && g > b + 50) : (r > 100 && std::max({r, g, b}) - std::min({r, g, b}) < 30);
    };
    c.expect(dot("##spot/9", false) && dot("##spot/10", true), "未收訊顯示灰點，同頻關聯顯示綠點");
    c.expect(!screen.ui().rect_of("##spot/7/dot") && !screen.ui().rect_of("##spot/8/dot"), "發射及一般收訊保留 TX 與 RX");
    if (const auto match = screen.ui().rect_of("##spot/10/dot"); match && std::getenv("NBTV_SELFTEST_SCREENS")) {
        screen.move_mouse(match->x + match->w / 2, match->y + match->h / 2);
        screen.frames(30);
        keep_screen(screen, "reporter-spots-match");
        const auto original = i18n::language();
        screen.move_mouse(8, 8);
        for (const auto& language : i18n::languages()) {
            i18n::use(language);
            screen.reload_fonts();
            screen.frames();
            keep_screen(screen, "reporter-spots-" + language);
        }
        i18n::use(original);
        screen.reload_fonts();
        screen.frames();
    }
    c.expect(screen.click("##spot/9") && screen.click("##spot/9") && !app.cat_busy, "沒有頻率的列不調頻");
    c.expect(click(), "點選第一列");
    app.debug_spots[0].id = 12;
    screen.frames(1);
    c.expect(screen.click("##spot/12") && !app.cat_busy && radio.received().empty(), "兩下之間換成另一台不調頻");
    app.debug_spots[0].id = 7;
    screen.frames(10);
    c.expect(click() && !app.cat_busy && radio.received().empty(), "單擊不應查詢或更改電台");
    const auto done = [&] { return rig.wait(8, [&] { return !app.cat_busy; }); };
    if (!click() || !done() || !app.cat_reading()) return c.expect(false, "未完成 Spots 雙擊調頻");
    c.expect(app.cat_reading()->state.status == NBTV_CAT_OK && app.cat_reading()->state.hz == 14236125 &&
             app.cat_reading()->state.mode == NBTV_CAT_USB && app.spot_notice() == L("電台已確認設定。") + " 14236.125 kHz",
             "雙擊後由 CAT 確認對方的精確頻率，模式不變");
    const auto before = radio.received();
    app.tx_phase = App::TxPhase::transmitting;
    app.tune_spot(8, 7140000);
    app.tx_phase = App::TxPhase::idle;
    app.tune_spot(8, 7140010);
    c.expect(!app.cat_busy && radio.received() == before, "發射中或頻率過期不調頻");
    app.tune_spot(8, 7140000);
    app.debug_spots[1].hz = 7140005;
    c.expect(done() && app.spot_notice() == L("電台狀態已變更，請重新選擇。"), "CAT 讀取期間轉台不可再寫舊值");
    writable = false;
    app.tune_spot(8, 7140005);
    c.expect(done() && app.spot_notice() == L("電台不支援這項操作。"), "僅支援讀取的電台不應調頻");
    writable = true;
    keyed = true;
    app.tune_spot(8, 7140005);
    c.expect(done() && app.cat_reading() && app.cat_reading()->state.status == NBTV_CAT_TRANSMITTING, "硬體發射中不調頻");
    keyed = false;
    app.tune_spot(8, 7140005);
    app.set_spots_open(false);
    c.expect(done() && app.spot_list().rows.empty(), "關閉 Spots 後不再套用等待中的調頻");
    const auto commands = radio.received();
    c.expect(std::count(commands.begin(), commands.end(), "+F 14236125") == 1 &&
             std::all_of(commands.begin(), commands.end(), [](const auto& cmd) {
                 return cmd == "+1" || cmd == "+m" || cmd == "+f" || cmd == "+t" || cmd == "+F 14236125";
             }) && rig.ptt->keys().empty(), "只寫一次頻率，不改模式、不按 PTT");
}

void test_freedv_reporter(Check& c) {
    // Rig 不開實體裝置，也不會啟用網路。
    Rig rig(10);
    auto& app = *rig.app;
    auto& prefs = app.settings;
    using State = App::ReporterActivity;
    OffscreenUI screen(app, 1280, 840, 1.0f);
    if (!screen.ok()) return c.expect(false, screen.error());
    screen.frames();
    c.expect(!screen.ui().rect_of("##reportermessage") && app.reporter_message() == window_title() &&
             !prefs.reporter_enabled && app.reporter_status() == NBTV_REPORTER_OFF,
             "預設訊息帶入 NBeeTV 和目前版本，不啟用公開通報");
    c.expect(screen.click("##settings"), "開啟設定");
    screen.frames();
    if (!voice::available()) {
        c.expect(!screen.ui().rect_of("##reporter") && !screen.ui().rect_of("##hamdv"), "未編入語音時不顯示通報設定");
        return;
    }
    c.expect(app.reporter_activity(true) == State::off && app.hamdv_activity(true) == State::off &&
             !prefs.hamdv_enabled && !screen.ui().rect_of("##reportergrid"), "預設不回報");
    c.expect(screen.click("##hamdv") && prefs.hamdv_enabled && app.hamdv_status() == NBTV_REPORTER_GRID &&
             !prefs.reporter_enabled, "HamDV 可獨立開啟，需有網格");
    screen.frames();
    c.expect(screen.ui().rect_of("##reportergrid") && screen.ui().rect_of("##reporterfrequency") &&
             screen.ui().rect_of("##hamdvmap"), "單獨啟用 HamDV 可編輯網格及頻率，附地圖連結");
    keep_screen(screen, "hamdv-settings");
    c.expect(screen.click("##hamdv") && !prefs.hamdv_enabled, "關閉 HamDV");
    screen.frames();
    c.expect(screen.click("##reporter") && prefs.reporter_enabled && app.reporter_status() == NBTV_REPORTER_GRID, "通報需有網格");
    c.expect(screen.click("##reportergrid"), "輸入網格");
    screen.type_text("pl05");
    c.expect(prefs.reporter_grid == "PL05" && app.reporter_status() == NBTV_REPORTER_FREQUENCY, "通報需有有效頻率");
    c.expect(screen.click("##reporterfrequency"), "輸入手動頻率");
    screen.type_text("7140.125");
    c.expect(app.reporter_editing && prefs.reporter_khz == "7140.125", "編輯通報資料時不連線");
    keep_screen(screen, "reporter-settings");
    c.expect(screen.click("##closesettings"), "關閉設定");
    screen.frames();
    c.expect(!app.reporter_editing && app.reporter_activity(true) == State::off, "純影像不通報");
    keep_screen(screen, "reporter-message-default");
    auto enter = [&] {
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true);
        screen.frames(1);
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
        screen.frames(2);
    };
    c.expect(screen.click("##reportermessage"), "主畫面可編輯 FreeDV 公開訊息");
    screen.type_text("  CQ 台灣 📻　");
    c.expect(app.reporter_message() == window_title() && !app.reporter_editing, "草稿不覆寫預設訊息，也不中斷通報");
    enter();
    c.expect(app.reporter_message() == "CQ 台灣 📻" && app.reporter_activity(true) == State::off, "離線按 Enter 套用訊息，不啟動語音");
    keep_screen(screen, "reporter-message");
    const auto toggle_reporter = [&] {
        prefs.reporter_enabled = false;
        screen.frames();
        prefs.reporter_enabled = true;
        screen.frames();
    };
    toggle_reporter();
    c.expect(app.reporter_message() == "CQ 台灣 📻", "重新啟用通報保留本次自訂訊息");
    std::string limit;
    for (int i = 0; i < NBTV_REPORTER_MESSAGE_MAX; ++i) limit += "📻";
    c.expect(screen.click("##reportermessage"), "重新編輯訊息");
    screen.type_text(limit + "x");
    enter();
    c.expect(app.reporter_message() == "CQ 台灣 📻", "超長草稿不可截斷或覆寫原訊息");
    c.expect(screen.click("##reportermessage"), "測試超過固定緩衝長度的輸入");
    screen.type_text("CQ" + std::string(600, ' ') + "x");
    enter();
    c.expect(app.reporter_message() == "CQ 台灣 📻", "不可截掉尾部字元而意外通過長度檢查");
    c.expect(screen.click("##reportermessage"), "重新輸入有效訊息");
    screen.type_text("  " + limit + "  ");
    c.expect(screen.click("##reporterupdate") && app.reporter_message() == limit, "支援 80 個四位元組字元");
    c.expect(screen.click("##reporterclear") && app.reporter_message().empty(), "清除已套用的訊息");
    toggle_reporter();
    c.expect(app.reporter_message().empty(), "清除後重新啟用通報不回填預設訊息");
    c.expect(App(prefs, false).reporter_message() == window_title(), "下次啟動才回填目前版本");
    prefs.voice_enabled = true;
    prefs.voice_layout = VoiceLayout::hf_split_v2;
    prefs.hamdv_enabled = true;
    c.expect(app.hamdv_activity(true) == State::off, "HamDV 不通報影像分頻");
    c.expect(app.reporter_activity(true) == State::receiving && app.reporter_status() == NBTV_REPORTER_OFF &&
             std::string(app.reporter_mode_label()) == "RADEV2 (NBeeTV)", "短波分頻可回報 RADEV2 (NBeeTV)，模擬電台不連線");
    prefs.voice_layout = VoiceLayout::hf_split_nora_v2;
    c.expect(!app.reporter_mode() && app.reporter_activity(true) == State::off && app.hamdv_activity(true) == State::off,
             "分頻 NORA V2 不通報為 RADE 或 HamDV 純語音");
    prefs.voice_layout = VoiceLayout::standard;
    c.expect(app.reporter_activity(true) == State::receiving && std::string(app.reporter_mode_label()) == "RADEV2 (NBeeTV)",
             "短波模式自動使用分頻 V2 通報");
    prefs.voice_enabled = false;
    c.expect(app.reporter_activity(true) == State::off, "關閉影像疊加語音不通報");
    c.expect(app.hamdv_activity(true) == State::off, "HamDV 不通報純影像");
    const auto hamdv_mode = [](VoiceLayout layout) {
        return layout == VoiceLayout::nora_v1 ? NBTV_REPORTER_MODE_NORA_V1 :
               layout == VoiceLayout::nora_v2 ? NBTV_REPORTER_MODE_NORA_V2 : NBTV_REPORTER_MODE_MONDRIAN;
    };
    for (const auto& mode : kNoraModes) {
        app.select_pure_voice_layout(mode.layout);
        c.expect(app.hamdv_activity(true) == State::receiving && app.hamdv_mode() == hamdv_mode(mode.layout),
                 "HamDV 待機時使用純語音發射預設");
        c.expect(!app.reporter_mode() && app.reporter_activity(true) == State::off,
                 voice::layout_title(mode.layout) + " 不以 RADE 模式登入通報");
        app.select_pure_voice_layout(VoiceLayout::voice_only_v1);
        app.select_receive_mode(mode.rx);
        c.expect(app.hamdv_activity(true) == State::receiving && app.hamdv_mode() == hamdv_mode(mode.layout),
                 "HamDV 手動接收模式優先");
        c.expect(!app.reporter_mode() && app.reporter_activity(true) == State::off,
                 voice::layout_title(mode.layout) + " 手動接收時不通報");
        app.select_receive_mode(ReceiveMode::automatic);
        RxUpdate heard;
        heard.has_status = true;
        heard.received_at = heard.hamdv_at = uptime_seconds();
        heard.voice_synced = true;
        heard.voice_report = heard.hamdv_report = VoiceReceiver::Report{mode.layout, -3.0, "W1AW"};
        app.apply(heard);
        c.expect(app.hamdv_mode() == hamdv_mode(mode.layout), "HamDV 自動接收優先回報實際語音模式");
        app.set_reporter_frequency("7140.125");
        c.expect(app.hamdv_mode() == NBTV_REPORTER_MODE_RADEV1, "手動調整頻率後不沿用前次收訊");
        heard.received_at = heard.hamdv_at = uptime_seconds() - 0.05;
        app.apply(heard);
        c.expect(app.hamdv_mode() == NBTV_REPORTER_MODE_RADEV1, "調頻前錄到的音訊即使較晚交付也不通報");
        heard.received_at = heard.hamdv_at = uptime_seconds();
        heard.voice_report = heard.hamdv_report = VoiceReceiver::Report{VoiceLayout::standard, 3.0};
        app.apply(heard);
        c.expect(!app.hamdv_mode(), "自動接收影像分頻時不回報預設的純語音模式");
        app.set_reporter_frequency("7140.125");
    }
    for (auto layout : {VoiceLayout::voice_only_v1, VoiceLayout::voice_only_v2}) {
        app.select_pure_voice(true);
        app.set_pure_voice_layout(layout);
        const char* expected_label = layout == VoiceLayout::voice_only_v2 ? "RADEV2" : "RADEV1";
        c.expect(app.hamdv_mode() == (layout == VoiceLayout::voice_only_v2 ? NBTV_REPORTER_MODE_RADEV2 : NBTV_REPORTER_MODE_RADEV1)
                 && app.hamdv_activity(true) == State::receiving, "HamDV 支援純語音 RADE V1／V2");
        c.expect(app.reporter_activity(true) == State::receiving &&
                 std::string(app.reporter_mode_label()) == expected_label, "純語音 V1／V2 可依實際模式回報");
    }
    app.ptt_testing = true;
    c.expect(app.reporter_activity(true) == State::off && app.hamdv_activity(true) == State::off, "測試 PTT 不通報");
    app.ptt_testing = false;
    app.scheduled_run = true;
    c.expect(app.reporter_activity(true) == State::off && app.hamdv_activity(true) == State::off, "定時發射不通報");
    app.scheduled_run = false;
    app.recording_decode.emplace().current = "sample.wav";
    c.expect(app.reporter_activity(true) == State::off && app.hamdv_activity(true) == State::off, "離線解檔不通報");
    app.recording_decode.reset();
    app.tx_phase = App::TxPhase::transmitting;
    c.expect(app.reporter_activity(true) == State::off && app.hamdv_activity(true) == State::off, "實際未啟動語音不能回報發射");
    app.tx_phase = App::TxPhase::idle;
    app.start_transmit();
    c.expect(rig.wait(4, [&] { return app.reporter_activity(false) == State::transmitting; }), "語音發射期間回報發射");
    c.expect(app.hamdv_activity(false) == State::transmitting && app.hamdv_mode() == NBTV_REPORTER_MODE_RADEV2,
             "HamDV 通報實際發射的語音模式");
    screen.frames();
    c.expect(screen.click("##reportermessage"), "發射中可編輯公開訊息");
    screen.type_text("CQ NBeeTV");
    c.expect(app.reporter_activity(false) == State::transmitting && app.reporter_message().empty(), "打字期間仍在發射，草稿不公開");
    c.expect(screen.click("##reporterupdate") && app.reporter_message() == "CQ NBeeTV" &&
             app.reporter_activity(false) == State::transmitting && app.reporter_frequency() == "7140.125", "更新訊息不打斷發射或改變頻率");
    c.expect(screen.click("##reportermessage"), "編輯後清空文字");
    screen.type_text(" ");
    enter();
    c.expect(app.reporter_message().empty() && app.reporter_activity(false) == State::transmitting, "空白訊息按 Enter 即清除");
    app.stop_transmit();
    c.expect(rig.wait_idle(4), "語音發射結束");
    c.expect(app.reporter_activity(false) == State::off && app.hamdv_activity(false) == State::off, "沒有開輸入裝置不回報接收");
    prefs.reporter_enabled = false;
    screen.frames();
    c.expect(!screen.ui().rect_of("##reportermessage"), "取消通報時隱藏公開訊息欄");
    c.expect(app.reporter_activity(true) == State::off && app.hamdv_activity(true) == State::receiving, "取消 FreeDV 不停止 HamDV");
    prefs.hamdv_enabled = false;
    c.expect(app.hamdv_activity(true) == State::off, "取消勾選就停止通報");

    RxUpdate update;
    update.has_status = true;
    update.voice_synced = true;
    update.voice_snr_db = 4.5;
    update.received_at = 10.0;
    constexpr auto image = VoiceLayout::standard, v1 = VoiceLayout::voice_only_v1, v2 = VoiceLayout::voice_only_v2;
    using Spots = std::vector<RxUpdate::Spot>;
    update.hamdv_at = 10.0;
    update.hamdv_report = VoiceReceiver::Report{image, 3.0, "N0ABC"};
    c.expect(!update.hamdv_spot(10.1), "HamDV 不傳分頻收訊");
    update.hamdv_report = VoiceReceiver::Report{v2, 4.0, "N0ABC"};
    c.expect(update.hamdv_spot(10.1) == RxUpdate::Spot{"", 4.0, NBTV_REPORTER_MODE_RADEV2}, "RADE 不挪用其他呼號");
    for (const auto& mode : kNoraModes) {
        update.hamdv_report = VoiceReceiver::Report{mode.layout, -3.0, "W1AW"};
        c.expect(update.hamdv_spot(10.1) == RxUpdate::Spot{"W1AW", -3.0, hamdv_mode(mode.layout)} &&
                 !update.hamdv_spot(12.0), "HamDV 只用兩秒內接收的對方呼號、模式與 SNR");
    }
    update.voice_synced = false;
    update.hamdv_report = VoiceReceiver::Report{VoiceLayout::nora_v2, -1.0, "W1AW"};
    c.expect(update.hamdv_spot(10.1) == RxUpdate::Spot{"W1AW", -1.0, NBTV_REPORTER_MODE_NORA_V2},
             "NORA V2 於通話結束才解出呼號時保留當下的 SNR 和呼號");
    update.voice_synced = true;
    auto& frame = update.frames.emplace_back();
    frame.header_ok = frame.decoded = true;
    frame.callsign = "N0ABC";
    c.expect(update.voice_spots(image, 10.1).empty(), "純影像不沿用當下語音的同步資訊");
    frame.voice_snr_db = 7.5;
    frame.air_time_factor = 1.8;
    frame.voice_nora = true;
    update.voice_report = update.hamdv_report = VoiceReceiver::Report{VoiceLayout::standard_nora_v2, 7.5, "N0ABC"};
    c.expect(update.voice_spots(image, 10.1).empty() && !update.hamdv_spot(10.1), "兩種服務都不通報分頻 NORA V2");
    update.voice_report.reset();
    c.expect(update.voice_spots(image, 10.1).empty(), "分頻 NORA V2 失鎖後才交付畫面也不得誤報 RADE");
    frame.voice_nora = false;
    c.expect(update.voice_spots(image, 10.1) == Spots{{frame.callsign, 7.5, NBTV_REPORTER_MODE_NBEETV}}, "分頻採用同一張圖片內的語音 SNR");
    c.expect(update.voice_spots(v1, 10.1) == Spots{{"", 4.5, NBTV_REPORTER_MODE_RADEV1}} &&
             update.voice_spots(v2, 10.1) == Spots{{"", 4.5, NBTV_REPORTER_MODE_RADEV2}},
             "純語音 V1 回報 RADEV1、V2 回報 RADEV2（皆不帶 containing_mode），兩者都不借用圖片呼號");
    for (const auto& mode : kNoraModes) {
        update.voice_report.reset();
        c.expect(update.voice_spots(mode.layout, 10.1).empty(), "手動純語音不應把 NORA 或 Mondrian 誤報為 RADE");
        update.voice_report = VoiceReceiver::Report{mode.layout, -3.0};
        c.expect(update.voice_spots(image, 10.1).empty(), "自動接收 NORA 或 Mondrian 不應借用先前的呼號或回報 RADE");
    }
    update.voice_report = VoiceReceiver::Report{image, -5.0};
    c.expect(update.voice_spots(image, 10.1) == Spots{{frame.callsign, 7.5, NBTV_REPORTER_MODE_NBEETV}}, "有分頻畫面時優先回報畫面的呼號及語音 SNR");
    frame.header_ok = false;
    c.expect(update.voice_spots(image, 10.1) == Spots{{"", -5.0, NBTV_REPORTER_MODE_NBEETV}}, "無有效呼號時仍回報已確認的分頻語音");
    frame.hq_id.reception_id = 9;
    std::snprintf(frame.hq_id.callsign, sizeof frame.hq_id.callsign, "%s", "BX4ACP");
    c.expect(update.voice_spots(image, 10.1) == Spots{{"BX4ACP", 7.5, NBTV_REPORTER_MODE_NBEETV}}, "HQ 跨組／軟標頭恢復呼號時照常回報發射方呼號");
    frame.hq_id = {};
    frame.decoded = false;
    frame.model_missing = true;
    frame.header_ok = true;
    c.expect(update.voice_spots(image, 10.1) == Spots{{frame.callsign, 7.5, NBTV_REPORTER_MODE_NBEETV}}, "模型缺檔但標頭 CRC 通過時仍照常回報呼號");
    frame.header_ok = false;
    c.expect(update.voice_spots(image, 10.1) == Spots{{"", -5.0, NBTV_REPORTER_MODE_NBEETV}}, "模型缺檔且標頭未過時不回報假呼號");
    frame.decoded = true;
    frame.model_missing = false;
    update.voice_report.reset();
    update.voice_synced = false;
    c.expect(update.voice_spots(v2, 10.1).empty() && update.voice_spots(image, 10.1).empty(), "未確認語音也沒有有效畫面時不回報");
    frame.header_ok = true;
    update.voice_report = VoiceReceiver::Report{v1, 3.0};
    c.expect(update.voice_spots(image, 10.1) == Spots{{"", 3.0, NBTV_REPORTER_MODE_RADEV1}}, "自動辨識純語音 V1 不借用先前圖片的呼號");
    update.voice_report = VoiceReceiver::Report{v2, 0.0};
    c.expect(update.voice_spots(image, 10.1) == Spots{{"", 0.0, NBTV_REPORTER_MODE_RADEV2}}, "標準 V2 獨立於喇叭播放狀態，也不沿用前一幀呼號");
    update.voice_synced = true;
    c.expect(update.voice_spots(v2, 12.0).empty() && update.voice_spots(image, 12.0).empty(), "排隊過久的收訊不當成即時回報");
    update.recording = true;
    c.expect(!update.hamdv_spot(10.1), "HamDV 不傳錄音檔中的收訊");
    c.expect(update.voice_spots(v2, 10.1).empty() && update.voice_spots(image, 10.1).empty(), "離線錄音不通報");

    // 同一個影像接收器分別接收沒有圖片的兩種 V2。單獨收到標準 V2 時仍不播放。
    auto receiver = VoiceReceiver::create(image, true);
    if (!receiver) return c.expect(false, "無法建立影像模式的 V2 接收器");
    const auto speech = speech_like(3);
    for (const auto layout : {v2, VoiceLayout::hf_split_v2}) {
        auto sender = VoiceSender::create(layout, 10, VoiceSource::microphone);
        if (!sender) return c.expect(false, "無法建立 V2 發射器");
        double level = 0;
        const auto air = sender->process(speech.data(), static_cast<int>(speech.size()), level);
        receiver->reset();
        bool emitted = false;
        int reports = 0;
        RxUpdate live;
        live.has_status = true;
        for (std::size_t at = 0; at + 960 <= air.size(); at += 960) {
            const auto pcm = receiver->process(air.data() + at, 960);
            emitted |= !pcm.empty();
            live.voice_report = receiver->report();
            const auto spots = live.voice_spots(image, 0.1);
            if (spots.empty()) continue;
            ++reports;
            const int expected_mode = layout == v2 ? NBTV_REPORTER_MODE_RADEV2 : NBTV_REPORTER_MODE_NBEETV;
            c.expect(spots.size() == 1 && spots.front().mode == expected_mode && spots.front().call.empty() &&
                     std::isfinite(spots.front().snr_db), "無圖片的 V2 應依頻帶回報語音 SNR，不推測呼號");
        }
        c.expect(reports > 0 && emitted == (layout != v2), "影像模式應能辨識兩種 V2，且不改變喇叭選路");
    }
    receiver->reset();
    std::array<float, 960> noise{};
    demo::Random random(17);
    for (int frame_id = 0; frame_id < 100; ++frame_id) {
        for (auto& x : noise) x = static_cast<float>(random.gauss() * 0.01);
        receiver->process(noise.data(), 960);
        c.expect(!receiver->report(), "重設後只有雜訊，不回報前一次語音");
    }
}

void test_voice_switch(Check& c) {
    Rig rig(10);
    auto& app = *rig.app;
    auto& prefs = app.settings;
    OffscreenUI screen(app, 1040, 700, 1.0f);
    if (!screen.ok()) return c.expect(false, "離屏繪圖起不來：" + screen.error());
    screen.frames();
    if (!voice::available()) {
        app.select_pure_voice(true);
        c.expect(!screen.ui().rect_of("##picturemode") && !screen.ui().rect_of("##purevoice/v1") && !screen.ui().rect_of("##purevoice/v2") &&
                     !screen.ui().rect_of("##voice") && !screen.ui().rect_of("##receivemode") && !app.pure_voice_selected(),
                 "沒編入語音時只提供影像模式");
        return;
    }
    const auto pic_tab = screen.ui().rect_of("##picturemode"), v1_tab = screen.ui().rect_of("##purevoice/v1"),
               v2_tab = screen.ui().rect_of("##purevoice/v2"), src0 = screen.ui().rect_of("##source/0");
    c.expect(pic_tab && v1_tab && v2_tab && src0 && pic_tab->y + pic_tab->h <= src0->y &&
                 pic_tab->x + pic_tab->w <= v1_tab->x + 1 && v1_tab->x + v1_tab->w <= v2_tab->x + 1,
             "頂部三段快切應位於發射來源上方且三格並排");
    const auto rx_picker = screen.ui().rect_of("##receivemode");
    c.expect(rx_picker && pic_tab && rx_picker->y + rx_picker->h <= pic_tab->y &&
                 prefs.receive_mode == ReceiveMode::automatic, "自動接收選單與發射快切分列");
    for (const auto mode : {ReceiveMode::voice_v1, ReceiveMode::voice_v2, ReceiveMode::nora_v1, ReceiveMode::nora_v2,
                            ReceiveMode::mondrian, ReceiveMode::image, ReceiveMode::automatic}) {
        c.expect(screen.click("##receivemode") && screen.click(std::string("##receivemode/") + voice::receive_key(mode)) &&
                     prefs.receive_mode == mode && app.receiving_voice_only() == voice_only(voice::receive_layout(mode)) &&
                     app.active_transmit_mode() == App::TransmitMode::picture && rig.ptt->keys().empty(),
                 "切換接收模式不改變發射選擇或按下 PTT");
    }
    c.expect(screen.click("##voice") && prefs.voice_enabled && prefs.voice_layout == VoiceLayout::hf_split_v2, "啟用疊加時依短波模式選擇相容版面");
    c.expect(screen.click("##voicelayout") && !screen.ui().rect_of("##voicelayout/standard-nora-v2") &&
             screen.click("##voicelayout/hf-split-nora-v2") && prefs.voice_layout == VoiceLayout::hf_split_nora_v2 &&
             app.voice_with_transmit() && screen.ui().rect_of("##hqgroups") && prefs.receive_mode == ReceiveMode::automatic &&
             !app.pure_voice_selected() && rig.ptt->keys().empty(), "短波 NORA V2 選單保留影像、HQ 組數與自動接收");
    c.expect(screen.click("##voicelayout") && screen.click("##voicelayout/hf-split-v2") &&
             prefs.voice_layout == VoiceLayout::hf_split_v2, "短波可切回 RADE V2");
    prefs.hq_groups = 7;
    prefs.hf_split_mode10_single = true;
    prefs.voice_source = VoiceSource::video;
    screen.frames();
    keep_screen(screen, "voice-switch-picture");
    for (const auto& mode : kNoraModes) {
        const auto id = std::string("##purevoice/") + mode.key;
        const auto cell = screen.ui().rect_of(id);
        c.expect(cell && pic_tab && src0 && cell->y >= pic_tab->y + pic_tab->h && cell->y + cell->h <= src0->y &&
                     cell->x + cell->w <= 1040, "第二列純語音快切在發射來源上方");
        c.expect(screen.click(id) && app.active_transmit_mode() == mode.tx && prefs.voice_only_layout == mode.layout &&
                     prefs.receive_mode == ReceiveMode::automatic && app.voice_with_transmit() && app.can_transmit() &&
                     !screen.ui().rect_of("##voice") && !screen.ui().rect_of("##mode") && screen.click("##picturemode") &&
                     prefs.voice_enabled && prefs.voice_layout == VoiceLayout::hf_split_v2 && prefs.voice_source == VoiceSource::video,
                 voice::layout_title(mode.layout) + " 快切不影響接收、影像及影片音軌設定");
    }
    c.expect(screen.click("##purevoice/v1") && app.pure_voice_selected() && prefs.voice_only_layout == VoiceLayout::voice_only_v1 &&
                 app.voice_with_transmit() && app.can_transmit() &&
                 !screen.ui().rect_of("##tagcq") && !screen.ui().rect_of("##voice") && !screen.ui().rect_of("##mode") &&
                 screen.ui().rect_of("##voiceaudiosettings"),
             "從影像模式點一下語音 V1 直接切換並可直接發射，隱藏影像設定並顯示音訊設定入口");
    keep_screen(screen, "voice-switch-only");
    c.expect(screen.click("##voiceaudiosettings") && screen.ui().show_settings && screen.click("##closesettings"),
             "純語音側欄點音訊設定可開啟設定視窗");
    c.expect(screen.click("##purevoice/v2") && app.pure_voice_selected() && prefs.voice_only_layout == VoiceLayout::voice_only_v2,
             "純語音模式可一鍵切換到 V2");
    RxUpdate voice;
    voice.has_status = true;
    voice.voice_synced = false;
    voice.voice_tuning = nbtv_voice_tuning{0, 0, 1};
    app.apply(voice);
    c.expect(app.voice_tuning_text() == L("語音頻率偏高，嘗試自動校正"), "訊號偏高時應提示正在嘗試校正");
    voice.voice_tuning->mistune = -1;
    app.apply(voice);
    c.expect(app.voice_tuning_text() == L("語音頻率偏低，嘗試自動校正"), "訊號偏低時應提示正在嘗試校正");
    voice.voice_synced = true;
    voice.voice_report = VoiceReceiver::Report{VoiceLayout::voice_only_v2, 4.5};
    voice.voice_tuning = nbtv_voice_tuning{-84, 1, 0};
    app.speaker_warning = L("找不到播放語音的喇叭");
    app.notice = "保留原有訊息";
    app.apply(voice);
    app.apply(RxUpdate{});  // 只有頻譜列的更新不應清除頻偏
    c.expect(app.voice_tuning_text() == LF("語音頻偏 %@ · 已自動校正", {std::string("−84 Hz")}) && app.notice == "保留原有訊息",
             "純語音 V2 應顯示實際頻偏與校正狀態，喇叭警告不取代其他訊息");
    screen.frames();
    c.expect(screen.click("##speakerwarning") && screen.ui().show_settings && screen.click("##closesettings"), "點喇叭警告可開啟裝置設定");
    app.speaker_warning.reset();
    app.notice.reset();
    voice.recording = true;
    app.apply(voice);
    c.expect(app.voice_tuning_text().empty(), "錄音檔解碼不顯示即時語音頻偏");
    voice.recording = false;
    voice.voice_tuning = nbtv_voice_tuning{8, 0, 0};
    app.apply(voice);
    c.expect(app.voice_tuning_text() == LF("語音頻偏 %@", {std::string("+8 Hz")}), "一般同步不應標示額外校正");
    c.expect(screen.click("##picturemode") && !app.pure_voice_selected() && screen.ui().rect_of("##tagcq") &&
                 prefs.voice_enabled && prefs.voice_layout == VoiceLayout::hf_split_v2 && prefs.voice_source == VoiceSource::video &&
                 prefs.tx_mode_id == 10 && prefs.hq_groups == 7 && prefs.hf_split_mode10_single, "切回影像保留短波分頻、影片音軌與 HQ 組數");
    c.expect(app.voice_tuning_text() == LF("語音頻偏 %@", {std::string("+8 Hz")}) &&
                 prefs.receive_mode == ReceiveMode::automatic && app.receiving_voice_only() && !screen.ui().rect_of("##speakerwarning"),
             "切換發射模式應保留自動接收中的語音與頻偏，喇叭恢復應移除警告");
    app.select_receive_mode(ReceiveMode::image);
    c.expect(app.voice_tuning_text().empty() && !app.receiving_voice_only(), "切換手動接收模式才清除舊語音與頻偏");
    app.choose_mode(3);
    screen.frames();
    for (const auto layout : {VoiceLayout::standard_nora_v2, VoiceLayout::narrow_nora_v2}) {
        c.expect(screen.click("##voicelayout") && !screen.ui().rect_of("##voicelayout/hf-split-nora-v2") &&
                 screen.click(std::string("##voicelayout/") + voice::layout_key(layout)) &&
                 prefs.voice_layout == layout && app.compatible_picture_voice_layout() == layout &&
                 app.active_transmit_mode() == App::TransmitMode::picture && rig.ptt->keys().empty(), "FM 可選標準與窄版面的 NORA V2");
    }
    c.expect(screen.click("##voicelayout") && !screen.ui().rect_of("##voicelayout/hf-split-v2") &&
                 screen.click("##voicelayout/narrow") && screen.click("##purevoice/v2") && screen.click("##picturemode") &&
                 prefs.voice_layout == VoiceLayout::narrow && prefs.voice_enabled, "切回影像保留 FM 窄版面");
    // 模擬各階段的畫面，不要讓離屏繪圖的 tick 真的開始處理發射。
    App locked(prefs, false);
    OffscreenUI locked_screen(locked, 1040, 700, 1.0f);
    for (const auto phase : {App::TxPhase::starting, App::TxPhase::stopping}) {
        locked.tx_phase = phase;
        locked_screen.frames();
        c.expect(locked_screen.click("##purevoice/v1") && locked_screen.click("##purevoice/v2") &&
                     !locked.pure_voice_selected() && locked.settings.voice_only_layout == VoiceLayout::voice_only_v2,
                 "準備與收尾期間點擊語音快切不生效");
        locked.select_pure_voice(true);
        locked.set_pure_voice_layout(VoiceLayout::voice_only_v1);
        locked.select_pure_voice_layout(VoiceLayout::voice_only_v1);
        c.expect(!locked.pure_voice_selected() && locked.settings.voice_only_layout == VoiceLayout::voice_only_v2, "準備與收尾期間都不接受切換");
    }
    c.expect(rig.ptt->keys().empty() && !app.voice_tx_on, "待機切換本身不操作 PTT，也不啟動語音發射");

    // 實際發射中不斷開 PTT 熱切換：從 RADE V2 起叫 → 送圖 → RADE V1 → NORA V1／V2 → Mondrian → RADE V2 → 停止
    Rig live_rig(14);
    auto& live_app = *live_rig.app;
    live_app.settings.voice_enabled = true;
    live_app.settings.voice_source = VoiceSource::microphone;
    live_rig.set_still(picture_or_gray("cat"));
    live_app.select_pure_voice_layout(VoiceLayout::voice_only_v2);
    OffscreenUI live_screen(live_app, 1040, 700, 1.0f);
    if (!live_screen.ok()) return c.expect(false, "熱切換離屏繪圖起不來：" + live_screen.error());
    auto talk = [&live_rig, speech = speech_like(20), began = uptime_seconds(), spoken = std::size_t{0}]
                (double timeout, const std::function<bool()>& done) mutable {
        return live_rig.wait(timeout, [&] {
            const auto due = std::min(speech.size(), static_cast<std::size_t>((uptime_seconds() - began + 0.6) * kSampleRate));
            if (due > spoken) {
                live_rig.app->debug_speak(std::vector<float>(speech.begin() + spoken, speech.begin() + due));
                spoken = due;
            }
            return done();
        });
    };
    live_app.start_transmit();
    c.expect(talk(5, [&] { return live_app.tx_phase == App::TxPhase::transmitting &&
                                  live_app.active_transmit_mode() == App::TransmitMode::voice_v2 && live_app.can_hot_switch(); }),
             "從純語音 V2 直接起叫");
    c.expect(live_rig.ptt->keys() == std::vector<bool>{true}, "起叫只按一次 PTT");
    live_screen.frames();
    c.expect(live_screen.click("##picturemode") &&
                 talk(8, [&] { return live_app.active_transmit_mode() == App::TransmitMode::picture &&
                                      live_app.tx_frames_sent >= 1 && live_app.can_hot_switch(); }),
             "純語音 V2 發射中直接點頂部影像熱切換送圖");
    live_screen.frames();
    c.expect(live_screen.click("##purevoice/v1") &&
                 talk(6, [&] { return live_app.active_transmit_mode() == App::TransmitMode::voice_v1 &&
                                      live_app.tx_voice_layout() == VoiceLayout::voice_only_v1 && live_app.can_hot_switch(); }),
             "送圖途中點頂部語音 V1 熱切換至 V1");
    for (const auto& mode : kNoraModes) {
        live_screen.frames();
        const auto previous = live_app.active_transmit_mode();
        c.expect(live_screen.click(std::string("##purevoice/") + mode.key) &&
                     (!live_app.switching_pause_voice() || live_app.active_transmit_mode() == previous) &&
                     talk(6, [&] { return live_app.active_transmit_mode() == mode.tx && live_app.tx_voice_layout() == mode.layout &&
                                          live_app.can_hot_switch() && live_app.voice_tx_on; }),
                 voice::layout_title(mode.layout) + " 在 PTT 按下時直接切換");
        if (mode.layout == VoiceLayout::nora_v2) {
            live_screen.frames();
            keep_screen(live_screen, "voice-switch-nora-v2");
        }
    }
    live_screen.frames();
    c.expect(live_screen.click("##purevoice/v2") &&
                 talk(6, [&] { return live_app.active_transmit_mode() == App::TransmitMode::voice_v2 &&
                                      live_app.tx_voice_layout() == VoiceLayout::voice_only_v2 && live_app.can_hot_switch(); }),
             "Mondrian 發射中熱切換回 RADE V2");
    c.expect(live_rig.ptt->keys() == std::vector<bool>{true}, "全程熱切換不斷開 PTT");
    live_app.stop_transmit();
    c.expect(live_rig.wait_idle(6) && live_rig.ptt->keys() == std::vector<bool>({true, false}) &&
                 live_app.pure_voice_selected() && live_app.settings.voice_only_layout == VoiceLayout::voice_only_v2,
             "停止後僅放開一次 PTT 並維持在最後選定的純語音 V2");

    // 影像發射中熱切換「影像疊加語音」：純影像（無語音）→ 勾選疊加語音 → 取消疊加語音 → 停止，全程不斷 PTT
    live_rig.ptt->take();
    live_app.select_pure_voice(false);
    live_app.set_picture_voice_enabled(false);
    auto talk2 = [&live_rig, speech = speech_like(25), began = uptime_seconds(), spoken = std::size_t{0}]
                 (double timeout, const std::function<bool()>& done) mutable {
        return live_rig.wait(timeout, [&] {
            const auto due = std::min(speech.size(), static_cast<std::size_t>((uptime_seconds() - began + 0.6) * kSampleRate));
            if (due > spoken) {
                live_rig.app->debug_speak(std::vector<float>(speech.begin() + spoken, speech.begin() + due));
                spoken = due;
            }
            return done();
        });
    };
    live_app.start_transmit();
    c.expect(talk2(6, [&] { return live_app.tx_phase == App::TxPhase::transmitting && live_app.tx_frames_sent >= 1 &&
                                   !live_app.voice_tx_on && live_app.can_edit_picture_overlay(); }),
             "從無語音純影像啟動發射");
    c.expect(live_rig.ptt->keys() == std::vector<bool>{true}, "純影像發射只按一次 PTT");
    live_screen.frames();
    c.expect(live_screen.click("##voice") && live_app.settings.voice_enabled &&
                 talk2(8, [&] { return live_app.voice_tx_on && live_app.tx_voice_layout() == VoiceLayout::hf_split_v2 &&
                                       live_app.tx_frames_sent >= 2 && live_app.can_edit_picture_overlay(); }),
             "發射中點選影像疊加語音熱切開啟分頻語音");
    live_screen.frames();
    c.expect(live_screen.click("##voice") && !live_app.settings.voice_enabled &&
                 talk2(8, [&] { return !live_app.voice_tx_on && !live_app.tx_voice_layout().has_value() &&
                                       live_app.tx_frames_sent >= 3 && live_app.can_edit_picture_overlay(); }),
             "發射中取消影像疊加語音熱切回純影像");
    c.expect(live_rig.ptt->keys() == std::vector<bool>{true}, "影像疊加語音熱切全程不斷開 PTT");
    live_app.stop_transmit();
    c.expect(live_rig.wait_idle(6) && live_rig.ptt->keys() == std::vector<bool>({true, false}) && !live_app.settings.voice_enabled,
             "熱切回純影像後停止發射應立即放開 PTT 不卡住");
}

// 用和裝置相同的時鐘補語音，讓發射實際經過組邊界與暫停時段。
auto talk_while_waiting(Rig& rig) {
    return [&rig, speech = speech_like(25), began = uptime_seconds(), spoken = std::size_t{0}]
           (double timeout, const std::function<bool()>& done) mutable {
        return rig.wait(timeout, [&] {
            const auto due = std::min(speech.size(), static_cast<std::size_t>((uptime_seconds() - began + 0.6) * kSampleRate));
            if (due > spoken) {
                rig.app->debug_speak(std::vector<float>(speech.begin() + spoken, speech.begin() + due));
                spoken = due;
            }
            return done();
        });
    };
}

void test_standard_picture_pause(Check& c) {
    if (!voice::available()) return c.skip("這份程式沒有編入語音", "voice");
    using Pause = App::PicturePause;
    const auto layout = VoiceLayout::hf_split_v2;
    Rig rig(14);
    auto& app = *rig.app;
    app.settings.voice_enabled = true;
    app.settings.voice_layout = layout;
    rig.set_still(picture_or_gray("cat"));
    OffscreenUI screen(app, 1280, 920, 1.0f);
    if (!screen.ok()) return c.expect(false, screen.error());
    screen.frames();
    c.expect(screen.click("##settings"), "開啟語音設定");
    screen.frames();
    c.expect(screen.click("##standardv2onpause") && !app.settings.standard_v2_on_pause, "可關閉暫停時切換標準語音");
    c.expect(screen.click("##standardv2onpause") && app.settings.standard_v2_on_pause, "可重新啟用切換標準語音");
    c.expect(screen.click("##closesettings"), "關閉語音設定");
    app.start_transmit();
    if (!rig.wait(10, [&] { return app.can_pause_picture(); })) return c.expect(false, "短波分頻 V2 麥克風未啟動");
    c.expect(app.standard_pause_voice(), "這次發射應在暫停時切換標準語音");
    auto talk_until = talk_while_waiting(rig);
    const auto paused = [&] { return app.picture_pause() == Pause::paused; };
    for (int n : {1, 2}) {
        if (!talk_until(5, [&] { return app.tx_frame_number == n && app.tx_frame_progress > 0.35; }))
            return c.expect(false, "未送出影像");
        app.toggle_picture_pause();
        if (!talk_until(4, [&] { return app.picture_pause() == Pause::entering_standard; }))
            return c.expect(false, "送完影像後沒有切換語音");
        app.toggle_picture_pause();
        c.expect(app.picture_pause() == Pause::entering_standard, "切換語音期間應忽略連按");
        if (!talk_until(3, paused)) return c.expect(false, "未進入標準語音");
        const auto at = app.tx_elapsed;
        c.expect(talk_until(4, [&] { return app.tx_elapsed > at + 1.6; }) && app.tx_frames_sent == n &&
                 app.voice_tx_on && rig.ptt->keys() == std::vector<bool>{true}, "標準語音期間暫停影像並維持 PTT");
        if (n == 1) {
            screen.frames();
            keep_screen(screen, "picture-paused-standard");
            c.expect(screen.click("##picturemode") && app.picture_pause() == Pause::resuming, "恢復前要送完標準語音的結束標記");
            app.toggle_picture_pause();
            c.expect(app.picture_pause() == Pause::resuming && app.tx_frames_sent == n, "恢復時不可連按或先送下一張");
        }
    }
    app.stop_transmit();
    c.expect(rig.wait_idle(5) && rig.ptt->keys() == std::vector<bool>({true, false}) && app.tx_frames_sent == 2 &&
             app.picture_pause() == Pause::off, "標準語音中停止應只放開一次 PTT 並清除暫停狀態");

    // 同一份發射波形分別交給只聽 1500 Hz 與自動跟隨的接收器。
    auto audio = rig.sink->drain();
    audio.resize(audio.size() + kSampleRate / 2, 0.0f);
    CoreReceiver rx;
    auto standard = VoiceReceiver::create(VoiceLayout::voice_only_v2);
    auto listener = VoiceReceiver::create(layout, true);
    if (!standard || !listener || !rx.set_duplex(layout)) return c.expect(false, "無法建立 V2 接收器");
    int pictures = 0, heard = 0;
    bool standard_audible = false;
    for (std::size_t pos = 0; pos < audio.size(); pos += 960) {
        const int count = static_cast<int>(std::min<std::size_t>(960, audio.size() - pos));
        rx.push(audio.data() + pos, count);
        while (auto frame = rx.poll_frame()) pictures += frame->decoded && frame->mode_id == 14;
        standard_audible |= demo::power(standard->process(audio.data() + pos, count)) > 1e-7;
        const auto pcm = listener->process(audio.data() + pos, count);
        if (heard < 4 && listener->standard() == (heard % 2 == 1) && demo::power(pcm) > 1e-7) ++heard;
    }
    const int overs = listener->status().overs_ended, standard_overs = standard->status().overs_ended;
    c.info("兩次暫停：影像 " + std::to_string(pictures) + " 張，跟隨 " + std::to_string(heard) + " 段，結束標記 " +
           std::to_string(overs) + " 次，純語音接收器 " + std::to_string(standard_overs) + " 次，輸出缺音 " + std::to_string(app.debug_voice_gaps()) + " 次");
    c.expect(pictures == 2 && app.debug_voice_gaps() == 0, "切換前後應解出兩幀且輸出沒有缺音");
    c.expect(standard_audible && standard_overs == 2, "標準 RADE V2 接收器可直接聽見暫停時的兩段語音");
    c.expect(heard == 4 && overs == 4, "自動跟隨 790、1500、790、1500 Hz，全數解出語音與結束標記");

    // 另一輪發射在切換途中停止。還沒送出的新頻帶不應再產生一個結束標記。
    rig.ptt->take();
    app.start_transmit();
    if (!rig.wait(5, [&] { return app.can_pause_picture(); })) return c.expect(false, "再次發射未啟動");
    app.debug_speak(speech_like(1.8));
    app.toggle_picture_pause();
    if (!rig.wait(4, [&] { return app.picture_pause() == Pause::entering_standard; }))
        return c.expect(false, "再次發射未進入切換");
    app.stop_transmit();
    c.expect(rig.wait_idle(5) && rig.ptt->keys() == std::vector<bool>({true, false}) && app.tx_frames_sent == 1 &&
             app.picture_pause() == Pause::off, "切換中停止不可多送一張或鎖住 PTT");
    audio = rig.sink->drain();
    audio.resize(audio.size() + kSampleRate / 2, 0.0f);
    listener->reset();
    for (std::size_t pos = 0; pos < audio.size(); pos += 960)
        listener->process(audio.data() + pos, static_cast<int>(std::min<std::size_t>(960, audio.size() - pos)));
    c.expect(listener->status().overs_ended == 1, "切換中止應只送完第一段的結束標記");
}

void test_picture_pause(Check& c, const std::string& work) {
    if (!voice::available()) return c.skip("這份程式沒有編入語音", "voice");
    const auto layout = VoiceLayout::hf_split_v2;
    const ModeInfo* mode = modes::find(10);
    if (!mode) return c.expect(false, "沒有模式 10");
    Rig rig(mode->id);
    auto& app = *rig.app;
    app.settings.voice_enabled = true;
    app.settings.voice_layout = layout;
    app.settings.standard_v2_on_pause = false;
    app.settings.set_picture_groups(10, true, 4);
    app.settings.reporter_enabled = true;
    app.set_source_kind(SourceKind::images);
    std::vector<std::string> paths;
    for (const char* name : {"rocket", "cat", "coffee"}) {
        paths.push_back(work + "/pause-" + name + ".png");
        if (!demo::write_picture_png(picture_or_gray(name), paths.back(), 3)) return c.expect(false, "無法建立測試圖");
    }
    if (app.open_images(paths, false) != 3 || !rig.wait(5, [&] { return app.can_transmit(); })) return c.expect(false, "無法開啟三張圖片");
    OffscreenUI screen(app, 1040, 700, 1.0f);
    if (!screen.ok()) return c.expect(false, "離屏繪圖起不來：" + screen.error());
    screen.frames();
    c.expect(screen.ui().rect_of("##picturemode") && screen.ui().rect_of("##purevoice/v2"), "頂部三段快切在待機與發射中皆可用");
    app.start_transmit();
    if (!rig.wait(10, [&] { return app.can_pause_picture(); })) return c.expect(false, "短波分頻 V2 麥克風未啟動");

    auto talk_until = talk_while_waiting(rig);
    const auto paused = [&] { return app.picture_pause() == App::PicturePause::paused; };
    const auto pending = [&] { return app.picture_pause() == App::PicturePause::pending; };
    c.expect(talk_until(4, [&] { return app.image_index == 2 && app.tx_elapsed > 0.8; }), "應已取出第二張預排");
    screen.frames();
    if (!screen.click("##purevoice/v2") || !pending()) return c.expect(false, "發射中點語音 V2 應等待第一組送完");
    c.expect(screen.click("##purevoice/v2") && pending(), "等待組邊界時頂部按鈕應暫停連按");
    if (!talk_until(7, paused)) return c.expect(false, "沒有在第一組送完後暫停");
    c.expect(app.reporter_activity(false) == App::ReporterActivity::transmitting, "影像暫停不改變發射狀態");
    const double at = app.tx_elapsed;
    const double group = mode->frame_seconds * voice::slow_factor(layout);
    c.expect(std::abs(at - group) < 0.35 && app.image_index == 1, "第一組送完應撤回預排的第二張");
    c.expect(talk_until(3, [&] { return app.tx_elapsed > at + 1.3; }) && app.tx_frames_sent == 1 && app.voice_tx_on &&
             rig.ptt->keys() == std::vector<bool>{true}, "暫停時語音、計時與 PTT 應保持，送出張數不動");
    screen.frames();
    keep_screen(screen, "picture-paused");
    app.toggle_picture_pause();
    app.toggle_picture_pause();   // 還沒再取圖就要求暫停
    c.expect(talk_until(1, paused) && app.tx_frames_sent == 1 && app.image_index == 1, "立即再暫停不可跳圖");
    c.expect(screen.click("##picturemode") && app.picture_pause() == App::PicturePause::off, "點頂部影像應恢復影像");
    if (!talk_until(4, [&] { return app.tx_frame_number == 2 && app.tx_frame_progress > 0.4; })) return c.expect(false, "恢復後未送出下一張");
    app.toggle_picture_pause();
    c.expect(talk_until(7, paused) && app.image_index == 2 && rig.ptt->keys() == std::vector<bool>{true}, "再次暫停後應保留第三張，PTT 一直按著");
    app.stop_transmit();
    c.expect(rig.wait_idle(5) && rig.ptt->keys() == std::vector<bool>({true, false}) && app.tx_frames_sent == 2 &&
             app.picture_pause() == App::PicturePause::off, "暫停中停止應只放開一次 PTT 並清除暫停狀態");

    auto audio = rig.sink->drain();
    audio.resize(audio.size() + kSampleRate / 2, 0.0f);
    CoreReceiver rx;
    auto listener = VoiceReceiver::create(layout);
    if (!listener || !rx.set_duplex(layout)) return c.expect(false, "無法建立短波分頻接收器");
    std::vector<DecodedFrame> frames;
    bool audible = false;
    for (std::size_t pos = 0; pos < audio.size(); pos += 960) {
        const int count = static_cast<int>(std::min<std::size_t>(960, audio.size() - pos));
        rx.push(audio.data() + pos, count);
        while (auto frame = rx.poll_frame()) frames.push_back(std::move(*frame));
        const auto pcm = listener->process(audio.data() + pos, count);
        const double seconds = static_cast<double>(pos) / kSampleRate - App::kPttLeadSeconds;
        if (seconds > group + 0.2 && seconds < group + 1.1) audible |= demo::power(pcm) > 1e-7;
    }
    const int overs = listener->status().overs_ended;
    c.expect(audible && overs == 1 && app.debug_voice_gaps() == 0, "暫停期間應解出語音、全程無缺音、只收到一次語音結束標記");
    c.expect(frames.size() == 2 && std::all_of(frames.begin(), frames.end(), [](const auto& f) {
        return f.decoded && f.header_ok && f.callsign == "BX4ACP" && f.mode_id == 10 && f.hq_groups == 4 && f.hq_received == 1;
    }) && frames[0].sequence != frames[1].sequence, "應解出不同的兩張模式 10，各收到四組中的第一組");
    c.info("模式 10：第一組約 " + number(at, 2) + " 秒暫停，解出 " + std::to_string(frames.size()) + " 張，語音中斷 " +
           std::to_string(app.debug_voice_gaps()) + " 次，結束標記 " + std::to_string(overs) + " 次");

    // 模式 14 送完一幀才暫停。恢復後再要求暫停，還沒到邊界就按停止。
    app.choose_mode(14);
    app.set_source_kind(SourceKind::video);
    const bool with_video = FileSource::ffmpeg_available();
    if (with_video) {
        const auto path = work + "/pause.mp4";
        if (!demo::make_video(path, picture_or_gray("cat"), 5, 10, 320, 180)) return c.expect(false, "無法建立暫停測試影片");
        app.open_video(path, false, false);
        if (!rig.wait(10, [&] { return app.can_transmit(); })) return c.expect(false, "無法開啟暫停測試影片");
    } else rig.set_still(picture_or_gray("cat"));
    rig.ptt->take();
    app.start_transmit();
    if (!rig.wait(10, [&] { return app.can_pause_picture(); })) return c.expect(false, "模式 14 未啟動");
    app.debug_speak(speech_like(1.8));
    if (with_video) c.expect(rig.wait(1, [&] { return app.video_position > 0.25; }), "影片應開始播放");
    app.toggle_picture_pause();
    const auto stopped_at = app.video_position;
    if (!rig.wait(4, paused)) return c.expect(false, "模式 14 未暫停");
    if (with_video) c.expect(!app.video_playing && std::abs(app.video_position - stopped_at) < 0.02, "暫停應保留影片位置");
    app.debug_speak(speech_like(1.4));
    app.toggle_picture_pause();
    if (with_video) c.expect(app.video_playing, "恢復影像應接著播放影片");
    c.expect(rig.wait(3, [&] { return app.tx_frame_number == 2; }), "模式 14 恢復後未送下一幀");
    app.toggle_picture_pause();
    app.stop_transmit();
    c.expect(rig.wait_idle(5) && rig.ptt->keys() == std::vector<bool>({true, false}) && app.tx_frames_sent == 2, "等待暫停時按停止應只放開一次 PTT");
    auto signal = rig.sink->drain();
    signal.resize(signal.size() + kSampleRate / 2, 0.0f);
    listener = VoiceReceiver::create(layout);
    if (!listener) return c.expect(false, "無法建立語音接收器");
    rx.reset();
    int pictures = 0;
    for (std::size_t pos = 0; pos < signal.size(); pos += 960) {
        const int count = static_cast<int>(std::min<std::size_t>(960, signal.size() - pos));
        rx.push(signal.data() + pos, count);
        while (auto frame = rx.poll_frame()) pictures += frame->decoded && frame->mode_id == 14;
        listener->process(signal.data() + pos, count);
    }
    c.expect(pictures == 2 && listener->status().overs_ended == 1, "模式 14 應解出兩幀和一次結束標記");

    // 暫停後沒有影像可判斷存活，仍要偵測麥克風斷線與裝置不再取樣。
    for (const bool stall : {false, true}) {
        // 先讓 1.8 秒語音、結束標記和尾端播放完，再模擬輸出裝置失去回應。
        Rig fault(14, stall ? std::optional<double>(3.0) : std::nullopt);
        auto& tx = *fault.app;
        tx.settings.voice_enabled = true;
        tx.settings.voice_layout = layout;
        fault.set_still(picture_or_gray("cat"));
        tx.start_transmit();
        if (!fault.wait(5, [&] { return tx.can_pause_picture(); })) return c.expect(false, "故障測試無法啟動發射");
        tx.debug_speak(speech_like(1.8));
        tx.toggle_picture_pause();
        if (!fault.wait(5, [&] { return tx.picture_pause() == App::PicturePause::paused; })) return c.expect(false, "故障測試未暫停影像");
        const auto dead_air = App::dead_air_seconds, output_stall = App::output_stall_seconds;
        if (stall) App::output_stall_seconds = 0.6;
        else App::dead_air_seconds = 0.6;
        const bool released = fault.wait_idle(5);
        App::dead_air_seconds = dead_air;
        App::output_stall_seconds = output_stall;
        c.expect(released && fault.ptt->keys() == std::vector<bool>({true, false}) && tx.notice ==
            (stall ? L("音訊輸出裝置沒有回應（可能被拔掉了），已停止發射並放開 PTT") : L("語音來源中斷，已停止發射並放開 PTT")),
            "暫停時裝置故障應顯示原因並放開 PTT");
    }
}

void test_picture_nora(Check& c) {
    if (!voice::available()) return c.skip("這份程式沒有編入語音", "voice");
    const auto check_audio = [&](std::vector<float> signal, VoiceLayout layout, int mode_id, int expected_images) {
        const auto label = voice::layout_title(layout);
        const auto image_layout = layout == VoiceLayout::standard_nora_v2 ? VoiceLayout::standard : VoiceLayout::narrow;
        CoreReceiver images;
        if (!images.set_duplex(image_layout)) return c.expect(false, "無法建立分頻畫面接收器");
        auto receiver = VoiceReceiver::create(ReceiveMode::image);
        if (!receiver) return c.expect(false, "無法建立影像模式的語音接收器");
        signal.resize(signal.size() + kSampleRate / 2);
        int pictures = 0;
        bool heard = false, wrong = false;
        for (std::size_t pos = 0; pos < signal.size(); pos += 960) {
            const int count = static_cast<int>(std::min<std::size_t>(960, signal.size() - pos));
            images.push(signal.data() + pos, count);
            while (auto frame = images.poll_frame()) pictures += frame->decoded && frame->mode_id == mode_id;
            const auto speech = receiver->process(signal.data() + pos, count);
            if (const auto report = receiver->report()) {
                wrong |= !split_nora(report->layout);
                heard |= !speech.empty() && demo::power(speech) > 1e-7;
            }
            wrong |= receiver->ending_report().has_value();
        }
        const int ends = receiver->status().overs_ended;
        c.info(label + "：畫面 " + std::to_string(pictures) + " 張，語音結束標記 " + std::to_string(ends) + " 次");
        c.expect(pictures == expected_images && heard && !wrong && ends == 1, label + " 畫面、分頻語音及結束標記");
    };
    for (auto layout : {VoiceLayout::standard_nora_v2, VoiceLayout::narrow_nora_v2}) {
        CoreTransmitter pictures;
        auto sender = VoiceSender::create(layout, 3, VoiceSource::video);
        if (!sender || !pictures.set_mode(3) || !pictures.set_duplex(layout)) return c.expect(false, "無法啟用 FM 分頻 NORA V2");
        pictures.set_callsign("N0CALL");
        const auto picture = pictures.encode(picture_or_gray("coffee", pictures.picture_size()));
        if (!picture) return c.expect(false, "無法編碼 FM 畫面");
        auto signal = picture->samples;
        const auto tail = pictures.finish();
        signal.insert(signal.end(), tail.begin(), tail.end());
        const auto speech = speech_like(3.0);
        double peak = 0;
        auto voice = sender->process(speech.data(), static_cast<int>(speech.size()), peak);
        const auto end = sender->finish();
        voice.insert(voice.end(), end.begin(), end.end());
        signal.resize(std::max(signal.size(), voice.size()));
        for (std::size_t i = 0; i < voice.size(); ++i) signal[i] += voice[i];
        check_audio(std::move(signal), layout, 3, 1);
    }
    Rig rig(14);
    auto& app = *rig.app;
    rig.set_still(picture_or_gray("cat"));
    app.set_picture_voice_enabled(true);
    app.set_picture_voice_layout(VoiceLayout::hf_split_nora_v2);
    app.settings.standard_v2_on_pause = true;  // 只對 RADE 生效
    app.start_transmit();
    if (!rig.wait(8, [&] { return app.can_pause_picture(); })) return c.expect(false, "分頻 NORA V2 麥克風未啟動");
    auto talk = talk_while_waiting(rig);
    using Mode = App::TransmitMode;
    if (!talk(4, [&] { return app.tx_frame_number == 1 && app.tx_frame_progress > 0.3; })) return c.expect(false, "未送出第一張");
    app.select_transmit_mode(Mode::nora_v2);
    if (!talk(4, [&] { return app.picture_pause() == App::PicturePause::paused; })) return c.expect(false, "暫停影像失敗");
    const auto at = app.tx_elapsed;
    c.expect(talk(3, [&] { return app.tx_elapsed > at + 1; }) && app.active_transmit_mode() == Mode::nora_v2 &&
             app.tx_voice_layout() == VoiceLayout::hf_split_nora_v2 && !app.standard_pause_voice() && !app.hamdv_mode() &&
             !app.reporter_mode() && rig.ptt->keys() == std::vector<bool>{true}, "分頻 NORA V2 暫停時持續送語音且不通報");
    app.select_transmit_mode(Mode::picture);
    if (!talk(4, [&] { return app.tx_frame_number == 2 && app.tx_frame_progress > 0.32; })) return c.expect(false, "未恢復影像");
    app.stop_transmit();
    c.expect(talk(6, [&] { return app.tx_phase == App::TxPhase::idle; }) && rig.wait_idle(2) &&
             rig.ptt->keys() == std::vector<bool>({true, false}), "NORA V2 送完結束標記才放開 PTT");
    check_audio(rig.sink->drain(), VoiceLayout::hf_split_nora_v2, 14, 2);
}

// 獨立的發射台依序送五種純語音、分頻語音加圖。接收端從頭到尾只有一次 begin。
void test_voice_auto(Check& c) {
    if (!voice::available()) return c.skip("這份程式沒有編入語音", "voice-auto");
    Rig rig(10);
    auto& app = *rig.app;
    const auto speaker = std::make_shared<Sink>();
    app.debug_use_simulated_speaker([speaker](const std::vector<float>& block) {
        std::lock_guard<std::mutex> lock(speaker->mutex);
        speaker->samples.insert(speaker->samples.end(), block.begin(), block.end());
    });
    const auto* mode = modes::find(14);
    if (!mode) return c.expect(false, "需要模式 14 產生分頻測試圖");
    app.debug_begin_receiving();
    const auto speech = speech_like(2.6);
    for (const auto layout : {VoiceLayout::voice_only_v1, VoiceLayout::voice_only_v2, VoiceLayout::nora_v1,
                              VoiceLayout::nora_v2, VoiceLayout::mondrian, VoiceLayout::hf_split_v2, VoiceLayout::hf_split_nora_v2}) {
        auto sender = VoiceSender::create(layout, 14, VoiceSource::microphone);
        if (!sender) return c.expect(false, "無法建立測試發射器");
        double level = 0;
        auto signal = sender->process(speech.data(), static_cast<int>(speech.size()), level);
        const auto end = sender->finish();
        signal.insert(signal.end(), end.begin(), end.end());
        if (!voice_only(layout)) {
            CoreTransmitter tx;
            tx.set_callsign("N0CALL");
            if (!tx.set_mode(14) || !tx.set_duplex(layout)) return c.expect(false, "無法設定分頻發射");
            const auto frame = tx.encode(picture_or_gray("coffee", mode->picture));
            if (!frame) return c.expect(false, "無法編碼分頻測試圖");
            auto image = frame->samples;
            const auto tail = tx.finish();
            image.insert(image.end(), tail.begin(), tail.end());
            if (signal.size() < image.size()) signal.resize(image.size());
            for (std::size_t i = 0; i < image.size(); ++i) signal[i] += image[i];
        }
        signal.resize(signal.size() + (nora_or_mondrian(layout) ? kSampleRate : kSampleRate / 2));
        const auto chosen = app.active_transmit_mode();
        bool heard = false;
        constexpr std::size_t block = kSampleRate / 4;
        for (std::size_t i = 0; i < signal.size(); i += block) {
            app.debug_feed_input({signal.begin() + i, signal.begin() + std::min(i + block, signal.size())});
            if (!rig.wait(4, [&] { return app.debug_receive_backlog() < 0.001; })) return c.expect(false, "接收佇列塞住");
            demo::spin(&app, 0.1);
            if (!app.voice_rx_synced) continue;
            const bool rade_v2 = layout == VoiceLayout::voice_only_v2 || layout == VoiceLayout::hf_split_v2;
            const auto expected = voice_only(layout) ? layout : split_nora(layout) ? VoiceLayout::standard_nora_v2 : VoiceLayout::standard;
            heard |= app.reception_layout() == expected && app.voice_rx_snr_db && app.voice_rx_tuning.has_value() == rade_v2;
        }
        c.expect(heard && demo::power(speaker->drain()) > 1e-7, voice::layout_title(layout) + " 自動接收應顯示正確頻帶且播出語音");
        c.expect(app.active_transmit_mode() == chosen && app.settings.tx_mode_id == 10 &&
                     app.settings.receive_mode == ReceiveMode::automatic && rig.ptt->keys().empty(), "收訊不影響發射模式或 PTT");
    }
    c.expect(app.history.size() == 2 && app.history.front().mode_id == 14 && app.history.front().voice_snr_db &&
                 app.history.front().voice_nora && !app.history.back().voice_nora && app.history.back().voice_snr_db &&
                 app.displayed_frame() == &app.history.front(), "連續收訊僅分頻訊號帶來圖片和語音 SNR");
    app.debug_stop_receiving();
    RxUpdate stale;
    stale.has_status = true;
    stale.voice_synced = true;
    stale.voice_report = VoiceReceiver::Report{VoiceLayout::voice_only_v2, 2};
    stale.voice_tuning = nbtv_voice_tuning{50, 1, 0};
    stale.received_at = uptime_seconds() - 2.1;
    app.apply(stale);
    c.expect(!app.voice_rx_synced && !app.voice_rx_tuning && !app.receiving_voice_only(), "過期的語音更新不應切換到語音畫面");
}

void test_voice_only(Check& c, const std::string& work) {
    if (!voice::available()) return c.skip("這份程式沒有編入語音", "voice-only");
    const auto* mode = modes::find(12);
    CoreTransmitter tx;
    tx.set_callsign("N0CALL");
    if (!mode || !tx.set_mode(12)) return c.expect(false, "無法產生圖像測試訊號");
    std::vector<float> picture_signal = demo::silence(0.4);
    const auto picture = picture_or_gray("rocket", mode->picture);
    for (int i = 0; i < 2; ++i) {
        auto frame = tx.encode(picture);
        if (!frame) return c.expect(false, "無法編碼測試圖");
        picture_signal.insert(picture_signal.end(), frame->samples.begin(), frame->samples.end());
    }
    const auto tail = tx.finish();
    picture_signal.insert(picture_signal.end(), tail.begin(), tail.end());
    picture_signal.resize(picture_signal.size() + kSampleRate / 2, 0.0f);
    const std::string picture_path = work + "/voice-only-picture.wav";
    if (!write_test_wav(picture_signal, picture_path, kSampleRate, 1, 16)) return c.expect(false, "無法寫入測試圖錄音");
    for (const auto receive : voice::kReceiveModes) {
        const auto layout = voice::receive_layout(receive);
        if (!voice_only(layout)) continue;
        Rig rig;
        auto& app = *rig.app;
        app.settings.tx_mode_id = 99;  // No image model is needed to talk.
        app.settings.voice_source = VoiceSource::video;
        app.set_pure_voice_layout(layout);
        app.select_pure_voice(true);
        const auto label = voice::layout_title(layout);
        c.expect(!app.source_preview && app.can_transmit(), label + " 應在沒有圖片時可發射");
        const std::string path = work + "/" + voice::layout_key(layout) + ".wav";
        app.start_signal_recording(true, path);
        if (!app.recording_signal(true)) { c.expect(false, label + " 發射訊號錄音沒有開始"); continue; }
        app.start_transmit();
        if (!rig.wait(5, [&] { return app.voice_tx_on; })) { c.expect(false, label + " 麥克風未開"); continue; }
        const auto speech = speech_like(3.2);
        constexpr int block = kSampleRate / 10;
        for (std::size_t pos = 0; pos < speech.size(); pos += block) {
            app.debug_speak(std::vector<float>(speech.begin() + pos, speech.begin() + std::min(pos + block, speech.size())));
            const double until = uptime_seconds() + 0.1;
            rig.wait(1, [&] { return uptime_seconds() >= until; });
        }
        const bool waveform_active = std::any_of(app.tx_waveform.begin(), app.tx_waveform.end(),
                                                 [](const TxWaveformBin& b) { return b.high - b.low > 0.05f && b.rms > 0.01f; });
        c.expect(waveform_active, label + " 發射中應產生即時調變波形");
        app.stop_transmit();
        c.expect(rig.wait_idle(6) && rig.ptt->keys() == std::vector<bool>{true, false} && app.tx_frames_sent == 0,
                 label + " 應只按放 PTT 各一次、發送 0 張圖");
        c.expect(app.tx_waveform.empty(), label + " 停止發射後應清除調變波形");
        auto signal = rig.sink->take();
        // 模擬放開 PTT 後接收機仍持續接收的靜音，讓最後一幀同步判定完成。
        if (nora_or_mondrian(layout)) signal.resize(signal.size() + kSampleRate);
        auto decoder = VoiceReceiver::create(layout);
        if (!decoder) { c.expect(false, label + " 接收器建立失敗"); continue; }
        bool audible = false;
        bool reportable = false;
        for (std::size_t pos = 0; pos < signal.size(); pos += block) {
            const auto pcm = decoder->process(signal.data() + pos, static_cast<int>(std::min<std::size_t>(block, signal.size() - pos)));
            audible |= std::any_of(pcm.begin(), pcm.end(), [](float v) { return std::abs(v) > 0.005f; });
            const auto status = decoder->status();
            RxUpdate live;
            live.has_status = true;
            live.voice_synced = status.synced;
            live.voice_snr_db = status.snr_db;
            const int expected_mode = layout == VoiceLayout::voice_only_v2 ? NBTV_REPORTER_MODE_RADEV2 : NBTV_REPORTER_MODE_RADEV1;
            for (const auto& spot : live.voice_spots(layout, 0.1)) {
                c.expect(spot.call.empty() && spot.mode == expected_mode &&
                         spot.snr_db == status.snr_db, label + " 只回報對應的模式與語音 SNR");
                reportable = true;
            }
        }
        if (nora_or_mondrian(layout)) c.expect(!reportable, label + " 不得誤報為 RADE");
        else c.expect(reportable, label + " 同步後可產生匿名收訊報告");
        c.expect(audible && decoder->status().overs_ended == 1, label + " 應有解碼語音與一個結束標記");
        if (!rig.wait(3, [&] { return !app.recording_signal(true); })) { c.expect(false, label + " 發射訊號錄音沒有存好"); continue; }
        std::atomic<bool> live_audible{false};
        Rig receiving;
        auto& rx = *receiving.app;
        rx.decode_recordings({picture_path});
        if (!receiving.wait(15, [&] { return !rx.decoding_recording(); }) || rx.history.size() != 2) {
            c.expect(false, label + " 一般接收應先解出兩張測試圖"); continue;
        }
        const auto previous = rx.history.front().id;
        rx.select(rx.history.back());
        rx.select_receive_mode(receive);
        c.expect(!rx.displayed_frame() && !rx.pure_voice_selected(), label + " 手動接收應清除原先選取的圖片，不改變影像發射");
        rx.select(rx.history.front());
        c.expect(rx.displayed_frame() && rx.displayed_frame()->id == previous, label + " 仍可手動查看歷史");
        rx.debug_use_simulated_speaker([&](const std::vector<float>& pcm) {
            if (std::any_of(pcm.begin(), pcm.end(), [](float v) { return std::abs(v) > 0.005f; })) live_audible.store(true);
        });
        rx.debug_begin_receiving();
        rx.debug_feed_input(picture_signal);
        const bool v2 = layout == VoiceLayout::voice_only_v2;
        const auto live_signal = v2 ? demo::radio_channel(signal, demo::power(signal), std::nullopt, 60) : signal;
        bool tuning_ok = false;
        // 讓接收佇列在通話中途也有時間把狀態交給 UI（UI 不會逐取樣更新）。
        constexpr std::size_t chunk = kSampleRate / 2;
        for (std::size_t pos = 0; pos < live_signal.size(); pos += chunk) {
            rx.debug_feed_input(std::vector<float>(live_signal.begin() + pos, live_signal.begin() + std::min(pos + chunk, live_signal.size())));
            receiving.wait(4, [&] { return rx.debug_receive_backlog() < 0.001; });
            demo::spin(&rx, 0.10);
            if (!rx.voice_rx_synced) continue;
            if (v2) tuning_ok |= rx.voice_rx_tuning && rx.voice_rx_tuning->corrected && std::abs(rx.voice_rx_tuning->offset_hz - 60) < 2;
            else tuning_ok |= !rx.voice_rx_tuning && rx.voice_tuning_text().empty();
        }
        c.expect(tuning_ok, v2 ? "RADE V2 應自動校正並顯示 +60 Hz 頻偏" : label + " 不應顯示 RADE V2 語音頻偏");
        c.expect(receiving.wait(4, [&] { return live_audible.load(); }), label + " 即時接收應從模擬喇叭播出語音");
        rx.debug_stop_receiving();
        rx.decode_recordings({path, picture_path});
        const bool done = receiving.wait(15, [&] { return !rx.decoding_recording(); });
        const double seconds = rx.recording_decode ? rx.recording_decode->voice_seconds() : 0;
        const auto pictures = rx.recording_decode ? rx.recording_decode->pictures() : -1;
        c.expect(done && seconds > 1 && pictures == 0 && rx.history.size() == 2 && rx.history.front().id == previous && !rx.displayed_frame(),
                 label + " 接收或匯入有效圖像訊號時仍應只解語音、保留歷史、不自動顯圖");
        c.info(label + "：錄音解出 " + number(seconds, 2) + " 秒語音，" + std::to_string(pictures) +
               " 張圖片，" + std::to_string(decoder->status().overs_ended) + " 次結束標記");
        rx.select_receive_mode(ReceiveMode::automatic);
        rx.decode_recordings({path, picture_path});
        const bool complete = receiving.wait(15, [&] { return !rx.decoding_recording(); });
        if (rx.recording_decode) for (const auto& item : rx.recording_decode->results) {
            c.info(label + " 自動接收 " + item.name + "：" + std::to_string(item.pictures) +
                   " 張圖片，" + number(item.voice_seconds(), 2) + " 秒語音");
        }
        c.expect(complete && rx.recording_decode && rx.recording_decode->results.size() == 2 &&
                     rx.recording_decode->pictures() == 2 && rx.recording_decode->voice_seconds() > 1 && !rx.pure_voice_selected() &&
                     std::all_of(rx.recording_decode->results.begin(), rx.recording_decode->results.end(), [](const auto& item) {
                         return item.name == "voice-only-picture.wav" ? item.pictures == 2 && !item.voice :
                                                                        item.pictures == 0 && item.voice_seconds() > 1;
                     }),
                 label + " 切回自動接收可以解出純語音及兩張圖片，且發射仍選影像");
    }
}

void test_recordings(Check& c, const std::string& work) {
    const std::string folder = work + "/錄音 recordings";
    SDL_CreateDirectory(folder.c_str());
    const double lead = 1.3;
    std::uint32_t seed = 12345;
    /// 一段錄音：前面 lead 秒、後面一秒只有雜訊（約 −50 dBFS），中間是 count 張（模式 mode_id）。duplex 有值時畫面放慢、搬到上面，
    /// 另外加上 RADE 的語音（和平常發射時一樣兩者相加）。回傳那一段與每張在空中多久。
    const auto recording = [&](int mode_id, int count, std::optional<VoiceLayout> duplex, bool with_speech = true) -> std::pair<std::vector<float>, double> {
        const ModeInfo* mode = modes::find(mode_id);
        if (mode == nullptr) return {};
        CoreTransmitter tx;
        if (!tx.set_mode(mode_id)) return {};
        tx.set_callsign("N0CALL");
        if (duplex && !tx.set_duplex(duplex)) return {};
        const Picture pictures[2] = {picture_or_gray("coffee", mode->picture), picture_or_gray("rocket", mode->picture)};
        std::vector<float> signal;
        for (int i = 0; i < count; ++i) {
            const std::optional<EncodedFrame> frame = tx.encode(pictures[i % 2]);
            if (!frame) return {};
            signal.insert(signal.end(), frame->samples.begin(), frame->samples.end());
        }
        const std::vector<float> tail = tx.finish();
        signal.insert(signal.end(), tail.begin(), tail.end());
        if (duplex && with_speech) {
            const std::unique_ptr<VoiceSender> sender = VoiceSender::create(*duplex, mode_id, VoiceSource::microphone);
            if (!sender) return {};
            // 提早送 EOO；最後一張分頻圖仍可解，該張的語音頻段已沒有訊號。
            const std::vector<float> speech = speech_like(static_cast<double>(signal.size()) / kSampleRate - 1.5);
            double level = 0;
            std::vector<float> voice = sender->process(speech.data(), static_cast<int>(speech.size()), level);
            const std::vector<float> end = sender->finish();
            voice.insert(voice.end(), end.begin(), end.end());
            if (signal.size() < voice.size()) signal.resize(voice.size(), 0.0f);
            for (std::size_t i = 0; i < voice.size(); ++i) signal[i] += voice[i];
        }
        std::vector<float> audio = demo::silence(lead);
        audio.insert(audio.end(), signal.begin(), signal.end());
        const std::vector<float> trail = demo::silence(1.0);
        audio.insert(audio.end(), trail.begin(), trail.end());
        for (float& x : audio) {
            seed = seed * 1664525u + 1013904223u;
            x += (static_cast<float>(seed >> 8) / static_cast<float>(1 << 24) - 0.5f) * 0.01f;
        }
        return {audio, mode->picture_seconds(0) * (duplex ? voice::slow_factor(*duplex) : 1.0)};
    };
    const auto hf = recording(11, 3, std::nullopt), fm = recording(5, 2, std::nullopt), longer = recording(11, 6, std::nullopt);
    if (hf.first.empty() || fm.first.empty() || longer.first.empty()) return c.expect(false, "做不出測試用的錄音");
    const auto path_of = [&folder](const std::string& name) { return folder + "/" + name; };
    // 「20261201_101500.wav」：檔名裡記著開始的時刻（電台 SD 卡的寫法），畫面的時間照檔名，不照修改的時刻
    bool written = write_test_wav(hf.first, path_of("01 hf 8k.wav"), 8000, 1, 16) && write_test_wav(hf.first, path_of("02 hf 44k stereo 24bit.wav"), 44100, 2, 24) &&
                   write_test_wav(hf.first, path_of("03 hf float.wav"), 48000, 1, 32) && write_test_wav(fm.first, path_of("10 fm 12k.wav"), 12000, 1, 16) &&
                   write_test_wav(hf.first, path_of("20261201_101500.wav"), 8000, 1, 16);
    for (const auto& [name, content] : {std::pair<const char*, const char*>{"broken.wav", "RIFF....WAVEjunk"}, {"notes.txt", "not audio"}}) {
        SDL_IOStream* out = SDL_IOFromFile(path_of(name).c_str(), "wb");
        written = written && out != nullptr && SDL_WriteIO(out, content, std::strlen(content)) == std::strlen(content);
        if (out != nullptr) SDL_CloseIO(out);
    }
    if (!written) return c.expect(false, "寫不出測試用的錄音：" + std::string(SDL_GetError()));
    // 有 ffmpeg、而且它做得出 FLAC 的話再加一個 FLAC：WAV 以外的聲音檔交給 ffmpeg 讀。
    // Windows 下載包附的 ffmpeg 只有影片用的格式（沒有 FLAC），那裡只測 WAV
    bool flac = false;
    if (FileSource::ffmpeg_available()) {
        run_and_capture({FileSource::ffmpeg_path(), "-y", "-nostdin", "-v", "error", "-i", path_of("03 hf float.wav"), "-c:a", "flac", path_of("05 hf.flac")}, 30);
        flac = file_size(path_of("05 hf.flac"), nullptr);
        if (!flac) c.info("這台電腦的 ffmpeg 做不出 FLAC（Windows 下載包附的那一個只有影片用的格式）：只測 WAV");
    } else {
        c.info("這台電腦沒有 ffmpeg：只測 WAV（FLAC 這類要靠 ffmpeg）");
    }

    Rig rig(11);   // 選的是短波的模式：FM 的錄音照樣要解得出來
    App& app = *rig.app;
    // 1. 整個資料夾：照檔名的順序一個一個解；不是聲音檔的不算，讀不了的說明原因
    app.decode_recordings({folder});
    const int expected_files = flac ? 7 : 6;
    c.expect(app.recording_decode && app.recording_decode->total == expected_files, "資料夾裡應該有 " + std::to_string(expected_files) + " 個聲音檔要解（文字檔不算）");
    if (!rig.wait(180, [&] { return !app.decoding_recording(); })) {
        app.stop_recording_decode();
        rig.wait(30, [&] { return !app.decoding_recording(); });
        return c.expect(false, "資料夾裡的錄音檔三分鐘還沒解完");
    }
    std::vector<std::string> order = {"01 hf 8k.wav", "02 hf 44k stereo 24bit.wav", "03 hf float.wav"};
    if (flac) order.push_back("05 hf.flac");
    order.push_back("10 fm 12k.wav");
    order.push_back("20261201_101500.wav");
    order.push_back("broken.wav");
    std::vector<std::string> names;
    const std::vector<App::RecordingResult> results = app.recording_decode ? app.recording_decode->results : std::vector<App::RecordingResult>();
    for (const App::RecordingResult& result : results) {
        names.push_back(result.name);
        if (result.name == "broken.wav") {
            c.expect(result.error.has_value(), "壞掉的 broken.wav 應該說明讀不了");
            continue;
        }
        c.expect(!result.error, "「" + result.name + "」讀不了：" + result.error.value_or(""));
        const int wanted = result.name.rfind("10", 0) == 0 ? 2 : 3;
        c.expect(result.pictures == wanted, "「" + result.name + "」解出 " + std::to_string(result.pictures) + " 張，應該是 " + std::to_string(wanted) + " 張");
    }
    c.expect(names == order, "解的順序不對");
    const int hf_files = flac ? 5 : 4;
    int from_folder = 0, fm_frames = 0;
    double worst = 0;
    std::set<int> sequences;
    for (const App::ReceivedFrame& frame : app.history) {
        if (frame.callsign != "N0CALL" || frame.recording == 0) continue;
        ++from_folder;
        if (frame.mode_id == 5) ++fm_frames;
        if (frame.mode_id != 11) continue;
        sequences.insert(frame.sequence);
    }
    c.expect(from_folder == hf_files * 3 + 2, "「最近收到」多了 " + std::to_string(from_folder) + " 張，應該是 " + std::to_string(hf_files * 3 + 2) + " 張");
    c.expect(fm_frames == 2, "FM（模式 5）的錄音應該解出 2 張");
    c.expect(sequences == std::set<int>({0, 1, 2}), "幀序號應該是 0、1、2");
    // 收到的時間照錄音的時間：錄音的開頭 = 檔名裡記著的時刻，沒有的話是檔案最後修改的時刻往前推錄音的長度；每張是送完的那一刻
    for (const std::string& name : {std::string("01 hf 8k.wav"), std::string("03 hf float.wav"), std::string("20261201_101500.wav")}) {
        SDL_PathInfo info{};
        RecordingReader reader;
        std::string error;
        if (!SDL_GetPathInfo(path_of(name).c_str(), &info) || !reader.open(path_of(name), &error)) {
            c.expect(false, "讀不回「" + name + "」");
            continue;
        }
        const std::optional<double> named = RecordingReader::start_time_from_name(name);
        const double first_end = (named ? *named : static_cast<double>(info.modify_time) / 1e9 - reader.duration()) + lead + hf.second;
        const int tag = static_cast<int>(std::find(names.begin(), names.end(), name) - names.begin()) + 1;   // 第幾個解的
        bool found = false;
        for (const App::ReceivedFrame& frame : app.history) {
            if (frame.recording == 0 || frame.mode_id != 11) continue;
            // 這個檔案的畫面：每個檔案一個編號，照解的順序（第一個資料夾的那一批從 1 開始）
            if (frame.recording != tag) continue;
            found = true;
            worst = std::max(worst, std::fabs(frame.time - (first_end + std::max(0, frame.sequence) * hf.second)));
        }
        c.expect(found, "找不到「" + name + "」的畫面");
    }
    c.expect(worst < 0.8, "收到的時間沒有照錄音的時間（最多差 " + number(worst) + " 秒）");
    // 檔名裡的時刻：電台 SD 卡的（當地時間，換回年月日時分秒要一樣）、KiwiSDR 的（UTC）；不像日期的不算
    if (const std::optional<double> card = RecordingReader::start_time_from_name("20261127_113349.wav")) {
        const std::time_t seconds = static_cast<std::time_t>(*card);
        const std::tm* local = std::localtime(&seconds);
        c.expect(local != nullptr && local->tm_year == 126 && local->tm_mon == 10 && local->tm_mday == 27 && local->tm_hour == 11 && local->tm_min == 33 && local->tm_sec == 49,
                 "「20261127_113349.wav」應該是當地時間 2026-11-27 11:33:49");
    } else {
        c.expect(false, "「20261127_113349.wav」裡的時刻沒有認出來");
    }
    c.expect(RecordingReader::start_time_from_name("SND.21083.proxy2.kiwisdr.com_2026-11-25T12_48_26Z_7060.00_usb.wav") == std::optional<double>(1795610906.0),
             "KiwiSDR 的檔名應該是 UTC 2026-11-25 12:48:26");
    for (const char* wrong : {"notes 2026.wav", "20261340_101010.wav", "20260230_101010.wav", "120261127_113349.wav", "20261127_1133490.wav"}) {
        c.expect(!RecordingReader::start_time_from_name(wrong), std::string("「") + wrong + "」裡沒有合理的時刻，不應該當成錄音的開頭");
    }
    c.expect(!app.decoding_recording() && app.tx_phase == App::TxPhase::idle, "解完之後應該回到待機");
    c.info("資料夾 " + std::to_string(results.size()) + " 個檔案（8 kHz、44.1 kHz 立體聲 24 位元、浮點" + std::string(flac ? "、FLAC（ffmpeg）" : "") + "、FM 12 kHz、檔名裡記著時刻的、壞掉的一個）：" +
           std::to_string(from_folder) + " 張進了「最近收到」，時間照錄音的時間（最多差 " + number(worst) + " 秒）");
    app.dismiss_recording_decode();

    // 2. 不是錄音檔：說明，不開始
    app.notice.reset();
    app.decode_recordings({path_of("notes.txt")});
    c.expect(!app.recording_decode && app.notice == L("沒有可以解碼的錄音檔（WAV、AIFF、M4A、MP3、FLAC 等聲音檔）"), "只給文字檔時應該說明沒有錄音檔，而且不開始解");

    // 3. 解的時候不能發射；按了停止，排在後面的不解
    const std::string longer_path = work + "/long.wav", second_path = work + "/second.wav";
    c.expect(write_test_wav(longer.first, longer_path, 48000, 1, 16) && write_test_wav(hf.first, second_path, 48000, 1, 16), "寫不出測試用的長錄音");
    app.notice.reset();
    app.decode_recordings({longer_path, second_path});
    c.expect(app.decoding_recording(), "給了兩個錄音檔，沒有開始解");
    app.start_transmit();
    c.expect(app.tx_phase == App::TxPhase::idle && app.notice == L("正在解碼錄音檔，解完或按停止之後才能發射"), "解錄音檔的時候按下發射，應該說明不能發射");
    // 等第一個真的開始讀了再按停止（還在開檔時按停止是當場結束、這個檔案不算，見 extreme-recordings）
    c.expect(rig.wait(30, [&] { return app.recording_decode && app.recording_decode->progress > 0; }), "第一個錄音檔一直沒有開始讀");
    app.stop_recording_decode();
    c.expect(rig.wait(60, [&] { return !app.decoding_recording(); }), "按了停止之後一直沒有停下來");
    if (app.recording_decode) {
        bool second = false;
        for (const App::RecordingResult& result : app.recording_decode->results) second = second || result.name == "second.wav";
        c.expect(!second && app.recording_decode->stopped == L("按了停止"), "按了停止：排在後面的不應該解，而且要說明是按了停止");
    } else {
        c.expect(false, "按了停止之後沒有結果");
    }
    app.dismiss_recording_decode();

    // 4. 拖進視窗：只有錄音檔的資料夾是解碼（不是當成發射來源）
    const SourceKind before_source = app.settings.source_kind;
    app.open_dropped({folder});
    c.expect(app.decoding_recording() && app.settings.source_kind == before_source, "把放著錄音檔的資料夾拖進視窗，應該開始解碼、發射來源不動");
    app.stop_recording_decode();
    rig.wait(60, [&] { return !app.decoding_recording(); });
    app.dismiss_recording_decode();

    // 5. 和語音一起送的錄音（FM 標準版面、模式 3，存成 16 kHz）
    if (!voice::available()) {
        c.info("這份程式沒有語音的編解碼器，略過語音的部分");
        return;
    }
    const auto combined = recording(3, 4, VoiceLayout::standard);
    const std::string voice_path = work + "/Grabación con voz.wav";
    if (combined.first.empty() || !write_test_wav(combined.first, voice_path, 16000, 1, 16)) return c.expect(false, "做不出和語音一起送的錄音");
    app.settings.voice_enabled = false;
    app.decode_recordings({voice_path});
    rig.wait(60, [&] { return !app.decoding_recording(); });
    c.expect(app.recording_decode && app.recording_decode->voice_seconds() >= 2 && app.recording_decode->pictures() == 4, "沒開「同時送語音」也應自動解出 4 張分頻圖與語音");
    app.dismiss_recording_decode();
    app.settings.voice_enabled = true;
    app.settings.voice_layout = VoiceLayout::standard;
    app.decode_recordings({voice_path});
    rig.wait(60, [&] { return !app.decoding_recording(); });
    const int pictures = app.recording_decode && !app.recording_decode->results.empty() ? app.recording_decode->results.front().pictures : 0;
    const double voice_seconds = app.recording_decode ? app.recording_decode->voice_seconds() : 0;
    // 對照：同一段訊號（還沒存成檔案的 48 kHz 原樣）直接交給語音的接收端，解得出多少語音
    double direct = 0;
    if (const std::unique_ptr<VoiceReceiver> receiver = VoiceReceiver::create(VoiceLayout::standard)) {
        std::size_t heard = 0;
        for (std::size_t at = 0; at < combined.first.size(); at += 960) {
            heard += receiver->process(combined.first.data() + at, static_cast<int>(std::min<std::size_t>(960, combined.first.size() - at))).size();
        }
        direct = static_cast<double>(heard) / kSampleRate;
    }
    c.expect(pictures == 4, "和語音一起送的錄音：應該解出 4 張，實際 " + std::to_string(pictures) + " 張");
    if (pictures == 4 && !app.history.empty()) {
        for (const auto& frame : app.history) {
            if (frame.recording != app.history.front().recording) continue;
            c.expect(frame.voice_snr_db.has_value() == (frame.sequence < 3),
                     "錄音第 " + std::to_string(frame.sequence + 1) + " 張應只在它的 RF 時段有鎖定時標示語音 SNR");
        }
    }
    c.expect(voice_seconds >= 2 && std::fabs(voice_seconds - direct) <= 0.4, "和語音一起送的錄音：解出 " + number(voice_seconds, 1) + " 秒的語音，同一段訊號直接解是 " + number(direct, 1) + " 秒");
    const auto with_speech = app.displayed_sequence();
    c.expect(with_speech.size() == 4 && std::all_of(with_speech.begin(), with_speech.end(), [](const App::ReceivedFrame& f) {
        return f.speech != nullptr;
    }), "同一個檔案解兩次要分成兩個時段，每一張分頻圖帶著這次的語音視窗");
    c.expect(!with_speech.empty() && with_speech.front().speech && with_speech.front().speech->has_audio(SpeechTrack::kRate),
             "錄音第一張分頻圖對應的時段應能匯出實收語音");
    if (!with_speech.empty() && FileSource::ffmpeg_available()) {
        const auto movie = work + "/Recepción con voz.mp4";
        std::optional<bool> exported;
        app.export_sequence(with_speech, movie, [&](bool ok) { exported = ok; });
        c.expect(rig.wait(60, [&] { return exported.has_value(); }) && exported.value_or(false), "匯出從錄音解出的分頻畫面與語音");
        const auto samples = decoded_movie_audio(movie);
        c.expect(std::any_of(samples.begin(), samples.end(), [](float x) { return std::abs(x) > 0.01f; }),
                 "從錄音匯出的 MP4 要能解回有聲的語音");
    }
    if (!app.recording_decode || app.recording_decode->voices() != 1) return c.expect(false, "和語音一起送的錄音：結果裡沒有可以存的語音");
    const std::string saved = work + "/saved-voice.wav";
    std::optional<std::optional<std::string>> finished;
    app.save_recording_voice(saved, [&finished](std::optional<std::string> failure) { finished = failure; });
    rig.wait(30, [&] { return finished.has_value(); });
    c.expect(finished.has_value() && !finished->has_value(), "語音存不起來：" + (finished && *finished ? **finished : std::string()));
    std::vector<std::uint8_t> bytes;
    if (SDL_IOStream* in = SDL_IOFromFile(saved.c_str(), "rb")) {
        bytes.resize(static_cast<std::size_t>(std::max<Sint64>(0, SDL_GetIOSize(in))));
        bytes.resize(SDL_ReadIO(in, bytes.data(), bytes.size()));
        SDL_CloseIO(in);
    }
    const auto le = [&bytes](std::size_t at, int n) {
        std::uint32_t v = 0;
        for (int i = 0; i < n; ++i) v |= static_cast<std::uint32_t>(bytes[at + static_cast<std::size_t>(i)]) << (8 * i);
        return v;
    };
    if (bytes.size() <= 44 || std::memcmp(bytes.data(), "RIFF", 4) != 0 || le(24, 4) != 16000 || le(22, 2) != 1 || le(34, 2) != 16) {
        return c.expect(false, "存下來的語音不是 16 kHz 單聲道 16 位元的 WAV");
    }
    // 語音從錄音的第 1.3 秒開始講（加上編解碼器的延遲）：存下來的檔案裡，前面一秒應該是靜音，之後才有聲音
    std::size_t first_loud = (bytes.size() - 44) / 2;
    for (std::size_t i = 0; i + 1 < bytes.size() - 44; i += 2) {
        if (std::abs(static_cast<int>(static_cast<std::int16_t>(le(44 + i, 2)))) > 300) {
            first_loud = i / 2;
            break;
        }
    }
    const double start = static_cast<double>(first_loud) / 16000;
    c.expect(start >= lead - 0.05 && start <= lead + 1.2, "存下來的語音在第 " + number(start) + " 秒才開始，和錄音（第 " + number(lead, 1) + " 秒開始講）對不上");
    c.info("和語音一起送（FM 標準版面、模式 3，存成 16 kHz）：" + std::to_string(pictures) + " 張、語音 " + number(voice_seconds, 1) + " 秒（同一段訊號直接解 " + number(direct, 1) +
           " 秒），存成 WAV 從第 " + number(start) + " 秒開始有聲音（錄音裡第 " + number(lead, 1) + " 秒開始講）");
    app.dismiss_recording_decode();

    // 下一個檔案用同一個分頻版面、同一個 RF 起點，只送畫面：舊檔案的語音讀值不能用在這裡。
    const auto silent_channel = recording(3, 1, VoiceLayout::standard, false);
    const std::string silent_path = work + "/split-picture-only.wav";
    if (silent_channel.first.empty() || !write_test_wav(silent_channel.first, silent_path, 16000, 1, 16)) return c.expect(false, "寫不出只有分頻畫面的錄音");
    app.decode_recordings({silent_path});
    rig.wait(60, [&] { return !app.decoding_recording(); });
    c.expect(app.recording_decode && app.recording_decode->pictures() == 1 && !app.history.empty() && !app.history.front().voice_snr_db,
             "新錄音的分頻畫面不應沿用前一個檔案的語音 SNR");
    app.dismiss_recording_decode();

    // 單一錄音中途換空中波形；發射面板完全不配合切換。
    struct Segment { int mode; std::optional<VoiceLayout> layout; };
    const std::array<Segment, 5> segments{{{11, {}}, {3, VoiceLayout::standard}, {3, VoiceLayout::narrow}, {14, VoiceLayout::hf_split_v2}, {5, {}}}};
    std::vector<float> mixed;
    for (const auto& segment : segments) {
        const auto [samples, seconds] = recording(segment.mode, 2, segment.layout);
        mixed.insert(mixed.end(), samples.begin(), samples.end());
    }
    const std::string mixed_path = work + "/mixed-rx.wav";
    if (!write_test_wav(mixed, mixed_path, 48000, 1, 16)) return c.expect(false, "寫不出混合版面的錄音");
    app.settings.voice_enabled = false;
    app.settings.voice_layout = VoiceLayout::standard;
    app.choose_mode(7);
    app.decode_recordings({mixed_path});
    rig.wait(60, [&] { return !app.decoding_recording(); });
    c.expect(app.recording_decode && app.recording_decode->pictures() == 10 && app.recording_decode->voices() == 1,
             "同一個錄音的普通短波、FM 標準分頻、FM 窄分頻、短波分頻和普通 FM 應各收兩張，並自動解語音");
    if (app.history.size() >= 10 && app.recording_decode && app.recording_decode->pictures() == 10) {
        for (std::size_t i = 0; i < 10; ++i) {
            const auto& got = app.history[9 - i];
            const auto& sent = segments[i / 2];
            c.expect(got.mode_id == sent.mode && got.sequence == static_cast<int>(i % 2) &&
                     got.air_time_factor == (sent.layout ? voice::slow_factor(*sent.layout) : 1.0),
                     "跨版面時仍應解回正確的第一張與第二張");
        }
    }
    app.dismiss_recording_decode();
}

/// 開發用：設了 NBTV_SELFTEST_RECORDINGS=<檔案或資料夾；好幾個用「;」或換行隔開> 時，把那些真的錄音經過 app 解一次（解錄音檔），
/// 和同一個檔案直接交給一個接收機解出來的張數比，要一樣多。直接解的那一份不用這個程式自己的 WAV 讀法（用 SDL 讀 WAV、
/// 用 SDL 轉成 48 kHz），所以兩邊一樣也表示讀檔的那一段沒有出錯。沒有給就略過。
void test_real_recordings(Check& c) {
    const char* given = std::getenv("NBTV_SELFTEST_RECORDINGS");
    if (given == nullptr || given[0] == '\0') return c.skip("沒有給 NBTV_SELFTEST_RECORDINGS", "recordings");
    std::vector<std::string> selection;
    std::string part;
    for (const char* p = given;; ++p) {
        if (*p == ';' || *p == '\n' || *p == '\0') {
            if (!part.empty()) selection.push_back(part);
            part.clear();
            if (*p == '\0') break;
        } else {
            part += *p;
        }
    }
    const std::vector<std::string> files = RecordingReader::files(selection);
    if (files.empty()) return c.expect(false, "給的路徑裡沒有錄音檔");
    Rig rig(11);
    App& app = *rig.app;
    const double began = uptime_seconds();
    app.decode_recordings(files);
    if (!rig.wait(7200, [&] { return !app.decoding_recording(); })) return c.expect(false, "兩小時還沒解完");
    const double app_seconds = uptime_seconds() - began;
    const std::vector<App::RecordingResult> results = app.recording_decode ? app.recording_decode->results : std::vector<App::RecordingResult>();
    c.expect(results.size() == files.size(), "給了 " + std::to_string(files.size()) + " 個錄音檔，結果有 " + std::to_string(results.size()) + " 個");
    int total = 0;
    double audio = 0;
    std::string details;
    for (std::size_t i = 0; i < std::min(results.size(), files.size()); ++i) {
        const App::RecordingResult& result = results[i];
        int direct = -1;
        SDL_AudioSpec spec{};
        Uint8* buffer = nullptr;
        Uint32 length = 0;
        if (SDL_LoadWAV(files[i].c_str(), &spec, &buffer, &length)) {
            const SDL_AudioSpec mono{SDL_AUDIO_F32, 1, kSampleRate};
            std::vector<float> samples;
            if (SDL_AudioStream* stream = SDL_CreateAudioStream(&spec, &mono)) {
                // 好幾個聲道：SDL 轉成單聲道時是平均（和這個程式的讀法一樣）
                SDL_PutAudioStreamData(stream, buffer, static_cast<int>(length));
                SDL_FlushAudioStream(stream);
                samples.resize(static_cast<std::size_t>(std::max(0, SDL_GetAudioStreamAvailable(stream))) / sizeof(float));
                const int got = SDL_GetAudioStreamData(stream, samples.data(), static_cast<int>(samples.size() * sizeof(float)));
                samples.resize(got > 0 ? static_cast<std::size_t>(got) / sizeof(float) : 0);
                SDL_DestroyAudioStream(stream);
            }
            SDL_free(buffer);
            direct = 0;
            const std::array<std::optional<VoiceLayout>, 3> layouts{{std::nullopt, VoiceLayout::standard, VoiceLayout::narrow}};
            for (const auto layout : layouts) {
                CoreReceiver receiver;
                receiver.set_merging(true);
                if (layout) receiver.set_duplex(layout);
                if (layout == VoiceLayout::standard) receiver.set_mode_family(NBTV_MODE_FAMILY_FM);
                std::set<std::uint64_t> pictures;
                const auto poll = [&] {
                    while (const auto frame = receiver.poll_frame()) {
                        if (!frame->decoded) continue;
                        if (!frame->hq_id.reception_id || pictures.insert(frame->hq_id.reception_id).second) ++direct;
                    }
                };
                for (std::size_t at = 0; at < samples.size(); at += kSampleRate / 4) {
                    receiver.push(samples.data() + at, static_cast<int>(std::min<std::size_t>(kSampleRate / 4, samples.size() - at)));
                    poll();
                }
                receiver.finish();
                poll();
            }
        }
        total += result.pictures;
        audio += result.seconds;
        details += (details.empty() ? "" : "，") + result.name + " " + std::to_string(result.pictures) + "/" + (direct < 0 ? std::string("—") : std::to_string(direct));
        c.expect(!result.error, "「" + result.name + "」讀不了：" + result.error.value_or(""));
        if (direct >= 0) c.expect(result.pictures == direct, "「" + result.name + "」經過 app 解出 " + std::to_string(result.pictures) + " 張，直接解出 " + std::to_string(direct) + " 張");
    }
    c.info(std::to_string(files.size()) + " 個錄音檔、共 " + number(audio / 60, 0) + " 分鐘，經過 app 解出 " + std::to_string(total) + " 張（" + number(app_seconds, 0) +
           " 秒解完）；每個檔案「經過 app／直接解（SDL 讀 WAV）」：" + details);
}

/// 介面：頻譜那一列的「解碼錄音檔…」，解的時候那一條的「停止」，解完的「儲存語音…」與「關閉」；解的時候發射鈕按不下去。
void test_ui_recording(Check& c) {
    Rig rig(11);
    App& app = *rig.app;
    rig.set_still(picture_or_gray("rocket"));
    OffscreenUI screen(app, 1280, 840, 1.0f);
    if (!screen.ok()) return c.expect(false, "離屏繪圖起不來：" + screen.error());
    screen.frames(2);
    c.expect(screen.ui().rect_of("##decoderecording").has_value(), "頻譜那一列應該有「解碼錄音檔…」");
    c.expect(!screen.ui().rect_of("##recordingbanner").has_value(), "沒有在解的時候不應該有那一條");
    // 解到一半（不真的解：直接放一個進度進去）
    App::RecordingDecode decode;
    decode.current = "20261127_113349.wav";
    decode.number = 1;
    decode.total = 2;
    decode.progress = 0.37;
    app.recording_decode = decode;
    screen.frames(2);
    c.expect(screen.ui().rect_of("##recordingbanner").has_value() && screen.ui().rect_of("##recordingstop").has_value(), "解的時候應該有那一條與「停止」");
    if (const auto banner = screen.ui().rect_of("##recordingbanner")) {
        const auto picture = screen.ui().rect_of("##saveimage");
        c.expect(!picture || banner->y >= picture->y + picture->h, "那一條應該疊在瀑布圖上，不擋住畫面");
    }
    c.expect(!screen.click("##transmit") || app.tx_phase == App::TxPhase::idle, "解的時候發射鈕應該按不下去");
    c.expect(screen.click("##recordingstop") && app.recording_decode && app.recording_decode->stopped == L("按了停止"), "按「停止」");
    // 解完、有語音可以存
    decode.current.reset();
    App::RecordingResult result;
    result.name = "20261127_113349.wav";
    result.pictures = 6;
    result.voice = std::make_shared<SpeechTrack>();
    result.voice->append(std::vector<float>(3 * 16000, 0.1f), 3 * 48000, 0);
    decode.results.push_back(result);
    app.recording_decode = decode;
    screen.frames(2);
    c.expect(screen.ui().rect_of("##recordingvoice").has_value(), "解完、有語音時應該有「儲存語音…」");
    c.expect(screen.click("##recordingclose") && !app.recording_decode, "按「關閉」拿掉那一條");
}

void test_receive_threads(Check& c) {
    const ModeInfo* mode = modes::find(14);  // 每張 0.67 秒，最容易來不及的模式
    if (mode == nullptr) return c.expect(false, "app 裡沒有模式 14");
    const Picture coffee = picture_or_gray("coffee", mode->picture), rocket = picture_or_gray("rocket", mode->picture);

    // 一次發射：count 張接在一起，前後留一點靜音
    const auto transmission = [&](int count, double lead, double trail) {
        CoreTransmitter tx;
        tx.set_mode(mode->id);
        tx.set_callsign("BX4ACP");
        std::vector<float> audio = demo::silence(lead);
        for (int i = 0; i < count; ++i) {
            const std::optional<EncodedFrame> frame = tx.encode(i % 2 == 0 ? coffee : rocket);
            if (frame) audio.insert(audio.end(), frame->samples.begin(), frame->samples.end());
        }
        const std::vector<float> tail = tx.finish(), pad = demo::silence(trail);
        audio.insert(audio.end(), tail.begin(), tail.end());
        audio.insert(audio.end(), pad.begin(), pad.end());
        return audio;
    };
    // 兩次發射：四張，停一下，再兩張
    std::vector<float> six = transmission(4, 0.3, 0.6);
    const std::vector<float> two = transmission(2, 0.0, 0.5), one = transmission(1, 0.3, 0.5);
    six.insert(six.end(), two.begin(), two.end());
    const double six_seconds = static_cast<double>(six.size()) / kSampleRate;

    Settings settings = Settings::load("");
    settings.callsign = "BX4ACP";
    App app(std::move(settings), true);
    const std::size_t chunk = kSampleRate / 50;  // 20 毫秒一段
    const auto piece = [&](const std::vector<float>& audio, std::size_t at) {
        return std::vector<float>(audio.begin() + static_cast<std::ptrdiff_t>(at), audio.begin() + static_cast<std::ptrdiff_t>(std::min(audio.size(), at + chunk)));
    };
    // 頻譜與接收的狀態都是攢一小段時間才交給介面的，最後那一小段要等下一段音訊進來才會交
    // （實際接收時音訊不會停，這裡交得比實際快很多又說停就停）：等一下，再給一段靜音
    const auto flush = [&] {
        demo::spin(&app, 0.12);
        app.debug_feed_input(demo::silence(0.02));
    };
    // 照接收機消化的速度交：還排著的不到 0.1 秒才交下一段，所以不會有來不及的時候
    const auto feed_paced = [&](const std::vector<float>& audio) {
        for (std::size_t at = 0; at < audio.size(); at += chunk) {
            demo::wait_until(&app, 20, [&] { return app.debug_receive_backlog() < 0.1; });
            app.debug_feed_input(piece(audio, at));
        }
        flush();
        return demo::wait_until(&app, 20, [&] { return app.debug_receive_backlog() == 0; });
    };
    // 解畫面的那一條設定成會停住（debug_hold_decoder）之後用：先照它的速度交到第一張解出來、停住為止，
    // 剩下的不等它，一段接一段交進去（每段之間讓出一毫秒，大約是實際的二十倍快）。回傳有沒有停住。
    const auto feed_until_held = [&](const std::vector<float>& audio) {
        for (std::size_t at = 0; at < audio.size(); at += chunk) {
            if (app.debug_decoder_held()) demo::spin(&app, 0.001);
            else demo::wait_until(&app, 20, [&] { return app.debug_receive_backlog() < 0.1 || app.debug_decoder_held(); });
            app.debug_feed_input(piece(audio, at));
        }
        flush();
        return demo::wait_until(&app, 20, [&] { return app.debug_decoder_held(); });
    };
    const auto lines = [&] { return static_cast<double>(app.waterfall.version()); };
    // 量 call 花多久。解畫面的那一條這時候是停著的：萬一 call 會等它（這正是要抓的毛病），測試自己也會跟著卡死，
    // 所以另外開一條執行緒，三秒之後把它放開——那樣量到的就是三秒多，下面的檢查會失敗，而不是整個測試停在這裡。
    const auto timed = [&](const std::function<void()>& call) {
        std::atomic<bool> returned{false};
        std::thread rescue([&] {
            for (int i = 0; i < 300 && !returned.load(); ++i) SDL_Delay(10);
            if (!returned.load()) app.debug_hold_decoder(false);
        });
        const double began = uptime_seconds();
        call();
        const double seconds = uptime_seconds() - began;
        returned.store(true);
        rescue.join();
        return seconds;
    };
    const double expected_lines = six_seconds * WaterfallStore::kLinesPerSecond;

    // 1. 平常：來得及的時候每一張都解出來，順序、呼號、幀序號都對，瀑布圖的列數和音訊的長度對得上
    app.debug_begin_receiving();
    const double lines_before = lines();
    c.expect(feed_paced(six), "照接收機的速度交音訊，應該消化得完");
    c.expect(demo::wait_until(&app, 10, [&] { return app.history.size() == 6; }), "來得及的時候六張都要解出來，解出 " + std::to_string(app.history.size()));
    c.expect(app.skipped_frames == 0, "來得及的時候不應該略過畫面");
    if (app.history.size() == 6) {
        bool ordered = true;
        const int sequences[6] = {1, 0, 3, 2, 1, 0};  // history 最新的在前面：第二次發射的第 1、0 張，第一次的第 3、2、1、0 張
        for (std::size_t i = 0; i < 6; ++i) ordered = ordered && app.history[i].sequence == sequences[i] && app.history[i].callsign == "BX4ACP" && app.history[i].mode_id == mode->id;
        c.expect(ordered, "收到的六張的順序、呼號或幀序號不對");
    }
    c.expect(demo::wait_until(&app, 5, [&] { return lines() - lines_before >= expected_lines - 3; }),
             "瀑布圖的列數和音訊的長度對不上：多了 " + number(lines() - lines_before, 0) + " 列，應該約 " + number(expected_lines, 0) + " 列");

    // 2. 解畫面的那一條停住的時候：瀑布圖照樣走完，主執行緒重新開始接收也不必等它
    app.debug_begin_receiving();
    app.debug_hold_decoder(true);
    const double lines_held = lines();
    const std::size_t history_before = app.history.size();
    c.expect(feed_until_held(six), "第一張解出來之後，解畫面的那一條應該停住");
    c.expect(demo::wait_until(&app, 10, [&] { return lines() - lines_held >= expected_lines - 3; }),
             "解畫面的那一條停住的時候瀑布圖應該照樣走完：只多了 " + number(lines() - lines_held, 0) + " 列，應該約 " + number(expected_lines, 0) + " 列");
    c.expect(app.debug_decoder_held() && app.debug_receive_backlog() > 3.0 && app.history.size() == history_before,
             "停住的時候後面的音訊應該都還排著（" + number(app.debug_receive_backlog(), 1) + " 秒）");
    const double restart_seconds = timed([&] { app.debug_begin_receiving(); });
    c.expect(restart_seconds < 0.25, "重新開始接收不可以等解畫面的那一條：等了 " + number(restart_seconds, 2) + " 秒");
    c.expect(app.debug_decoder_held(), "重新開始接收的時候，解畫面的那一條應該還停著（測試沒有測到東西）");
    app.debug_hold_decoder(false);
    c.expect(demo::wait_until(&app, 10, [&] { return app.debug_receive_backlog() == 0 && !app.debug_decoder_held(); }), "重新開始之後，先前排著的音訊應該很快就丟完");
    demo::spin(&app, 0.3);
    c.expect(app.history.size() == history_before && app.skipped_frames == 0, "重新開始之前那一次的結果不可以再交出來");

    // 3. 來不及的時候：停住期間積下來的那幾張略過不解（幀照樣收到），不堆積；消化完之後又照常解
    app.debug_hold_decoder(true);
    c.expect(feed_until_held(six), "第一張解出來之後應該停住");
    app.debug_hold_decoder(false);
    c.expect(demo::wait_until(&app, 20, [&] { return app.debug_receive_backlog() == 0 && app.skipped_frames == 5; }),
             "積下來的五張應該略過：略過 " + std::to_string(app.skipped_frames) + " 張，還排著 " + number(app.debug_receive_backlog(), 1) + " 秒");
    c.expect(app.history.size() == history_before + 1, "停住之前解出來的那一張要在：多了 " + std::to_string(app.history.size() - history_before) + " 張");
    // 底列的說明在第一次略過時寫上，之後沒有別的訊息蓋掉它，消化完再看也一樣
    c.expect(app.notice == L("這台電腦解一張畫面比收一張還久，來不及的畫面會略過"), "略過的時候要告訴使用者");
    // 「上一張」那一列與認得的呼號，對方一停止發射（接收機回報不再同步）就清掉了；消化完的那一刻清掉了沒有，
    // 要看這台電腦解得多快（CI 的 Linux x86-64 上就已經清掉了）。所以這兩樣另外用一個不開接收的 App，直接交給它略過的幀來看
    {
        App plain(Settings::load(""), false);
        DecodedFrame skipped;
        skipped.mode_id = mode->id;
        skipped.skipped = true;
        skipped.header_ok = true;
        skipped.callsign = "BX4ACP";
        skipped.sequence = 2;
        skipped.snr_db = 12;
        plain.add(skipped, 0);
        plain.add(skipped, 0);
        c.expect(plain.last_result == App::LastResult::skipped && plain.sync_callsign == "BX4ACP" && plain.skipped_frames == 2 && plain.history.empty() &&
                     plain.notice == L("這台電腦解一張畫面比收一張還久，來不及的畫面會略過"),
                 "略過的幀：「上一張」要寫來不及解、呼號照樣要認得、不進「最近收到」、底列要說明");
    }
    // 開發用（NBTV_SELFTEST_SCREENS）：這時候主視窗的樣子，五種語言、最小的視窗各存一張——看「上一張」那一列與底列的說明放不放得下
    if (const char* keep = std::getenv("NBTV_SELFTEST_SCREENS"); keep != nullptr && *keep != '\0') {
        const std::string original = i18n::language();
        for (const std::string& language : i18n::languages()) {
            i18n::use(language);
            app.notice = L("這台電腦解一張畫面比收一張還久，來不及的畫面會略過");
            OffscreenUI screen(app, 1040, 700, 1.0f);
            screen.frames(3);
            keep_screen(screen, "rx-skipped-" + language);
        }
        i18n::use(original);
        app.notice = L("這台電腦解一張畫面比收一張還久，來不及的畫面會略過");
    }
    c.expect(feed_paced(one) && demo::wait_until(&app, 10, [&] { return app.history.size() == history_before + 2; }), "消化完之後，下一張應該照常解出來");
    // （「上一張」那一列在對方停止發射、同步消失之後會清掉，這裡不看它）
    c.expect(app.skipped_frames == 5 && !app.history.empty() && app.history.front().sequence == 0 && app.history.front().picture != nullptr,
             "消化完之後不應該再略過：略過 " + std::to_string(app.skipped_frames) + " 張");

    // 4. 停止接收也不必等；停止之後交進來的音訊不算
    app.debug_hold_decoder(true);
    c.expect(feed_until_held(six), "應該停住");
    const double stop_seconds = timed([&] { app.debug_stop_receiving(); });
    c.expect(stop_seconds < 0.25, "停止接收不可以等解畫面的那一條：等了 " + number(stop_seconds, 2) + " 秒");
    c.expect(app.debug_decoder_held(), "停止接收的時候，解畫面的那一條應該還停著（測試沒有測到東西）");
    app.debug_hold_decoder(false);
    c.expect(demo::wait_until(&app, 10, [&] { return app.debug_receive_backlog() == 0; }), "停止之後，排著的音訊應該很快就丟完");
    const std::size_t history_stopped = app.history.size();
    for (std::size_t at = 0; at < one.size(); at += chunk) app.debug_feed_input(piece(one, at));
    demo::spin(&app, 0.3);
    c.expect(app.history.size() == history_stopped && app.debug_receive_backlog() == 0, "停止之後交進來的音訊不可以再解");
    c.info("重新開始接收等了 " + number(restart_seconds * 1000, 1) + " 毫秒，停止接收等了 " + number(stop_seconds * 1000, 1) + " 毫秒（解畫面的那一條當時停著）");
    app.shutdown();
}

void test_sdl_audio(Check& c) {
    // 只有在指定用 SDL 的「假」音訊驅動（SDL_AUDIODRIVER=dummy）時才跑：它不碰任何真的音效裝置，卻走和真的裝置一樣的程式路徑
    const char* driver = std::getenv("SDL_AUDIODRIVER");
    if (driver == nullptr || std::string(driver) != "dummy") return c.skip("沒有設定 SDL_AUDIODRIVER=dummy（自我測試不碰真的音效裝置）", "audio");
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return c.expect(false, std::string("SDL 的音訊起不來：") + SDL_GetError());
    const char* current = SDL_GetCurrentAudioDriver();
    if (current == nullptr || std::string(current) != "dummy") {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return c.expect(false, std::string("音訊驅動不是 dummy，而是 ") + (current != nullptr ? current : "（沒有）"));
    }
    c.info("輸入裝置 " + std::to_string(audio_inputs().size()) + " 個，輸出裝置 " + std::to_string(audio_outputs().size()) + " 個");
    const std::optional<AudioDevice> playback = resolve_audio_device("", false), recording = resolve_audio_device("", true);
    c.expect(playback.has_value() && recording.has_value(), "系統預設的輸入、輸出裝置");
    c.expect(!resolve_audio_device("沒有這個裝置", false).has_value(), "指定的裝置不在時不能改用別的");
    if (playback && recording) {
        std::string error;
        AudioOutput output(4.0);
        c.expect(output.start(playback->id, &error), "輸出裝置開不起來：" + error);
        output.enqueue(std::vector<float>(24000, 0.1f));
        c.expect(demo::wait_until(nullptr, 5, [&] { return output.played_samples() >= 24000; }), "排進去的取樣沒有被裝置取走");
        const std::int64_t rendered = output.rendered_frames();
        c.expect(demo::wait_until(nullptr, 3, [&] { return output.rendered_frames() > rendered; }), "佇列空了裝置也要繼續來取（取到的是靜音）");
        output.stop();
        AudioInput input;
        std::mutex mutex;
        std::size_t received = 0;
        input.on_samples = [&](std::vector<float> samples) {
            std::lock_guard<std::mutex> lock(mutex);
            received += samples.size();
        };
        c.expect(input.start(recording->id, &error) && input.running(), "輸入裝置開不起來：" + error);
        c.expect(demo::wait_until(nullptr, 5, [&] {
            std::lock_guard<std::mutex> lock(mutex);
            return received >= 24000;
        }), "輸入裝置沒有送取樣過來");
        input.stop();
    }
    // 整個 app 照平常的方式啟動（開始接收），再發射兩張
    {
        const std::shared_ptr<PttLog> log = std::make_shared<PttLog>();
        Settings settings = Settings::load("");
        settings.callsign = "BX4ACP";
        settings.tx_mode_id = 12;
        settings.debug_ptt_driver = [log] { return std::make_unique<RecordingPTT>(log, false, false); };
        App app(std::move(settings), true);
        app.start();
        c.expect(demo::wait_until(&app, 5, [&] { return app.input_level_db < 0 && !app.input_devices.empty(); }), "啟動後應該開始接收");
        c.expect(!app.notice.has_value(), "啟動後不應該有錯誤訊息：" + app.notice.value_or(""));
        auto frame = std::make_shared<SourceFrame>();
        frame->width = kImageWidth;
        frame->height = kImageHeight;
        const Picture coffee = picture_or_gray("coffee");
        frame->rgb.assign(coffee.rgb.begin(), coffee.rgb.end());
        app.debug_set_source_frame(frame);
        app.start_transmit();
        c.expect(demo::wait_until(&app, 40, [&] { return app.tx_frames_sent >= 2; }), "經過 SDL 的輸出裝置應該送得出兩張：" + app.notice.value_or(""));
        app.stop_transmit();
        c.expect(demo::wait_until(&app, 20, [&] { return app.tx_phase == App::TxPhase::idle; }), "要回到待機");
        c.expect(demo::wait_until(&app, 3, [&] { return log->keys().size() == 2; }) && log->keys() == std::vector<bool>({true, false}), "PTT 按下一次、放開一次");
        c.expect(!app.notice.has_value(), "正常結束不應該有訊息：" + app.notice.value_or(""));
        app.shutdown();
    }
    // 喇叭和送去電台的輸出是不是同一個，比的是系統上實際的裝置，不是設定裡的名稱
    {
        const std::string system_default = physical_audio_device_name("", false);
        c.expect(!system_default.empty() && !audio_outputs().empty() && system_default == audio_outputs().front().name, "系統預設的輸出裝置要問得到名稱：「" + system_default + "」");
        c.expect(same_audio_device("", "", false) && same_audio_device("", system_default, false) && same_audio_device(system_default, "", false),
                 "「系統預設」和指名的那一個是同一個裝置時，要算同一個");
        c.expect(!same_audio_device("", "別的裝置", false) && !same_audio_device("甲", "乙", false) && same_audio_device("甲", "甲", false), "名稱不同的裝置不算同一個");
        c.expect(same_audio_device("", physical_audio_device_name("", true), true) && !same_audio_device("", "別的裝置", true), "輸入裝置也一樣");
        const std::optional<AudioDevice> pinned = current_default_audio_device(false);
        c.expect(pinned && pinned->id != SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK && pinned->name == system_default, "系統預設的裝置要在清單裡找得到（開的是它，不是「預設」）");
        if (std::getenv("NBTV_NO_DEVICES") != nullptr) {
            c.info("設了 NBTV_NO_DEVICES（app 啟動後不開始接收，喇叭也就不會開），喇叭的檢查沒有跑");
        } else if (voice::available()) {
            struct Route {
                const char* what;
                std::string speaker, radio;
                bool plays;
            };
            const std::vector<Route> routes = {
                {"喇叭選系統預設、電台的輸出指名同一個裝置", "", system_default, false},
                {"喇叭指名、電台的輸出選系統預設，而且是同一個裝置", system_default, "", false},
                {"喇叭與電台的輸出都是系統預設", "", "", false},
                {"喇叭是系統預設、電台的輸出是另一個裝置", "", "另一個裝置（測試）", true},
            };
            for (const Route& route : routes) {
                Settings settings = Settings::load("");
                settings.callsign = "BX4ACP";
                settings.speaker = route.speaker;
                settings.output_device = route.radio;
                settings.source_kind = SourceKind::images;
                settings.voice_enabled = true;
                App app(std::move(settings), true);
                app.start(false);
                c.expect(demo::wait_until(&app, 5, [&] { return app.input_level_db < 0 && !app.input_devices.empty(); }), std::string(route.what) + "：啟動後應該開始接收");
                demo::spin(&app, 0.3);
                c.expect(app.debug_speaker_on() == route.plays, std::string(route.what) + (route.plays ? "：收到的語音應該播得出來" : "：收到的語音不可以播（會送進電台）"));
                c.expect(app.show_speaker_warning() == !route.plays, std::string(route.what) + "：同步前應能判斷是否可播放");
                if (route.plays) {
                    // 之後「系統預設」變成送去電台的那個裝置（這裡用改設定來代替：走的是同一條「每 0.1 秒重新看一次」的路，沒有呼叫 devices_changed）
                    app.settings.output_device = system_default;
                    c.expect(demo::wait_until(&app, 2, [&] { return !app.debug_speaker_on(); }), "喇叭和電台的輸出變成同一個裝置之後，要自己停播");
                    c.expect(app.show_speaker_warning(), "停播時應持續提醒喇叭問題");
                    app.settings.output_device = route.radio;
                    c.expect(demo::wait_until(&app, 2, [&] { return app.debug_speaker_on(); }), "不再是同一個裝置之後，要自己恢復播放");
                    c.expect(!app.speaker_warning, "恢復播放後不應再有喇叭警告");
                    app.settings.speaker = "測試不存在的喇叭";
                    app.devices_changed();
                    c.expect(!app.debug_speaker_on() && app.speaker_warning == L("找不到播放語音的喇叭"), "喇叭不存在應停播並提示");
                    app.settings.speaker = route.speaker;
                    app.devices_changed();
                    c.expect(app.debug_speaker_on() && !app.speaker_warning, "重新選擇喇叭後即恢復");
                }
                app.shutdown();
            }
        } else {
            c.info("這一份沒有編進語音，喇叭的檢查沒有跑");
        }
    }
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

// ---------------------------------------------------------------- 極端的操作：來源出狀況、輸入是亂值、亂按
//
// 使用者各種極端的操作之下不可以當掉、不可以卡住，PTT 更不可以留著不放：發射到一半來源的檔案不見了、
// 讀檔卡在系統裡不回來、音效卡送來不是數字的取樣、什麼都亂按一通。這幾項要抓的正是「卡住不回來」，
// 所以每一步都有人看著（StallGuard）：真的卡住時說得出停在哪裡，而不是整輪測試跟著等到天荒地老。

/// PTT 的紀錄對不對：一定是按下、放開、按下、放開…（finished：而且最後是放開的）。有問題回傳說明，沒有問題是空字串。
std::string ptt_problem(const std::vector<bool>& keys, bool finished = true) {
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (keys[i] == (i % 2 == 0)) continue;
        return std::string(keys[i] ? "PTT 還按著的時候又按了一次" : "PTT 沒有按著的時候放開了一次") + "（第 " + std::to_string(i + 1) + " 個動作）";
    }
    return finished && keys.size() % 2 != 0 ? "PTT 最後還按著" : "";
}

const char* phase_name(App::TxPhase phase) {
    switch (phase) {
    case App::TxPhase::idle: return "待機";
    case App::TxPhase::starting: return "準備中";
    case App::TxPhase::transmitting: return "發射中";
    case App::TxPhase::stopping: return "結束發射中";
    }
    return "?";
}

/// 看著主執行緒有沒有卡住：每一步開始前說一聲在做什麼（step）；超過 limit 秒沒有下一步，就印出停在哪一步，
/// 整個程式直接結束（結束碼 3）。
class StallGuard {
public:
    explicit StallGuard(double limit) : limit_(limit), at_(uptime_seconds()), thread_([this] { watch(); }) {}
    ~StallGuard() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_ = true;
        }
        wake_.notify_all();
        thread_.join();
    }
    void step(std::string what) {
        std::lock_guard<std::mutex> lock(mutex_);
        what_ = std::move(what);
        at_ = uptime_seconds();
    }

private:
    void watch() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!done_) {
            wake_.wait_for(lock, std::chrono::milliseconds(200));
            if (done_ || uptime_seconds() - at_ <= limit_) continue;
            log::line("[selftest] ✗ 卡住了：超過 " + number(limit_, 0) + " 秒沒有回來，停在「" + what_ + "」");
            std::fflush(nullptr);
            std::_Exit(3);
        }
    }
    const double limit_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::string what_ = "開始";
    double at_;
    bool done_ = false;
    std::thread thread_;   // 宣告在最後：上面的都準備好了才開始看
};

/// 讀圖的那一邊的閘門：關上（block(true)）之後，還沒讀過的圖片一讀就停在那裡，到打開為止——
/// 像檔案放在斷了線的網路磁碟、還沒下載回來的雲端資料夾上那樣。
struct ReadGate {
    std::mutex mutex;
    std::condition_variable wake;
    bool hold = false;
    int waiting = 0;
    void block(bool on) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            hold = on;
        }
        wake.notify_all();
    }
    /// 現在有幾個讀取停在閘門前
    int stuck() {
        std::lock_guard<std::mutex> lock(mutex);
        return waiting;
    }
    void pass() {
        std::unique_lock<std::mutex> lock(mutex);
        ++waiting;
        wake.wait(lock, [this] { return !hold; });
        --waiting;
    }
};

/// 在 directory 底下做 count 張測試用的圖片（p1.png、p2.png…）。做不出來回傳空的。
std::vector<std::string> make_test_images(const std::string& directory, int count) {
    SDL_CreateDirectory(directory.c_str());
    std::vector<std::string> paths;
    for (int i = 0; i < count; ++i) {
        const std::string path = directory + "/p" + std::to_string(i + 1) + ".png";
        if (!demo::write_picture_png(picture_or_gray(i % 3 == 0 ? "coffee" : i % 3 == 1 ? "rocket" : "cat"), path, 2)) return {};
        paths.push_back(path);
    }
    return paths;
}

/// 等這一次發射結束（最多 timeout 秒）。沒有結束就記一筆，然後立刻停止，讓後面的檢查能繼續。回傳這段時間 PTT 的紀錄。
std::vector<bool> wait_transmit_end(Check& c, Rig& rig, double timeout, const std::string& label) {
    App& app = *rig.app;
    const auto idle = [&app] { return app.tx_phase == App::TxPhase::idle; };
    if (!rig.wait(timeout, idle)) {
        c.expect(false, label + "：發射沒有結束（停在「" + phase_name(app.tx_phase) + "」）");
        app.abort_transmit();   // 發射中、結束發射中
        app.stop_transmit();    // 準備中
        rig.wait(5, idle);
    }
    rig.wait(3, [&rig] { return rig.ptt->keys().size() % 2 == 0; });   // 放開是在另一條執行緒上做的
    return rig.ptt->take();
}

void test_extreme_images(Check& c, const std::string& work) {
    StallGuard guard(60);
    const std::string folder = work + "/extreme-images";
    SDL_CreateDirectory(folder.c_str());
    const std::vector<bool> once = {true, false};
    /// 選好那一批圖片、等到可以發射
    const auto ready = [&c](Rig& rig, const std::string& directory, bool loop) {
        App& app = *rig.app;
        app.settings.loop_images = loop;
        app.set_source_kind(SourceKind::images);
        app.open_images({directory}, false);
        const bool ok = rig.wait(10, [&app] { return app.can_transmit() && app.source_preview != nullptr; });
        c.expect(ok, "選了圖片之後一直沒有來源畫面");
        return ok;
    };
    /// 開始發射、等第一張開始送
    const auto on_air = [&c](Rig& rig, const std::string& label) {
        App& app = *rig.app;
        app.start_transmit();
        const bool ok = rig.wait(15, [&app] { return app.tx_phase == App::TxPhase::transmitting && app.tx_frame_number >= 1; });
        c.expect(ok, label + "：沒有開始發射");
        return ok;
    };

    // 一、發射到一半，圖片檔全部不見了（隨身碟被拔掉、資料夾被搬走）
    {
        guard.step("發射中圖片檔被刪掉");
        const std::vector<std::string> paths = make_test_images(folder + "/gone", 6);
        if (paths.empty()) return c.expect(false, "測試用的圖片檔做不出來");
        Rig rig(12);   // 每張 1.04 秒
        App& app = *rig.app;
        if (!ready(rig, folder + "/gone", true) || !on_air(rig, "發射中圖片檔被刪掉")) return;
        for (const std::string& path : paths) SDL_RemovePath(path.c_str());
        // 讀過的那幾張留在記憶體裡，繼續輪著送；還沒讀過的讀不到了：從序列裡拿掉，底列說明。發射不可以卡住
        const bool removed = rig.wait(15, [&] { return app.image_files.size() < paths.size() || app.tx_phase == App::TxPhase::idle; });
        c.expect(removed && app.image_files.size() < paths.size() && app.notice.has_value(), "發射中圖片檔不見了：讀不到的那幾張沒有從序列裡拿掉（還有 " + std::to_string(app.image_files.size()) + " 張）");
        const int sent = app.tx_frames_sent;
        c.expect(rig.wait(10, [&] { return app.tx_frames_sent > sent; }) && app.tx_phase == App::TxPhase::transmitting, "圖片檔不見之後，沒有接著送手上讀過的那幾張");
        app.stop_transmit();
        c.expect(wait_transmit_end(c, rig, 15, "發射中圖片檔被刪掉") == once, "發射中圖片檔被刪掉：PTT 不是按下一次、放開一次");
        c.info("發射中六張圖片檔全部刪掉：序列剩下讀過的 " + std::to_string(app.image_files.size()) + " 張繼續輪著送，按停止正常結束，一共送出 " + std::to_string(app.tx_frames_sent) + " 張");
    }

    // 讀圖卡在系統裡不回來。閘門接在讀圖的最前面，在沒有任何 app 開著的時候裝上、拿掉
    const std::shared_ptr<ReadGate> gate = std::make_shared<ReadGate>();
    struct HookGuard {
        explicit HookGuard(std::shared_ptr<ReadGate> gate_) : gate(std::move(gate_)) {
            ImageSequence::debug_before_load = [held = gate](const std::string&) { held->pass(); };
        }
        ~HookGuard() {
            gate->block(false);
            ImageSequence::debug_before_load = nullptr;
        }
        std::shared_ptr<ReadGate> gate;
    } hook(gate);
    /// 離開這一段之前一定把閘門打開：app 結束時要等讀圖的那條執行緒
    struct Unblock {
        ReadGate& gate;
        ~Unblock() { gate.block(false); }
    };
    const double normal_dead_air = App::dead_air_seconds;
    struct RestoreDeadAir {
        double value;
        ~RestoreDeadAir() { App::dead_air_seconds = value; }
    } restore_dead_air{normal_dead_air};

    // 二、發射中讀下一張圖卡住：手上的送完之後沒有畫面可送，電台空著發射。超過上限要自己停下來、放開 PTT
    {
        guard.step("發射中讀圖卡住：沒有畫面可送時要自己停");
        if (make_test_images(folder + "/stuck", 6).empty()) return c.expect(false, "測試用的圖片檔做不出來");
        Rig rig(12);
        Unblock unblock{*gate};
        App& app = *rig.app;
        App::dead_air_seconds = 1.5;
        if (!ready(rig, folder + "/stuck", true) || !on_air(rig, "發射中讀圖卡住")) return;
        gate->block(true);
        const double began = uptime_seconds();
        const bool stopped = rig.wait(20, [&] { return app.tx_phase == App::TxPhase::idle; });
        const double took = uptime_seconds() - began;
        c.expect(gate->stuck() > 0, "測試沒有成立：沒有哪一次讀圖停在閘門前");
        c.expect(stopped, "讀圖卡住、沒有畫面可送的時候，發射沒有自己停下來：電台一直空著發射（PTT 按著、沒有訊號）");
        if (stopped) {
            c.expect(app.notice == std::optional<std::string>(L("來源一直沒有給下一張畫面，已停止發射並放開 PTT")), "自己停下來的時候底列要說明原因，卻是「" + app.notice.value_or("") + "」");
            c.info("發射中讀圖卡住：手上的送完之後空著 " + number(App::dead_air_seconds, 1) + " 秒就自己停止發射、放開 PTT（從卡住算起 " + number(took, 1) + " 秒；平常的上限是 " + number(normal_dead_air, 0) + " 秒）");
        }
        c.expect(wait_transmit_end(c, rig, 1, "發射中讀圖卡住") == once, "發射中讀圖卡住：PTT 不是按下一次、放開一次");
        App::dead_air_seconds = normal_dead_air;
    }

    // 三、同樣卡住的時候使用者按停止：按一次就要結束（不必再按一次「立刻停止」）
    {
        guard.step("讀圖卡住的時候按停止");
        if (make_test_images(folder + "/stuck2", 6).empty()) return c.expect(false, "測試用的圖片檔做不出來");
        Rig rig(12);
        Unblock unblock{*gate};
        App& app = *rig.app;
        if (!ready(rig, folder + "/stuck2", true) || !on_air(rig, "讀圖卡住的時候按停止")) return;
        gate->block(true);
        c.expect(rig.wait(15, [&] { return gate->stuck() > 0; }), "測試沒有成立：沒有哪一次讀圖停在閘門前");
        demo::spin(&app, 0.3);
        app.stop_transmit();
        c.expect(app.tx_phase == App::TxPhase::stopping, "按了停止卻不是「結束發射中」");
        const double pressed = uptime_seconds();
        const bool finished = rig.wait(8, [&] { return app.tx_phase == App::TxPhase::idle; });
        c.expect(finished, "讀圖卡住的時候按一次停止，發射沒有結束（要再按一次「立刻停止」才停得下來）");
        if (finished) c.info("讀圖卡住的時候按一次停止：" + number(uptime_seconds() - pressed, 1) + " 秒後結束、放開 PTT");
        c.expect(wait_transmit_end(c, rig, 1, "讀圖卡住的時候按停止") == once, "讀圖卡住的時候按停止：PTT 不是按下一次、放開一次");
    }

    // 四、按下發射的時候第一張就讀不回來：停在準備中，PTT 不可以按下；再按一次取消；之後讀得到了照常發射
    {
        guard.step("按下發射的時候讀圖卡住");
        if (make_test_images(folder + "/stuck3", 6).empty()) return c.expect(false, "測試用的圖片檔做不出來");
        Rig rig(12);
        Unblock unblock{*gate};
        App& app = *rig.app;
        if (!ready(rig, folder + "/stuck3", false)) return;
        gate->block(true);
        app.select_image(4);   // 還沒讀過的一張：預覽去讀它，就停在閘門前
        c.expect(rig.wait(10, [&] { return gate->stuck() > 0; }), "測試沒有成立：沒有哪一次讀圖停在閘門前");
        app.start_transmit();
        demo::spin(&app, 1.5);
        c.expect(app.tx_phase == App::TxPhase::starting && rig.ptt->keys().empty(), std::string("第一張還沒讀到：要停在準備中、PTT 不可以按下（現在是「") + phase_name(app.tx_phase) + "」，PTT 動了 " + std::to_string(rig.ptt->keys().size()) + " 次）");
        app.toggle_transmit();
        c.expect(app.tx_phase == App::TxPhase::idle && rig.ptt->keys().empty(), "準備中再按一次要能取消");
        gate->block(false);
        c.expect(rig.wait(10, [&] { return gate->stuck() == 0 && app.can_transmit(); }), "讀取回來之後應該可以發射");
        demo::spin(&app, 0.3);
        app.notice.reset();
        if (on_air(rig, "讀取回來之後再發射")) {
            c.expect(rig.wait(10, [&] { return app.tx_frames_sent >= 1; }), "讀取回來之後再發射：沒有送出畫面");
            app.stop_transmit();
        }
        c.expect(wait_transmit_end(c, rig, 15, "讀取回來之後再發射") == once, "讀取回來之後再發射：PTT 不是按下一次、放開一次");
    }
    if (voice::available()) {
        guard.step("暫停影像不等卡住的讀圖");
        if (make_test_images(folder + "/stuck4", 6).empty()) return c.expect(false, "測試用的圖片檔做不出來");
        Rig rig(14);
        Unblock unblock{*gate};
        auto& app = *rig.app;
        app.settings.voice_enabled = true;
        app.settings.voice_layout = VoiceLayout::hf_split_v2;
        if (!ready(rig, folder + "/stuck4", true) || !on_air(rig, "暫停影像不等卡住的讀圖")) return;
        gate->block(true);
        app.select_image(4);   // 下一張尚未讀過
        app.debug_speak(speech_like(1.8));
        c.expect(rig.wait(5, [&] { return gate->stuck() > 0 && app.tx_elapsed > 0.5; }), "預讀下一張時應卡住");
        app.toggle_picture_pause();
        c.expect(rig.wait(3, [&] { return app.picture_pause() == App::PicturePause::paused; }) &&
                 rig.ptt->keys() == std::vector<bool>{true}, "暫停影像須在本幀結束時完成，不等讀圖");
        app.debug_speak(speech_like(1.5));
        app.select_image(3);
        app.toggle_picture_pause();
        demo::spin(&app, 0.1);
        gate->block(false);
        c.expect(rig.wait(5, [&] { return app.tx_frame_number == 2 && app.tx_frame_progress > 0.1; }), "恢復後應重新取圖");
        app.stop_transmit();
        c.expect(wait_transmit_end(c, rig, 5, "暫停後恢復讀圖") == once && app.image_index == 4 && app.tx_frames_sent == 2,
                 "遲到的舊圖不能插隊或改變下一張的位置");
    }
}

void test_extreme_video(Check& c, const std::string& work) {
    StallGuard guard(90);
    const std::string folder = work + "/extreme-video";
    SDL_CreateDirectory(folder.c_str());
    const std::vector<bool> once = {true, false};
    /// 開一個檔案當影片來源，等開完；回傳開成了沒有。等超過 timeout 秒回傳空的（卡住了）
    const auto open_file = [](Rig& rig, const std::string& path, double timeout) -> std::optional<bool> {
        std::optional<bool> result;
        rig.app->open_video(path, false, std::nullopt, [&result](bool ok) { result = ok; });
        if (!rig.wait(timeout, [&result] { return result.has_value(); })) return std::nullopt;
        return result;
    };

    // 一、不是影片的東西當成影片檔開：空的檔案、亂的內容、資料夾、不存在的路徑。都要馬上說開不了，之後按發射不會出事
    {
        guard.step("不是影片的東西當成影片檔開");
        demo::Random random(77);
        const auto write_bytes = [&](const std::string& path, std::size_t size) {
            std::string bytes(size, '\0');
            for (char& byte : bytes) byte = static_cast<char>(random.next() & 0xFF);
            write_text(path, bytes);
        };
        write_text(folder + "/empty.mp4", "");
        write_bytes(folder + "/noise.mp4", 64 * 1024);
        write_bytes(folder + "/noise.png", 4096);
        write_text(folder + "/header-only.png", std::string("\x89PNG\r\n\x1a\n", 8));
        write_text(folder + "/text.mov", "這不是影片\n");
        SDL_CreateDirectory((folder + "/directory.mp4").c_str());
        Rig rig(12);
        App& app = *rig.app;
        const std::vector<std::string> bad = {folder + "/empty.mp4", folder + "/noise.mp4", folder + "/noise.png", folder + "/header-only.png", folder + "/text.mov",
                                              folder + "/directory.mp4", folder + "/不存在.mp4", "", std::string(3000, 'x') + ".mp4"};
        for (const std::string& path : bad) {
            const std::string name = path.size() > 80 ? "很長的路徑" : path.empty() ? "空的路徑" : file_part(path);
            guard.step("當成影片檔開：" + name);
            const std::optional<bool> opened = open_file(rig, path, 30);
            c.expect(opened.has_value(), "開「" + name + "」一直沒有結果");
            c.expect(opened != std::optional<bool>(true), "「" + name + "」不是影片，卻開成了");
            if (!opened) return;   // 還卡在裡面：後面的沒辦法測
            c.expect(app.source_message.has_value() && !app.can_transmit(), "「" + name + "」開不了的時候，預覽的地方要有說明、不能發射");
            app.start_transmit();   // 硬按發射：沒有來源畫面，不可以按下 PTT
            rig.wait(5, [&] { return app.tx_phase == App::TxPhase::idle; });
            c.expect(app.tx_phase == App::TxPhase::idle && rig.ptt->keys().empty(), "「" + name + "」開不了之後按發射：不可以按下 PTT");
        }
    }

    if (!FileSource::ffmpeg_available()) return c.skip("這台電腦沒有 ffmpeg：影片的部分沒有測", "ffmpeg");
    const std::string clip = folder + "/clip.mp4";
    if (!demo::make_video(clip, picture_or_gray("coffee"), 3, 5, 320, 240)) return c.skip("做不出測試用的影片", "ffmpeg");

    // 二、發射中亂拖影片的位置、亂按播放與暫停
    {
        guard.step("發射中亂拖影片的位置");
        Rig rig(12);
        App& app = *rig.app;
        app.settings.loop_video = true;
        if (open_file(rig, clip, 30) != std::optional<bool>(true)) return c.expect(false, "測試用的影片開不起來");
        if (!rig.wait(10, [&] { return app.can_transmit(); })) return c.expect(false, "開了影片之後一直沒有來源畫面");
        app.start_transmit();
        c.expect(rig.wait(15, [&] { return app.tx_phase == App::TxPhase::transmitting; }), "影片來源沒有開始發射");
        demo::Random random(5);
        const std::vector<double> places = {-100.0, 0.0, 1.5, 2.99, 3.0, 3.01, 1e9, -1e9, 0.001};
        for (int i = 0; i < 60; ++i) {
            guard.step("發射中亂拖影片的位置：第 " + std::to_string(i + 1) + " 下");
            const std::uint64_t pick = random.next() % 4;
            if (pick == 0) app.toggle_video_playback();
            else app.scrub_video(places[random.next() % places.size()], pick == 1);
            demo::spin(&app, 0.02 + 0.05 * random.uniform());
        }
        c.expect(app.tx_phase == App::TxPhase::transmitting, std::string("亂拖影片的位置之後應該還在發射，卻是「") + phase_name(app.tx_phase) + "」" + (app.notice ? "：" + *app.notice : ""));
        c.expect(std::isfinite(app.video_position) && app.video_duration > 0, "影片的位置或長度變成不是數字");
        app.stop_transmit();
        c.expect(wait_transmit_end(c, rig, 15, "發射中亂拖影片的位置") == once, "發射中亂拖影片的位置：PTT 不是按下一次、放開一次");
    }

    // 三、發射到一半影片檔不見了（或只剩半個）：播到結尾要從頭再來的時候已經讀不到。之後沒有新的畫面，重送最後一格；
    // 發射不可以卡住，按停止正常結束
    {
        guard.step("發射中影片檔不見了");
        Rig rig(12);
        App& app = *rig.app;
        app.settings.loop_video = true;
        if (open_file(rig, clip, 30) != std::optional<bool>(true)) return c.expect(false, "測試用的影片開不起來");
        if (!rig.wait(10, [&] { return app.can_transmit(); })) return c.expect(false, "開了影片之後一直沒有來源畫面");
        app.start_transmit();
        c.expect(rig.wait(15, [&] { return app.tx_phase == App::TxPhase::transmitting && app.tx_frame_number >= 1; }), "影片來源沒有開始發射");
        std::string how = "刪掉";
        if (!SDL_RemovePath(clip.c_str()) || file_size(clip, nullptr)) {
            // Windows：正在被 ffmpeg 讀的檔案刪不掉。改成把它截短（也不行的話就只是照常播）
            std::error_code error;
            std::filesystem::resize_file(std::filesystem::path(std::u8string(clip.begin(), clip.end())), 4096, error);
            how = error ? "刪不掉也截不短（照常播）" : "截短成 4 KB";
        }
        demo::spin(&app, 4.5);   // 過了影片的結尾（3 秒）
        c.expect(app.tx_phase == App::TxPhase::transmitting, std::string("影片檔不見之後應該還在發射（重送最後一格），卻是「") + phase_name(app.tx_phase) + "」" + (app.notice ? "：" + *app.notice : ""));
        const int sent = app.tx_frames_sent;
        c.expect(rig.wait(10, [&] { return app.tx_frames_sent > sent; }), "影片檔不見之後沒有繼續送畫面");
        app.toggle_video_playback();   // 這時候再按播放：讀不到，不可以卡住
        demo::spin(&app, 0.5);
        app.scrub_video(1.0, false);
        demo::spin(&app, 0.5);
        app.stop_transmit();
        c.expect(wait_transmit_end(c, rig, 15, "發射中影片檔不見了") == once, "發射中影片檔不見了：PTT 不是按下一次、放開一次");
        c.info("發射中把影片檔" + how + "：繼續送最後一格，按停止正常結束，一共送出 " + std::to_string(app.tx_frames_sent) + " 張");
        // 檔案不在了，再開一次要馬上說開不了
        if (!file_size(clip, nullptr)) c.expect(open_file(rig, clip, 30) == std::optional<bool>(false), "影片檔不在了，再開一次要說開不了");
    }

#if !defined(_WIN32)
    // 四、不是一般檔案的東西（具名管線、裝置）被當成影片檔：打開它會一直等到另一頭有人寫，讀檔的那條執行緒就回不來，
    // 之後換檔案、關 app 都跟著卡住。要馬上說開不了
    {
        guard.step("把具名管線當成影片檔開（開它會一直等另一頭）");
        const std::string pipe = folder + "/pipe.mp4";
        ::unlink(pipe.c_str());   // 上一次留下來的（同一個工作資料夾再跑一次）
        if (mkfifo(pipe.c_str(), 0600) != 0) return c.expect(false, "做不出測試用的具名管線");
        Rig rig(12);
        const std::optional<bool> opened = open_file(rig, pipe, 5);
        c.expect(opened.has_value(), "把具名管線當成影片檔開：五秒了還沒有結果（讀檔的那條執行緒卡在裡面）");
        c.expect(opened != std::optional<bool>(true), "具名管線不是影片，卻開成了");
        if (!opened) {
            // 還沒修好的時候：放一個寫的人進去再關掉，讓卡在裡面的讀取看到結尾，app 才結束得了
            for (int i = 0; i < 100 && !rig.wait(0.1, [] { return false; }); ++i) {
                const int writer = ::open(pipe.c_str(), O_WRONLY | O_NONBLOCK);
                if (writer >= 0) ::close(writer);
            }
        }
    }
#endif
}

/// 收尾回不來的時候（讀檔的那一邊卡在系統裡），行程也要在期限內自己結束；有存檔的工作在做的時候要等它做完才算時間。
/// 另外啟動一個自己來試（期限到了是整個行程直接結束）。
void test_exit_stuck(Check& c, const Options& options, const std::string& work) {
    StallGuard guard(60);
    const std::string image = work + "/exit-stuck.png";
    if (!demo::write_picture_png(picture_or_gray("coffee"), image, 2)) return c.expect(false, "測試用的圖片檔做不出來");
    /// 啟動一個自己、等它結束。回傳它印的字；took：從它印出「開始收尾」到結束隔了多久（看不出來時是負的）
    const auto run = [&](const std::vector<std::string>& arguments, const std::string& label, double* took) {
        Process::Options child;
        child.args = {options.executable, "--exit-stuck-test"};
        child.args.insert(child.args.end(), arguments.begin(), arguments.end());
        child.pipe_stdout = true;
        std::string printed;
        *took = -1;
        const std::unique_ptr<Process> process = Process::spawn(child, nullptr);
        if (!process) {
            c.expect(false, label + "：另一個自己啟動不了");
            return printed;
        }
        // 一邊讀它印的字一邊記時間：讀到結尾就是它結束了（它的子行程沒有，不會有人還握著管線）
        double closing = -1;
        std::string line;
        char byte = 0;
        std::thread killer([&process] {
            if (!process->wait(30)) process->kill(true);   // 三十秒了還沒結束：這就是要抓的毛病
        });
        while (read_exact(process->out(), &byte, 1)) {
            printed += byte;
            if (byte != '\n') {
                line += byte;
                continue;
            }
            if (contains(line, "開始收尾")) closing = uptime_seconds();
            line.clear();
        }
        const double ended = uptime_seconds();
        killer.join();
        int code = 0;
        process->exited(&code);
        if (closing >= 0) *took = ended - closing;
#if !defined(_WIN32)
        c.expect(code == 0, label + "：結束碼應該是 0（期限到了直接結束），卻是 " + std::to_string(code));
#endif
        return printed;
    };

    guard.step("讀圖卡住的時候收尾");
    double took = 0;
    std::string printed = run({"read", image}, "讀圖卡住的時候收尾", &took);
    c.expect(contains(printed, "讀圖卡住了"), "測試沒有成立：另一個自己沒有卡在讀圖上（印的是：" + printed + "）");
    c.expect(contains(printed, "期限到了") && took >= 0.8 && took < 10, "讀圖卡住的時候收尾：行程沒有在期限（1 秒）前後自己結束，隔了 " + number(took, 1) + " 秒（印的是：" + printed + "）");
    c.info("讀圖卡住不回來的時候收尾：電台先收好、設定先存好，期限（測試裡 1 秒，app 是 6 秒）一到行程自己結束，實際 " + number(took, 1) + " 秒");

    guard.step("有存檔在做的時候收尾");
    printed = run({"saving"}, "有存檔在做的時候收尾", &took);
    c.expect(contains(printed, "存檔做完了") && contains(printed, "期限到了") && printed.find("存檔做完了") < printed.find("期限到了"), "有存檔在做的時候收尾：應該等存檔做完才到期限（印的是：" + printed + "）");
    c.expect(took >= 2.2 && took < 12, "有存檔在做的時候收尾：存檔 1.5 秒、之後期限 1 秒，行程卻隔了 " + number(took, 1) + " 秒結束");
    c.info("有存檔的工作在做（1.5 秒）的時候收尾：等它做完才開始算期限，實際 " + number(took, 1) + " 秒結束");
}

/// 音效卡送來的不是聲音：不是數字（NaN）、無限大、大得離譜的值、極小的非正規數、空的、一次一個取樣、一次一大包。
/// 介面照樣要畫得出來（瀑布圖、音量、訊雜比都是正常的數字），之後正常的訊號進來照樣解得出畫面。
/// 使用者手上會遇到的極端情況（解錄音檔）：選到的不是聲音（空的、亂數、文字、具名管線、指到裝置的連結），
/// 以及錄音檔一開就回不來（在沒有回應的磁碟上）。app 不能跟著不動；按停止要當場結束；之後照常發射、照常解碼。
void test_extreme_recordings(Check& c, const std::string& work) {
    StallGuard guard(60);
    const std::string folder = work + "/extreme-recordings";
    SDL_CreateDirectory(folder.c_str());
    const std::string mixed = folder + "/mixed";
    SDL_CreateDirectory(mixed.c_str());
    const std::vector<bool> once = {true, false};

    // 一段短的錄音：模式 12（每張 1.04 秒）三張，前後各留一點只有雜訊的時間
    guard.step("做測試用的錄音");
    std::vector<float> audio = demo::silence(1.3);
    {
        const ModeInfo* mode = modes::find(12);
        CoreTransmitter tx;
        if (mode == nullptr || !tx.set_mode(12)) return c.expect(false, "做不出測試用的錄音");
        tx.set_callsign("N0CALL");
        const Picture pictures[2] = {picture_or_gray("coffee", mode->picture), picture_or_gray("rocket", mode->picture)};
        for (int i = 0; i < 3; ++i) {
            const std::optional<EncodedFrame> frame = tx.encode(pictures[i % 2]);
            if (!frame) return c.expect(false, "做不出測試用的錄音");
            audio.insert(audio.end(), frame->samples.begin(), frame->samples.end());
        }
        const std::vector<float> tail = tx.finish(), trail = demo::silence(1.0);
        audio.insert(audio.end(), tail.begin(), tail.end());
        audio.insert(audio.end(), trail.begin(), trail.end());
    }
    std::uint32_t seed = 4242;
    for (float& x : audio) {
        seed = seed * 1664525u + 1013904223u;
        x += (static_cast<float>(seed >> 8) / static_cast<float>(1 << 24) - 0.5f) * 0.01f;
    }
    std::string noise(300000, '\0');
    for (char& byte : noise) {
        seed = seed * 1664525u + 1013904223u;
        byte = static_cast<char>(seed >> 24);
    }
    const std::string good = folder + "/good.wav", stuck = folder + "/1 stuck.wav", after = folder + "/2 after.wav";
    const auto write_file = [](const std::string& path, const std::string& content) {
        SDL_IOStream* out = SDL_IOFromFile(path.c_str(), "wb");
        if (out == nullptr) return false;
        const bool ok = content.empty() || SDL_WriteIO(out, content.data(), content.size()) == content.size();
        return SDL_CloseIO(out) && ok;
    };
    bool written = write_test_wav(audio, good, 48000, 1, 16) && write_test_wav(audio, stuck, 48000, 1, 16) && write_test_wav(audio, after, 48000, 1, 16) &&
                   write_test_wav(audio, mixed + "/3 good.wav", 48000, 1, 16) && write_file(mixed + "/1 empty.wav", "") && write_file(mixed + "/2 noise.wav", noise) &&
                   write_file(mixed + "/4 text.wav", "this is not audio\n");
    if (!written) return c.expect(false, "寫不出測試用的檔案：" + std::string(SDL_GetError()));
    std::vector<std::string> bad = {"1 empty.wav", "2 noise.wav", "4 text.wav"};
    int skipped = 0;
#if !defined(_WIN32)
    // 不是一般檔案的東西：具名管線（打開它會一直等另一頭有人寫）、指到裝置的連結。名字像聲音檔也不算錄音檔，不去開它
    const std::string pipe = mixed + "/0 pipe.wav", link = mixed + "/5 zero.wav";
    ::unlink(pipe.c_str());   // 上一次留下來的（同一個工作資料夾再跑一次）
    ::unlink(link.c_str());
    if (mkfifo(pipe.c_str(), 0600) != 0) return c.expect(false, "做不出測試用的具名管線");
    skipped = 1;
    if (symlink("/dev/zero", link.c_str()) == 0) ++skipped;
#endif

    // 開檔的閘門：在沒有任何 app 開著的時候裝上、拿掉
    const std::shared_ptr<ReadGate> gate = std::make_shared<ReadGate>();
    struct HookGuard {
        explicit HookGuard(std::shared_ptr<ReadGate> gate_) : gate(std::move(gate_)) {
            RecordingReader::debug_before_open = [held = gate](const std::string& path) {
                if (path.size() >= 11 && path.compare(path.size() - 11, 11, "1 stuck.wav") == 0) held->pass();
            };
        }
        ~HookGuard() {
            gate->block(false);
            RecordingReader::debug_before_open = nullptr;
        }
        std::shared_ptr<ReadGate> gate;
    };
    const HookGuard hook(gate);

    Rig rig(12);
    App& app = *rig.app;
    // 這個 app 結束之前閘門一定要打開：讀檔的那條執行緒還卡著的話，app 收不掉
    struct Release {
        std::shared_ptr<ReadGate> gate;
        ~Release() { gate->block(false); }
    } release{gate};

    // 一、資料夾裡混著不是聲音的東西：好的那一個照常解出來，其餘的沒有畫面，app 不會停在哪一個上面
    {
        guard.step("資料夾裡混著不是聲音的檔案");
        const double began = uptime_seconds();
        app.decode_recordings({mixed});
        const int total = app.recording_decode ? app.recording_decode->total : 0;
        c.expect(total == static_cast<int>(bad.size()) + 1, "資料夾裡應該有 " + std::to_string(bad.size() + 1) + " 個要解（具名管線、指到裝置的連結不算），實際是 " + std::to_string(total) + " 個");
        if (rig.wait(120, [&] { return !app.decoding_recording(); })) {
            int pictures = -1;
            for (const App::RecordingResult& result : app.recording_decode ? app.recording_decode->results : std::vector<App::RecordingResult>()) {
                if (result.name == "3 good.wav") pictures = result.pictures;
                else c.expect(result.pictures == 0, "「" + result.name + "」不是聲音，卻解出了畫面");
            }
            c.expect(pictures == 3, "混在裡面的那個好的錄音應該解出 3 張，實際 " + std::to_string(pictures) + " 張");
            c.info(std::to_string(bad.size()) + " 個不是聲音的檔案（空的、亂數、文字）沒有解出東西" +
                   (skipped > 0 ? "，具名管線與指到裝置的連結（" + std::to_string(skipped) + " 個）不當成錄音檔" : "") + "，混在裡面的錄音照常解出 " + std::to_string(pictures) +
                   " 張（一共 " + number(uptime_seconds() - began) + " 秒）");
        } else {
            c.expect(false, "資料夾裡混著不是聲音的檔案：兩分鐘還沒解完（停在「" + (app.recording_decode && app.recording_decode->current ? *app.recording_decode->current : std::string("無")) + "」）");
            app.stop_recording_decode();
            rig.wait(30, [&] { return !app.decoding_recording(); });
        }
        app.dismiss_recording_decode();
#if !defined(_WIN32)
        app.notice.reset();
        app.decode_recordings({pipe});
        c.expect(!app.recording_decode && app.notice == L("沒有可以解碼的錄音檔（WAV、AIFF、M4A、MP3、FLAC 等聲音檔）"), "只給一條具名管線時應該說明沒有錄音檔，而且不開始解");
        app.notice.reset();
#endif
    }

    // 二、錄音檔一開就回不來：開檔卡在讀檔的那條執行緒上。app 不能跟著卡住；這時候不能發射（還算在解）；
    //     按停止當場結束，排在後面的不解；之後照常發射
    {
        guard.step("錄音檔開檔卡住");
        gate->block(true);
        app.decode_recordings({stuck, after});
        c.expect(rig.wait(10, [&] { return gate->stuck() == 1; }), "測試沒有成立：開檔沒有停在閘門前");
        // 開檔卡著的這一秒，主迴圈照常在轉（真的跟著卡住的話這裡回不來，由上面的 StallGuard 抓到）
        const double began = uptime_seconds();
        rig.wait(1.0, [] { return false; });
        c.expect(uptime_seconds() - began < 10, "錄音檔開不回來：主執行緒卡了 " + number(uptime_seconds() - began) + " 秒");
        c.expect(app.decoding_recording() && app.recording_decode->current == std::optional<std::string>("1 stuck.wav"), "錄音檔開不回來：應該還停在開那個檔案");
        app.notice.reset();
        app.start_transmit();
        c.expect(app.tx_phase == App::TxPhase::idle && app.notice == L("正在解碼錄音檔，解完或按停止之後才能發射"), "錄音檔還在開的時候按下發射，應該說明不能發射");
        app.stop_recording_decode();
        c.expect(!app.decoding_recording(), "錄音檔開不回來：按了停止沒有當場結束");
        c.expect(app.recording_decode && app.recording_decode->results.empty() && app.recording_decode->stopped == L("按了停止"),
                 "錄音檔開不回來時按停止：不應該有結果，而且要說明是按了停止");
        rig.wait(5, [&] { return !app.decoding_recording(); });
        app.dismiss_recording_decode();
        app.notice.reset();

        // 開檔還卡著：照常發射
        guard.step("開檔還卡著的時候發射");
        const std::vector<std::string> images = make_test_images(folder + "/images", 2);
        if (images.empty()) return c.expect(false, "測試用的圖片檔做不出來");
        rig.ptt->take();
        app.settings.loop_images = true;
        app.set_source_kind(SourceKind::images);
        app.open_images({folder + "/images"}, false);
        if (rig.wait(10, [&app] { return app.can_transmit() && app.source_preview != nullptr; })) {
            app.start_transmit();
            c.expect(rig.wait(15, [&app] { return app.tx_phase == App::TxPhase::transmitting && app.tx_frames_sent >= 1; }),
                     std::string("開檔還卡著的時候發射不了（停在「") + phase_name(app.tx_phase) + "」" + (app.notice ? "：" + *app.notice : "") + "）");
            app.stop_transmit();
            c.expect(wait_transmit_end(c, rig, 15, "開檔還卡著的時候發射") == once, "開檔還卡著的時候發射：PTT 不是按下一次、放開一次");
        } else {
            c.expect(false, "選了圖片之後一直沒有來源畫面");
        }
        c.expect(gate->stuck() == 1, "測試沒有成立：發射完的時候開檔應該還卡著");

        // 卡住的那一次這時候才回來：不算數。之後別的錄音檔照常解
        guard.step("卡住的開檔回來之後");
        const std::size_t before = app.history.size();
        gate->block(false);
        rig.wait(1.0, [] { return false; });
        c.expect(!app.decoding_recording() && !app.recording_decode && app.history.size() == before, "卡住的那一次後來才回來，卻又解了起來");
        app.decode_recordings({good});
        const bool finished = rig.wait(60, [&] { return !app.decoding_recording(); });
        const int pictures = app.recording_decode && !app.recording_decode->results.empty() ? app.recording_decode->results.front().pictures : -1;
        c.expect(finished && pictures == 3, "之後別的錄音檔應該照常解出 3 張（實際 " + std::to_string(pictures) + " 張" + (finished ? "" : "，60 秒還沒解完") + "）");
        if (!finished) {
            app.stop_recording_decode();
            rig.wait(30, [&] { return !app.decoding_recording(); });
        }
        app.dismiss_recording_decode();
        c.info("錄音檔開檔卡住：app 沒有跟著卡住，按停止當場結束，開檔還卡著的時候照常發射（送出 " + std::to_string(app.tx_frames_sent) +
               " 張），卡住的那一次後來才回來也不算數，之後別的錄音檔照常解出 " + std::to_string(pictures) + " 張");
    }
}

void test_extreme_input(Check& c) {
    StallGuard guard(90);
    const ModeInfo* mode = modes::find(12);
    if (mode == nullptr) return c.expect(false, "app 裡沒有模式 12");
    Settings settings = Settings::load("");
    settings.callsign = "BX4ACP";
    App app(std::move(settings), true);
    OffscreenUI screen(app, 1280, 840, 1.0f);
    if (!screen.ok()) return c.expect(false, "離屏繪圖起不來：" + screen.error());
    app.debug_begin_receiving();
    demo::Random random(11);
    const std::size_t chunk = kSampleRate / 50;
    const auto noise = [&random](double seconds, double level) {
        std::vector<float> out(static_cast<std::size_t>(seconds * kSampleRate));
        for (float& x : out) x = static_cast<float>(random.gauss() * level);
        return out;
    };
    /// 照接收機消化的速度交進去，一邊畫介面
    const auto feed = [&](const std::vector<float>& audio, std::size_t block) {
        for (std::size_t at = 0; at < audio.size(); at += block) {
            demo::wait_until(&app, 20, [&] { return app.debug_receive_backlog() < 0.2; });
            app.debug_feed_input(std::vector<float>(audio.begin() + static_cast<std::ptrdiff_t>(at), audio.begin() + static_cast<std::ptrdiff_t>(std::min(audio.size(), at + block))));
            if (at / block % 25 == 0) screen.frames(1);
        }
    };
    const auto shown_ok = [&](const std::string& label) {
        screen.frames(2);
        c.expect(std::isfinite(app.input_level_db), label + "：顯示的輸入音量不是數字");
        c.expect(!app.snr_db || std::isfinite(*app.snr_db), label + "：顯示的訊雜比不是數字");
        c.expect(!app.offset_hz || std::isfinite(*app.offset_hz), label + "：顯示的頻率偏移不是數字");
        c.expect(screen.distinct_colors() > 8, label + "：介面畫不出來");
    };
    const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    const std::size_t fifth = kSampleRate / 5;
    std::vector<std::pair<std::string, std::vector<float>>> kinds;
    kinds.emplace_back("不是數字（NaN）", std::vector<float>(fifth, nan));
    kinds.emplace_back("正無限大", std::vector<float>(fifth, inf));
    kinds.emplace_back("負無限大", std::vector<float>(fifth, -inf));
    {
        std::vector<float> huge(fifth);
        for (std::size_t i = 0; i < huge.size(); ++i) huge[i] = (i & 1) ? 3.0e38f : -3.0e38f;
        kinds.emplace_back("正負 3e38 交替", huge);
    }
    kinds.emplace_back("極小的非正規數", std::vector<float>(fifth, 1e-42f));
    {
        std::vector<float> mixed(fifth);
        const float values[] = {nan, inf, -inf, 0.0f, 1.0f, -1.0f, 1e30f, -1e-40f};
        for (float& x : mixed) x = values[random.next() % 8];
        kinds.emplace_back("各種壞值混在一起", mixed);
    }
    feed(noise(0.5, 0.003), chunk);
    for (const auto& kind : kinds) {
        guard.step("輸入是亂值：" + kind.first);
        feed(kind.second, chunk);
        feed(noise(0.2, 0.003), chunk);
        shown_ok(kind.first);
    }
    // 大小很極端的一包一包：空的、一次一個取樣、一次十秒
    guard.step("輸入的一包大小很極端");
    for (int i = 0; i < 200; ++i) app.debug_feed_input({});
    const std::vector<float> dribble = noise(0.05, 0.003);
    feed(dribble, 1);
    app.debug_feed_input(noise(10.0, 0.003));
    c.expect(demo::wait_until(&app, 60, [&] { return app.debug_receive_backlog() == 0; }), "一次交進十秒的音訊之後，接收機一直沒有消化完");
    shown_ok("一包大小很極端");

    // 之後正常的訊號：三張畫面都要解得出來（亂值過去兩秒之後才來）
    guard.step("亂值之後收正常的訊號");
    const int before = static_cast<int>(app.history.size());
    CoreTransmitter tx;
    tx.set_mode(mode->id);
    tx.set_callsign("BX4ACP");
    std::vector<float> signal = noise(2.0, 0.003);
    const Picture pictures[] = {picture_or_gray("coffee"), picture_or_gray("rocket"), picture_or_gray("cat")};
    for (const Picture& picture : pictures) {
        if (const std::optional<EncodedFrame> frame = tx.encode(picture)) {
            for (const float x : frame->samples) signal.push_back(x * 0.3f + static_cast<float>(random.gauss() * 0.003));
        }
    }
    const std::vector<float> tail = tx.finish(), pad = noise(1.0, 0.003);
    signal.insert(signal.end(), tail.begin(), tail.end());
    signal.insert(signal.end(), pad.begin(), pad.end());
    feed(signal, chunk);
    demo::spin(&app, 0.12);
    app.debug_feed_input(demo::silence(0.02));
    demo::wait_until(&app, 20, [&] { return app.debug_receive_backlog() == 0 && static_cast<int>(app.history.size()) - before >= 3; });
    const int decoded = static_cast<int>(app.history.size()) - before;
    c.expect(decoded == 3, "亂值之後正常的三張畫面只解出 " + std::to_string(decoded) + " 張");
    shown_ok("亂值之後收正常的訊號");
    c.info("輸入是 NaN、無限大、±3e38、非正規數、空的、一次一個取樣、一次十秒：介面照常，之後的三張畫面解出 " + std::to_string(decoded) + " 張");
    app.debug_stop_receiving();
}

/// 亂按：照固定的亂數種子，把 app 上能做的事（發射、停止、立刻停止、換模式、換來源、開各種檔案、拖影片、
/// 解錄音檔、定時發射、測 PTT、改設定，還有在介面上亂點亂打字）隨機地一件接一件做，中間隔的時間也是亂的。
/// 每做一件就檢查：PTT 的紀錄一定是按下、放開交替；待機超過兩秒 PTT 不可以還按著；圖片序列的位置在範圍裡。
/// 最後用三種方式之一收場（按停止、立刻停止、發射到一半直接關 app），PTT 都要放開。
/// NBTV_MONKEY_SECONDS：一共按多久（預設 24 秒）；NBTV_MONKEY_SEED：亂數種子（預設固定，失敗時會印出來）。
void test_monkey(Check& c, const std::string& work) {
    StallGuard guard(180);
    const char* seconds_text = std::getenv("NBTV_MONKEY_SECONDS");
    const char* seed_text = std::getenv("NBTV_MONKEY_SEED");
    const double budget = seconds_text != nullptr && std::atof(seconds_text) > 0 ? std::atof(seconds_text) : 24.0;
    const std::uint64_t base_seed = seed_text != nullptr ? std::strtoull(seed_text, nullptr, 10) : 20261204;
    const std::string folder = work + "/monkey";
    SDL_CreateDirectory(folder.c_str());

    // 給它亂開的東西：好的圖片、影片、錄音，還有各種壞的
    const std::vector<std::string> images = make_test_images(folder + "/images", 6);
    if (images.empty()) return c.expect(false, "測試用的圖片檔做不出來");
    demo::Random bytes(3);
    const auto write_bytes = [&](const std::string& path, std::size_t size) {
        std::string data(size, '\0');
        for (char& byte : data) byte = static_cast<char>(bytes.next() & 0xFF);
        write_text(path, data);
        return path;
    };
    SDL_CreateDirectory((folder + "/bad").c_str());
    SDL_CreateDirectory((folder + "/empty-folder").c_str());
    std::vector<std::string> paths = images;
    paths.push_back(folder + "/images");
    paths.push_back(folder + "/empty-folder");
    paths.push_back(folder + "/bad");
    paths.push_back(write_bytes(folder + "/bad/noise.png", 4096));
    paths.push_back(write_bytes(folder + "/bad/noise.jpg", 20000));
    paths.push_back(write_bytes(folder + "/bad/noise.mp4", 50000));
    paths.push_back(write_bytes(folder + "/bad/noise.wav", 30000));
    paths.push_back(write_bytes(folder + "/bad/empty.png", 0));
    paths.push_back(write_bytes(folder + "/bad/empty.wav", 0));
    paths.push_back(folder + "/不存在.png");
    paths.push_back("");
    const bool has_ffmpeg = FileSource::ffmpeg_available();
    const std::string clip = folder + "/clip.mp4";
    if (has_ffmpeg && demo::make_video(clip, picture_or_gray("rocket"), 3, 5, 320, 240)) paths.push_back(clip);
    {
        // 一段錄音：一張模式 12 的畫面
        CoreTransmitter tx;
        tx.set_mode(12);
        tx.set_callsign("BX4ACP");
        std::vector<float> audio = demo::silence(0.3);
        if (const std::optional<EncodedFrame> frame = tx.encode(picture_or_gray("cat"))) audio.insert(audio.end(), frame->samples.begin(), frame->samples.end());
        const std::vector<float> tail = tx.finish(), pad = demo::silence(0.5);
        audio.insert(audio.end(), tail.begin(), tail.end());
        audio.insert(audio.end(), pad.begin(), pad.end());
        for (float& x : audio) x *= 0.3f;
        if (write_test_wav(audio, folder + "/recording.wav", 48000, 1, 16)) paths.push_back(folder + "/recording.wav");
    }
    std::vector<int> mode_ids;
    for (const ModeInfo& mode : modes::all()) mode_ids.push_back(mode.id);
    if (mode_ids.empty()) return c.expect(false, "app 裡一個模式都沒有");
    const bool camera_ready = SDL_WasInit(SDL_INIT_CAMERA) != 0;   // 自我測試不開鏡頭的子系統：是開著的話就不去碰鏡頭

    const int rounds = std::max(4, static_cast<int>(budget / 6));
    const double round_seconds = budget / rounds;
    int operations = 0, transmissions = 0, clicks = 0;
    const double normal_dead_air = App::dead_air_seconds;
    for (int round = 0; round < rounds && c.failures().empty(); ++round) {
        const std::uint64_t seed = base_seed + static_cast<std::uint64_t>(round) * 7919;
        demo::Random random(seed);
        const auto pick = [&random](std::size_t count) { return static_cast<std::size_t>(random.next() % count); };
        const auto chance = [&random](double p) { return random.uniform() < p; };
        const bool with_screen = round % 2 == 1;
        const std::string label = "第 " + std::to_string(round + 1) + " 輪（種子 " + std::to_string(seed) + (with_screen ? "，有介面" : "") + "）";
        guard.step(label + "：準備");
        std::vector<std::string> recent;   // 最近做的幾件事，出問題時印出來
        const auto remember = [&](const std::string& what) {
            recent.push_back(what);
            if (recent.size() > 14) recent.erase(recent.begin());
            guard.step(label + "：" + what);
        };
        const auto trail = [&recent] {
            std::string text;
            for (const std::string& item : recent) text += (text.empty() ? "" : " → ") + item;
            return text;
        };
        // 大部分用送得快的模式（才有機會一輪裡發射很多次），偶爾用別的
        const int mode_id = chance(0.7) ? (chance(0.5) ? 12 : 14) : mode_ids[pick(mode_ids.size())];
        double fake_now = 1796000000.0 + static_cast<double>(pick(100000));
        const double clock_base = uptime_seconds();
        Rig rig(modes::find(mode_id) != nullptr ? mode_id : mode_ids.front());
        App& app = *rig.app;
        app.clock = [&fake_now, clock_base] { return fake_now + (uptime_seconds() - clock_base); };
        app.settings.ptt_mode = PTTMode::rigctld;   // 「測試 PTT」才按得下去；實際用的是只做紀錄的那一個
        rig.set_still(picture_or_gray("coffee"));
        std::unique_ptr<OffscreenUI> screen;
        if (with_screen) {
            const int sizes[][2] = {{1280, 840}, {1040, 700}, {1920, 1200}, {640, 480}};
            const std::size_t size = pick(4);
            screen = std::make_unique<OffscreenUI>(app, sizes[size][0], sizes[size][1], size == 3 ? 2.0f : 1.0f);
            if (!screen->ok()) screen.reset();
        }
        const auto any_path = [&] { return paths[pick(paths.size())]; };
        const auto some_paths = [&] {
            std::vector<std::string> chosen;
            const std::size_t count = pick(4);
            for (std::size_t i = 0; i < count; ++i) chosen.push_back(any_path());
            return chosen;
        };
        const auto name_of = [](const std::string& path) { return path.empty() ? std::string("空的路徑") : file_part(path); };
        double idle_since = uptime_seconds();
        const auto check = [&] {
            const std::string problem = ptt_problem(rig.ptt->keys(), false);
            if (!problem.empty()) c.expect(false, label + "：" + problem + "。最近做的：" + trail());
            const double now = uptime_seconds();
            if (app.tx_phase != App::TxPhase::idle || app.ptt_testing) idle_since = now;
            else if (now - idle_since > 2.0 && rig.ptt->keys().size() % 2 != 0) c.expect(false, label + "：待機超過兩秒，PTT 還按著。最近做的：" + trail());
            if (!app.image_files.empty() && (app.image_index < 0 || app.image_index >= static_cast<int>(app.image_files.size())))
                c.expect(false, label + "：圖片序列的位置 " + std::to_string(app.image_index) + " 超出範圍（共 " + std::to_string(app.image_files.size()) + " 張）。最近做的：" + trail());
            if (!std::isfinite(app.tx_frame_progress) || !std::isfinite(app.tx_elapsed) || !std::isfinite(app.video_position))
                c.expect(false, label + "：顯示的進度不是數字。最近做的：" + trail());
        };
        const auto rest = [&](double seconds) {
            const double deadline = uptime_seconds() + seconds;
            do {
                if (screen) screen->frames(1);
                else demo::spin(&app, 0.004);
                check();
            } while (uptime_seconds() < deadline && c.failures().empty());
        };

        const double deadline = uptime_seconds() + round_seconds;
        while (uptime_seconds() < deadline && c.failures().empty()) {
            ++operations;
            const std::size_t what = pick(100);
            if (what < 16) {
                remember("按發射鈕");
                if (app.tx_phase == App::TxPhase::idle) ++transmissions;
                app.toggle_transmit();
            } else if (what < 20) {
                remember("開始發射");
                if (app.tx_phase == App::TxPhase::idle) ++transmissions;
                app.start_transmit(chance(0.3));
            } else if (what < 24) {
                remember("停止");
                app.stop_transmit();
            } else if (what < 27) {
                remember("立刻停止");
                app.abort_transmit();
            } else if (what < 32) {
                const int id = chance(0.2) ? static_cast<int>(pick(40)) - 5 : mode_ids[pick(mode_ids.size())];
                remember("選模式 " + std::to_string(id));
                app.choose_mode(id);
            } else if (what < 36) {
                remember("換縮放方式或畫布");
                if (chance(0.5)) app.settings.scale_mode = app.settings.scale_mode == ScaleMode::fill ? ScaleMode::fit : ScaleMode::fill;
                else {
                    app.settings.canvas_text = chance(0.3) ? std::string(pick(400), 'W') : chance(0.5) ? "BX4ACP 測試 テスト ñ" : "";
                    app.set_canvas_enabled(chance(0.6));
                }
            } else if (what < 42) {
                const std::size_t kind = pick(camera_ready ? 2 : 3);
                remember(kind == 0 ? "來源換成影片檔" : kind == 1 ? "來源換成圖片序列" : "來源換成鏡頭");
                app.set_source_kind(kind == 0 ? SourceKind::video : kind == 1 ? SourceKind::images : SourceKind::camera);
            } else if (what < 48) {
                const std::string path = any_path();
                remember("開影片檔「" + name_of(path) + "」");
                app.open_video(path, false);
            } else if (what < 53) {
                remember("影片播放／暫停或拖位置");
                if (chance(0.4)) app.toggle_video_playback();
                else app.scrub_video(chance(0.2) ? (chance(0.5) ? -50.0 : 1e7) : random.uniform() * 3.2, chance(0.5));
            } else if (what < 59) {
                const std::vector<std::string> chosen = chance(0.5) ? std::vector<std::string>{folder + "/images"} : some_paths();
                remember("選圖片序列（" + std::to_string(chosen.size()) + " 項）");
                app.open_images(chosen, false);
            } else if (what < 64) {
                remember("圖片序列換位置或循環");
                if (chance(0.3)) app.settings.loop_images = !app.settings.loop_images;
                else if (chance(0.2)) app.settings.loop_video = !app.settings.loop_video;
                else app.select_image(static_cast<int>(pick(12)) - 3);
            } else if (what < 68) {
                const std::vector<std::string> chosen = some_paths();
                remember("拖進 " + std::to_string(chosen.size()) + " 個檔案");
                app.open_dropped(chosen);
            } else if (what < 72) {
                const std::vector<std::string> chosen = chance(0.5) ? std::vector<std::string>{folder + "/recording.wav"} : some_paths();
                remember("解錄音檔（" + std::to_string(chosen.size()) + " 項）");
                app.decode_recordings(chosen);
            } else if (what < 75) {
                remember("停止解錄音檔或收掉結果");
                if (chance(0.5)) app.stop_recording_decode();
                else app.dismiss_recording_decode();
            } else if (what < 79) {
                remember("定時發射的開關或間隔");
                if (chance(0.6)) app.set_schedule_armed(!app.schedule_armed);
                else {
                    app.settings.schedule_interval_minutes = schedule::intervals()[pick(schedule::intervals().size())];
                    app.schedule_interval_changed();
                }
            } else if (what < 83) {
                // 時鐘跳動：往後跳到下一次定時發射前後、往回調、跳很遠（電腦睡了一覺）
                const std::size_t jump = pick(4);
                remember(jump == 0 ? "時鐘跳到定時發射的時刻" : jump == 1 ? "時鐘往回調" : jump == 2 ? "時鐘跳很遠" : "時鐘往前一點");
                if (jump == 0 && app.schedule_next_fire) fake_now += *app.schedule_next_fire - app.clock() - 0.05;
                else if (jump == 1) fake_now -= 3600.0 * static_cast<double>(1 + pick(30));
                else if (jump == 2) fake_now += 86400.0 * static_cast<double>(1 + pick(400));
                else fake_now += static_cast<double>(pick(120));
            } else if (what < 86) {
                remember("測試 PTT 或取消");
                if (chance(0.6)) app.test_ptt();
                else app.cancel_ptt_test();
            } else if (what < 89) {
                remember("裝置清單重新整理");
                if (chance(0.5)) app.refresh_devices();
                else app.devices_changed();
            } else if (what < 93) {
                remember("語音的開關、版面或來源");
                const std::size_t kind = pick(4);
                if (kind == 0) app.settings.voice_enabled = !app.settings.voice_enabled;
                else if (kind == 1) {
                    const auto layout = voice::kLayouts[pick(voice::kLayouts.size())];
                    if (voice_only(layout)) app.set_pure_voice_layout(layout);
                    else app.settings.voice_layout = layout;
                    app.select_pure_voice(voice_only(layout));
                }
                else if (kind == 2) app.settings.voice_source = app.settings.voice_source == VoiceSource::video ? VoiceSource::microphone : VoiceSource::video;
                else app.debug_speak(speech_like(0.2));
            } else if (what < 97) {
                remember("接收：交一段音訊進去");
                if (chance(0.15)) app.debug_begin_receiving();
                else if (chance(0.1)) app.debug_stop_receiving();
                std::vector<float> audio(pick(4800));
                const float bad[] = {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), 1e30f, 0.0f};
                const bool garbage = chance(0.3);
                for (float& x : audio) x = garbage ? bad[random.next() % 4] : static_cast<float>(random.gauss() * 0.05);
                app.debug_feed_input(std::move(audio));
            } else {
                remember("選一張收到的畫面、存影片的選取");
                if (!app.history.empty()) app.select(app.history[pick(app.history.size())]);
                app.selecting_video_frames = chance(0.5);
            }
            // 介面上亂點、亂打字
            if (screen && chance(0.5)) {
                const std::size_t kind = pick(10);
                ++clicks;
                if (kind < 5) {
                    const std::vector<std::string> ids = screen->ui().hit_ids();
                    if (!ids.empty()) {
                        const std::string id = ids[pick(ids.size())];
                        remember("點「" + id + "」");
                        if (id.find("transmit") != std::string::npos && app.tx_phase == App::TxPhase::idle) ++transmissions;
                        screen->click(id);
                    }
                } else if (kind < 7) {
                    const float x = static_cast<float>(random.uniform() * 2000.0 - 40.0), y = static_cast<float>(random.uniform() * 1300.0 - 40.0);
                    remember("點畫面上的 (" + std::to_string(static_cast<int>(x)) + ", " + std::to_string(static_cast<int>(y)) + ")");
                    screen->click(x, y);
                } else if (kind == 7) {
                    remember("打字");
                    screen->type_text(chance(0.5) ? "BX4ACP/P 7.171" : chance(0.5) ? "測試テスト ñ 🙂" : std::string(300, '9'));
                } else if (kind == 8) {
                    remember("按 Esc");
                    screen->press_escape();
                } else {
                    remember("捲動");
                    screen->scroll(static_cast<float>(random.uniform() * 20.0 - 10.0));
                }
            }
            check();
            // 兩件事之間隔多久：多半很短（連按），有時候長一點（讓畫面真的送出去）
            rest(chance(0.85) ? random.uniform() * 0.06 : chance(0.75) ? 0.2 + random.uniform() * 0.5 : 1.0 + random.uniform() * 1.2);
        }

        // 收場。一張要送很久的模式（HQ）不等它送完：改成立刻停止
        const ModeInfo* sending = modes::find(app.tx_mode_id);
        const double picture_seconds = sending != nullptr ? sending->picture_seconds(app.settings.hq_groups) : 10.0;
        std::size_t ending = pick(3);
        if (ending == 0 && picture_seconds > 5) ending = 1;
        if (ending == 2) {
            remember("直接關 app（" + std::string(phase_name(app.tx_phase)) + "）");
            app.shutdown();
            c.expect(ptt_problem(rig.ptt->keys()).empty(), label + "：關 app 回來的時候 PTT 的紀錄不對——" + ptt_problem(rig.ptt->keys()) + "。最近做的：" + trail());
        } else {
            remember(ending == 0 ? "收場：按停止" : "收場：立刻停止");
            app.set_schedule_armed(false);
            app.cancel_ptt_test();
            if (ending == 0) {
                app.stop_transmit();
                const double longest = 2 * picture_seconds + App::dead_air_seconds + 12;
                if (!rig.wait(longest, [&] { return app.tx_phase == App::TxPhase::idle; })) {
                    c.expect(false, label + "：按了停止，" + number(longest, 0) + " 秒了還沒有結束（停在「" + phase_name(app.tx_phase) + "」）。最近做的：" + trail());
                    app.abort_transmit();
                }
            } else {
                app.abort_transmit();
                app.stop_transmit();   // 還在準備中的話：取消
            }
            rig.wait(5, [&] { return app.tx_phase == App::TxPhase::idle && !app.ptt_testing && rig.ptt->keys().size() % 2 == 0; });
            c.expect(app.tx_phase == App::TxPhase::idle, label + "：收場之後不是待機，是「" + phase_name(app.tx_phase) + "」。最近做的：" + trail());
            c.expect(ptt_problem(rig.ptt->keys()).empty(), label + "：收場之後 PTT 的紀錄不對——" + ptt_problem(rig.ptt->keys()) + "。最近做的：" + trail());
        }
        guard.step(label + "：關掉這一輪的 app");
        screen.reset();
    }
    App::dead_air_seconds = normal_dead_air;
    i18n::use("zh-Hant");   // 亂點的時候可能換過介面的語言
    c.info("亂按 " + number(budget, 0) + " 秒、" + std::to_string(rounds) + " 輪（種子從 " + std::to_string(base_seed) + " 起）：做了 " + std::to_string(operations) + " 件事、在介面上點了 " + std::to_string(clicks) +
           " 下、開始發射 " + std::to_string(transmissions) + " 次，PTT 每次都有放開");
}

}  // namespace

int run(const Options& options) {
    // 暫存檔的目錄
    std::string work = options.work_directory;
    bool temporary = false;
    if (work.empty()) {
        std::error_code error;
        const std::filesystem::path base = std::filesystem::temp_directory_path(error);
        work = (error ? std::filesystem::path(".") : base).string() + "/nbtv-gui-selftest-" + std::to_string(static_cast<long long>(schedule::now()));
        temporary = true;
    }
    SDL_CreateDirectory(work.c_str());
    i18n::use("zh-Hant");

    const std::vector<Case> cases = {
        {"i18n", "五種語言的翻譯", test_i18n},
        {"settings", "設定檔的讀寫", [&work](Check& c) { test_settings(c, work); }},
        {"schedule", "定時發射的時刻", test_schedule},
        {"models", "模型與模式", test_models},
        {"hq-transmit", "HQ 模式的整張模擬音訊與漸進接收", test_hq_transmit},
        {"loopback", "每個模式的收發", test_loopback},
        {"channel", "短波多路徑衰落、頻率漂移與收發機失真的收訊", test_channel},
        {"fm", "FM 大畫面（模式 15）：畫面的大小跟著模式", [&work](Check& c) { test_large_picture(c, work); }},
        {"fm-pilotfree", "FM 無導頻的大畫面（模式 4 到 7）：模式表與選單、連續發射中換模式", test_pilot_free},
        {"fm-fast", "FM 無導頻的快速模式（模式 3、4）：預覽另外解、連續發射不能斷", test_fast_fm},
        {"scale", "來源畫面的縮放", test_scale},
        {"png", "圖片檔的讀寫", [&work](Check& c) { test_png(c, work); }},
        {"fonts", "系統的字型", test_fonts},
        {"canvas", "畫布的字", test_canvas},
        {"waterfall", "瀑布圖", test_waterfall},
        {"audio-output", "輸出佇列（模擬的裝置）", test_audio_output},
        {"net", "TCP 連線", test_net},
        {"rigctld", "rigctld 的 PTT", test_rigctld},
        {"cat-pulse", "設定裡測試 CAT PTT", test_cat_pulse},
        {"cat-control", "CAT 頻率與模式", test_cat_control},
        {"hamlib-parse", "Hamlib 的型號清單與參數", test_hamlib_parse},
        {"process", "啟動別的程式、看門的程序", [&options](Check& c) { test_process(c, options); }},
        {"hamlib-ptt", "用 Hamlib 的假電台按 PTT", [&options](Check& c) { test_hamlib_ptt(c, options); }},
        {"serial", "序列埠", test_serial},
        {"transmit", "發射的流程", test_transmit},
        {"transmit-canvas", "畫布的字跟著畫面送出去", test_transmit_canvas},
        {"transmit-abort", "立刻停止與取消", test_transmit_abort},
        {"transmit-failures", "PTT 失敗、輸出裝置不回應", test_transmit_failures},
        {"file-sources", "圖片與影片檔來源", [&work](Check& c) { test_file_sources(c, work); }},
        {"rx-muse", "Muse 收圖通知", [&work](Check& c) { test_muse(c, work); }},
        {"history", "最近收到、存圖片、存影片", [&work](Check& c) { test_history(c, work); }},
        {"sequence-stamp", "存成影片時在每一張的左上角印上訊雜比", [&work](Check& c) { test_video_stamp(c, work); }},
        {"schedule-run", "定時發射實際跑一次", [&work](Check& c) { test_schedule_run(c, work); }},
        {"images", "圖片序列：挑出圖片檔、照檔名排、照記載的方向轉正", [&work](Check& c) { test_image_files(c, work); }},
        {"images-transmit", "圖片序列：依序一張一張送、送完自動停止、沒送出去的下次再送", [&work](Check& c) { test_image_transmit(c, work); }},
        {"images-fm", "圖片序列與存影片印訊雜比：配上 192×144 的模式", [&work](Check& c) { test_large_image_sequence(c, work); }},
        {"ui-render", "介面：各語言、各面板、各種視窗大小", [&work](Check& c) { test_ui_render(c, work); }},
        {"ui-pictures", "介面：主畫面與預覽照原樣放大（96×72 與 192×144）", test_ui_pictures},
        {"ui-click", "介面：按鈕、選單、輸入框", test_ui_click},
        {"mcp-settings", "本機唯讀 MCP：圖片、呼號與通知設定", test_mcp_settings},
        {"setup-direct", "Icom 原生連線：登入、CI-V 與密碼保存", [&work](Check& c) { test_setup_direct(c, work); }},
        {"setup-network", "網路電台：連線、選擇音效與確認 CAT 模式", test_setup_network},
        {"setup-other", "其他型號：搜尋、拔插比對與部分裝置", test_setup_other},
        {"setup-wizard", "設定精靈：邀請、接線、音效卡與手動設定", test_setup_wizard},
        {"ui-no-models", "介面：找不到權重檔時要說清楚", test_ui_no_models},
        {"ui-scale", "介面：Windows 的顯示放大倍率與小螢幕（用滑鼠開選單、選模式、開設定）", test_ui_scale},
        {"ui-images", "介面：圖片序列的上一張、下一張、滑桿，從按鈕發射", [&work](Check& c) { test_ui_images(c, work); }},
        {"ui-transmit", "介面：從按鈕發射", test_ui_transmit},
        {"contact-tags", "CQ、QSY、73 逐幀發射與重新接收", test_contact_tags},
        {"voice", "同時送語音：發射、接收、開關", test_voice},
        {"video-voice", "影片 AAC 音軌經 RADE V2 發射與接收", [&work](Check& c) { test_video_voice(c, work); }},
        {"voice-switch", "影像和純語音快切、版本與發射互鎖", test_voice_switch},
        {"freedv-reporter", "FreeDV Reporter 通報設定與收發狀態", test_freedv_reporter},
        {"reporter-spots", "NBeeTV Spots 電台列表與雙擊調頻", test_reporter_spots},
        {"hamdv-spots", "HamDV 公開回報、雙擊調頻與同頻收訊", test_hamdv_spots},
        {"reporter-frequency", "FreeDV Reporter 自動讀取 CAT 頻率", test_reporter_frequency},
        {"ux-transition", "快捷鍵、Spots QRZ 右鍵、鏡頭鎖麥、LSB 提醒與新舊模型過渡期", [&work](Check& c) { test_ux_transition(c, work); }},
        {"picture-pause", "短波分頻 V2 發射中暫停與恢復影像", [&work](Check& c) { test_picture_pause(c, work); }},
        {"picture-pause-standard", "暫停影像切換標準 RADE V2 與自動跟隨接收", test_standard_picture_pause},
        {"picture-nora", "短波與 FM 的 NORA V2 影像分頻、麥克風暫停及影片音軌", test_picture_nora},
        {"voice-auto", "同時支援 RADE、NORA、Mondrian 與影像＋語音自動辨識", test_voice_auto},
        {"voice-only", "純語音 RADE、NORA、Mondrian 收發與錄音", [&work](Check& c) { test_voice_only(c, work); }},
        {"voice-source", "切到鏡頭或圖片序列時，語音來源換成麥克風", test_voice_source_switch},
        {"recordings", "解錄音檔：各種格式、畫面與語音、停止、解的時候不能發射", [&work](Check& c) { test_recordings(c, work); }},
        {"recordings-real", "真的錄音：經過 app 解與直接解，張數一樣（要給 NBTV_SELFTEST_RECORDINGS）", test_real_recordings},
        {"ui-recording", "介面：解碼錄音檔的按鈕與進度那一條", test_ui_recording},
        {"rx-threads", "接收：解畫面不擋瀑布圖、來不及時略過不堆積、停止不必等", test_receive_threads},
        {"sdl-audio", "SDL 的音訊裝置（假的驅動）", test_sdl_audio},
        {"extreme-images", "極端：發射中圖片檔不見了、讀圖卡住不回來", [&work](Check& c) { test_extreme_images(c, work); }},
        {"extreme-video", "極端：不是影片的東西當影片開、發射中亂拖影片、影片檔不見了", [&work](Check& c) { test_extreme_video(c, work); }},
        {"extreme-recordings", "極端：不是聲音的東西當錄音檔、錄音檔開檔卡住不回來", [&work](Check& c) { test_extreme_recordings(c, work); }},
        {"extreme-input", "極端：音訊輸入送來不是數字、無限大、大小很極端的一包一包", test_extreme_input},
        {"exit-stuck", "極端：收尾回不來的時候，行程在期限內自己結束", [&options, &work](Check& c) { test_exit_stuck(c, options, work); }},
        {"monkey", "極端：照亂數把能做的事亂按一通，PTT 每次都要放開", [&work](Check& c) { test_monkey(c, work); }},
    };

    int passed = 0, failed = 0, skipped = 0;
    bool matched = false;
    const double began = uptime_seconds();
    for (const Case& test : cases) {
        if (!options.only.empty() && options.only != test.name) continue;
        matched = true;
        Check check;
        const double start = uptime_seconds();
        test.body(check);
        MainQueue::shared().drain();
        const std::string label = std::string(test.name) + "（" + test.title + "）";
        const std::string seconds = number(uptime_seconds() - start, 1) + " 秒";
        if (!check.failures().empty()) {
            ++failed;
            log::line("[selftest] ✗ " + label + " " + seconds);
            for (const std::string& failure : check.failures()) log::line("[selftest]     失敗：" + failure);
        } else if (check.skipped()) {
            ++skipped;
            log::line("[selftest] － " + label + "：略過，" + *check.skipped());
        } else {
            ++passed;
            log::line("[selftest] ✓ " + label + " " + seconds);
        }
        for (const std::string& note : check.notes()) log::line("[selftest]     " + note);
    }
    if (!matched) {
        log::line("[selftest] 沒有叫做「" + options.only + "」的項目。有這些：");
        for (const Case& test : cases) log::line(std::string("[selftest]     ") + test.name + "　" + test.title);
        return 2;
    }
    if (temporary) {
        std::error_code error;
        std::filesystem::remove_all(std::filesystem::path(work), error);
    }
    log::line("[selftest] 通過 " + std::to_string(passed) + " 項，失敗 " + std::to_string(failed) + " 項，略過 " + std::to_string(skipped) + " 項，共 " + number(uptime_seconds() - began, 1) + " 秒");
    return failed == 0 ? 0 : 1;
}

}  // namespace nbtvgui::selftest
