// 同時送語音（實驗性）：一邊送畫面，一邊送即時的語音。對應 macOS 版的 Voice.swift。
//   標準、窄  給 FM 用的模式。通道的音訊頻帶切成兩段，語音在低的一段（360–1220 Hz），畫面放慢之後搬到高的一段（1335 Hz 起）。
//             語音可選 RADE V2 或窄頻 NORA V2。
//   短波分頻 V2   給短波模式 8–14 使用窄版面的頻帶，畫面放慢 1.8 倍。
// 以前另有短波的「疊加 V1／V2」（RADE 的語音直接加在畫面的頻帶上），2026-12 拿掉了：實測效果不好。
// 舊設定檔裡的 overlay、overlay-v2 讀成短波分頻 V2；核心與命令列工具 nbtv-duplex 還留著那兩種版面。
// 編解碼器在核心之外的 voice 模組；建置時沒有把它編進來的話，voice::available() 是 false，介面上不會出現這個功能。
// 合成與分離由核心做（nbtv.h 的 nbtv_duplex_*）。
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "audio.hpp"
#include "core_bridge.hpp"
#include "nbtv/pause.h"
#include "nbtv/voice.h"
#include "tasks.hpp"

struct nbtv_duplex_tx;
struct nbtv_duplex_rx;

namespace nbtvgui {

enum class VoiceSource { microphone, video };
/// 接收選擇與發射版面分開儲存。影像沿用原有的分頻通話與暫停跟隨。
enum class ReceiveMode { automatic, image, voice_v1, voice_v2, nora_v1, nora_v2, mondrian };

namespace voice {
inline constexpr std::array kReceiveModes{ReceiveMode::automatic, ReceiveMode::image, ReceiveMode::voice_v1, ReceiveMode::voice_v2,
                                          ReceiveMode::nora_v1, ReceiveMode::nora_v2, ReceiveMode::mondrian};
constexpr VoiceLayout receive_layout(ReceiveMode mode) {
    if (mode == ReceiveMode::voice_v1) return VoiceLayout::voice_only_v1;
    if (mode == ReceiveMode::voice_v2) return VoiceLayout::voice_only_v2;
    if (mode == ReceiveMode::nora_v1) return VoiceLayout::nora_v1;
    if (mode == ReceiveMode::nora_v2) return VoiceLayout::nora_v2;
    if (mode == ReceiveMode::mondrian) return VoiceLayout::mondrian;
    return VoiceLayout::standard;
}
const char* receive_key(ReceiveMode mode);
std::string receive_title(ReceiveMode mode);
/// 這份程式有沒有把語音的編解碼器編進來
bool available();
/// 編解碼器的名稱與版本，例如「FreeDV RADE V1 + V2 (rade_c 28d4483)」
std::string codec_name();
/// 依選單的順序。
inline constexpr std::array kLayouts{VoiceLayout::standard, VoiceLayout::narrow, VoiceLayout::hf_split_v2,
                                     VoiceLayout::standard_nora_v2, VoiceLayout::narrow_nora_v2, VoiceLayout::hf_split_nora_v2,
                                     VoiceLayout::voice_only_v1, VoiceLayout::voice_only_v2,
                                     VoiceLayout::nora_v1, VoiceLayout::nora_v2, VoiceLayout::mondrian};
const char* layout_key(VoiceLayout layout);
/// 設定檔裡的值 → 版面。已經拿掉的短波疊加（overlay、overlay-v2）讀成短波分頻 V2，不認得的讀成標準。
VoiceLayout layout_from_key(std::string_view key);
/// 介面上的名稱（標準、窄、短波分頻 V2）
std::string layout_title(VoiceLayout layout);
/// 此版面適用的發射模式。短波分頻 V2 適用短波模式 8–14，標準與窄適用 FM 的模式。
bool supports(const ModeInfo* mode, VoiceLayout layout);
VoiceLayout picture_layout(const ModeInfo* mode, VoiceLayout preferred);
/// 一幀在空中的時間是原來的幾倍
double slow_factor(VoiceLayout layout);
/// 放慢最多的那一種是幾倍（輸出佇列照它配置）
double slowest_factor(const ModeInfo& mode);
/// 語音的佇列中途空掉之後，輸出要等到停的長度是這麼多個取樣（48 kHz）的整數倍才接回去，對方的接收端才不必重新同步
/// （見 AudioOutput::voice_gap_step）。RADE V2 是一個數據幀（1920 個，40 毫秒）；沒有編解碼器時是 0。
int gap_samples(VoiceLayout layout);
/// 對應 nbtv_pause_tx_set_mode 的語音模式代號。
int pause_mode(VoiceLayout layout);
/// 語音在空中的名目頻率範圍（Hz）。
double voice_low_hz(VoiceLayout layout);
double voice_high_hz(VoiceLayout layout);
std::string voice_band_text(VoiceLayout layout);
/// 語音排進輸出佇列之後，墊到這麼多才開始送。語音是一段一段編出來的：RADE V2 每段 40 毫秒（墊三段）
inline constexpr double kStartSeconds = 0.12;
/// 和語音一起送時，結尾留這麼久的靜音：語音的「結束」標記要在放開 PTT 之前送完。
/// 要放得下墊著的那些、最後不滿一段補滿的、和標記本身（RADE V2 是 120 毫秒）
inline constexpr double kEndSeconds = 0.45;
/// NORA V2 結束時還需送完交錯器殘留的語音和結束標記。
constexpr double end_seconds(std::optional<VoiceLayout> layout) {
    return layout && (split_nora(*layout) || *layout == VoiceLayout::nora_v2) ? 1.2 : kEndSeconds;
}
/// 喇叭那一頭：解出來的語音墊到這麼多才開始播，積到上限就先不排新的（兩邊音效卡的快慢不會剛好一樣）
inline constexpr double kSpeakerStartSeconds = 0.15;
inline constexpr double kSpeakerLimitSeconds = 0.8;
}  // namespace voice

/// 發射端：麥克風的語音（48 kHz）→「語音那一半」的音訊（48 kHz，已經放到語音該在的頻段、照比例調好音量），
/// 播放時一個取樣一個取樣加到畫面那一半上（AudioOutput::enqueue_voice）。只能在同一條執行緒上用。
class VoiceSender {
public:
    /// 編解碼器開不起來時回傳空的。
    static std::unique_ptr<VoiceSender> create(VoiceLayout layout, int mode_id, VoiceSource source);
    ~VoiceSender();
    VoiceSender(const VoiceSender&) = delete;
    VoiceSender& operator=(const VoiceSender&) = delete;

    /// 推入語音，回傳新編好的音訊與輸入電平。影片量編碼器保護後的峰值，麥克風量來源的均方根。
    std::vector<float> process(const float* speech, int count, double& input_level_db);
    /// 這一次發射的語音結束：送出剩下的，加上「結束」的標記（對方的接收端看到它就知道講完了），並把濾波器裡的尾巴擠出來。
    std::vector<float> finish();

private:
    VoiceSender(nbtv_voice_tx* encoder, nbtv_duplex_tx* mixer, VoiceSource source);
    std::vector<float> drain();
    std::vector<float> take();
    nbtv_voice_tx* encoder_;
    nbtv_duplex_tx* mixer_;
    VoiceSource source_;
    std::vector<float> iq_;
};

/// 接收端：電台收到的音訊（48 kHz）→ 分出語音那一段 → 解出語音（48 kHz）。只能在同一條執行緒上用。
class VoiceReceiver {
public:
    static std::unique_ptr<VoiceReceiver> create(ReceiveMode mode);
    static std::unique_ptr<VoiceReceiver> create(VoiceLayout layout, bool follow_pause = false);
    ~VoiceReceiver();
    VoiceReceiver(const VoiceReceiver&) = delete;
    VoiceReceiver& operator=(const VoiceReceiver&) = delete;

    VoiceLayout layout() const { return layout_; }
    /// 影像接收時自動跟隨到標準 V2 的語音頻帶。
    bool standard() const;
    /// 回到剛建立的狀態（重新開始接收時）。
    void reset();
    /// 推入收到的音訊，回傳解出來的語音（沒有同步到語音的訊號時是空的）。
    std::vector<float> process(const float* samples, int count);

    struct Status {
        bool synced = false;   // 目前是不是同步到語音的訊號
        double snr_db = 0;     // 訊雜比的估計
        int overs_ended = 0;   // 到目前為止收到幾次「結束」的標記
    };
    Status status() const;
    nbtv_voice_tuning tuning() const;
    /// 影像接收的通報訊號可來自另一個頻帶，和喇叭有沒有播放分開判定。
    struct Report {
        VoiceLayout layout;
        double snr_db;
        std::string callsign{};
    };
    std::optional<Report> report() const;
    std::optional<Report> ending_report() const;

private:
    VoiceReceiver(VoiceLayout layout, nbtv_duplex_rx* splitter, nbtv_voice_rx* decoder, nbtv_voice_follow_rx* follower);
    VoiceLayout layout_;
    nbtv_duplex_rx* splitter_;
    nbtv_voice_rx* decoder_;
    nbtv_voice_follow_rx* follower_;
    std::vector<float> iq_;
    std::vector<float> speech_;
};

/// 以 48 kHz 電台輸入取樣計時。純語音同步也可用來排除假畫面，但不計入圖片的語音訊雜比。
class VoiceSnrHistory {
public:
    enum class Band { pure, split_rade, split_nora };
    void reset(std::int64_t start) { intervals_.clear(); input_ = start; }
    void append(int samples, VoiceReceiver::Status status, Band band = Band::split_rade);
    std::optional<double> average(std::int64_t first, std::int64_t end, bool* nora = nullptr) const;
    bool mostly_synced(std::int64_t first, std::int64_t end) const;
    void trim();
private:
    struct Interval { std::int64_t first, end; double db; Band band; };
    struct Observation { std::int64_t samples = 0; double sum = 0; Band band = Band::pure; };
    Observation observe(std::int64_t first, std::int64_t end, bool split_only) const;
    std::deque<Interval> intervals_;
    std::int64_t input_ = 0;
};

/// 語音發射調變波形的一格（每格 320 個 48 kHz 取樣 ≈ 6.67 ms，240 格 ≈ 1.6 秒）。
struct TxWaveformBin {
    float low = 0;
    float high = 0;
    float rms = 0;
};

class TxWaveformBuffer {
public:
    static constexpr std::size_t kBins = 240;
    static constexpr int kSamplesPerBin = 320;

    void reset();
    void push(const float* samples, std::size_t count);
    std::uint64_t version() const { return version_; }
    const std::deque<TxWaveformBin>& bins() const { return bins_; }

private:
    std::deque<TxWaveformBin> bins_;
    std::uint64_t version_ = 0;
    float cur_low_ = 0;
    float cur_high_ = 0;
    double cur_energy_ = 0;
    int cur_count_ = 0;
};

/// 發射時語音走的那一條路：麥克風 → 編碼 → 排進輸出的語音佇列。編碼在自己的執行緒上做。
class VoiceTransmitPath {
public:
    VoiceTransmitPath();
    ~VoiceTransmitPath();

    /// 最近一次送入的電平（dBFS）：影片為編碼輸入峰值，麥克風為來源均方根，靜音時為 −120。
    double level_db() const { return level_.load(); }
    std::uint64_t waveform_version() const;
    std::vector<TxWaveformBin> waveform_snapshot(std::uint64_t& version) const;

    /// 開始。microphone 是空的時不開任何裝置（測試用：語音由 speak 給）。開不了時回傳 false，這條路不會啟動。
    /// output 要活到 stop 之後。
    bool start(VoiceLayout layout, int mode_id, VoiceSource source, std::optional<SDL_AudioDeviceID> microphone, AudioOutput* output,
               std::string* error, bool switch_on_pause = true);
    bool is_hot_switch_active() const;
    /// 麥克風繼續開著。在語音工作佇列上熱切換至指定模式（NBTV_PAUSE_MODE_*），回傳舊模式最後一個取樣的結束位置。
    std::optional<std::int64_t> switch_mode(int mode);
    /// 麥克風繼續開著。在語音工作佇列上換頻帶，回傳舊頻帶最後一個取樣的結束位置。
    std::optional<std::int64_t> switch_band(bool standard);
    /// 發射中從影片音軌熱切到麥克風時，先送完影片音軌的結束標記並回傳佇列結束位置。
    std::optional<std::int64_t> finish_movie_for_hot_switch();
    /// 測試用：當成麥克風收到了這一段語音（48 kHz）。
    void speak(std::vector<float> samples);
    /// 這一次發射快結束了：不再收麥克風，把剩下的語音與「結束」的標記排進去。
    void finish();
    /// 立刻停下來（發射結束或中止）。
    void stop();

private:
    void feed(const std::vector<float>& samples);
    void reset_metrics();
    std::vector<float> take_pause_audio();

    AudioInput microphone_;
    std::atomic<double> level_{-120.0};
    mutable std::mutex waveform_mutex_;
    TxWaveformBuffer waveform_;
    // 以下只在 worker_ 上讀寫
    std::unique_ptr<VoiceSender> sender_;
    std::unique_ptr<nbtv_pause_tx, decltype(&nbtv_pause_tx_destroy)> pause_tx_{nullptr, nbtv_pause_tx_destroy};
    AudioOutput* output_ = nullptr;
    bool active_ = false;
    Worker worker_;   // 宣告在最後：解構時最先結束
};

}  // namespace nbtvgui
