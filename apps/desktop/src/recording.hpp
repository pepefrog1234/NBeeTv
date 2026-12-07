// 解錄音檔：把錄下來的空中訊號（電台 SD 卡裡的錄音、網路 SDR 錄的 WAV…）讀成 48 kHz 單聲道，一段一段交給接收端
// （流程見 App::decode_recordings）；解出來的語音照錄音的時間放好，可以存成 WAV。對應 macOS 版的 RecordingDecoder.swift。
#pragma once

#include <SDL3/SDL.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <map>
#include <span>
#include <optional>
#include <string>
#include <vector>

namespace nbtvgui {

class Process;

/// 一個錄音檔。WAV（PCM 8、16、24、32 位元與 32、64 位元浮點，取樣率與聲道數不拘）程式自己讀；
/// 其他聲音檔（FLAC、MP3、M4A、OGG、AIFF…）與自己讀不了的 WAV 交給 ffmpeg。好幾個聲道時合成一個。只在一條執行緒上用。
class RecordingReader {
public:
    /// 認得的聲音檔副檔名（小寫）。
    static const std::vector<std::string>& extensions();
    /// 這個檔案是不是聲音檔（只看副檔名，不開檔）。
    static bool is_recording(const std::string& path);
    /// 使用者選的（或拖進來的）東西 → 要解的錄音檔：資料夾換成它裡面那一層的聲音檔，照檔名排（數字照大小），同一個只算一次。
    static std::vector<std::string> files(const std::vector<std::string>& selection);
    /// 檔名裡記著的錄音開始時刻（1970 年起的秒數）：電台 SD 卡的「20261127_113349.wav」（年月日_時分秒，當地時間），
    /// 或網路 SDR（KiwiSDR）的「…_2026-11-25T12_48_26Z_…」（UTC）。檔名裡沒有（或不是合理的日期）時是空的。
    static std::optional<double> start_time_from_name(const std::string& name);

    RecordingReader();
    ~RecordingReader();
    RecordingReader(const RecordingReader&) = delete;
    RecordingReader& operator=(const RecordingReader&) = delete;

    /// 開檔（用 ffmpeg 時會先問它錄音多長，要一點時間：不要在主執行緒上呼叫）。失敗時回傳 false，error 是給使用者看的原因。
    bool open(const std::string& path, std::string* error);
    /// 下一段音訊（48 kHz 單聲道，大約 0.25 秒；偶爾是空的）。讀完了回傳 false；讀到一半出錯也是 false，error 有原因。
    bool next(std::vector<float>& out, std::string* error);
    /// 錄音的長度（秒；不知道是 0）、原本的取樣率與聲道數（交給 ffmpeg 讀的不知道，是 0）
    double duration() const { return duration_; }
    int sample_rate() const { return rate_; }
    int channels() const { return channels_; }
    /// 讀到哪裡了（0–1；不知道長度時是 0）
    double progress() const;
    bool through_ffmpeg() const { return process_ != nullptr; }

    /// 測試用：有設定時，open 一開始先呼叫它（在讀檔的那條執行緒上）。用來重現「開檔卡在系統裡不回來」
    /// （檔案放在斷線的網路磁碟上）：這段時間 app 不可以跟著卡住，按停止要結束得了。
    static std::function<void(const std::string& path)> debug_before_open;

private:
    bool open_wav(const std::string& path, std::string* error);
    bool open_ffmpeg(const std::string& path, std::string* error);
    bool read_wav(std::vector<float>& mono, std::string* error);
    bool read_ffmpeg(std::vector<float>& mono, std::string* error);
    void close();

    SDL_IOStream* file_ = nullptr;
    std::unique_ptr<Process> process_;
    SDL_AudioStream* resampler_ = nullptr;   // 原本不是 48 kHz 時：轉成 48 kHz
    int format_ = 0;                         // 1：整數 PCM、3：浮點
    int bits_ = 0;
    int channels_ = 0;
    int rate_ = 0;
    std::int64_t frames_total_ = 0;          // WAV 裡一共幾格（每格每個聲道各一個取樣）
    std::int64_t frames_read_ = 0;
    std::int64_t samples_out_ = 0;           // 已經交出去幾個（48 kHz）
    double duration_ = 0;
    bool ended_ = false;
    std::vector<std::uint8_t> raw_;
    std::vector<float> mono_;
    std::vector<std::uint8_t> carry_;        // ffmpeg：還不滿一個取樣的那幾個位元組
};

// Each archive has a private temporary directory. Pages and exports may outlive the receiver session.
class SpeechDirectory {
public:
    SpeechDirectory();
    ~SpeechDirectory();
    SpeechDirectory(const SpeechDirectory&) = delete;
    SpeechDirectory& operator=(const SpeechDirectory&) = delete;
    std::string file(const std::string& name) const;
private:
    std::string path_;
};

class SpeechPage;
struct SpeechWindow {
    std::int64_t start = 0, count = 0;  // 16 kHz receiver clock
    std::vector<std::shared_ptr<SpeechPage>> pages;
    bool has_audio(std::int64_t samples) const;
    // Fill the entire buffer; gaps and samples outside this window are silent.
    bool read(std::int64_t offset, std::span<std::int16_t> pcm_le) const;
};

/// Only the receiver writes. History keeps references to its pictures' pages; a live
/// receiver drops older pages while an imported recording retains its whole WAV.
class SpeechTrack {
public:
    static constexpr int kRate = 16000;
    explicit SpeechTrack(bool keep_all = true) : keep_all_(keep_all) {}
    ~SpeechTrack();
    void finish();
    void advance(std::int64_t radio_end);
    void append(const std::vector<float>& decoded, std::int64_t input_end, int delay);
    void end_of_speech() { previous_end_.reset(); }
    double seconds() const { return static_cast<double>(spoken_) / kRate; }
    std::int64_t spoken_end() const { return end_; }
    SpeechWindow window(double start_seconds, double seconds);
    bool write_wav(const std::string& path, std::string* error) const;

private:
    std::shared_ptr<SpeechPage> page(std::int64_t index);
    std::shared_ptr<SpeechDirectory> directory_;
    std::map<std::int64_t, std::shared_ptr<SpeechPage>> pages_;
    std::shared_ptr<SpeechPage> writing_;
    bool keep_all_;
    std::optional<std::int64_t> previous_end_;
    std::int64_t spoken_ = 0, end_ = 0;
};

}  // namespace nbtvgui
