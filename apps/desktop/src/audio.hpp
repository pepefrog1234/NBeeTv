// 音訊裝置（SDL3）：列出裝置、從指定的裝置收音、把排好的取樣送到指定的裝置。對應 macOS 版的 AudioDevices.swift 與 AudioIO.swift。
// 和核心之間一律是 48 kHz、單聲道、float；裝置自己的格式與取樣率由 SDL 轉換。
#pragma once

#include <SDL3/SDL.h>
#include "signal_recorder.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace nbtvgui {

struct AudioDevice {
    std::string name;
    SDL_AudioDeviceID id = 0;   // 只在這一次列出來的結果裡有效；設定裡記的是名稱
};

/// 系統上的音訊裝置。要先 SDL_InitSubSystem(SDL_INIT_AUDIO)。
std::vector<AudioDevice> audio_inputs();
std::vector<AudioDevice> audio_outputs();

/// 設定裡記的那個裝置。name 是空字串表示用系統預設的；指定的名稱現在不在（被拔掉了）時回傳空的，
/// 不會改用別的裝置——發射的聲音送錯地方比送不出去糟。
std::optional<AudioDevice> resolve_audio_device(const std::string& name, bool input);

/// 設定裡記的那個裝置，現在是系統上的哪一個（它的名稱）。name 是空字串（系統預設）時，是系統「現在」的預設裝置：
/// 預設裝置隨時會換（插上電台的 USB 音效、使用者在系統裡改），所以每次要用都重新問，不要記著。問不到時回傳空字串。
std::string physical_audio_device_name(const std::string& name, bool input);

/// 設定裡的兩個裝置（空字串＝系統預設）現在是不是系統上的同一個。只比設定裡的名稱不夠：
/// 一邊選「系統預設」、另一邊指名的正好就是系統預設的那一個時，名稱不一樣，聲音卻從同一個裝置出去。
/// 問不到系統預設的是哪一個時當作是同一個（寧可不播，也不要把聲音送錯地方）。
bool same_audio_device(const std::string& a, const std::string& b, bool input);

/// 系統預設的裝置現在是清單裡的哪一個（開它的話，之後系統預設換了也不會跟著換）；找不到時回傳空的。
std::optional<AudioDevice> current_default_audio_device(bool input);

/// 從一個輸入裝置收音。多聲道的裝置只取第一個聲道。
class AudioInput {
public:
    ~AudioInput();

    /// 收到的取樣（48 kHz）。在 SDL 的音訊執行緒上呼叫，不要在裡面做花時間的事。開始之前設定好。
    std::function<void(std::vector<float>)> on_samples;

    bool start(SDL_AudioDeviceID device, std::string* error);
    void stop();
    bool running() const { return stream_ != nullptr; }

private:
    static void SDLCALL callback(void* userdata, SDL_AudioStream* stream, int additional_amount, int total_amount);
    SDL_AudioStream* stream_ = nullptr;
    int channels_ = 1;
    std::vector<float> scratch_;
};

/// 發射用的輸出：外面把取樣排進佇列（enqueue），裝置來取多少就給多少；佇列空了給靜音。
/// 「位置」都是從這一次 start 算起、排進佇列的第幾個取樣。
class AudioOutput {
public:
    explicit AudioOutput(double queue_seconds);
    ~AudioOutput();

    /// 輸出音量（線性的倍數），隨時可以改，下一批取樣就生效。
    nbtv_signal_recorder* signal_recorder = nullptr; // configured before start; owned by the engine
    std::atomic<float> gain{1.0f};

    // 測試用：不開音訊裝置，改由一條執行緒照實際的時間把取樣取走。取走的取樣交給 simulated_sink（在那條執行緒上呼叫）。
    // simulated_stall_after：取了這麼多秒之後就不再取，用來重現輸出裝置在發射中沒有回應。
    bool simulated = false;
    std::function<void(const std::vector<float>&)> simulated_sink;
    std::optional<double> simulated_stall_after;

    /// 佇列裡至少有這麼多個取樣才開始播（剛開始、或中途空掉之後）；0 是有多少播多少。
    /// 一小段一小段送來的即時聲音（解出來的語音）用它先墊一點，才不會斷斷續續。要在 start 之前設定。
    std::size_t start_level = 0;

    // 語音＋畫面：語音那一半另外排一條佇列，播放時一個取樣一個取樣加到主佇列的那一半上。
    // 畫面可以提早好幾秒排好，語音到要送的那一刻才編得出來，所以兩者不能排在同一條佇列裡。
    /// 語音的佇列墊到這麼多個取樣才開始加（語音是一段一段編出來的）；中途空掉之後也一樣。要在 start 之前設定。
    std::size_t voice_start_level = 0;
    /// 語音的佇列中途空掉（電腦一時忙不過來，語音還沒編出來）之後，要等到停的長度是這麼多個取樣的整數倍才接回去；
    /// 0 是墊夠了就接。發射端設為整個數據幀的長度（voice::gap_samples），讓短暫的停頓保留接收端的幀邊界。要在 start 之前設定。
    std::size_t voice_gap_step = 0;
    /// 發射中切換語音模式時，在同一把鎖下更新幀長與起播門檻。
    void set_voice_timing(std::size_t step, std::size_t threshold);
    /// 語音中途停下來、後來又接回去的次數（除錯用）。
    int voice_gaps() const;
    std::int64_t voice_played_samples() const;
    /// 模擬輸出已播過語音，並在等待下一段時播出了靜音。
    bool simulated_voice_starved() const;
    /// 把實際交給裝置的取樣（兩半加起來、還沒乘輸出音量）留一份，給發射時的頻譜顯示用（take_rendered）。要在 start 之前設定。
    bool keep_rendered = false;
    /// 把語音那一半排進它自己的佇列；放不下的部分丟掉（語音晚了就不送，不能愈積愈多）。
    void enqueue_voice(const float* samples, std::size_t count);
    /// 切換語音頻帶時，完整排入前段尾巴並在同一把鎖下記下它的結束位置。
    std::int64_t enqueue_voice_boundary(const std::vector<float>& tail);
    /// 麥克風已停止。把編解碼器最後的語音與結束標記完整排入輸出，並保留裝置緩衝的時間。
    void finish_voice(const std::vector<float>& tail);
    /// 語音的佇列裡還有幾個取樣沒有播。
    std::int64_t voice_queued_samples() const;
    /// 取出從上次到現在實際交給裝置的取樣（keep_rendered 打開時才有）。
    std::vector<float> take_rendered();

    /// 開始輸出：佇列與計數都清掉。simulated 時 device 不用。
    bool start(SDL_AudioDeviceID device, std::string* error);
    void stop();
    bool running() const { return stream_ != nullptr || simulating_.load(); }

    /// 排進佇列。放不下時回傳 false（什麼都沒排）。
    bool enqueue(const float* samples, std::size_t count);
    bool enqueue(const std::vector<float>& samples) { return enqueue(samples.data(), samples.size()); }
    /// 截斷畫面佇列，可選擇淡出截點前的取樣。已播超過淡出起點時不動，語音佇列不受影響。
    bool discard_queued(std::int64_t from, int fade = 0);

    std::int64_t played_samples() const;    // 佇列裡的取樣已經被裝置取走幾個
    std::int64_t queued_samples() const;    // 還排著幾個
    std::int64_t rendered_frames() const;   // 裝置總共來取了幾格（含靜音）；不再增加就表示裝置沒有回應了
    std::int64_t silent_frames() const;     // 其中有幾格是佇列空了補的靜音
    int underruns() const;                  // 佇列從有東西變成空的次數

private:
    static void SDLCALL callback(void* userdata, SDL_AudioStream* stream, int additional_amount, int total_amount);
    /// 取 count 個取樣到 out（乘上音量）；不夠的補靜音。
    void render(float* out, std::size_t count);
    void reset();

    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::vector<float> ring_;
    std::int64_t enqueued_ = 0;
    std::int64_t played_ = 0;
    std::int64_t rendered_ = 0;
    std::int64_t silent_ = 0;
    int underruns_ = 0;
    bool flowing_ = false;            // 主佇列已經墊夠、正在播
    std::size_t waited_ = 0;          // 佇列裡有東西、但還沒墊夠，已經等了幾個取樣
    std::deque<float> voice_;         // 語音那一半
    bool voice_flowing_ = false;
    bool voice_finished_ = false;     // 已排入最後一批取樣，送完就不會再有下一段
    std::size_t voice_waited_ = 0;
    bool voice_begun_ = false;        // 這一次（start 之後）語音開始送過了
    std::size_t voice_gap_ = 0;       // 語音停下來到現在幾個取樣了
    std::int64_t voice_played_ = 0;
    int voice_gaps_ = 0;
    std::vector<float> rendered_tap_; // keep_rendered：交給裝置的取樣
    SDL_AudioStream* stream_ = nullptr;
    std::vector<float> scratch_;
    std::thread simulator_;
    std::atomic<bool> simulating_{false};
};

}  // namespace nbtvgui
