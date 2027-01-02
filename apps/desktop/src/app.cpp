#include "app.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>

#include "i18n.hpp"
#include "net.hpp"
#include "nbtv/voice.h"
#include "png.hpp"
#include "process.hpp"
#include "recording.hpp"
#include "voice.hpp"

namespace nbtvgui {

std::function<void(const std::string&)> App::trace;
std::function<bool(const std::string&)> App::open_external_url = [](const std::string& url) { return SDL_OpenURL(url.c_str()); };
double App::output_stall_seconds = 3.0;
double App::dead_air_seconds = 10.0;
double App::schedule_margin_seconds = 5.0;
double App::still_schedule_seconds = 30.0;

namespace {

void note(const std::string& text) {
    if (App::trace) App::trace(text);
}

std::string base_name(const std::string& path) {
    const std::size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string trim(const std::string& text) {
    std::size_t first = 0, last = text.size();
    while (first < last && (text[first] == ' ' || text[first] == '\t' || text[first] == '\n' || text[first] == '\r')) ++first;
    while (last > first && (text[last - 1] == ' ' || text[last - 1] == '\t' || text[last - 1] == '\n' || text[last - 1] == '\r')) --last;
    return text.substr(first, last - first);
}

std::string slashes_to_dashes(std::string text) {
    std::replace(text.begin(), text.end(), '/', '-');
    return text;
}

}  // namespace

// ---------------------------------------------------------------- 音訊裝置與核心之間的橋樑（macOS 版的 RadioEngine）
//
// 收到的音訊由音訊的執行緒交給兩條執行緒各做各的，都不在音訊的執行緒、也不在主執行緒上做：
//   spectrum  算瀑布圖的頻譜。很快，所以瀑布圖一直在動；
//   rx        核心的接收機：同步、解調，一幀收完時解一張畫面。解畫面是最花時間的一步
//             （核心會另外用幾條執行緒一起算），慢的電腦上可能要幾百毫秒，這段時間不可以擋到別的事。
// 發射機只在 App 的 tx_worker_ 上使用。
//
// 來不及的時候：解一張畫面的時間比一幀還長的話（例如每張 0.67 秒的模式 14 配上很慢的電腦），還沒處理的音訊會愈積愈多，
// 畫面愈來愈晚出來。所以積超過 kSkipAbove 秒就請接收機先不解畫面（幀照樣收，只少畫面），消化到 kResumeBelow 秒以下再恢復：
// 少幾張畫面，但出來的畫面不會晚超過解一張的時間，同步也不會斷。
//
// 主執行緒不等這兩條執行緒（從前開始、停止接收時會等它們把排著的工作做完，積多了視窗就跟著停住）：
// 每一段音訊帶著「第幾次接收」的編號，停止或重新開始之後，先前排著的一看編號不對就丟掉。

struct App::Engine {
    /// 輸出佇列要放得下開頭的靜音、一整張，再加上提早排進去的下一張；照最長的模式算，至少 14 秒。
    static double queue_seconds() {
        double longest = 6;
        for (const ModeInfo& mode : modes::all()) {
            const double slow = voice::available() ? voice::slowest_factor(mode) : 1.0;
            longest = std::max(longest, mode.picture_seconds(11) * slow);
        }
        return std::max(14.0, 2 * longest + 2);
    }

    static constexpr double kSkipAbove = 1.0;
    static constexpr double kResumeBelow = 0.2;
    /// 音訊每十幾毫秒進來一段，但介面不需要更新得那麼勤：攢到這麼久才交一次；解出新的一幀時立刻交。
    static constexpr double kDeliveryInterval = 0.08;

    using Recorder = std::unique_ptr<nbtv_signal_recorder, decltype(&nbtv_signal_destroy)>;
    Recorder rx_recorder{nbtv_signal_create(), nbtv_signal_destroy};
    Recorder tx_recorder{nbtv_signal_create(), nbtv_signal_destroy};
    AudioOutput output{queue_seconds()};
    /// 接收解出的語音從這裡播。語音是一小段一小段解出來的，先墊一點才開始播。
    AudioOutput speaker{2.0};
    /// 喇叭開著嗎（主執行緒寫，rx 那條執行緒讀）
    std::atomic<bool> speaker_on{false};
    /// 發射時語音走的那一條路（麥克風 → 編碼 → output 的語音佇列）。宣告在 output 後面：比它先解構
    VoiceTransmitPath voice_path;
    AudioInput input;
    // 窄版 FM 與短波分頻共用 1.8 倍的空中波形，兩種語音共用相同的畫面接收路徑。
    struct PicturePath {
        CoreReceiver receiver;
        double factor = 1;
        std::int64_t last_header = -1;
        int last_mode = -1;
        double last_offset = 0;
    };
    std::array<PicturePath, 3> picture_paths;  // 原速、FM 標準、FM 窄／短波分頻
    ReceiveMode receive_mode = ReceiveMode::automatic;  // receiver worker only
    int reception_revision = 0;
    std::int64_t picture_origin = 0; // RF input samples when the picture receivers were reset
    std::unique_ptr<VoiceReceiver> voice_receiver;
    bool previous_split_nora = false;
    VoiceSnrHistory voice_snr;
    struct SeenHeader { std::int64_t start; double factor; int mode, sequence; std::string call; };
    std::deque<SeenHeader> recent_headers;
    CoreSpectrum spectrum;       // 只在 spectrum 這條執行緒上使用
    CoreTransmitter transmitter;
    /// 開始接收了幾次（主執行緒上讀寫）。
    int generation = 0;
    /// 接收的更新、發射監看的頻譜列：在上面兩條執行緒上呼叫，由 App 轉回主執行緒。
    std::function<void(RxUpdate)> on_rx_update;
    std::function<void(std::vector<std::array<float, kSpectrumBins>>)> on_monitor_rows;

    /// 現在這一次接收的編號；沒有在接收時是 0。
    std::atomic<int> active{0};
    /// 交給 rx、還沒處理的取樣數。
    std::atomic<std::int64_t> rx_waiting{0};
    /// 接收機最近一次回報是不是同步中（瀑布圖的參考位準要不要跟著動，看的是這個）。
    std::atomic<bool> rx_synced{false};
    /// 測試用：test_hold 開著的時候，rx 每解出一張畫面就停在那裡（test_held 變成 true），直到關掉為止——
    /// 等於一台解一張畫面要很久的電腦，而且要停多久由測試決定，不靠計時。和真的解碼一樣，停止或重新開始接收也打斷不了它。
    std::atomic<bool> test_hold{false};
    std::atomic<bool> test_held{false};

    // 以下只在 rx 這條執行緒上讀寫
    RxUpdate rx_pending;         // 還沒交給介面的狀態與幀
    double rx_delivered = 0;
    bool skipping = false;       // 現在是不是請接收機先不解畫面
    std::int64_t rx_input = 0;   // 這一次接收交進來的取樣數（48 kHz）：解出來的語音照它放到錄音的時間上
    /// 現在交進來的是錄音檔（begin_recording）：不略過畫面（交的那一邊會等），語音不排到喇叭，記到 speech_track
    bool recording = false;
    std::shared_ptr<SpeechTrack> speech_track;

    // 以下只在 spectrum 這條執行緒上讀寫
    std::vector<std::array<float, kSpectrumBins>> rows_pending;
    double rows_delivered = 0;

    Worker spectrum_worker;  // 這兩條宣告在最後：解構時最先結束
    Worker rx_worker;

    Engine() {
        // app 接收用的接收機一律把最近幾幀合起來解（畫面沒變的地方合併前面幾張，訊號弱時比較清楚也比較穩定）
        picture_paths[1].receiver.set_duplex(VoiceLayout::standard);
        picture_paths[1].receiver.set_mode_family(NBTV_MODE_FAMILY_FM);
        picture_paths[1].factor = voice::slow_factor(VoiceLayout::standard);
        picture_paths[2].receiver.set_duplex(VoiceLayout::narrow);
        picture_paths[2].factor = voice::slow_factor(VoiceLayout::narrow);
        for (auto& path : picture_paths) path.receiver.set_merging(true);
        speaker.start_level = static_cast<std::size_t>(voice::kSpeakerStartSeconds * kSampleRate);
        output.signal_recorder = tx_recorder.get();
        input.on_samples = [this](std::vector<float> samples) {
            nbtv_signal_push(rx_recorder.get(), samples.data(), samples.size());
            feed(std::move(samples), active.load());
        };
    }

    ~Engine() {
        test_hold.store(false);
        active.store(0);  // 還排著的音訊一輪到就丟掉，兩條執行緒很快就結束
        input.stop();
        voice_path.stop();
        speaker_on.store(false);
        speaker.stop();
        output.stop();
    }

    bool is_receiving() const { return input.running(); }

    // 在音訊執行緒上依各自的 RF 時鐘收幀。兩組不同速率的分頻畫面共用語音觀測。
    bool collect_frames(PicturePath& path) {
        bool decoded = false;
        while (auto frame = path.receiver.poll_frame()) {
            frame->air_time_factor = path.factor;
            frame->offset_hz /= path.factor;
            const double scale = path.factor * kSampleRate / NBTV_DUPLEX_PICTURE_RATE;
            const auto origin = std::llround(static_cast<double>(picture_origin) / scale);
            frame->frame_start_sample += origin;
            frame->picture_start_sample += origin;
            const auto start = std::llround(static_cast<double>(frame->frame_start_sample) * scale);
            const auto* mode = modes::find(frame->mode_id);
            const auto end = mode ? std::llround(static_cast<double>(frame->frame_start_sample + mode->frame_samples) * scale) : rx_input;
            // 分頻影像暫停或恢復時，原速接收機可能把語音誤解為畫面。只排除該幀過半時間
            // 同步到 RADE 的無標頭原速畫面，保留短暫假鎖時的弱訊號與所有分頻畫面。
            if (path.factor == 1 && frame->decoded && !frame->header_ok && mode && voice_snr.mostly_synced(start, end)) continue;
            if (frame->header_ok) {
                if (std::any_of(recent_headers.begin(), recent_headers.end(), [&](const SeenHeader& seen) {
                    return seen.factor != path.factor && seen.mode == frame->mode_id && seen.sequence == frame->sequence &&
                           seen.call == frame->callsign && std::abs(start - seen.start) < kSampleRate / 4;
                })) continue;
                recent_headers.push_back({start, path.factor, frame->mode_id, frame->sequence, frame->callsign});
                if (end >= path.last_header) {
                    path.last_header = end;
                    path.last_mode = frame->mode_id;
                    path.last_offset = frame->offset_hz;
                }
            }
            if (path.factor != 1 && mode && (frame->decoded || (frame->header_ok && !frame->callsign.empty()))) {
                const auto first = std::llround(static_cast<double>(frame->picture_start_sample) * scale);
                frame->voice_snr_db = voice_snr.average(first, end, &frame->voice_nora);
                if (frame->decoded && speech_track) {
                    const double duration = mode->picture_seconds(frame->hq_groups) * path.factor;
                    const double begin = static_cast<double>(frame->picture_start_sample) * path.factor / NBTV_DUPLEX_PICTURE_RATE;
                    frame->speech = std::make_shared<SpeechWindow>(speech_track->window(begin, duration + App::kSequenceGapSeconds));
                }
            }
            decoded = decoded || frame->decoded;
            rx_pending.frames.push_back(std::move(*frame));
        }
        return decoded;
    }

    void reset_pictures() {
        picture_origin = rx_input;
        for (auto& path : picture_paths) {
            path.receiver.reset();
            path.receiver.set_decode_pictures(true);
            path.last_header = -1;
        }
        skipping = false;
        recent_headers.clear();
    }

    int begin(bool from_recording = false, std::shared_ptr<SpeechTrack> track = {}) {
        const int current = ++generation;
        rx_worker.post([this, from_recording, track = std::move(track)] {
            rx_input = 0;
            reset_pictures();
            if (voice_receiver) voice_receiver->reset();
            else if (voice::available()) voice_receiver = VoiceReceiver::create(receive_mode);
            voice_snr = {};
            previous_split_nora = false;
            rx_pending = RxUpdate();
            rx_synced.store(false);
            recording = from_recording;
            speech_track = from_recording ? track : voice_receiver ? std::make_shared<SpeechTrack>(false) : nullptr;
        });
        spectrum_worker.post([this] {
            spectrum.reset();
            rows_pending.clear();
        });
        active.store(current);
        return current;
    }

    /// 從指定的輸入裝置開始接收。
    bool start_receiving(SDL_AudioDeviceID device, std::string* error) {
        begin();
        if (input.start(device, error)) return true;
        active.store(0);
        return false;
    }

    /// 解出來的語音從這個裝置播。開不了時回傳 false：接收照常，只是聽不到語音。
    bool start_speaker(SDL_AudioDeviceID device, std::string* error) {
        const bool ok = speaker.start(device, error);
        speaker_on.store(ok);
        return ok;
    }

    void stop_receiving() {
        input.stop();
        nbtv_signal_end_stream(rx_recorder.get());
        speaker_on.store(false);
        speaker.stop();
        active.store(0);
    }

    /// 一段音訊交給 rx 與頻譜那兩條執行緒（輸入裝置與錄音檔都走這裡）。session 不是現在這一次的就不交。
    void feed(std::vector<float> samples, int session) {
        if (session == 0 || session != active.load()) return;
        const auto shared = std::make_shared<const std::vector<float>>(std::move(samples));
        rx_waiting.fetch_add(static_cast<std::int64_t>(shared->size()));
        rx_worker.post([this, shared, session, at = uptime_seconds()] { receive(*shared, session, at); });
        spectrum_worker.post([this, shared, session] { analyse(*shared, session); });
    }

    /// 開始解一個錄音檔：關掉輸入裝置與喇叭，接收機清成初始狀態並沿用接收模式。
    int begin_recording(std::shared_ptr<SpeechTrack> track) {
        input.stop();
        nbtv_signal_end_stream(rx_recorder.get());
        speaker_on.store(false);
        speaker.stop();
        return begin(true, std::move(track));
    }

    /// 錄音檔讀完了（或停了）：接收機留著的那一幀交出來，最後的更新立刻交給介面，之後在 rx 那條執行緒上呼叫 done。
    /// 排在已經交進來的音訊後面，所以那些都處理完了才做。這一次已經被取代（開始發射、重新接收）時只呼叫 done。
    void finish_recording(int session, std::function<void()> done) {
        rx_worker.post([this, session, done = std::move(done)] {
            if (recording && session == active.load()) {
                if (!voice_only(voice::receive_layout(receive_mode))) {
                    for (auto& path : picture_paths) {
                        path.receiver.finish();
                        collect_frames(path);
                    }
                }
                RxUpdate update = std::move(rx_pending);
                rx_pending = RxUpdate();
                update.has_status = true;
                update.synced = false;
                update.generation = session;
                update.reception_revision = reception_revision;
                update.recording = true;
                rx_synced.store(false);
                if (on_rx_update) on_rx_update(std::move(update));
            }
            recording = false;
            if (speech_track) speech_track->finish();
            speech_track.reset();
            done();
        });
    }

    /// 發射時把送出的音訊交給頻譜分析，瀑布圖顯示送出的訊號。
    void monitor(std::vector<float> samples) {
        spectrum_worker.post([this, samples = std::move(samples)] {
            spectrum.push(samples.data(), static_cast<int>(samples.size()));
            std::vector<std::array<float, kSpectrumBins>> rows;
            std::array<float, kSpectrumBins> row{};
            while (spectrum.poll(row)) rows.push_back(row);
            if (!rows.empty() && on_monitor_rows) on_monitor_rows(std::move(rows));
        });
    }

    /// 等頻譜那條執行緒把排著的做完再清（它的工作都很短）。
    void reset_spectrum() {
        spectrum_worker.sync([this] {
            spectrum.reset();
            rows_pending.clear();
        });
    }

    // rx 執行緒
    void receive(const std::vector<float>& samples, int session, double received_at) {
        const std::int64_t waiting = rx_waiting.fetch_sub(static_cast<std::int64_t>(samples.size())) - static_cast<std::int64_t>(samples.size());
        if (session != active.load()) return;
        const double behind = static_cast<double>(waiting) / kSampleRate;  // 這一段後面還排著幾秒
        const std::int64_t input_start = rx_input;
        rx_input += static_cast<std::int64_t>(samples.size());
        if (speech_track) speech_track->advance(rx_input);
        bool ever_voice_synced = false;
        if (voice_receiver) {
            ever_voice_synced = voice_receiver->status().synced;
            const auto layout = voice::receive_layout(receive_mode);
            constexpr int kVoiceQuantum = kSampleRate / 50;
            for (std::size_t at = 0; at < samples.size(); at += static_cast<std::size_t>(kVoiceQuantum)) {
                const int count = static_cast<int>(std::min<std::size_t>(kVoiceQuantum, samples.size() - at));
                const std::vector<float> speech = voice_receiver->process(samples.data() + at, count);
                const VoiceReceiver::Status status = voice_receiver->status();
                rx_pending.voice_report = voice_receiver->report();
                const bool nora = rx_pending.voice_report && split_nora(rx_pending.voice_report->layout);
                if (!recording && receive_mode != ReceiveMode::image && (!status.synced || !speech.empty())) {
                    auto report = status.synced ? rx_pending.voice_report : voice_receiver->ending_report();
                    if (report) {
                        rx_pending.hamdv_report = std::move(report);
                        rx_pending.hamdv_at = received_at;
                    }
                }
                // 所有頻帶共用 RF 時鐘。只讓分頻 V2 的 SNR 隨圖保存。
                if (!voice_only(layout)) {
                    const bool split = receive_mode == ReceiveMode::image ? !voice_receiver->standard() :
                                       rx_pending.voice_report && !voice_only(rx_pending.voice_report->layout);
                    using Band = VoiceSnrHistory::Band;
                    voice_snr.append(count, status, !split ? Band::pure : nora ? Band::split_nora : Band::split_rade);
                }
                const bool voice_synced = status.synced;
                ever_voice_synced = ever_voice_synced || voice_synced;
                if (speech_track) {
                    // 分頻 NORA V2 的交錯器延遲較長，結束標記會在同步歸零時交出最後一批語音。
                    const bool nora_audio = nora || (!status.synced && previous_split_nora);
                    const int delay = kSampleRate * (nora_audio ? 330 : 80) / 1000;
                    speech_track->append(speech, input_start + static_cast<std::int64_t>(at) + count, delay);
                    if (!voice_synced) speech_track->end_of_speech();
                }
                previous_split_nora = nora;
                if (!recording && !speech.empty() && speaker_on.load() && speaker.queued_samples() < static_cast<std::int64_t>(voice::kSpeakerLimitSeconds * kSampleRate)) {
                    // 喇叭那邊積太多（兩邊音效卡的快慢不同）就先不排，聲音才不會愈來愈晚
                    speaker.enqueue(speech);
                }
            }
            const VoiceReceiver::Status voice = voice_receiver->status();
            rx_pending.voice_synced = voice.synced;
            rx_pending.voice_snr_db = voice.snr_db;
            const auto detected = rx_pending.voice_report ? rx_pending.voice_report->layout : layout;
            if (!recording && detected != VoiceLayout::voice_only_v1 && !nora_or_mondrian(detected))
                rx_pending.voice_tuning = voice_receiver->tuning();
            else rx_pending.voice_tuning.reset();
        }
        rx_pending.received_at = received_at;
        rx_pending.has_status = true;
        rx_pending.synced = false;
        rx_pending.snr_valid = false;
        rx_pending.mode_id = -1;
        if (voice_only(voice::receive_layout(receive_mode))) {
            double energy = 0;
            for (float sample : samples) {
                if (std::isfinite(sample)) energy += static_cast<double>(sample) * sample;
            }
            rx_pending.input_level_db = 10 * std::log10(std::max(1e-12, energy / std::max<std::size_t>(1, samples.size())));
        } else {
            receive_pictures(samples, behind, ever_voice_synced);
        }
        rx_synced.store(rx_pending.synced);
        voice_snr.trim();
        const double now = uptime_seconds();
        if (rx_pending.frames.empty() && now - rx_delivered < kDeliveryInterval) return;
        rx_delivered = now;
        if (session != active.load()) {  // 解這一幀的時候停止了：不交
            rx_pending = RxUpdate();
            return;
        }
        RxUpdate update = std::move(rx_pending);
        update.generation = session;
        update.reception_revision = reception_revision;
        update.recording = recording;
        rx_pending = RxUpdate();
        if (on_rx_update) on_rx_update(std::move(update));
    }

    void receive_pictures(const std::vector<float>& samples, double behind, bool ever_voice_synced) {
        if (!recording && !skipping && behind > kSkipAbove) {
            skipping = true;
            for (auto& path : picture_paths) path.receiver.set_decode_pictures(false);
        } else if (skipping && behind < kResumeBelow) {
            skipping = false;
            for (auto& path : picture_paths) path.receiver.set_decode_pictures(true);
        }
        bool decoded = false;
        for (auto& path : picture_paths) {
            path.receiver.push(samples.data(), static_cast<int>(samples.size()));
            decoded = collect_frames(path) || decoded;
        }
        const PicturePath& latest = *std::max_element(picture_paths.begin(), picture_paths.end(), [](const PicturePath& a, const PicturePath& b) {
            return a.last_header < b.last_header;
        });
        // 幀尾與 RADE 收尾有時會讓另一支線暫時假鎖。只在顯示器使用短暫的確認期；各接收機照常搜尋，新標頭可立即接手。
        const bool confirmed = latest.last_header >= 0 && rx_input - latest.last_header <= kSampleRate * 3 / 2;
        double best = -1;
        for (const auto& path : picture_paths) {
            const auto status = path.receiver.status();
            if (path.factor == 1) rx_pending.input_level_db = status.input_level_db;
            if (!status.synced) continue;
            const double offset = status.freq_offset_hz / path.factor;
            if (confirmed && (&path != &latest || status.mode_id != path.last_mode || std::abs(offset - path.last_offset) > 30.0)) continue;
            const bool recent = path.last_header >= 0 && rx_input - path.last_header < 8 * kSampleRate;
            if (path.factor == 1 && ever_voice_synced && !recent) continue;
            const double progress = static_cast<double>(status.frame_symbols_done) / std::max(1, status.frame_symbols_total);
            const double score = (recent ? 2.0 : 0) + (status.snr_valid ? 1.0 : 0) + progress;
            if (score <= best) continue;
            best = score;
            rx_pending.synced = true;
            rx_pending.mode_id = status.mode_id;
            rx_pending.snr_valid = status.snr_valid != 0;
            rx_pending.snr_db = status.snr_db;
            rx_pending.offset_hz = offset;
        }
        while (!recent_headers.empty() && rx_input - recent_headers.front().start > 20 * kSampleRate) recent_headers.pop_front();
        if (decoded && test_hold.load()) {
            test_held.store(true);
            while (test_hold.load()) SDL_Delay(1);
            test_held.store(false);
        }
    }

    // spectrum 執行緒
    void analyse(const std::vector<float>& samples, int session) {
        if (session != active.load()) return;
        spectrum.push(samples.data(), static_cast<int>(samples.size()));
        std::array<float, kSpectrumBins> row{};
        while (spectrum.poll(row)) rows_pending.push_back(row);
        const double now = uptime_seconds();
        if (rows_pending.empty() || now - rows_delivered < kDeliveryInterval) return;
        rows_delivered = now;
        RxUpdate update;
        update.generation = session;
        update.spectrum_rows = std::move(rows_pending);
        update.rows_synced = rx_synced.load();
        rows_pending.clear();
        if (on_rx_update) on_rx_update(std::move(update));
    }
};

// ---------------------------------------------------------------- 啟動與結束

App::App(Settings initial, bool live_) : settings(std::move(initial)), live(live_), clock(schedule::now) {
    if (settings.source_kind == SourceKind::camera) settings.voice_source = VoiceSource::microphone;
    tx_mode_id = settings.tx_mode_id;
    tx_model_generation_ = settings.model_generation;
    tx_worker_ = std::make_unique<Worker>();
    tx_preview_worker_ = std::make_unique<Worker>();
    ptt_worker_ = std::make_unique<Worker>();
    preview_worker_ = std::make_unique<Worker>();
    io_worker_ = std::make_unique<Worker>();
    recording_worker_ = std::make_unique<Worker>();
    if (!live) return;
    engine_ = std::make_unique<Engine>();
    update_voice_reception();
    engine_->on_rx_update = [this](RxUpdate update) {
        post_main([this, update = std::move(update)] {
            // 重新開始接收之前留下來的不算
            if (update.generation == engine_->generation && (!update.has_status || update.reception_revision == reception_revision_)) apply(update);
        });
    };
    engine_->on_monitor_rows = [this](std::vector<std::array<float, kSpectrumBins>> rows) {
        post_main([this, rows = std::move(rows)] { queued_monitor_rows_.insert(queued_monitor_rows_.end(), rows.begin(), rows.end()); });
    };
    engine_->output.gain = settings.output_gain();
}

App::~App() {
    clear_mcp_clipboard();
    cancel_ptt_test();
    cancel_reporter_read();
    cancel_cat_mode_read();
    *alive_ = false;
    // 先讓各條執行緒把手上的工作做完再結束：它們的工作會用到下面還沒解構的成員
    if (recording_stop_) recording_stop_->store(true);   // 正在解錄音檔：讀檔的那一邊不再交（它用到 engine_）
    recording_worker_.reset();
    io_worker_.reset();
    video_.set_audio_sink({});
    preview_worker_.reset();
    tx_preview_worker_.reset();
    tx_worker_.reset();
    ptt_worker_.reset();
    engine_.reset();
}

void App::post_main(std::function<void()> job) {
    MainQueue::shared().post([alive = alive_, job = std::move(job)] {
        if (*alive) job();
    });
}

void App::after(double seconds, std::function<void()> job) { timers_.emplace_back(uptime_seconds() + seconds, std::move(job)); }

void App::start(bool allow_reporting) {
    if (!live) return;
    if (allow_reporting) muse.start(settings);
    refresh_devices();
    reopen_last_images();   // 先帶回來：下面打開來源時，圖片序列才有東西
    if (std::getenv("NBTV_NO_DEVICES") == nullptr) {
        reporting_allowed_ = allow_reporting;
        update_mcp();
        receive_wanted_ = true;
        start_receiving();
        restart_source();
    }
    reopen_last_video();
    check_legacy_model_notice();
    started_ = true;
}

void App::release_radio() {
    set_spots_open(false);
    set_spots_open(false, SpotSource::hamdv);
    cancel_reporter_read();
    cancel_cat_mode_read();
    if (ptt_testing) cancel_ptt_test();
    ++tx_session_;
    video_.set_audio_sink({});
    if (engine_) engine_->voice_path.stop();
    if (engine_) engine_->output.stop();
    if (ptt_driver_) {
        const std::shared_ptr<PTTDriver> driver = ptt_driver_;
        ptt_driver_.reset();
        ptt_worker_->post([driver] { driver->key(false); });
    }
    // 等 PTT 那條執行緒把排著的都做完：上面這個放開、測試 PTT 的放開、剛按停止時排進去的放開
    ptt_worker_->sync([] {});
    reporting_allowed_ = false;
    update_mcp();
    if (reporter_) nbtv_reporter_update(reporter_.get(), 0, "", "", 0, 0, 0);
    if (hamdv_) nbtv_reporter_update(hamdv_.get(), 0, "", "", 0, 0, 0);
}

void App::shutdown() {
    release_radio();
    muse.stop();
    // 設定先存：下面等檔案的那幾步萬一回不來（讀檔卡在系統裡），電台已經收好、設定也已經存好了
    settings.save();
    reporter_.reset();
    hamdv_.reset();
    if (recording_stop_) recording_stop_->store(true);   // 正在解錄音檔：讀檔的那一邊不再交（接收機下面就停了）
    if (engine_) {
        engine_->stop_receiving();
        nbtv_signal_finish(engine_->rx_recorder.get());
        nbtv_signal_finish(engine_->tx_recorder.get());
    }
    io_worker_->sync([] {});   // 正在開的檔案等它開完、正在存的檔案等它存完
    camera_.stop();
    video_.close();
    if (sleep_inhibited_) {
        SDL_EnableScreenSaver();
        sleep_inhibited_ = false;
    }
}

bool App::recording_signal(bool transmit) const {
    return !signal_paths_[transmit ? 1 : 0].empty();
}

void App::start_signal_recording(bool transmit, const std::string& path) {
    if (!engine_ || path.empty() || recording_signal(transmit)) return;
    auto* recorder = transmit ? engine_->tx_recorder.get() : engine_->rx_recorder.get();
    if (signal_paths_[transmit ? 0 : 1] == path || nbtv_signal_start(recorder, path.c_str()) != NBTV_SIGNAL_RECORDING) {
        notice = LF("無法儲存訊號錄音：%@", {path});
        return;
    }
    signal_paths_[transmit ? 1 : 0] = path;
}

void App::stop_signal_recording(bool transmit) {
    if (engine_) nbtv_signal_stop(transmit ? engine_->tx_recorder.get() : engine_->rx_recorder.get());
}

void App::check_signal_recordings() {
    if (!engine_) return;
    for (int i = 0; i < 2; ++i) {
        auto& path = signal_paths_[i];
        if (path.empty()) continue;
        const auto state = nbtv_signal_state(i ? engine_->tx_recorder.get() : engine_->rx_recorder.get());
        if (state == NBTV_SIGNAL_RECORDING || state == NBTV_SIGNAL_FINISHING) continue;
        if (state == NBTV_SIGNAL_SAVED) {
            notice = LF("已儲存訊號錄音：%@", {path});
        } else {
            const auto why = state == NBTV_SIGNAL_NO_SAMPLES ? L("錄音期間沒有收到音訊取樣") :
                             (state == NBTV_SIGNAL_OVERRUN || state == NBTV_SIGNAL_SAVED_OVERRUN) ? L("磁碟寫入太慢，錄音緩衝區已滿") :
                             (state == NBTV_SIGNAL_SIZE || state == NBTV_SIGNAL_SAVED_LIMIT) ? L("錄音已達 WAV 大小上限") : L("無法寫入或完成 WAV 檔案");
            if (state == NBTV_SIGNAL_SAVED_OVERRUN || state == NBTV_SIGNAL_SAVED_LIMIT)
                notice = LF("訊號錄音已提早結束，已保留 %@（%@）", {path, why});
            else notice = LF("無法儲存訊號錄音：%@", {path + " — " + why});
        }
        note(*notice);
        path.clear();
    }
}

void App::tick() {
    muse.tick(uptime_seconds());
    check_signal_recordings();
    if (last_cat_target_ && (tx_phase != TxPhase::idle || last_cat_target_ != cat_target())) last_cat_target_.reset();
    if (!settings.uses_cat()) {
        cancel_cat_mode_read();
        cat_mode_target_.reset();
        cat_rig_mode = 0;
    } else if (cat_mode_target_ && cat_mode_target_ != cat_target()) {
        cancel_cat_mode_read();
        cat_mode_target_.reset();
        cat_rig_mode = 0;
    }
    const double now = uptime_seconds();
    if (voice_status_expiry_ && now >= *voice_status_expiry_) clear_voice_state();
    if (mcp_clipboard_until_ && now >= mcp_clipboard_until_) clear_mcp_clipboard();
    // 到時間的延後工作（做的時候可能再排新的，所以先拿出來）
    if (!timers_.empty()) {
        std::vector<std::function<void()>> due;
        for (auto it = timers_.begin(); it != timers_.end();) {
            if (it->first <= now) {
                due.push_back(std::move(it->second));
                it = timers_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto& job : due) job();
    }
    if (!live) return;
    if (engine_) engine_->output.gain = settings.output_gain();
    if (is_on_air() && now - last_tx_tick_ >= 0.05) {
        last_tx_tick_ = now;
        tx_tick();
    }
    if (now - last_ui_tick_ >= 0.1) {
        last_ui_tick_ = now;
        ui_tick();
        update_reporter();
    }
    if (started_ && now - last_device_refresh_ >= 5.0) {
        last_device_refresh_ = now;
        refresh_devices();
    }
}

/// PTT 的指令沒有成功，電台可能還按著：記下來並在主視窗上顯示警告（底列的一行字太容易沒看到，而且下一次發射就被清掉）。
void App::warn_ptt_may_be_keyed(const std::string& reason) {
    note("警告：PTT 可能還按著（" + reason + "）");
    ptt_warning = LF("PTT 的指令沒有成功（%@），電台可能還在發射。請看一下電台；還在發射的話，直接用電台上的按鍵或開關停下來。", {reason});
}

// ---------------------------------------------------------------- 裝置

void App::refresh_devices() {
    last_device_refresh_ = uptime_seconds();
    input_devices = audio_inputs();
    output_devices = audio_outputs();
    serial_ports = nbtvgui::serial_ports();
    cameras = CameraSource::devices();
    const std::optional<AudioDevice> input = resolve_audio_device(settings.input_device, true);
    input_device_name = input ? input->name : L("沒有輸入裝置");
    const std::optional<AudioDevice> output = resolve_audio_device(settings.output_device, false);
    const std::string new_output = output ? output->name : L("沒有輸出裝置");
    const std::optional<AudioDevice> microphone = resolve_audio_device(settings.microphone, true);
    microphone_name = microphone ? microphone->name : L("沒有輸入裝置");
    const auto speaker = selected_speaker();
    // 喇叭那條路要不要重新看：設定裡的名稱變了，或是名稱沒變、但「系統預設」現在指的是另一個裝置了
    const std::string route = speaker_route();
    const bool speaker_route_changed = new_output != output_device_name || (speaker ? speaker->id : 0) != speaker_device_ || route != speaker_route_;
    output_device_name = new_output;
    speaker_route_ = route;

    // 該用的輸入裝置和正在用的不一樣了（改了設定、裝置被拔掉或插回來，或是先前沒開成功）：改從現在該用的那一個接收。
    // 正在解錄音檔時不動（解完會重新開始接收）。
    if (!engine_ || !receive_wanted_ || tx_phase != TxPhase::idle || decoding_recording()) return;
    const std::optional<std::string> wanted = input ? std::optional<std::string>(input->name) : std::nullopt;
    if (wanted != active_input_ || (wanted && !engine_->is_receiving())) {
        note("輸入裝置改變，重新開始接收");
        engine_->stop_receiving();
        start_receiving();
    } else if (speaker_route_changed && engine_->is_receiving() && voice::available()) {
        engine_->speaker_on.store(false);
        engine_->speaker.stop();
        start_speaker();
    }
}

void App::devices_changed() {
    settings.save();
    refresh_devices();
}

void App::choose_mode(int mode_id) {
    if (tx_phase == TxPhase::idle && modes::find(mode_id)) settings.tx_mode_id = mode_id;
}

void App::start_receiving() {
    if (!engine_ || !receive_wanted_ || tx_phase != TxPhase::idle || decoding_recording()) return;
    active_input_.reset();
    clear_sync_state();
    clear_voice_state();
    speaker_warning.reset();
    const std::optional<AudioDevice> device = resolve_audio_device(settings.input_device, true);
    if (!device) {
        notice = L("找不到音訊輸入裝置");
        return;
    }
    std::string error;
    if (engine_->start_receiving(device->id, &error)) {
        active_input_ = device->name;
        input_device_name = device->name;
        note("開始接收：輸入「" + device->name + "」");
    } else {
        notice = LF("無法開啟輸入裝置「%@」：%@", {device->name, error});
        return;
    }
    start_speaker();
}

// ---------------------------------------------------------------- FreeDV Reporter

std::vector<RxUpdate::Spot> RxUpdate::voice_spots(VoiceLayout layout, double now) const {
    if (recording || !has_status || now - received_at >= 2.0) return {};
    if (nora_or_mondrian(layout) || (voice_report && nora_or_mondrian(voice_report->layout))) return {};
    if (voice_only(layout)) {
        if (voice_synced.value_or(false) && std::isfinite(voice_snr_db)) {
            const int mode = layout == VoiceLayout::voice_only_v2 ? NBTV_REPORTER_MODE_RADEV2 : NBTV_REPORTER_MODE_RADEV1;
            return {{"", voice_snr_db, mode}};
        }
        return {};
    }
    // 純語音不借用同批較早解出的畫面呼號。手動影像模式也可以獨立通報標準 V2。
    if (voice_report && voice_only(voice_report->layout)) {
        const int mode = voice_report->layout == VoiceLayout::voice_only_v1 ? NBTV_REPORTER_MODE_RADEV1 : NBTV_REPORTER_MODE_RADEV2;
        return {{"", voice_report->snr_db, mode}};
    }
    // 分頻只採用同一張圖涵蓋期間同步的語音訊雜比。不能把純圖或前一次通聯的呼號當成新收訊。
    std::vector<Spot> spots;
    for (const auto& frame : frames) {
        const std::string hq_call = (frame.decoded && frame.hq_id.reception_id != 0) ? frame.hq_id.callsign : std::string();
        const std::string call = !hq_call.empty() ? hq_call : (frame.header_ok ? frame.callsign : std::string());
        if (!call.empty() && frame.air_time_factor > 1 && !frame.voice_nora &&
            frame.voice_snr_db && std::isfinite(*frame.voice_snr_db))
            spots.push_back({call, *frame.voice_snr_db, NBTV_REPORTER_MODE_NBEETV});
    }
    if (spots.empty() && voice_report) spots.push_back({"", voice_report->snr_db, NBTV_REPORTER_MODE_NBEETV});
    return spots;
}

bool App::reporter_uses_cat() const {
    return needs_dial_frequency() && reporter_cat_hz_ > 0 && reporter_target_ && reporter_target_ == cat_target();
}

std::string App::trim_reporter_message(const std::string& draft) {
    // 對齊 macOS 的 .whitespaces（含全形空格）。換行要交給共用驗證拒絕。
    const auto space = [](Uint32 c) {
        return c == '\t' || c == ' ' || c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) ||
               c == 0x202f || c == 0x205f || c == 0x3000;
    };
    const char* first = draft.data();
    const char* last = first + draft.size();
    const char* p = first;
    while (p < last && space(SDL_StepUTF8(&p, nullptr))) first = p;
    p = last;
    while (p > first && space(SDL_StepBackUTF8(first, &p))) last = p;
    return std::string(first, last);
}

bool App::set_reporter_message(const std::string& draft) {
    if (!settings.reporter_enabled || draft.find('\0') != std::string::npos) return false;
    const auto value = trim_reporter_message(draft);
    if (!nbtv_reporter_message_valid(value.c_str())) return false;
    reporter_message_ = value;
    return true;
}

std::int64_t App::reporter_hz() const {
    return reporter_uses_cat() ? reporter_cat_hz_ : nbtv_cat_parse_khz(settings.reporter_khz.c_str());
}

std::string App::format_khz(std::int64_t hz) {
    return std::to_string(hz / 1000) + "." + std::to_string(1000 + hz % 1000).substr(1);
}

std::string App::reporter_frequency() const {
    return reporter_uses_cat() ? format_khz(reporter_cat_hz_) : settings.reporter_khz;
}

void App::set_reporter_frequency(std::string khz) {
    clear_hamdv_reception();
    cancel_reporter_read();
    reporter_target_.reset();
    reporter_cat_hz_ = 0;
    reporter_needs_read_ = false;
    settings.reporter_khz = std::move(khz);
}

void App::cancel_reporter_read() {
    // 保留取消旗標到工作回來，任何時候最多只有一次讀取排在背景。
    if (reporter_read_) *reporter_read_ = true;
}

void App::reporter_read_done(const CatTarget& target, std::int64_t hz) {
    if (reporter_cat_hz_ != hz || reporter_target_ != target) clear_hamdv_reception();
    reporter_target_ = target;
    reporter_cat_hz_ = hz;
    reporter_needs_read_ = false;
    reporter_next_read_ = uptime_seconds() + (hz > 0 ? 2.0 : 10.0);
}

void App::poll_reporter_frequency() {
    // Spots 和 HamDV 共用同一筆 CAT 讀頻，開啟清單不代表同意公開通報。
    auto target = needs_dial_frequency() && voice::available() ? cat_target() : std::nullopt;
    if (target && debug_reporter_cat_port > 0 &&
        (target->host != "127.0.0.1" || target->port != std::to_string(debug_reporter_cat_port))) target.reset();
    const double now = uptime_seconds();
    const bool voice_on = voice_with_transmit() || (settings.hamdv_enabled && settings.receive_mode != ReceiveMode::image);
    const bool activated = voice_on && !reporter_voice_;
    reporter_voice_ = voice_on;
    if (reporter_target_ != target) {
        clear_hamdv_reception();
        cancel_reporter_read();
        reporter_target_ = target;
        reporter_cat_hz_ = 0;
        reporter_needs_read_ = target.has_value();
        reporter_next_read_ = now + 0.5;   // 避免剛換型號、連接埠或速率時連到半套設定
    } else if (target && activated && !reporter_read_ && !reporter_needs_read_) {
        reporter_needs_read_ = true;
        reporter_next_read_ = now;
    }
    if (!target) return;
    if (reporter_editing || reporter_suspended || decoding_recording()) {
        cancel_reporter_read();
        return;
    }
    if (reporter_read_ || now < reporter_next_read_ || !can_control_cat()) return;
    // 外部 rigctld 可追蹤面板旋鈕。直連序列埠須啟動並結束本機 rigctld，只在首次或開啟語音時讀。
    if (!reporter_needs_read_ && (target->model || (!voice_on && !reporter_settings_open && !viewing_spots()))) return;
    if (!target->model && net::normalized_endpoint(target->host, target->port).first.empty()) {
        reporter_read_done(*target, 0);
        return;
    }
    auto cancel = reporter_read_ = std::make_shared<std::atomic_bool>(false);
    // 查頻和 PTT 依序執行。外接橋接程式可能在查頻連線關閉時放開 PTT，
    // 因此等已開始的查頻收尾後才送 T 1。直連則避免兩個 rigctld 同時開啟序列埠。
    ptt_worker_->post([this, cancel, target = *target] {
        std::int64_t hz = 0;
        if (!*cancel) {
            hz = target.model ? HamlibPTT::read_frequency(target.model, target.port, target.baud, *cancel)
                              : nbtv_cat_read_frequency(target.host.c_str(), target.port.c_str());
        }
        post_main([this, cancel, target, hz] {
            reporter_read_.reset();
            if (*cancel || !needs_dial_frequency() || reporter_editing || reporter_suspended || cat_busy ||
                decoding_recording() || target != cat_target()) return;
            reporter_read_done(target, hz);
        });
    });
}

App::ReporterActivity App::reporter_activity(bool receiving) const {
    if (!reporter_mode()) return ReporterActivity::off;
    if (!settings.reporter_enabled || reporter_suspended || reporter_editing || ptt_testing || scheduled_run || decoding_recording())
        return ReporterActivity::off;
    // 語音這次是否真的開起來，要以音訊路徑為準。暫停影像時語音還在送，PTT 也仍按著。
    if (is_on_air()) return voice_tx_on && tx_voice_layout_ ? ReporterActivity::transmitting : ReporterActivity::off;
    if (tx_phase == TxPhase::starting) return tx_voice_layout_ ? ReporterActivity::receiving : ReporterActivity::off;
    return receiving && voice_with_transmit() ? ReporterActivity::receiving : ReporterActivity::off;
}

std::optional<int> App::reporter_mode() const {
    // FreeDV Reporter 沒有 NORA 或 Mondrian 代號，不用 RADE 代報。
    if (tx_phase == TxPhase::idle && nora_or_mondrian(reception_layout())) return std::nullopt;
    const std::optional<VoiceLayout> active =
        (tx_phase == TxPhase::idle)
            ? (pure_voice_selected() ? std::optional<VoiceLayout>(settings.voice_only_layout)
                                     : std::optional<VoiceLayout>(compatible_picture_voice_layout()))
            : tx_voice_layout_;
    if (active && nora_or_mondrian(*active)) return std::nullopt;
    if (active == VoiceLayout::voice_only_v1) return NBTV_REPORTER_MODE_RADEV1;
    if (active == VoiceLayout::voice_only_v2) return NBTV_REPORTER_MODE_RADEV2;
    return NBTV_REPORTER_MODE_NBEETV;
}

const char* App::reporter_mode_label() const {
    const auto mode = reporter_mode();
    return mode ? nbtv_reporter_mode_label(*mode) : "";
}

int App::reporter_status() const {
    if (!settings.reporter_enabled || !reporter_mode()) return NBTV_REPORTER_OFF;
    const int validation = nbtv_reporter_validate(settings.callsign.c_str(), settings.reporter_grid.c_str(), reporter_hz());
    return validation == NBTV_REPORTER_OFF ? reporter_status_ : validation;
}

// HamDV 的模式只代表純語音，不能把分頻、圖片或未知版面算成 RADE V2。
static std::optional<int> hamdv_voice_mode(VoiceLayout layout) {
    switch (layout) {
    case VoiceLayout::voice_only_v1: return NBTV_REPORTER_MODE_RADEV1;
    case VoiceLayout::voice_only_v2: return NBTV_REPORTER_MODE_RADEV2;
    case VoiceLayout::nora_v1: return NBTV_REPORTER_MODE_NORA_V1;
    case VoiceLayout::nora_v2: return NBTV_REPORTER_MODE_NORA_V2;
    case VoiceLayout::mondrian: return NBTV_REPORTER_MODE_MONDRIAN;
    default: return std::nullopt;
    }
}

std::optional<RxUpdate::Spot> RxUpdate::hamdv_spot(double now) const {
    if (recording || !has_status || !hamdv_report || !std::isfinite(hamdv_report->snr_db) ||
        !(hamdv_at > 0 && hamdv_at <= now && now - hamdv_at < 2.0)) return std::nullopt;
    const auto mode = hamdv_voice_mode(hamdv_report->layout);
    if (!mode) return std::nullopt;
    // RADE 沒有數位呼號，絕不沿用圖片標頭或前一次收到的電台。
    return Spot{nora_or_mondrian(hamdv_report->layout) ? hamdv_report->callsign : "", hamdv_report->snr_db, *mode};
}

std::optional<int> App::hamdv_mode() const {
    if (!voice::available()) return std::nullopt;
    if (tx_phase != TxPhase::idle) return tx_voice_layout_ ? hamdv_voice_mode(*tx_voice_layout_) : std::nullopt;
    if (settings.receive_mode != ReceiveMode::automatic) return hamdv_voice_mode(voice::receive_layout(settings.receive_mode));
    if (hamdv_recent_ && uptime_seconds() < hamdv_until_) return hamdv_voice_mode(*hamdv_recent_);
    if (synced || !pure_voice_selected()) return std::nullopt;
    return hamdv_voice_mode(settings.voice_only_layout);
}

App::ReporterActivity App::hamdv_activity(bool receiving) const {
    if (!settings.hamdv_enabled || reporter_suspended || reporter_editing || ptt_testing || scheduled_run ||
        decoding_recording() || !hamdv_mode()) return ReporterActivity::off;
    if (is_on_air()) return voice_tx_on ? ReporterActivity::transmitting : ReporterActivity::off;
    return tx_phase == TxPhase::starting || receiving ? ReporterActivity::receiving : ReporterActivity::off;
}

int App::hamdv_status() const {
    if (!settings.hamdv_enabled) return NBTV_REPORTER_OFF;
    const int validation = nbtv_reporter_validate(settings.callsign.c_str(), settings.reporter_grid.c_str(), reporter_hz());
    return validation == NBTV_REPORTER_OFF ? hamdv_status_ : validation;
}

void App::update_hamdv(bool enabled) {
    const auto activity = hamdv_activity(engine_->is_receiving());
    const auto mode = hamdv_mode();
    if (!enabled || activity == ReporterActivity::off || !mode || reporter_needs_read_) {
        if (!settings.hamdv_enabled || reporter_editing || reporter_suspended || decoding_recording()) clear_hamdv_reception();
        if (hamdv_ && hamdv_status_ != NBTV_REPORTER_OFF) nbtv_reporter_update(hamdv_.get(), 0, "", "", 0, 0, 0);
        hamdv_status_ = NBTV_REPORTER_OFF;
        return;
    }
    if (!hamdv_) hamdv_.reset(nbtv_hamdv_create());
    hamdv_status_ = hamdv_ ? nbtv_reporter_update(hamdv_.get(), 1, settings.callsign.c_str(), settings.reporter_grid.c_str(),
                                                 reporter_hz(), *mode, activity == ReporterActivity::transmitting) : NBTV_REPORTER_RETRY;
}

void App::clear_hamdv_reception() {
    hamdv_recent_.reset();
    hamdv_since_ = uptime_seconds();  // 忽略調頻前已收到、仍在解碼或等待交付的音訊。
}

void App::report_hamdv_reception(const RxUpdate& update) {
    if (!settings.hamdv_enabled || update.recording || decoding_recording() || tx_phase != TxPhase::idle ||
        reporter_editing || reporter_suspended || ptt_testing || scheduled_run) return;
    const auto now = uptime_seconds();
    if (settings.receive_mode == ReceiveMode::automatic) {
        const auto fresh = [&](double at) { return at > 0 && at >= hamdv_since_ && at <= now && now - at < 2.0; };
        const bool split = update.voice_synced.value_or(false) &&
                           (!update.voice_report || !voice_only(update.voice_report->layout));
        if (update.hamdv_report && fresh(update.hamdv_at)) {
            hamdv_recent_ = update.hamdv_report->layout;
            hamdv_until_ = update.hamdv_at + 2.0;
        } else if (fresh(update.received_at) && (update.synced || !update.frames.empty() || split)) {
            // 接收影像或分頻時，不能因為這批音訊沒有純語音而改報 TX 預選。
            hamdv_recent_ = VoiceLayout::standard;
            hamdv_until_ = update.received_at + 2.0;
        }
    }
    if (!reporting_allowed_ || update.hamdv_at < hamdv_since_) return;
    if (const auto spot = update.hamdv_spot(now)) {
        update_reporter();
        if (hamdv_ && hamdv_status_ != NBTV_REPORTER_OFF && update.hamdv_at >= hamdv_since_ && hamdv_mode() == spot->mode)
            nbtv_hamdv_rx(hamdv_.get(), spot->call.c_str(), spot->mode, spot->snr_db);
    }
}

void App::update_reporter() {
    const bool enabled = reporting_allowed_ && !engine_->output.simulated && !engine_->speaker.simulated &&
                         !settings.debug_ptt_driver;
    if (enabled || debug_reporter_cat_port > 0) poll_reporter_frequency();
    if (!reporting_allowed_) return;
    update_hamdv(enabled);
    const auto activity = reporter_activity(engine_->is_receiving());
    const auto mode = reporter_mode();
    if (!mode || activity == ReporterActivity::off || !enabled || reporter_needs_read_) {
        if (reporter_ && reporter_status_ != NBTV_REPORTER_OFF) nbtv_reporter_update(reporter_.get(), 0, "", "", 0, 0, 0);
        reporter_status_ = NBTV_REPORTER_OFF;
        return;
    }
    if (!reporter_) reporter_.reset(nbtv_reporter_create());
    if (reporter_) nbtv_reporter_set_message(reporter_.get(), reporter_message_.c_str());
    reporter_status_ = reporter_ ? nbtv_reporter_update(reporter_.get(), 1, settings.callsign.c_str(), settings.reporter_grid.c_str(),
                                                        reporter_hz(), *mode, activity == ReporterActivity::transmitting) : NBTV_REPORTER_RETRY;
}

void App::set_spots_open(bool open, SpotSource source) {
    const bool hamdv = source == SpotSource::hamdv;
    auto& viewer = hamdv ? hamdv_spots_ : spots_;
    if (viewer.open == open) return;
    viewer.open = open;
    ++viewer.generation;
    viewer.notice.clear();
    viewer.list = {};
    viewer.next_read = 0;
    if (open && reporting_allowed_ && !viewer.client)
        viewer.client.reset(hamdv ? nbtv_hamdv_spots_create() : nbtv_spots_create());
    if (viewer.client) nbtv_spots_set_open(viewer.client.get(), open);
    update_spot_tx(viewer);
}

void App::update_spot_tx() {
    update_spot_tx(spots_);
    update_spot_tx(hamdv_spots_);
}

void App::update_spot_tx(SpotViewer& viewer) {
    if (!viewer.open || !viewer.client) return;
    // 發射邊界即時通知，避免把開始前的回報算入本次發射，或停止後還留著綠點。
    nbtv_spots_set_local(viewer.client.get(), is_on_air(), reporter_hz(), settings.callsign.c_str());
    viewer.next_read = 0;
}

App::SpotList App::spot_list(SpotSource source) {
    const bool hamdv = source == SpotSource::hamdv;
    auto& viewer = hamdv ? hamdv_spots_ : spots_;
    if (!viewer.open) return {};
    if (!reporting_allowed_) return {NBTV_REPORTER_ONLINE, hamdv ? debug_hamdv_spots : debug_spots};
    const auto now = uptime_seconds();
    if (viewer.client && now >= viewer.next_read) {
        update_spot_tx(viewer);
        const nbtv_spot* rows = nullptr;
        int count = 0;
        viewer.list.status = nbtv_spots_snapshot(viewer.client.get(), &rows, &count);
        viewer.list.rows = std::span(rows, static_cast<std::size_t>(count));
        viewer.next_read = now + 0.5;
    }
    return viewer.list;
}

const std::string& App::spot_notice(SpotSource source) const {
    return source == SpotSource::hamdv ? hamdv_spots_.notice : spots_.notice;
}

bool App::can_tune_spot() const {
    return can_control_cat() && !reporter_editing && !reporter_suspended && !decoding_recording();
}

bool App::spot_current(SpotSource source, std::uint64_t id, std::int64_t hz) const {
    const bool hamdv = source == SpotSource::hamdv;
    const auto& viewer = hamdv ? hamdv_spots_ : spots_;
    if (!viewer.open || !id || hz <= 0) return false;
    if (reporting_allowed_) return viewer.client && nbtv_spots_current(viewer.client.get(), id, hz);
    const auto& rows = hamdv ? debug_hamdv_spots : debug_spots;
    return std::any_of(rows.begin(), rows.end(), [id, hz](const nbtv_spot& row) {
        return row.id == id && row.hz == hz;
    });
}

void App::tune_spot(std::uint64_t id, std::int64_t hz, SpotSource source) {
    auto& viewer = source == SpotSource::hamdv ? hamdv_spots_ : spots_;
    if (!can_tune_spot() || !viewer.open || !id || hz <= 0) return;
    if (!spot_current(source, id, hz)) {
        viewer.notice = L("電台狀態已變更，請重新選擇。");
        return;
    }
    viewer.notice.clear();
    // 先讀取目前電台的型號、Slice 與調頻能力。兩個清單的編號可能相同，
    // 必須回到原視窗核對，再次開啟同一清單也不能沿用上次的要求。
    const auto generation = viewer.generation;
    run_cat(0, 0, [this, source, &viewer, generation, id, hz] {
        if (!viewer.open || viewer.generation != generation || !can_tune_spot()) return;
        if (!spot_current(source, id, hz)) viewer.notice = L("電台狀態已變更，請重新選擇。");
        else if (cat_reading_.state.status != NBTV_CAT_OK) viewer.notice = cat_reading_.message;
        else if (!cat_reading_.state.can_set_freq) viewer.notice = L("電台不支援這項操作。");
        else {
            const auto show_result = [this, &viewer, generation] {
                if (!viewer.open || viewer.generation != generation) return;
                viewer.notice = cat_reading_.state.status == NBTV_CAT_OK
                    ? L("電台已確認設定。") + " " + format_khz(cat_reading_.state.hz) + " kHz" : cat_reading_.message;
            };
            if (cat_reading_.state.hz == hz) show_result();
            else run_cat(hz, 0, show_result);
        }
    });
}

std::optional<std::string> App::qrz_url(const std::string& callsign) {
    std::string trimmed = trim(callsign);
    if (trimmed.empty()) return std::nullopt;
    for (char& c : trimmed) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    if (trimmed.front() == '/' || trimmed.back() == '/' || trimmed.find("//") != std::string::npos) return std::nullopt;
    for (const char c : trimmed) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '/' || c == '-';
        if (!ok) return std::nullopt;
    }
    return "https://www.qrz.com/db/" + trimmed;
}

bool App::open_spot_qrz(const std::string& callsign) {
    const auto url = qrz_url(callsign);
    if (!url || !open_external_url) return false;
    return open_external_url(*url);
}

std::optional<std::string> App::lsb_warning_text() const {
    if (!settings.uses_cat() || !is_lsb_mode(cat_rig_mode)) return std::nullopt;
    return cat_rig_mode == NBTV_CAT_PKTLSB
               ? L("偵測到電台目前為 LSB-D 模式，NBeeTV 短波請切換為 USB／USB-D。")
               : L("偵測到電台目前為 LSB 模式，NBeeTV 短波請切換為 USB／USB-D。");
}

void App::cancel_cat_mode_read() {
    if (cat_mode_read_) *cat_mode_read_ = true;
}

void App::accept_cat_mode(const CatTarget& target, int mode, bool ok) {
    if (target != cat_target()) return;
    cat_mode_target_ = target;
    cat_mode_needs_read_ = false;
    cat_mode_next_read_ = uptime_seconds() + (ok ? 3.0 : 10.0);
    cat_rig_mode = ok ? mode : 0;
}

void App::poll_cat_mode_monitor(bool force_in_tests) {
    auto target = live && settings.uses_cat() ? cat_target() : std::nullopt;
    const double now = uptime_seconds();
    if (cat_mode_target_ != target) {
        cancel_cat_mode_read();
        cat_mode_target_ = target;
        cat_rig_mode = 0;
        cat_mode_needs_read_ = target.has_value();
        cat_mode_next_read_ = now + 0.5;
    }
    if (!target) return;
    if (!force_in_tests) {
        if (!reporting_allowed_ || std::getenv("NBTV_NO_DEVICES") != nullptr || settings.debug_ptt_driver ||
            !engine_ || engine_->output.simulated || engine_->speaker.simulated)
            return;
    }
    if (reporter_read_ || cat_mode_read_ || now < cat_mode_next_read_ || !can_control_cat() ||
        reporter_editing || reporter_suspended || decoding_recording())
        return;
    // 外部 rigctld 持續溫和輪詢模式以即時提醒 LSB；直連序列埠只在首次／切換目標時查一次，避免與 PTT 爭用序列埠。
    if (!cat_mode_needs_read_ && target->model != 0) return;
    if (!target->model && net::normalized_endpoint(target->host, target->port).first.empty()) {
        accept_cat_mode(*target, 0, false);
        return;
    }
    auto cancel = cat_mode_read_ = std::make_shared<std::atomic_bool>(false);
    ptt_worker_->post([this, cancel, target = *target] {
        int mode = 0;
        bool ok = false;
        if (!*cancel) {
            if (target.model) {
                const auto st = HamlibPTT::read_status(target.model, target.port, target.baud, *cancel);
                mode = st.mode;
                ok = st.ok;
            } else {
                std::int64_t hz = 0;
                const int status = nbtv_cat_read_status(target.host.c_str(), target.port.c_str(), &hz, &mode);
                ok = status == NBTV_CAT_OK;
            }
        }
        post_main([this, cancel, target, mode, ok] {
            if (cat_mode_read_ == cancel) cat_mode_read_.reset();
            if (*cancel || target != cat_target()) return;
            accept_cat_mode(target, mode, ok);
        });
    });
}

void App::set_model_generation(ModelGeneration generation) {
    if (tx_phase != TxPhase::idle) return;
    if (generation == ModelGeneration::clean_room && !Models::shared().has_clean_room_models()) return;
    settings.model_generation = generation;
    if (generation == ModelGeneration::legacy) {
        check_legacy_model_notice();
    } else {
        show_legacy_model_notice = false;
    }
    settings.save();
}

void App::check_legacy_model_notice() {
    if (!live || !Models::shared().has_clean_room_models() || settings.model_generation != ModelGeneration::legacy ||
        settings.legacy_model_notice_seen)
        return;
    show_legacy_model_notice = true;
}

void App::dismiss_legacy_model_notice() {
    settings.legacy_model_notice_seen = true;
    show_legacy_model_notice = false;
    settings.save();
}

void App::switch_to_clean_room_models() {
    settings.legacy_model_notice_seen = true;
    show_legacy_model_notice = false;
    if (tx_phase == TxPhase::idle && Models::shared().has_clean_room_models()) {
        settings.model_generation = ModelGeneration::clean_room;
    }
    settings.save();
}

void App::set_voice_source(VoiceSource source) {
    const VoiceSource resolved = voice_source_locked_to_microphone() ? VoiceSource::microphone : source;
    if (resolved == settings.voice_source) return;
    settings.voice_source = resolved;
    settings.save();
    if (tx_phase == TxPhase::transmitting && can_hot_switch() && active_transmit_mode() == TransmitMode::picture && settings.voice_enabled) {
        hot_switch_picture_overlay();
    }
}

bool App::handle_transmit_hotkey() {
    if (ptt_testing || cat_busy || decoding_recording()) return false;
    if (tx_phase != TxPhase::idle || (can_transmit() && !settings.callsign.empty())) {
        toggle_transmit();
        return true;
    }
    return false;
}

// ---------------------------------------------------------------- 同時送語音

bool App::voice_on() const { return voice::available() && settings.voice_enabled; }

bool App::pure_voice_selected() const { return voice::available() && settings.voice_only_enabled; }

bool App::can_switch_voice() const { return voice::available() && tx_phase == TxPhase::idle && !scheduled_run; }

VoiceLayout App::compatible_picture_voice_layout() const {
    return voice::picture_layout(modes::find(settings.tx_mode_id), settings.voice_layout);
}

static App::TransmitMode voice_target(VoiceLayout layout) {
    for (const auto& [mode, version] : App::kVoiceTargets) {
        if (version == layout) return mode;
    }
    // 暫停影像且保留原分頻時，按鈕仍對應目前的編解碼器。
    return split_nora(layout) ? App::TransmitMode::nora_v2 : App::TransmitMode::voice_v2;
}

static VoiceLayout target_voice_layout(App::TransmitMode target) {
    for (const auto& [mode, layout] : App::kVoiceTargets) {
        if (mode == target) return layout;
    }
    return VoiceLayout::standard;
}

App::TransmitMode App::active_transmit_mode() const {
    if (tx_phase == TxPhase::idle) {
        if (!pure_voice_selected() || scheduled_run) return TransmitMode::picture;
        return voice_target(settings.voice_only_layout);
    }
    // 熱切換時，上一段語音及其結束標記尚未送完。這時仍應顯示原本的語音模式。
    if (picture_pause_ == PicturePause::paused || (switching_pause_voice() && tx_voice_layout_ && voice_only(*tx_voice_layout_))) {
        return voice_target(tx_voice_layout_.value_or(VoiceLayout::voice_only_v2));
    }
    return TransmitMode::picture;
}

bool App::can_hot_switch() const {
    return voice::available() && engine_ && tx_phase == TxPhase::transmitting && !scheduled_run &&
           (picture_pause_ == PicturePause::off || picture_pause_ == PicturePause::paused);
}

bool App::can_edit_picture_overlay() const {
    if (tx_phase == TxPhase::idle) return can_switch_voice() && !pure_voice_selected();
    return can_hot_switch() && active_transmit_mode() == TransmitMode::picture;
}

bool App::is_reconfiguring_picture_overlay() const {
    return tx_phase == TxPhase::transmitting && picture_pause_ == PicturePause::pending && hot_switch_target_ == TransmitMode::picture;
}

bool App::can_hot_switch_to_picture() const {
    const int id = tx_has_picture_session_ ? tx_mode_id : settings.tx_mode_id;
    if (!modes::find(id)) return false;
    if (!live || tx_has_picture_session_ || last_source_rgb_.has_value() || latest_frame_ != nullptr) return true;
    switch (settings.source_kind) {
        case SourceKind::camera: return !cameras.empty();
        case SourceKind::video: return video_name.has_value();
        case SourceKind::images: return !image_files.empty();
    }
    return false;
}

void App::select_transmit_mode(TransmitMode mode) {
    if (tx_phase == TxPhase::idle) {
        if (mode == TransmitMode::picture) select_pure_voice(false);
        else select_pure_voice_layout(target_voice_layout(mode));
        return;
    }
    hot_switch_transmit(mode, true);
}

void App::set_picture_voice_enabled(bool enabled) {
    if (!can_edit_picture_overlay()) return;
    settings.voice_enabled = enabled;
    if (enabled) settings.voice_layout = compatible_picture_voice_layout();
    settings.save();
    if (tx_phase == TxPhase::transmitting) hot_switch_picture_overlay();
}

void App::set_picture_voice_layout(VoiceLayout layout) {
    if (!can_edit_picture_overlay() || voice_only(layout) || !voice::supports(modes::find(settings.tx_mode_id), layout)) return;
    settings.voice_layout = layout;
    settings.save();
    if (tx_phase == TxPhase::transmitting && settings.voice_enabled) hot_switch_picture_overlay();
}

void App::select_pure_voice(bool enabled) {
    if (!can_switch_voice() || enabled == pure_voice_selected()) return;
    clear_hamdv_reception();
    if (enabled) pause_source_video();
    settings.voice_only_enabled = enabled;
    if (started_ && settings.source_kind == SourceKind::camera) restart_source();
    settings.save();
}

void App::set_pure_voice_layout(VoiceLayout layout) {
    if (!can_switch_voice() || !voice_only(layout) || layout == settings.voice_only_layout) return;
    clear_hamdv_reception();
    settings.voice_only_layout = layout;
    settings.save();
}

void App::select_pure_voice_layout(VoiceLayout layout) {
    if (!can_switch_voice() || !voice_only(layout)) return;
    const bool entering = !pure_voice_selected();
    if (!entering && layout == settings.voice_only_layout) return;
    clear_hamdv_reception();
    if (entering) pause_source_video();
    settings.voice_only_layout = layout;
    settings.voice_only_enabled = true;
    if (entering && started_ && settings.source_kind == SourceKind::camera) restart_source();
    settings.save();
}

VoiceLayout App::reception_layout() const {
    if (!voice::available()) return VoiceLayout::standard;
    if (voice_rx_synced && (settings.receive_mode == ReceiveMode::automatic ||
                            (settings.receive_mode == ReceiveMode::image && split_nora(detected_layout_)))) return detected_layout_;
    return voice::receive_layout(settings.receive_mode);
}

bool App::can_select_receive_mode() const {
    return voice::available() && tx_phase == TxPhase::idle && !decoding_recording();
}

void App::select_receive_mode(ReceiveMode mode) {
    if (!can_select_receive_mode() || mode == settings.receive_mode) return;
    settings.receive_mode = mode;
    update_voice_reception();
    settings.save();
}

void App::update_voice_reception() {
    const auto mode = voice::available() ? settings.receive_mode : ReceiveMode::image;
    if (receive_mode_ == mode) return;
    const bool resume_pictures = voice_only(voice::receive_layout(receive_mode_)) && !voice_only(voice::receive_layout(mode));
    receive_mode_ = mode;
    clear_sync_state();
    clear_voice_state();
    if (receiving_voice_only() && !selecting_video_frames) selected_id.reset();
    if (!engine_) return;
    engine_->rx_worker.post([e = engine_.get(), mode, resume_pictures, revision = ++reception_revision_] {
        e->reception_revision = revision;
        e->rx_pending = RxUpdate();
        e->rx_synced.store(false);
        e->receive_mode = mode;
        e->voice_receiver = VoiceReceiver::create(mode);
        e->previous_split_nora = false;
        e->voice_snr.reset(e->rx_input);
        if (resume_pictures) e->reset_pictures();
        if (e->speech_track) e->speech_track->end_of_speech();
    });
}

bool App::voice_with_transmit() const {
    if (scheduled_run) return false;
    if (pure_voice_selected()) return true;
    const auto* mode = modes::find(settings.tx_mode_id);
    const auto layout = compatible_picture_voice_layout();
    return voice_on() && voice::supports(mode, layout) && !video_voice_problem();
}

std::optional<std::string> App::video_voice_problem() const {
    if (pure_voice_selected() || effective_voice_source() != VoiceSource::video) return std::nullopt;
    if (settings.source_kind != SourceKind::video || opening_video_ || !video_.is_open() || video_is_image)
        return L("影片音軌需要選擇影片檔作為發射來源");
    if (!video_.has_audio()) return L("這部影片沒有音軌，這次只送畫面");
    return std::nullopt;
}

/// 喇叭與送去電台的輸出，現在各是系統上的哪一個裝置。和上一次看的不一樣（設定改了、系統預設換了）就要重新決定喇叭能不能播。
std::string App::speaker_route() const {
    return physical_audio_device_name(settings.speaker, false) + "\n" + physical_audio_device_name(settings.output_device, false);
}

/// 先把「系統預設」釘在實體裝置上，再檢查並開同一個裝置。找不到時不能退回會自動改道的 SDL 預設串流。
std::optional<AudioDevice> App::selected_speaker() const {
    return settings.speaker.empty() ? current_default_audio_device(false) : resolve_audio_device(settings.speaker, false);
}

/// 解出來的語音從設定的喇叭播。開不了只是聽不到語音，接收照常。
void App::start_speaker() {
    speaker_warning.reset();
    speaker_device_ = 0;
    speaker_route_ = speaker_route();
    if (!engine_ || !voice::available()) return;
    const auto device = selected_speaker();
    if (!device) {
        speaker_warning = L("找不到播放語音的喇叭");
        return;
    }
    speaker_device_ = device->id;
    // 喇叭不可以是送去電台的那個輸出裝置：收到的語音會被送進電台的音訊輸入，電台開著 VOX 的話還會自己發射出去。
    // 比的是系統上實際的裝置，不是設定裡的名稱：一邊選「系統預設」、另一邊指名的正好就是現在的系統預設時，
    // 名稱不一樣，聲音卻從同一個裝置出去（Windows 插上電台的 USB 音效之後，常常就把它當成預設的輸出）。
    if (settings.speaker == settings.output_device || same_audio_device(device->name, settings.output_device, false)) {
        speaker_warning = L("喇叭和送去電台的輸出裝置是同一個，收到的語音不會播出來：請到設定裡另外選喇叭");
        note("語音的喇叭和電台的輸出裝置是同一個（「" + device->name + "」）：不播");
        return;
    }
    std::string error;
    if (engine_->start_speaker(device->id, &error)) {
        note("語音從「" + device->name + "」播出");
    } else {
        speaker_device_ = 0;  // 暫時開不了時，讓定期的裝置檢查重試
        speaker_warning = LF("無法開啟喇叭「%@」：%@", {device->name, error});
    }
}

bool App::show_speaker_warning() const {
    return speaker_warning && tx_phase == TxPhase::idle && !decoding_recording() &&
           (receiving_voice_only() || settings.voice_enabled || heard_voice_);
}

/// 這一次發射要和語音一起送：打開麥克風、開始編碼。麥克風開不了的話畫面照送，只是沒有語音。
void App::start_voice_path(VoiceLayout layout, bool force_mic) {
    if (!engine_) return;
    if (!force_mic && !voice_only(layout) && effective_voice_source() == VoiceSource::video) {
        if (const auto problem = video_voice_problem()) {
            notice = *problem;
            return;
        }
        std::string error;
        if (!engine_->voice_path.start(layout, tx_mode_id, VoiceSource::video, std::nullopt, &engine_->output, &error, false)) {
            notice = LF("無法讀取影片音軌：%@", {error});
            return;
        }
        tx_voice_active_ = voice_tx_on = true;
        tx_video_voice_ = true;
        const int session = tx_session_;
        video_.set_audio_sink([this](std::vector<float> pcm) { engine_->voice_path.speak(std::move(pcm)); }, [this, session](const std::string& path, const std::string& reason) {
            post_main([this, session, path, reason] {
                if (session != tx_session_ || opening_video_ || video_.path() != path || tx_voice_finished_) return;
                stop_video_voice(LF("無法讀取影片音軌：%@", {reason}));
            });
        });
        return;
    }
    std::optional<AudioDevice> device;
    if (!engine_->output.simulated) {
        device = resolve_audio_device(settings.microphone, true);
        if (!device) {
            notice = L("找不到麥克風，這次發射沒有語音");
            return;
        }
        // 麥克風不可以是接電台的那個輸入裝置：送出去的會是電台收到的聲音，不是自己講的話。
        // 和喇叭一樣，比的是系統上實際的裝置（見 start_speaker）
        if (same_audio_device(settings.microphone, settings.input_device, true)) {
            notice = L("麥克風和接電台的輸入裝置是同一個，這次發射沒有語音：請到設定裡另外選麥克風");
            note("語音的麥克風和電台的輸入裝置是同一個（「" + physical_audio_device_name(settings.microphone, true) + "」）：這次沒有語音");
            return;
        }
    }
    std::string error;
    if (layout == VoiceLayout::hf_split_v2 && !scheduled_run) tx_standard_on_pause_ = settings.standard_v2_on_pause;
    if (engine_->voice_path.start(layout, tx_mode_id, VoiceSource::microphone, device ? std::optional<SDL_AudioDeviceID>(device->id) : std::nullopt,
                                  &engine_->output, &error, true)) {
        tx_voice_active_ = true;
        tx_mic_ = true;
        tx_video_voice_ = false;
        voice_tx_on = true;
        if (device) microphone_name = device->name;
        note("和語音一起送：麥克風「" + (device ? device->name : std::string("（測試：不開裝置）")) + "」");
    } else {
        notice = LF("無法開啟麥克風「%@」：%@，這次發射沒有語音", {device ? device->name : std::string("—"), error});
    }
}

void App::stop_video_voice(const std::string& problem) {
    video_.set_audio_sink({});
    tx_voice_finished_ = true;
    engine_->voice_path.finish();
    voice_tx_on = false;
    notice = problem;
}

void App::clear_voice_state() {
    clear_hamdv_reception();
    voice_rx_synced = false;
    voice_status_expiry_.reset();
    detected_layout_ = VoiceLayout::standard;
    voice_rx_snr_db.reset();
    voice_rx_tuning.reset();
    heard_voice_ = false;
}

std::string App::voice_tuning_text() const {
    if (!voice_rx_tuning) return {};
    if (voice_rx_synced) {
        const auto offset = offset_text(voice_rx_tuning->offset_hz);
        return voice_rx_tuning->corrected ? LF("語音頻偏 %@ · 已自動校正", {offset}) : LF("語音頻偏 %@", {offset});
    }
    if (voice_rx_tuning->mistune > 0) return L("語音頻率偏高，嘗試自動校正");
    if (voice_rx_tuning->mistune < 0) return L("語音頻率偏低，嘗試自動校正");
    return {};
}

void App::debug_speak(std::vector<float> samples) {
    if (engine_) engine_->voice_path.speak(std::move(samples));
}

int App::debug_voice_gaps() const { return engine_ ? engine_->output.voice_gaps() : 0; }

bool App::debug_voice_starved() const { return engine_ && engine_->output.simulated_voice_starved(); }

void App::debug_use_simulated_speaker(std::function<void(const std::vector<float>&)> sink) {
    if (!engine_) return;
    engine_->speaker.simulated = true;
    engine_->speaker.simulated_sink = std::move(sink);
}

// ---------------------------------------------------------------- 本機唯讀 MCP

void App::update_mcp() {
    // reporting_allowed_ 只在正常啟動時成立。示範、快照、自測及限時啟動不公開任何資料。
    if (!reporting_allowed_ || !settings.mcp_enabled) {
        clear_mcp_clipboard();
        stop_mcp_claude();
        mcp_.reset();
        return;
    }
    if (!mcp_) {
        // 重啟 app 時圖片序號從 1 開始，不能讓代理用上次的 ID 取到不同圖片。
        mcp_prefix_ = std::to_string(std::chrono::system_clock::now().time_since_epoch().count()) + "-";
        mcp_.reset(nbtv_mcp_start("desktop", settings.mcp_images, settings.mcp_callsigns, settings.mcp_notify));
        set_mcp_claude_days(settings.claude_days);
        set_mcp_claude_cache_minutes(settings.claude_cache_minutes);
    } else {
        nbtv_mcp_permissions(mcp_.get(), settings.mcp_images, settings.mcp_callsigns, settings.mcp_notify);
    }
    publish_mcp_status();
}

bool App::start_mcp_http(int port) {
    return mcp_ && !mcp_http_port() && port != mcp_claude_port_ && port >= 1024 && port <= 65535 && nbtv_mcp_http_start(mcp_.get(), port);
}

void App::stop_mcp_http() {
    clear_mcp_clipboard();
    if (mcp_) nbtv_mcp_http_stop(mcp_.get());
}

bool App::rotate_mcp_http_token() {
    clear_mcp_clipboard();
    return mcp_http_port() && nbtv_mcp_http_rotate(mcp_.get());
}

bool App::copy_mcp_http_token() {
    const char* token = mcp_ ? nbtv_mcp_http_token(mcp_.get()) : nullptr;
    if (!token || !*token || !SDL_SetClipboardText(token)) return false;
    mcp_clipboard_until_ = uptime_seconds() + 60;
    return true;
}

void App::clear_mcp_clipboard() {
    // 只在使用者按過複製時檢查。權杖留在服務內，不另存副本，也不清掉後來複製的資料。
    if (!mcp_clipboard_until_) return;
    mcp_clipboard_until_ = 0;
    const char* token = mcp_ ? nbtv_mcp_http_token(mcp_.get()) : nullptr;
    if (!token || !*token) return;
    char* content = SDL_GetClipboardText();
    if (content && SDL_strcmp(content, token) == 0) SDL_ClearClipboardData();
    SDL_free(content);
}

bool App::set_mcp_claude_days(int days) {
    if (!mcp_ || !nbtv_mcp_claude_set_days(mcp_.get(), days)) return false;
    settings.claude_days = days;
    return true;
}

bool App::set_mcp_claude_cache_minutes(int minutes) {
    if (!mcp_ || !nbtv_mcp_claude_set_cache_minutes(mcp_.get(), minutes)) return false;
    settings.claude_cache_minutes = minutes;
    return true;
}

bool App::start_mcp_claude(int port) {
    if (!mcp_ || mcp_claude_port_ || port == mcp_http_port() || port < 1024 || port > 65535) return false;
    if (!nbtv_mcp_claude_start(mcp_.get(), port)) return false;
    mcp_claude_port_ = port;
    return true;
}

bool App::publish_mcp_claude(const std::string& origin) {
    return mcp_claude_port_ && origin.find('\0') == std::string::npos && nbtv_mcp_claude_publish(mcp_.get(), origin.c_str());
}

void App::stop_mcp_claude() {
    if (mcp_claude_port_) nbtv_mcp_claude_stop(mcp_.get());
    mcp_claude_port_ = 0;
}

bool App::renew_mcp_claude() {
    if (mcp_claude_url().empty()) return false;
    if (nbtv_mcp_claude_renew(mcp_.get())) return true;
    stop_mcp_claude();
    return false;
}

bool App::mcp_claude_connected() const {
    return mcp_claude_port_ && nbtv_mcp_claude_connected(mcp_.get());
}

std::string App::mcp_claude_url() const {
    const char* url = mcp_claude_port_ ? nbtv_mcp_claude_url(mcp_.get()) : nullptr;
    return url ? url : "";
}

std::string App::mcp_claude_code() const {
    const char* code = mcp_claude_port_ ? nbtv_mcp_claude_code(mcp_.get()) : nullptr;
    return code ? code : "";
}

void App::publish_mcp_status() {
    if (!mcp_) return;
    const bool locked = synced && !decoding_recording() && tx_phase == TxPhase::idle;
    nbtv_mcp_status(mcp_.get(), locked, locked ? rx_mode_id.value_or(0) : 0, locked ? snr_db.value_or(NAN) : NAN);
}

void App::test_mcp_notification() {
    // 沒有開啟通知時，代理仍可輪詢取得測試圖。
    if (!mcp_) return;
    // 直接交給 MCP，不經過發射機、電台或「最近收到」。
    constexpr int w = 192, h = 144;
    std::vector<std::uint8_t> rgb;
    if (settings.mcp_images) {
        rgb.reserve(w * h * 3);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                rgb.push_back(static_cast<std::uint8_t>(x * 255 / (w - 1)));
                rgb.push_back(static_cast<std::uint8_t>(y * 255 / (h - 1)));
                rgb.push_back(128);
            }
        }
    }
    const auto id = "test-" + mcp_prefix_ + std::to_string(next_frame_id_++);
    nbtv_mcp_receive(mcp_.get(), id.c_str(), 2, schedule::now(), 0, "", 0, 0, w, h,
                     rgb.empty() ? nullptr : rgb.data(), rgb.size());
}

// ---------------------------------------------------------------- 接收

void App::clear_sync_state() {
    synced = false;
    sync_callsign.clear();
    snr_db.reset();
    offset_hz.reset();
    rx_mode_id.reset();
    last_result = LastResult::none;
    publish_mcp_status();
}

// 一份更新裡有接收機的狀態與解出來的幀（has_status），或是瀑布圖的頻譜列，或是兩樣都有：
// 實際接收時這兩樣來自兩條執行緒（見 Engine），各交各的。
void App::apply(const RxUpdate& update) {
    if (update.recording && tx_phase != TxPhase::idle && live) {
        // 解錄音檔最後的那幾張在定時發射開始之後才到：只收進「最近收到」，接收的狀態不動（主畫面正在顯示送出的畫面）
        for (const DecodedFrame& frame : update.frames) add(frame, recording_time(frame), recording_tag_);
        return;
    }
    if (tx_phase != TxPhase::idle && live) return;
    if (update.has_status) {
        // 錄音檔裡的訊號不算「頻率上有人在送」（定時發射看的是這個）
        if (!update.recording && (update.synced || !update.frames.empty())) last_signal_time_ = clock();
        input_level_db = update.input_level_db;
        // 語音那一路的狀態和畫面的同步無關（對方可以只講話）
        if (live && !update.recording && update.received_at > 0) voice_status_expiry_ = update.received_at + 2.0;
        else voice_status_expiry_.reset();
        const bool current = !voice_status_expiry_ || uptime_seconds() < *voice_status_expiry_;
        const bool voice = current && update.voice_synced.value_or(false);
        const bool listening_to_pure = voice_rx_synced && receiving_voice_only();
        detected_layout_ = update.voice_report ? update.voice_report->layout : VoiceLayout::standard;
        voice_rx_synced = voice;
        if (voice && !listening_to_pure && receiving_voice_only() && !selecting_video_frames) selected_id.reset();
        if (voice && !update.recording) heard_voice_ = true;
        voice_rx_tuning = current && !update.recording && update.voice_synced.has_value() ? update.voice_tuning : std::nullopt;
        voice_rx_snr_db = voice && std::isfinite(update.voice_snr_db) ? std::optional<double>(std::round(update.voice_snr_db)) : std::nullopt;
        for (const DecodedFrame& frame : update.frames) {
            if (update.recording) add(frame, recording_time(frame), recording_tag_, update.generation);
            else {
                add(frame, schedule::now(), 0, update.generation);
                // 只有即時收圖能送到 Muse。錄音回放、無法解出的幀和來不及解的幀都不算。
                if (muse.enabled() && !decoding_recording() && tx_phase == TxPhase::idle &&
                    !frame.skipped && frame.decoded && frame.picture) {
                    const auto& image = history.front();
                    muse.receive(image.id, image.mode_id, image.snr_db, image.callsign, image.hq_groups,
                                 image.hq_received, image.picture);
                }
            }
        }
        report_hamdv_reception(update);
        if (reporter_ && reporter_status_ == NBTV_REPORTER_ONLINE) {
            const auto spots = update.voice_spots(voice::receive_layout(receive_mode_), uptime_seconds());
            if (!spots.empty()) {
                update_reporter();
                if (reporter_status_ == NBTV_REPORTER_ONLINE) {
                    for (const auto& spot : spots) {
                        if (spot.mode == NBTV_REPORTER_MODE_RADEV2) nbtv_reporter_rx_radev2(reporter_.get(), spot.snr_db);
                        else if (spot.mode == NBTV_REPORTER_MODE_RADEV1) nbtv_reporter_rx_radev1(reporter_.get(), spot.snr_db);
                        else nbtv_reporter_rx(reporter_.get(), spot.call.c_str(), spot.snr_db);
                    }
                }
            }
        }
        if (update.synced) {
            synced = true;
            rx_mode_id = update.mode_id;
            snr_db = update.snr_valid ? std::optional<double>(update.snr_db) : std::nullopt;
            offset_hz = update.offset_hz;
            if (!update.recording) publish_mcp_status();
        } else if (synced || update.frames.empty()) {
            clear_sync_state();
        }
    }
    append_spectrum(update.spectrum_rows, update.rows_synced ? WaterfallStore::Reference::hold : WaterfallStore::Reference::noise);
}

void App::add(const DecodedFrame& frame, double time, int recording, int rx_session) {
    if (frame.skipped) {
        // 幀收到了，但這台電腦來不及解畫面（Engine 請接收機先不解）。第一次發生時在底列說明，之後只記在「上一張」那一列
        last_result = LastResult::skipped;
        if (frame.header_ok && !frame.callsign.empty()) sync_callsign = frame.callsign;
        if (skipped_frames++ == 0) {
            notice = L("這台電腦解一張畫面比收一張還久，來不及的畫面會略過");
            note("解畫面的速度跟不上，開始略過來不及的畫面");
        }
        return;
    }
    if (!frame.decoded || !frame.picture) {
        // 幀收到了，但對方用的是另一份權重（或沒有那個模式的權重檔）
        last_result = frame.model_missing ? LastResult::model_missing : LastResult::failed;
        return;
    }
    last_result = LastResult::ok;
    if (frame.header_ok && !frame.callsign.empty()) sync_callsign = frame.callsign;
    ReceivedFrame received;
    const bool hq = frame.hq_id.reception_id != 0;
    received.picture = frame.picture;
    received.mode_id = frame.mode_id;
    received.callsign = hq ? frame.hq_id.callsign : frame.header_ok ? frame.callsign : std::string();
    received.sequence = hq ? frame.hq_id.picture_number : frame.header_ok ? frame.sequence : -1;
    received.hq_groups = frame.hq_groups;
    received.hq_received = frame.hq_received;
    received.hq_reception_id = frame.hq_id.reception_id;
    received.air_time_factor = frame.air_time_factor;
    received.decoded_model_id = frame.decoded_model_id;
    received.time = time;
    received.recording = recording;
    received.rx_session = rx_session;
    if (rx_session) received.air_start = static_cast<double>(frame.picture_start_sample) * frame.air_time_factor / NBTV_DUPLEX_PICTURE_RATE;
    received.speech = frame.speech;
    received.snr_db = frame.snr_db;
    received.voice_snr_db = frame.voice_snr_db;
    received.voice_nora = frame.voice_nora;
    received.contact_tag = frame.contact_tag;
    if (hq) {
        const auto prior = std::find_if(history.begin(), history.end(), [&](const ReceivedFrame& f) {
            return f.rx_session == rx_session && f.hq_reception_id == received.hq_reception_id;
        });
        if (prior != history.end()) {
            received.id = prior->id;
            history.erase(prior);
        }
    }
    if (!received.id) received.id = next_frame_id_++;
    history.push_front(std::move(received));
    if (mcp_ && recording == 0 && !decoding_recording() && tx_phase == TxPhase::idle) {
        const auto& item = history.front();
        const auto& picture = *item.picture;
        nbtv_mcp_receive(mcp_.get(), (mcp_prefix_ + std::to_string(item.id)).c_str(), item.mode_id, item.time, item.snr_db,
                         settings.mcp_callsigns ? item.callsign.c_str() : "", item.hq_groups, item.hq_received,
                         picture.width(), picture.height(), settings.mcp_images ? picture.rgb.data() : nullptr,
                         settings.mcp_images ? picture.rgb.size() : 0);
    }
    while (history.size() > kHistoryLimit) {
        muse.forget(history.back().id);
        if (mcp_) nbtv_mcp_forget(mcp_.get(), (mcp_prefix_ + std::to_string(history.back().id)).c_str());
        video_frame_ids.erase(history.back().id);
        history.pop_back();
    }
    // 有新的畫面進來：主畫面一律換成它。先前點選來看的那一張還在「最近收到」裡，要看可以再點
    selected_id.reset();
}

void App::append_spectrum(const std::vector<std::array<float, kSpectrumBins>>& rows, WaterfallStore::Reference reference) {
    for (const auto& row : rows) waterfall.append(row, reference);
}

/// 主畫面優先顯示手選的圖。自動顯示時，收圖模式跟隨最新一張，純語音模式顯示語音狀態。
const App::ReceivedFrame* App::displayed_frame() const {
    if (selected_id) {
        for (const ReceivedFrame& frame : history) {
            if (frame.id == *selected_id) return &frame;
        }
    }
    return history.empty() || receiving_voice_only() ? nullptr : &history.front();
}

void App::select(const ReceivedFrame& frame) {
    // 收圖模式點最新一張會恢復跟隨；純語音模式再點目前這張回到即時瀑布圖。
    if (receiving_voice_only() && selected_id && *selected_id == frame.id) {
        selected_id.reset();
        return;
    }
    if (!receiving_voice_only() && !history.empty() && frame.id == history.front().id) selected_id.reset();
    else selected_id = frame.id;
}

bool App::is_displayed(const ReceivedFrame& frame) const {
    const ReceivedFrame* shown = displayed_frame();
    return shown != nullptr && shown->id == frame.id;
}

void App::clear_recent(const std::set<std::uint64_t>& ids) {
    if (!can_clear_recent() || ids.empty()) return;
    selecting_video_frames = false;
    video_frame_ids.clear();
    selected_id.reset();
    for (const auto id : ids) muse.forget(id);
    // 等待確認時仍在接收，保留開啟對話框後收到的新圖。
    std::erase_if(history, [&](const ReceivedFrame& frame) {
        if (!ids.count(frame.id)) return false;
        if (mcp_) nbtv_mcp_forget(mcp_.get(), (mcp_prefix_ + std::to_string(frame.id)).c_str());
        return true;
    });
}

std::string App::export_file_name(const ReceivedFrame& frame) {
    const std::string call = frame.callsign.empty() ? "unknown" : slashes_to_dashes(frame.callsign);
    return "NBTV-" + call + "-" + schedule::stamp_text(frame.time) + ".png";
}

void App::save_displayed_frame(const std::string& path) {
    const ReceivedFrame* frame = displayed_frame();
    if (frame == nullptr || !frame->picture) return;
    // 和收到的畫面一樣大的 PNG（96×72，模式 4–7 與 15 是 192×144），像素完全相同
    if (!write_png(path, frame->picture->rgb.data(), frame->picture->width(), frame->picture->height())) notice = LF("存檔失敗：%@", {path});
}

// 那一張畫面所在的「一段」：同一個呼號、一張接一張，中間的空檔都不到 10 秒。回傳的順序由舊到新。
//
// 空檔是前一張收完到後一張開始送之間的時間（後一張收完的時刻減掉它那個模式一張的長度，再減前一張收完的時刻），
// 所以連續發射時是 0，中間漏掉一張時是一張的長度。
// 標頭沒有解出來、不知道呼號的畫面，時間接得上就跟著前面那一段（它是一段的開頭的話，跟著後面的）。
// 每一張畫面只屬於一段：不論從一段裡的哪一張問，得到的都是同一段。
std::vector<App::ReceivedFrame> App::sequence(std::uint64_t id, const std::deque<ReceivedFrame>& history) {
    std::size_t index = history.size();
    for (std::size_t i = 0; i < history.size(); ++i) {
        if (history[i].id == id) index = i;
    }
    if (index == history.size()) return {};
    // older 收完之後到 newer 開始送，中間的空檔夠不夠短
    const auto contiguous = [](const ReceivedFrame& older, const ReceivedFrame& newer) {
        if (older.rx_session != newer.rx_session || older.recording != newer.recording) return false;
        if (older.air_start && newer.air_start) {
            const ModeInfo* previous = modes::find(older.mode_id);
            const double hold = previous ? previous->picture_seconds(older.hq_groups) * older.air_time_factor : 1.0;
            const double gap = *newer.air_start - *older.air_start;
            return gap > 0 && gap - hold < kSequenceGapSeconds;
        }
        const ModeInfo* mode = modes::find(newer.mode_id);
        const double started = newer.time - (mode != nullptr ? mode->picture_seconds(newer.hq_groups) * newer.air_time_factor : 0.0);
        return started - older.time < kSequenceGapSeconds;
    };
    // 1. 時間上接在一起的那一串（history 是新的在前：往後是更早的，往前是更晚的）
    std::size_t oldest = index, newest = index;
    while (oldest + 1 < history.size() && contiguous(history[oldest + 1], history[oldest])) ++oldest;
    while (newest > 0 && contiguous(history[newest], history[newest - 1])) --newest;
    // 2. 這一串由舊到新照呼號分段：出現和這一段不一樣的呼號就是下一段的開頭
    std::vector<std::vector<ReceivedFrame>> groups;
    std::string callsign;
    for (std::size_t i = oldest + 1; i-- > newest;) {
        const ReceivedFrame& frame = history[i];
        if (groups.empty() || (!frame.callsign.empty() && !callsign.empty() && frame.callsign != callsign)) {
            groups.push_back({frame});
            callsign = frame.callsign;
        } else {
            groups.back().push_back(frame);
            if (callsign.empty()) callsign = frame.callsign;
        }
    }
    for (const auto& group : groups) {
        for (const ReceivedFrame& frame : group) {
            if (frame.id == id) return group;
        }
    }
    return {};
}

std::vector<App::ReceivedFrame> App::displayed_sequence() const {
    const ReceivedFrame* frame = displayed_frame();
    return frame != nullptr ? sequence(frame->id, history) : std::vector<ReceivedFrame>();
}

std::vector<App::ReceivedFrame> App::video_frames() const {
    if (!selecting_video_frames) return displayed_sequence();
    std::vector<ReceivedFrame> frames;
    for (auto it = history.rbegin(); it != history.rend(); ++it) {
        if (video_frame_ids.count(it->id)) frames.push_back(*it);
    }
    return frames;
}

std::string App::frame_model_name(const ReceivedFrame& frame) {
    if (frame.decoded_model_id != 0) {
        const std::string name = Models::shared().name_by_id(frame.decoded_model_id);
        if (!name.empty()) return name;
        char hex[16];
        std::snprintf(hex, sizeof hex, "%08X", static_cast<unsigned int>(frame.decoded_model_id));
        return hex;
    }
    const ModeInfo* mode = modes::find(frame.mode_id);
    return mode ? mode->model_name_for_groups(frame.hq_groups) : std::string();
}

std::string App::frame_stamp(const ReceivedFrame& frame, bool for_video) {
    std::string label = "SNR " + snr_text(frame.snr_db);
    const std::string model_name = frame_model_name(frame);
    if (!model_name.empty()) label += " · " + model_name;
    if (!for_video) return label;
    if (frame.voice_snr_db) label += (frame.voice_nora ? " · NORA V2 SNR " : " · RADE V2 SNR ") + snr_text(*frame.voice_snr_db);
    return schedule::date_text(frame.time) + " · " + label;
}

std::string App::video_file_name(const std::vector<ReceivedFrame>& frames) {
    std::string known;
    for (const ReceivedFrame& frame : frames) {
        if (!frame.callsign.empty()) {
            known = frame.callsign;
            break;
        }
    }
    const std::string call = known.empty() ? "unknown" : slashes_to_dashes(known);
    return "NBTV-" + call + "-" + schedule::stamp_text(frames.empty() ? schedule::now() : frames.front().time) + ".mp4";
}

App::VideoTimeline App::video_timeline(const std::vector<ReceivedFrame>& frames, bool stamp_snr, bool selected_only) {
    VideoTimeline timeline;
    if (frames.empty()) return timeline;
    double start = 0.0;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const ReceivedFrame& frame = frames[i];
        const ModeInfo* mode = modes::find(frame.mode_id);
        const double duration = mode ? mode->picture_seconds(frame.hq_groups) * frame.air_time_factor : 1.0;
        const auto* next = i + 1 < frames.size() ? &frames[i + 1] : nullptr;
        const bool same_session = next && next->rx_session == frame.rx_session && next->recording == frame.recording;
        const bool continuous = !selected_only && same_session && next->speech;
        const auto limit = frame.speech ? (continuous ? frame.speech->count : std::llround(duration * SpeechTrack::kRate)) : 0;
        timeline.pictures.push_back({frame.picture, start, stamp_snr ? frame_stamp(frame, true) : std::string(), frame.speech, limit});
        if (!next) {
            timeline.last_hold = std::max(1.0, duration);
        } else {
            const double gap = next->air_start.value_or(next->time) - frame.air_start.value_or(frame.time);
            start += selected_only ? (same_session && gap > 0 ? std::min(gap, duration) : duration) : gap;
        }
    }
    return timeline;
}

namespace {

// Exclusive reservation in the destination directory; the final rename cannot cross filesystems.
std::string stage_movie(const std::string& target, std::string& error) {
    const auto slash = target.find_last_of("/\\");
    const auto parent = slash == std::string::npos ? std::string{} : target.substr(0, slash + 1);
    static std::atomic<unsigned> serial{0};
    for (int attempt = 0; attempt < 16; ++attempt) {
        const auto path = parent + ".nbtv-" + std::to_string(SDL_GetTicksNS()) + "-" + std::to_string(serial++) + ".mp4";
        if (auto* file = SDL_IOFromFile(path.c_str(), "wbx")) {
            if (SDL_CloseIO(file)) return path;
            error = SDL_GetError();
            SDL_RemovePath(path.c_str());
            return {};
        }
        error = SDL_GetError();
        SDL_PathInfo info{};
        if (!SDL_GetPathInfo(path.c_str(), &info)) break;
    }
    return {};
}

// Audio boundaries come from the same rounded video-frame counts actually sent to FFmpeg.
std::vector<std::int64_t> movie_frame_ends(const App::VideoTimeline& timeline) {
    std::vector<std::int64_t> ends;
    std::int64_t frames = 0;
    for (std::size_t i = 0; i < timeline.pictures.size(); ++i) {
        const auto& picture = timeline.pictures[i];
        if (picture.picture) {
            const double end = i + 1 < timeline.pictures.size() ? timeline.pictures[i + 1].start : picture.start + timeline.last_hold;
            frames = std::max<std::int64_t>(frames + 1, std::llround(end * sequence_video::kFrameRate));
        }
        ends.push_back(frames);
    }
    return ends;
}

bool movie_audio(const std::vector<App::VideoPicture>& pictures, const std::vector<std::int64_t>& ends,
                 std::unique_ptr<SpeechDirectory>& directory, std::string& path, std::string& error) {
    std::vector<std::int64_t> counts;
    std::int64_t previous = 0;
    bool heard = false;
    for (std::size_t i = 0; i < pictures.size(); ++i) {
        const auto end = (ends[i] * SpeechTrack::kRate + sequence_video::kFrameRate / 2) / sequence_video::kFrameRate;
        counts.push_back(end - previous);
        previous = end;
        const auto& p = pictures[i];
        if (p.speech && p.speech->has_audio(std::min(counts.back(), p.speech_limit))) heard = true;
    }
    if (!heard) return true;
    directory = std::make_unique<SpeechDirectory>();
    path = directory->file("soundtrack.pcm");
    auto* out = path.empty() ? nullptr : SDL_IOFromFile(path.c_str(), "wb");
    if (!out) { error = SDL_GetError(); return false; }
    std::array<std::int16_t, 4096> pcm{};
    bool ok = true;
    for (std::size_t i = 0; ok && i < pictures.size(); ++i) {
        const auto& p = pictures[i];
        for (std::int64_t pos = 0; ok && pos < counts[i];) {
            const auto n = std::min<std::int64_t>(pcm.size(), counts[i] - pos);
            std::fill_n(pcm.begin(), n, 0);
            const auto available = std::min(n, p.speech_limit - pos);
            if (p.speech && available > 0) ok = p.speech->read(pos, std::span(pcm).first(available));
            if (ok) ok = SDL_WriteIO(out, pcm.data(), 2 * n) == static_cast<std::size_t>(2 * n);
            pos += n;
        }
    }
    if (!SDL_CloseIO(out)) ok = false;
    if (!ok) error = SDL_GetError();
    return ok;
}
} // namespace

// 每秒 24 格、960×720（96×72 的畫面每個像素放大成 10×10，192×144 的放大成 5×5，不內插）。
// 編碼交給 ffmpeg：把畫面照原來的大小一格一格從管線送給它，由它放大。一段裡的畫面大小不一樣時（中途換了模式），
// 照最大的那一種送：小的先在這裡把每個像素原樣重複成一樣大，影片裡看到的格子和它自己直接放大的相同。
//
// 要印訊雜比的時候，字是這裡自己畫的（見 VideoStamp）：字只蓋住影片左上角的一小塊，所以不把 960×720 的整格畫面送過去
// （一格 2 MB，管線會慢得多），而是把「印好字的那一小塊」接在畫面右邊一起送——送過去的一格是
// 「原來大小的畫面 ｜ 那一小塊（已經是影片的大小）」，ffmpeg 把左邊放大成 960×720，再把右邊那一塊原樣貼回左上角。
// 那一小塊是從 sequence_video::frame_image 切下來的，所以貼上去之後就是那一格該有的樣子。
void App::export_sequence(const std::vector<ReceivedFrame>& frames, const std::string& path, std::function<void(bool)> completion, bool selected_only) {
    if (frames.empty() || exporting_video) return;
    const std::string ffmpeg = FileSource::ffmpeg_path();
    if (ffmpeg.empty()) {
        notice = LF("影片存檔失敗：%@", {L("這台電腦沒有裝 ffmpeg")});
        if (completion) completion(false);
        return;
    }
    exporting_video = true;
    const VideoTimeline timeline = video_timeline(frames, settings.stamp_video_snr, selected_only);
    const bool wanted = settings.stamp_video_snr;
    ++*saving_jobs_;
    io_worker_->post([this, timeline, wanted, path, ffmpeg, completion, saving = saving_jobs_] {
        // 這件存檔的工作做完（不論成不成功）就少一件
        const std::shared_ptr<void> saved(nullptr, [saving](void*) { --*saving; });
        const double fps = sequence_video::kFrameRate;
        const std::vector<VideoPicture>& pictures = timeline.pictures;
        // 送給 ffmpeg 的畫面多大：這一段裡最大的那一種
        PictureSize sent = kStandardPicture;
        bool sized = false;
        for (const VideoPicture& picture : pictures) {
            if (!picture.picture) continue;
            if (!sized || picture.picture->size.rgb_bytes() > sent.rgb_bytes()) sent = picture.picture->size;
            sized = true;
        }
        // 要印的字佔影片畫面的哪一塊：每一張的字不一樣長，取最寬的。邊界對齊到偶數的像素（影片的色度是兩個像素一格）
        int left = 0, top = 0, right = 0, bottom = 0;
        if (wanted) {
            for (const VideoPicture& picture : pictures) {
                const VideoStamp::Rect rect = VideoStamp::rect_for(picture.label);
                if (rect.width <= 0 || rect.height <= 0) continue;
                if (right == 0) {
                    left = rect.x;
                    top = rect.y;
                }
                left = std::min(left, rect.x);
                top = std::min(top, rect.y);
                right = std::max(right, rect.x + rect.width);
                bottom = std::max(bottom, rect.y + rect.height);
            }
            left -= left % 2;
            top -= top % 2;
            right += right % 2;
            bottom += bottom % 2;
        }
        const int patch_width = right - left, patch_height = bottom - top;
        // 找不到字型（或那一塊放不進畫面）時印不了：影片照存，結果裡說明沒有印
        const bool stamping = wanted && patch_width > 0 && patch_height > 0 && right <= sequence_video::kWidth && bottom <= sequence_video::kHeight;
        const int frame_width = sent.width + (stamping ? patch_width : 0), frame_height = stamping ? std::max(sent.height, patch_height) : sent.height;

        Process::Options options;
        options.args = {ffmpeg, "-y", "-nostdin", "-hide_banner", "-loglevel", "error", "-f", "rawvideo", "-pix_fmt", "rgb24",
                        "-s", std::to_string(frame_width) + "x" + std::to_string(frame_height), "-r", std::to_string(sequence_video::kFrameRate), "-i", "pipe:0"};
        const auto ends = movie_frame_ends(timeline);
        std::unique_ptr<SpeechDirectory> audio_directory;
        std::string audio, reason;
        const bool audio_ready = movie_audio(pictures, ends, audio_directory, audio, reason);
        if (!audio.empty()) options.args.insert(options.args.end(), {"-f", "s16le", "-ar", "16000", "-ac", "1", "-i", audio});
        const std::string size = std::to_string(sequence_video::kWidth) + ":" + std::to_string(sequence_video::kHeight);
        if (stamping) {
            const std::string graph = "[0:v]split[picture][corner];[picture]crop=" + std::to_string(sent.width) + ":" + std::to_string(sent.height) + ":0:0,scale=" + size +
                                      ":flags=neighbor[large];[corner]crop=" + std::to_string(patch_width) + ":" + std::to_string(patch_height) + ":" + std::to_string(sent.width) +
                                      ":0[stamp];[large][stamp]overlay=" + std::to_string(left) + ":" + std::to_string(top) + "[out]";
            options.args.insert(options.args.end(), {"-filter_complex", graph, "-map", "[out]"});
        } else {
            options.args.insert(options.args.end(), {"-vf", "scale=" + size + ":flags=neighbor", "-map", "0:v:0"});
        }
        if (!audio.empty()) options.args.insert(options.args.end(), {"-map", "1:a:0", "-c:a", "aac", "-b:a", "32k"});
        const auto staging = audio_ready ? stage_movie(path, reason) : std::string{};
        options.args.insert(options.args.end(), {"-pix_fmt", "yuv420p", "-movflags", "+faststart", staging});
        options.pipe_stdin = true;
        options.pipe_stderr = true;
        auto process = staging.empty() ? nullptr : Process::spawn(options, &reason);
        bool ok = process != nullptr;
        std::int64_t written = 0;
        if (ok) {
            auto errors = std::async(std::launch::async, [&] { return trim(read_all(process->err())); });
            std::vector<std::uint8_t> packed(static_cast<std::size_t>(frame_width) * static_cast<std::size_t>(frame_height) * 3, 0);
            // 每一張要佔幾格：照它和下一張相隔的時間，四捨五入到整格（至少一格）；累計起來算，誤差才不會一路加上去
            for (std::size_t i = 0; i < pictures.size() && ok; ++i) {
                if (!pictures[i].picture) continue;
                const auto target = ends[i];
                // 比這一段裡最大的畫面小的那幾張：每個像素原樣重複，放大成一樣大
                const Picture shown = replicate_picture(*pictures[i].picture, sent);
                const std::uint8_t* data = shown.rgb.data();
                if (stamping) {
                    // 左邊是原來大小的畫面，右邊是影片那一格（印好字的）左上角的那一塊
                    const std::vector<std::uint8_t> full = sequence_video::frame_image(*pictures[i].picture, pictures[i].label);
                    const std::size_t row = static_cast<std::size_t>(sent.width) * 3;
                    for (int y = 0; y < sent.height; ++y) {
                        std::copy_n(data + static_cast<std::size_t>(y) * row, row, packed.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(y) * static_cast<std::size_t>(frame_width) * 3));
                    }
                    for (int y = 0; y < patch_height; ++y) {
                        std::copy_n(full.begin() + static_cast<std::ptrdiff_t>((static_cast<std::size_t>(top + y) * sequence_video::kWidth + static_cast<std::size_t>(left)) * 3), patch_width * 3,
                                    packed.begin() + static_cast<std::ptrdiff_t>((static_cast<std::size_t>(y) * static_cast<std::size_t>(frame_width) + static_cast<std::size_t>(sent.width)) * 3));
                    }
                    data = packed.data();
                }
                // 這一張顯示到下一張開始為止：同一格畫面重複送，影片的格率才是固定的每秒 24 格
                for (; written < target && ok; ++written) ok = write_exact(process->in(), data, stamping ? packed.size() : shown.rgb.size());
            }
            process->close_stdin();
            int code = 0;
            const bool finished = process->wait(120.0, &code);
            if (!finished) process->kill(true);
            reason = errors.get();
            SDL_PathInfo info{};
            ok = ok && finished && code == 0 && written > 0 && SDL_GetPathInfo(staging.c_str(), &info) && info.type == SDL_PATHTYPE_FILE && info.size > 0;
            if (ok && !SDL_RenamePath(staging.c_str(), path.c_str())) {
                reason = SDL_GetError();
                ok = false;
            }
        }
        if (!ok && !staging.empty()) SDL_RemovePath(staging.c_str());
        if (!audio.empty()) SDL_RemovePath(audio.c_str());
        const int count = static_cast<int>(pictures.size());
        const double seconds = static_cast<double>(written) / fps;
        const bool stamped = stamping || !wanted;
        post_main([this, ok, stamped, reason, path, count, seconds, completion] {
            exporting_video = false;
            if (!ok) notice = LF("影片存檔失敗：%@", {reason.empty() ? path : reason});
            else if (!stamped) notice = LF("影片已存成「%@」，但找不到字型，沒有印上訊雜比", {base_name(path)});
            else notice = LF("影片已存成「%@」：%d 張，%@", {base_name(path), count, clock_text(seconds)});
            if (completion) completion(ok);
        });
    });
}

// ---------------------------------------------------------------- 發射來源

void App::set_source_kind(SourceKind kind) {
    if (settings.source_kind == kind) {
        // 鏡頭模式固定鎖定為麥克風
        if (kind == SourceKind::camera && settings.voice_source != VoiceSource::microphone) {
            settings.voice_source = VoiceSource::microphone;
            settings.save();
        }
        return;
    }
    tx_resume_video_ = false;
    if (settings.source_kind == SourceKind::images) invalidate_image_lookahead(true);
    schedule_restore_source_.reset();   // 定時發射中使用者自己換了來源：結束後就不再換回去
    settings.source_kind = kind;
    // 鏡頭模式固定鎖定為麥克風；圖片序列也沒有影片音軌，語音來源換成麥克風。
    // 換回影片檔時不會自動換回影片音軌。定時發射暫時換成影片檔、送完換回來的那兩次不經過這裡，語音來源不受影響
    if (kind != SourceKind::video && settings.voice_source == VoiceSource::video) settings.voice_source = VoiceSource::microphone;
    restart_source();
}

void App::select_camera(const std::string& name) {
    settings.camera_name = name;
    restart_source();
}

/// 目前選的鏡頭名稱。
std::string App::camera_name() const {
    for (const CameraInfo& camera : cameras) {
        if (camera.name == settings.camera_name) return camera.name;
    }
    return cameras.empty() ? L("沒有鏡頭") : cameras.front().name;
}

void App::restart_source() {
    if (!live) return;
    source_message.reset();
    clear_source_frame();
    switch (settings.source_kind) {
    case SourceKind::camera:
        if (!opening_video_) video_.pause();
        video_playing = false;
        if (pure_voice_selected()) camera_.stop(); else start_camera();
        break;
    case SourceKind::video:
        camera_.stop();
        if (opening_video_) break;   // 開完會自己接手
        if (!video_.is_open()) {
            source_message = L("還沒選擇影片檔");
        } else if (!pure_voice_selected() && picture_pause_ == PicturePause::off && settings.loop_video && !video_.is_image()) {
            video_.play();   // 不循環的影片停在原來的位置，按下發射才開始播（見 go_on_air）
        }
        break;
    case SourceKind::images:
        camera_.stop();
        if (!opening_video_) video_.pause();
        video_playing = false;
        // 預覽（下一張要送的那一張）由 ui_tick 讀進來（見 refresh_image_preview）
        if (image_files.empty()) source_message = L("還沒選擇圖片");
        break;
    }
}

PictureSize App::tx_picture_size() const {
    // tx_mode_id 在沒有發射時由 ui_tick 跟著設定走，會慢一拍（不碰裝置的示範圖裡根本不跑）：直接看設定
    const ModeInfo* mode = modes::find(tx_phase == TxPhase::idle ? settings.tx_mode_id : tx_mode_id);
    return mode != nullptr ? mode->picture : kStandardPicture;
}

/// 畫布目前的圖層；沒有打開（或沒有字）時是空的。設定或畫面的大小改了就在這裡重算一次（不到一毫秒）。
std::shared_ptr<const CanvasLayer> App::current_canvas() {
    const std::optional<CanvasStyle> style = settings.canvas_style();
    const PictureSize picture = tx_picture_size();
    if (!canvas_ever_built_ || style != canvas_built_ || picture != canvas_built_picture_) {
        canvas_ever_built_ = true;
        canvas_built_ = style;
        canvas_built_picture_ = picture;
        canvas_layer_ = style ? CanvasLayer::make(*style, picture) : nullptr;
        ++canvas_version_;
    }
    return canvas_layer_;
}

Picture App::apply_canvas(const Picture& picture) {
    const std::shared_ptr<const CanvasLayer> layer = current_canvas();
    return layer ? layer->apply(picture) : picture;
}

/// 打開、關掉畫布。第一次打開而還沒有填字的時候，先填上「CQ 呼號」。
void App::set_canvas_enabled(bool on) {
    if (on && trim(settings.canvas_text).empty()) settings.canvas_text = settings.callsign.empty() ? "CQ" : "CQ " + settings.callsign;
    settings.canvas_enabled = on;
}

/// 換了來源（或換了影片檔）：上一個來源留下的畫面不能再顯示，也不能再拿來發射。
void App::clear_source_frame() {
    ++source_epoch_;
    latest_frame_.reset();
    ++latest_version_;
    video_frame_version_ = static_cast<std::uint64_t>(-1);
    preview_version_ = static_cast<std::uint64_t>(-1);
    image_preview_key_.reset();
    last_source_rgb_.reset();
    source_preview.reset();
    source_size.reset();
}

void App::start_camera() {
    // 開發用：設了 NBTV_NO_DEVICES 就完全不開鏡頭
    if (std::getenv("NBTV_NO_DEVICES") != nullptr) {
        source_message = L("沒有開鏡頭（NBTV_NO_DEVICES）");
        return;
    }
    if (const std::optional<std::string> error = camera_.start(settings.camera_name)) source_message = *error;
}

/// 上次選的影片檔還在的話，啟動時自動開啟：定時發射播的就是它，不必每次開 app 都重選。
void App::reopen_last_video() {
    if (settings.video_path.empty() || video_.is_open() || opening_video_) return;
    SDL_PathInfo info{};
    if (!SDL_GetPathInfo(settings.video_path.c_str(), &info) || info.type != SDL_PATHTYPE_FILE) return;
    open_video(settings.video_path, false);
}

// autoplay 沒有給時照「循環播放」的設定：循環的影片開了就播；不循環的停在開頭，按下發射才開始播、播完自動停止發射。
// 來源不是影片檔的時候（從定時發射的面板選影片）只開啟，不播放。
void App::open_video(const std::string& path, bool remember, std::optional<bool> autoplay, std::function<void(bool)> completion) {
    if (opening_video_) return;
    if (settings.source_kind == SourceKind::video) {
        source_message.reset();
        clear_source_frame();
    }
    video_.set_loop(settings.loop_video && !scheduled_run);
    opening_video_ = true;
    video_playing = false;
    io_worker_->post([this, path, remember, autoplay, completion] {
        const std::optional<std::string> error = video_.open(path);
        post_main([this, path, remember, autoplay, completion, error] {
            opening_video_ = false;
            if (!error) {
                video_name = base_name(path);
                video_is_image = video_.is_image();
                video_duration = video_.duration();
                video_position = 0;
                video_frame_version_ = static_cast<std::uint64_t>(-1);
                if (remember) settings.video_path = path;   // 使用者自己選的記下來，下次啟動時自動開啟
                const bool is_source = settings.source_kind == SourceKind::video;
                if (is_source && tx_voice_active_ && !tx_voice_finished_ && settings.voice_source == VoiceSource::video) {
                    if (const auto problem = video_voice_problem()) stop_video_voice(*problem);
                }
                if (!pure_voice_selected() && !video_is_image && autoplay.value_or(settings.loop_video && is_source)) {
                    if (picture_pause_ == PicturePause::off) video_.play();
                    else tx_resume_video_ = is_source;
                }
            } else {
                video_name.reset();
                video_is_image = false;
                video_duration = 0;
                // 來源是鏡頭時，預覽那一格是鏡頭的地方，訊息改放底列
                if (settings.source_kind == SourceKind::video) source_message = *error;
                else notice = LF("無法播放影片檔「%@」", {base_name(path)});
            }
            if (completion) completion(!error);
        });
    });
}

void App::toggle_video_playback() {
    if (picture_pause_ != PicturePause::off || !video_.is_open() || opening_video_ || video_is_image) return;
    if (video_.is_playing()) video_.pause();
    else video_.play();
    video_playing = video_.is_playing();
}

void App::scrub_video(double seconds, bool editing) {
    if (!video_.is_open() || opening_video_ || video_is_image) return;
    scrubbing_ = editing;
    video_position = seconds;
    // 每移一次都要 ffmpeg 重新找位置：拖著的時候最多每 0.15 秒一次，放開時再對準一次
    const double now = uptime_seconds();
    if (editing && now - last_seek_time_ < 0.15) return;
    last_seek_time_ = now;
    video_.seek(seconds);
}

// ---------------------------------------------------------------- 發射來源：圖片序列
//
// 使用者選一批圖片（或一個資料夾），照檔名排好（見 ImageSequence::files）。image_index 是「下一張要送的」，
// 右側欄的預覽就是它。發射時每準備一張畫面就取這一張、位置往後移一張；沒有勾循環播放的話，
// 播到最後一張時自動收尾，位置回到第一張。
// 取走了卻沒有完整送出去的那一張會退回去，下一次發射從它開始，所以不會有哪一張被跳過：
// 按停止時已經排進去、還沒開始播的（stop_transmit）；送到一半被切掉的、還沒開始送就取消的（end_transmit）。
// 讀圖在 preview_worker_ 上做。讀不到的檔案從序列裡拿掉，並在底列說明。

int App::open_images(const std::vector<std::string>& selection, bool remember) {
    std::vector<std::string> files = ImageSequence::files(selection);
    if (files.empty()) {
        notice = L("選的項目裡沒有可以讀取的圖片");
        return 0;
    }
    set_images(std::move(files));
    // 使用者自己選的這一批記下來，下次啟動時自動帶回來（見 reopen_last_images）
    if (remember) settings.image_paths = image_files;
    return static_cast<int>(image_files.size());
}

void App::set_images(std::vector<std::string> files) {
    invalidate_image_lookahead(true);
    image_files = std::move(files);
    image_index = 0;
    preview_worker_->post([this] { images_.forget(); });
    note("圖片序列：" + std::to_string(image_files.size()) + " 張，第一張「" + base_name(image_files.front()) + "」");
    if (settings.source_kind == SourceKind::images) {
        source_message.reset();
        clear_source_frame();
    }
}

/// 上次選的那一批圖片還在的話，啟動時自動帶回來（已經不在的檔案略過）。
void App::reopen_last_images() {
    if (!image_files.empty()) return;
    std::vector<std::string> files;
    for (const std::string& path : settings.image_paths) {
        SDL_PathInfo info{};
        if (SDL_GetPathInfo(path.c_str(), &info) && info.type == SDL_PATHTYPE_FILE) files.push_back(path);
    }
    if (!files.empty()) set_images(std::move(files));
}

void App::select_image(int index) {
    if (image_files.empty()) return;
    invalidate_image_lookahead(true);
    image_index = std::clamp(index, 0, static_cast<int>(image_files.size()) - 1);
}

std::optional<std::string> App::next_image() const {
    if (image_index < 0 || image_index >= static_cast<int>(image_files.size())) return std::nullopt;
    return image_files[static_cast<std::size_t>(image_index)];
}

void App::open_dropped(const std::vector<std::string>& paths) {
    if (paths.empty()) return;
    bool folder = false;
    bool only_recordings = true;   // 拖進來的檔案都是聲音檔
    std::string first_file;   // 第一個不是資料夾的
    for (const std::string& path : paths) {
        SDL_PathInfo info{};
        if (!SDL_GetPathInfo(path.c_str(), &info)) continue;
        if (info.type == SDL_PATHTYPE_DIRECTORY) {
            folder = true;
        } else {
            if (first_file.empty()) first_file = path;
            only_recordings = only_recordings && RecordingReader::is_recording(path);
        }
    }
    // 錄音檔（或放著錄音檔、沒有圖片的資料夾）：解碼（見 decode_recordings）。發射來源不動
    if (only_recordings && !RecordingReader::files(paths).empty() && !(folder && !ImageSequence::files(paths).empty())) {
        decode_recordings(paths);
        return;
    }
    // 拖進來的是不是一批圖片：有資料夾、不只一個檔案，或來源已經是圖片序列而拖進來的是圖片
    const bool sequence = folder || paths.size() > 1 || (settings.source_kind == SourceKind::images && ImageSequence::is_image(paths.front()));
    if (sequence && !ImageSequence::files(paths).empty()) {
        set_source_kind(SourceKind::images);
        open_images(paths, true);
        return;
    }
    if (first_file.empty()) {
        // 拖進來的只有資料夾，裡面沒有圖片：來源不動，在底列說明
        notice = L("選的項目裡沒有可以讀取的圖片");
        return;
    }
    // 其餘的當成在「影片檔」那裡選了它（影片或圖片）；拖了好幾個不是圖片的檔案時用第一個
    set_source_kind(SourceKind::video);
    open_video(first_file, true);
}

// ---------------------------------------------------------------- 解錄音檔

namespace {
std::string file_name_of(const std::string& path) {
    const std::size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string one_decimal(double value) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f", value);
    return text;
}
}  // namespace

double App::RecordingResult::voice_seconds() const { return voice ? voice->seconds() : 0.0; }

int App::RecordingDecode::pictures() const {
    int total_pictures = 0;
    for (const RecordingResult& result : results) total_pictures += result.pictures;
    return total_pictures;
}

double App::RecordingDecode::voice_seconds() const {
    double seconds = 0;
    for (const RecordingResult& result : results) seconds += result.voice_seconds();
    return seconds;
}

int App::RecordingDecode::voices() const {
    return static_cast<int>(std::count_if(results.begin(), results.end(), [](const RecordingResult& result) { return result.voice != nullptr; }));
}

void App::decode_recordings(const std::vector<std::string>& selection) {
    if (!live || !engine_) return;
    const std::vector<std::string> files = RecordingReader::files(selection);
    if (files.empty()) {
        notice = L("沒有可以解碼的錄音檔（WAV、AIFF、M4A、MP3、FLAC 等聲音檔）");
        return;
    }
    if (decoding_recording()) {
        // 正在解：排在後面
        recording_decode->pending.insert(recording_decode->pending.end(), files.begin(), files.end());
        recording_decode->total += static_cast<int>(files.size());
        return;
    }
    if (tx_phase != TxPhase::idle) {
        notice = L("發射中不能解碼錄音檔");
        return;
    }
    if (ptt_testing) {
        notice = L("正在測試 CAT PTT…");
        return;
    }
    RecordingDecode decode;
    decode.pending = files;
    decode.total = static_cast<int>(files.size());
    recording_decode = std::move(decode);
    start_next_recording();
}

int App::recording_pictures() const {
    if (!recording_decode) return 0;
    int current = 0;
    if (recording_decode->running()) {
        for (const ReceivedFrame& frame : history) current += frame.recording == recording_tag_ ? 1 : 0;
    }
    return recording_decode->pictures() + current;
}

void App::stop_recording_decode(const std::string& reason) {
    if (!decoding_recording() || recording_decode->stopped) return;
    recording_decode->stopped = reason.empty() ? L("按了停止") : reason;
    if (recording_stop_) recording_stop_->store(true);
    note("解錄音檔：停止（" + *recording_decode->stopped + "）");
    // 這一個還在開檔（檔案在沒有回應的磁碟上時，開檔那一步可能很久、甚至一直不回來）：不等它，當場結束；
    // 它晚一點回來也不算。不這樣的話 app 會一直停在「解碼錄音檔」，不能發射、也回不到接收。
    // 讀檔的那條執行緒這時候還卡在開檔上：它回來之前，之後再選的錄音檔排在它後面等。
    if (!recording_stop_) {
        ++recording_ticket_;
        finish_recording_decode();
    }
}

void App::dismiss_recording_decode() {
    if (!decoding_recording()) recording_decode.reset();
}

/// 下一個錄音檔：在讀檔那條執行緒上開檔（交給 ffmpeg 讀的要先問它錄音多長，要一點時間），開好了回到主執行緒開始接收。
void App::start_next_recording() {
    if (!recording_decode) return;
    RecordingDecode& decode = *recording_decode;
    if (decode.stopped || decode.pending.empty()) return finish_recording_decode();
    const std::string path = decode.pending.front();
    decode.pending.erase(decode.pending.begin());
    ++decode.number;
    decode.current = file_name_of(path);
    decode.progress = 0;
    const int ticket = ++recording_ticket_;
    recording_worker_->post([this, path, ticket] {
        auto reader = std::make_shared<RecordingReader>();
        std::string error;
        const bool opened = reader->open(path, &error);
        post_main([this, path, ticket, reader, opened, error] {
            if (ticket != recording_ticket_ || !recording_decode) return;
            if (recording_decode->stopped) return finish_recording_decode();   // 開檔的時候按了停止
            if (!opened) {
                RecordingResult result;
                result.name = file_name_of(path);
                result.error = error.empty() ? L("讀不懂這個檔案裡的聲音") : error;
                recording_decode->results.push_back(std::move(result));
                note("解錄音檔「" + file_name_of(path) + "」：讀不了（" + error + "）");
                return start_next_recording();
            }
            recording_opened(path, reader, ticket);
        });
    });
}

void App::recording_opened(const std::string& path, std::shared_ptr<RecordingReader> reader, int ticket) {
    // 收到的畫面的時間照錄音的時間。錄音的開頭：檔名裡記著時刻的（電台 SD 卡、KiwiSDR）用它；
    // 沒有的話用檔案最後修改的時刻（錄完的時候）往前推錄音的長度
    SDL_PathInfo info{};
    const double modified = SDL_GetPathInfo(path.c_str(), &info) && info.modify_time > 0 ? static_cast<double>(info.modify_time) / 1e9 : schedule::now();
    const std::optional<double> named = RecordingReader::start_time_from_name(file_name_of(path));
    recording_epoch_ = named ? *named : modified - reader->duration();
    clear_sync_state();
    clear_voice_state();
    if (receiving_voice_only()) selected_id.reset();
    recording_track_ = voice::available() ? std::make_shared<SpeechTrack>() : nullptr;
    active_input_.reset();   // 輸入裝置關掉了：解完之後重新打開
    ++recording_tag_;
    const int session = engine_->begin_recording(recording_track_);
    auto stop = std::make_shared<std::atomic<bool>>(false);
    recording_stop_ = stop;
    const std::string name = file_name_of(path);
    const double seconds = reader->duration();
    note("解錄音檔「" + name + "」：" + (reader->through_ffmpeg() ? std::string("交給 ffmpeg 讀") : std::to_string(reader->sample_rate()) + " Hz、" + std::to_string(reader->channels()) + " 聲道") +
         "，" + one_decimal(seconds) + " 秒" + (recording_track_ ? "，也解語音" : ""));
    Engine* engine = engine_.get();
    recording_worker_->post([this, engine, reader, session, stop, ticket, name, seconds] {
        std::vector<float> chunk;
        std::string error;
        double reported = uptime_seconds();
        while (!stop->load()) {
            if (!reader->next(chunk, &error)) break;
            // 等接收那條執行緒消化：積著的不超過半秒（不等的話，它會以為這台電腦來不及而開始略過畫面）
            while (engine->rx_waiting.load() > kSampleRate / 2 && engine->active.load() == session && !stop->load()) SDL_Delay(1);
            if (engine->active.load() != session) break;   // 被取代了（定時發射開始、app 要結束）
            if (!chunk.empty()) engine->feed(std::move(chunk), session);
            chunk = std::vector<float>();
            const double now = uptime_seconds();
            if (now - reported >= 0.1) {
                reported = now;
                const double progress = reader->progress();
                post_main([this, ticket, progress] {
                    if (ticket == recording_ticket_ && decoding_recording()) recording_decode->progress = progress;
                });
            }
        }
        engine->finish_recording(session, [this, ticket, name, seconds, error] {
            post_main([this, ticket, name, seconds, error] { recording_finished(ticket, name, seconds, error); });
        });
    });
}

void App::recording_finished(int ticket, const std::string& name, double seconds, const std::string& error) {
    if (ticket != recording_ticket_ || !recording_decode) return;
    // 這個檔案最後的那幾張已經進了「最近收到」（那一份更新排在這個前面）
    RecordingResult result;
    result.name = name;
    result.seconds = seconds;
    for (const ReceivedFrame& frame : history) result.pictures += frame.recording == recording_tag_ ? 1 : 0;
    if (recording_track_ && recording_track_->seconds() > 0) result.voice = recording_track_;
    if (!error.empty()) result.error = error;
    recording_track_.reset();
    recording_stop_.reset();
    note("解錄音檔「" + name + "」：" + std::to_string(result.pictures) + " 張畫面、語音 " + one_decimal(result.voice_seconds()) + " 秒" + (error.empty() ? "" : "；出錯：" + error));
    recording_decode->results.push_back(std::move(result));
    recording_decode->progress = 1;
    start_next_recording();
}

void App::finish_recording_decode() {
    if (!recording_decode) return;
    recording_decode->current.reset();
    clear_sync_state();
    clear_voice_state();
    // 回到接收（定時發射已經開始的話，發射結束時自己會回到接收）。沒有要接收的話（測試、還沒開始）接收端也停下來
    if (receive_wanted_) start_receiving();
    else if (engine_ && tx_phase == TxPhase::idle) engine_->stop_receiving();
}

double App::recording_time(const DecodedFrame& frame) const {
    const ModeInfo* mode = modes::find(frame.mode_id);
    const double start = static_cast<double>(frame.picture_start_sample) / 12000.0 * frame.air_time_factor;
    return recording_epoch_ + start + (mode != nullptr ? mode->picture_seconds(frame.hq_groups) * frame.air_time_factor : 0.0);
}

std::string App::recording_voice_file_name(const std::string& recording_name) {
    const std::size_t dot = recording_name.find_last_of('.');
    return (dot == std::string::npos || dot == 0 ? recording_name : recording_name.substr(0, dot)) + "-voice.wav";
}

void App::save_recording_voice(const std::string& path, std::function<void(std::optional<std::string>)> completion) {
    if (!recording_decode || recording_decode->running()) return;
    std::vector<std::pair<std::shared_ptr<SpeechTrack>, std::string>> items;
    if (recording_decode->voices() == 1) {
        for (const RecordingResult& result : recording_decode->results) {
            if (result.voice) items.emplace_back(result.voice, path);
        }
    } else {
        // 好幾個：存到 path 這個資料夾，每個錄音檔一個 WAV；已經有同名的檔案就加上 -2、-3…
        std::string folder = path;
        if (!folder.empty() && folder.back() != '/' && folder.back() != '\\') folder += '/';
        std::vector<std::string> taken;
        for (const RecordingResult& result : recording_decode->results) {
            if (!result.voice) continue;
            const std::string file = recording_voice_file_name(result.name);
            std::string target = folder + file;
            for (int n = 2;; ++n) {
                SDL_PathInfo info{};
                if (!SDL_GetPathInfo(target.c_str(), &info) && std::find(taken.begin(), taken.end(), target) == taken.end()) break;
                target = folder + file.substr(0, file.size() - 4) + "-" + std::to_string(n) + ".wav";
            }
            taken.push_back(target);
            items.emplace_back(result.voice, target);
        }
    }
    if (items.empty()) return;
    ++*saving_jobs_;
    io_worker_->post([this, items, completion, saving = saving_jobs_] {
        const std::shared_ptr<void> saved(nullptr, [saving](void*) { --*saving; });
        std::optional<std::string> failure;
        for (const auto& [voice, target] : items) {
            std::string error;
            if (!voice->write_wav(target, &error)) failure = error.empty() ? std::string("—") : error;
        }
        post_main([this, items, failure, completion] {
            if (failure) notice = LF("存檔失敗：%@", {*failure});
            else notice = items.size() == 1 ? LF("語音已存成「%@」", {file_name_of(items.front().second)}) : LF("已存了 %d 個語音檔", {static_cast<int>(items.size())});
            if (completion) completion(failure);
        });
    });
}

/// 圖片序列的預覽：「下一張要送的」那一張縮成送出的大小（96×72，模式 4–7 與 15 是 192×144）、印上畫布的樣子。
/// 位置、縮放方式、畫布或送出的大小變了就重算。
/// 一次只算一張：還在算的時候位置又變了（拖著滑桿），等這一張算完再算最新的那一張，不會越積越多。
void App::refresh_image_preview() {
    if (image_preview_loading_) return;
    const std::optional<std::string> path = next_image();
    if (!path) return;
    const std::shared_ptr<const CanvasLayer> canvas = current_canvas();
    const ImagePreviewKey key{*path, settings.scale_mode, canvas_version_, tx_picture_size()};
    if (image_preview_key_ && key == *image_preview_key_) return;
    image_preview_loading_ = true;
    const int epoch = source_epoch_;
    // 順便把再下一張也先讀好：發射中輪到它的時候不必等（幾千萬像素的相片要讀一陣子）
    const std::string ahead = image_files[static_cast<std::size_t>(image_index + 1) % image_files.size()];
    preview_worker_->post([this, key, canvas, epoch, ahead] {
        const SourceFramePtr frame = images_.picture(key.path);
        std::optional<Picture> scaled;
        PicturePtr shown;
        if (frame) {
            scaled = scale_frame(*frame, key.scale, key.size);
            shown = std::make_shared<Picture>(canvas ? canvas->apply(*scaled) : *scaled);
        }
        post_main([this, key, epoch, frame, scaled, shown] {
            image_preview_loading_ = false;
            if (epoch != source_epoch_) return;   // 這段時間裡換了來源，或換了一批圖片
            if (!frame) {
                remove_unreadable_images({key.path});   // 下一次 ui_tick 改算接替它的那一張
                return;
            }
            image_preview_key_ = key;
            last_source_rgb_ = scaled;
            source_preview = shown;
            source_size = std::make_pair(frame->shown_width(), frame->shown_height());
        });
        if (ahead != key.path) images_.picture(ahead);
    });
}

/// 讀不到的圖片（檔案不見了、壞了）從序列裡拿掉，並在底列說明。
/// 位置留在原來那一張上；原來那一張就是被拿掉的，那就是它後面的那一張（後面沒有了就回到第一張）。
void App::remove_unreadable_images(const std::vector<std::string>& unreadable) {
    std::vector<std::string> gone;
    for (const std::string& path : unreadable) {
        if (std::find(image_files.begin(), image_files.end(), path) != image_files.end() && std::find(gone.begin(), gone.end(), path) == gone.end()) gone.push_back(path);
    }
    if (gone.empty()) return;
    const auto is_gone = [&gone](const std::string& path) { return std::find(gone.begin(), gone.end(), path) != gone.end(); };
    int kept_before = 0;
    for (int i = 0; i < image_index && i < static_cast<int>(image_files.size()); ++i) {
        if (!is_gone(image_files[static_cast<std::size_t>(i)])) ++kept_before;
    }
    image_files.erase(std::remove_if(image_files.begin(), image_files.end(), is_gone), image_files.end());
    image_index = kept_before < static_cast<int>(image_files.size()) ? kept_before : 0;
    if (gone.size() == 1) notice = LF("無法讀取圖片「%@」，已從序列中拿掉", {base_name(gone.front())});
    else notice = LF("有 %d 張圖片無法讀取，已從序列中拿掉", {static_cast<int>(gone.size())});
    note("圖片序列：拿掉讀不到的 " + std::to_string(gone.size()) + " 張（" + base_name(gone.front()) + (gone.size() > 1 ? "…" : "") + "），剩 " + std::to_string(image_files.size()) + " 張");
    if (image_files.empty() && settings.source_kind == SourceKind::images) {
        clear_source_frame();
        source_message = L("選的圖片都無法讀取");
    }
}

/// 圖片序列：讀「下一張要送的」那一張，縮成送出的大小。讀不到的從序列裡拿掉，改讀它後面那一張
/// （勾了循環播放的話，找到最後一張還沒有，再從第一張找）。都讀不到時 rgb 是空的、last 是 true。
/// 位置在這一格確定要用的時候才往後移（見 accept）：取了之後才發現這次發射已經取消的話，這一張就不算取走。
void App::capture_next_image(std::function<void(SourceCapture)> completion) {
    const int revision = image_selection_revision_;
    std::vector<std::string> candidates;
    if (!image_files.empty()) {
        const std::ptrdiff_t start = std::clamp<std::ptrdiff_t>(image_index, 0, static_cast<std::ptrdiff_t>(image_files.size()) - 1);
        candidates.assign(image_files.begin() + start, image_files.end());
        if (settings.loop_images) candidates.insert(candidates.end(), image_files.begin(), image_files.begin() + start);
    }
    const ScaleMode mode = settings.scale_mode;
    const PictureSize size = tx_picture_size();
    preview_worker_->post([this, candidates, mode, size, completion, revision] {
        std::vector<std::string> unreadable;
        SourceCapture capture;
        for (const std::string& path : candidates) {
            if (const SourceFramePtr frame = images_.picture(path)) {
                capture.rgb = scale_frame(*frame, mode, size);
                capture.image = path;
                break;
            }
            unreadable.push_back(path);
        }
        capture.last = !capture.rgb.has_value();
        post_main([this, unreadable, capture, completion, revision] {
            // 後面沒有讀得到的了：這一輪到此為止，位置回到第一張
            if (revision == image_selection_revision_) {
                remove_unreadable_images(unreadable);
                if (!capture.rgb) image_index = 0;
            }
            completion(capture);
        });
    });
}

/// 取到的這一格確定要拿去編碼了。來源是圖片序列時：位置往後移一張（下一次取到的是下一張），
/// 並記下這一張還沒排進輸出佇列（見 put_back_image）。
/// 回傳來源是不是到這一格為止（影片播完了；不循環的圖片序列送到最後一張）：是的話，這一張排進去之後就收尾。
bool App::accept(const SourceCapture& capture) {
    if (!capture.image) return capture.last;
    tx_pending_image_ = capture.image;
    const auto found = std::find(image_files.begin(), image_files.end(), *capture.image);
    if (found == image_files.end()) return false;   // 這段時間裡換了一批圖片
    const std::size_t position = static_cast<std::size_t>(found - image_files.begin());
    const bool at_end = position + 1 >= image_files.size();
    image_index = at_end ? 0 : static_cast<int>(position) + 1;
    return at_end && !settings.loop_images;
}

/// 圖片序列：取走了卻沒有完整送出去的那一張退回去，下一次取到的就是它。
void App::put_back_image(const std::optional<std::string>& path) {
    if (!path) return;
    const auto found = std::find(image_files.begin(), image_files.end(), *path);
    if (found == image_files.end()) return;
    const int index = static_cast<int>(found - image_files.begin());
    if (index == image_index) return;
    image_index = index;
    note("圖片序列：「" + base_name(*path) + "」沒有送完，下一次從它開始");
}

/// 每 0.1 秒一次：把這段時間累積的結果一起反映到畫面上。
void App::ui_tick() {
    schedule_tick();   // 定時發射：到時間了嗎
    poll_cat_mode_monitor();
    // 系統預設的輸出裝置換了（設定沒有動）：喇叭那條路馬上重新看，不等五秒一次的檢查——
    // 換過去的要是送去電台的那個輸出裝置，收到的語音就不可以再播
    if (started_ && speaker_route() != speaker_route_) refresh_devices();
    // 發射：送出去的訊號的頻譜，以及目前這張的進度
    if (!queued_monitor_rows_.empty()) {
        if (is_on_air()) append_spectrum(queued_monitor_rows_, WaterfallStore::Reference::transmit);
        queued_monitor_rows_.clear();
    }
    publish_transmit_display();
    if (tx_phase == TxPhase::idle) tx_mode_id = settings.tx_mode_id;
    // 和語音一起送的時候：麥克風的音量（整數的 dB）
    voice_tx_level_db = engine_ && is_on_air() && tx_voice_active_ && !tx_voice_finished_ ? std::optional<double>(std::round(engine_->voice_path.level_db())) : std::nullopt;

    // 發射來源
    if (settings.source_kind == SourceKind::camera && camera_.running()) {
        if (camera_.denied()) {
            source_message = L("沒有使用鏡頭的權限");
        } else if (SourceFramePtr frame = camera_.poll()) {
            latest_frame_ = frame;
            ++latest_version_;
        }
    }
    if (video_.is_open() && !opening_video_) {
        video_.set_loop(settings.loop_video && !scheduled_run);   // 定時發射中一律只播一次
        // 畫面只在來源是影片檔時才取；播放的位置與狀態隨時照實更新（來源是鏡頭時影片也可能開著，定時發射要用）
        if (settings.source_kind == SourceKind::video) {
            std::uint64_t version = 0;
            SourceFramePtr frame = video_.current_frame(&version);
            if (frame && version != video_frame_version_) {
                video_frame_version_ = version;
                latest_frame_ = frame;
                ++latest_version_;
            }
        }
        if (!scrubbing_) video_position = video_.position();
        video_playing = video_.is_playing();
    }
    if (settings.source_kind == SourceKind::images) refresh_image_preview();
    else refresh_preview();
}

void App::publish_transmit_display() {
    if (!is_on_air() || !tx_display_) return;
    if (tx_frame_number != tx_display_->number || !tx_preview) {
        tx_frame_number = tx_display_->number;
        // 預覽另外解的模式：這一張的預覽可能還沒解好，先留著上一張的，解好了再換（見 decode_next_transmit_preview）
        if (tx_display_->preview) tx_preview = tx_display_->preview;
    }
    tx_frames_sent = tx_display_->sent;
    tx_frame_progress = tx_display_->progress;
    tx_elapsed = tx_display_->elapsed;
}

/// 來源有新的一格（或縮放方式、畫布、送出的畫面大小改了）時，重算預覽。預覽就是會送出去的樣子：
/// 和送出的畫面一樣大（96×72，模式 4–7 與 15 是 192×144），畫布的字也印在上面。
void App::refresh_preview() {
    const SourceFramePtr frame = latest_frame_;
    const ScaleMode mode = settings.scale_mode;
    const PictureSize picture = tx_picture_size();
    const std::shared_ptr<const CanvasLayer> canvas = current_canvas();
    const bool restyled = !preview_scale_ || mode != *preview_scale_ || canvas_version_ != preview_canvas_version_ || !preview_picture_ || picture != *preview_picture_;
    if (!frame || (latest_version_ == preview_version_ && !restyled)) return;
    // 把整格來源畫面縮小並不便宜：來源一直在動時每秒更新 5 次就夠了；改縮放方式、改畫布或剛換來源時立刻更新
    const double now = uptime_seconds();
    if (!restyled && source_preview && now - preview_time_ < 0.19) return;
    preview_time_ = now;
    preview_version_ = latest_version_;
    preview_scale_ = mode;
    preview_picture_ = picture;
    preview_canvas_version_ = canvas_version_;
    const int epoch = source_epoch_;
    preview_worker_->post([this, frame, mode, picture, canvas, epoch] {
        const Picture scaled = scale_frame(*frame, mode, picture);
        auto shown = std::make_shared<Picture>(canvas ? canvas->apply(scaled) : scaled);
        post_main([this, scaled, shown, epoch, width = frame->shown_width(), height = frame->shown_height()] {
            if (epoch != source_epoch_) return;   // 這段時間裡換了來源
            last_source_rgb_ = scaled;
            source_preview = shown;
            source_size = std::make_pair(width, height);
        });
    });
}

/// 取來源當下那一格（縮成送出的大小，還沒有印上畫布的字）。鏡頭與影片檔沒有新的畫面時沿用上一格
/// （上一格是照另一種畫面大小縮的話，換成現在的大小）；
/// 圖片序列取的是「下一張要送的」那一張（見 capture_next_image）。取到之後確定要用，再呼叫 accept。
void App::capture_source_frame(std::function<void(SourceCapture)> completion) {
    if (settings.source_kind == SourceKind::images) {
        capture_next_image(std::move(completion));
        return;
    }
    // 來源的影片已經播完：這次取到的是它的最後一格
    const bool last = video_finished();
    if (settings.source_kind == SourceKind::video && video_.is_open() && !opening_video_) {
        std::uint64_t version = 0;
        SourceFramePtr frame = video_.current_frame(&version);
        if (frame && version != video_frame_version_) {
            video_frame_version_ = version;
            latest_frame_ = frame;
            ++latest_version_;
        }
    }
    const SourceFramePtr frame = latest_frame_;
    const ScaleMode mode = settings.scale_mode;
    const PictureSize size = tx_picture_size();
    const std::optional<Picture> fallback = last_source_rgb_;
    preview_worker_->post([this, frame, mode, size, fallback, last, completion] {
        SourceCapture capture;
        if (frame) capture.rgb = scale_frame(*frame, mode, size);
        else if (fallback) capture.rgb = resize_picture(*fallback, size);
        capture.last = last;
        post_main([completion, capture] { completion(capture); });
    });
}

bool App::can_transmit() const {
    if (ptt_testing || cat_busy) return false;
    if (demo_source_ready) return tx_phase == TxPhase::idle;
    return live && tx_phase == TxPhase::idle && (pure_voice_selected() || last_source_rgb_.has_value() || latest_frame_ != nullptr);
}

bool App::can_test_ptt() const {
    return live && settings.uses_cat() && tx_phase == TxPhase::idle && !schedule_armed && !ptt_testing && !cat_busy;
}

std::optional<App::CatTarget> App::cat_target() const {
    if (settings.ptt_mode == PTTMode::rigctld && !settings.rig_host.empty() && !settings.rig_port.empty())
        return CatTarget{0, 0, settings.rig_port, settings.rig_host};
    if (settings.ptt_mode == PTTMode::cat && (settings.rig_model == 1 || (settings.rig_model >= 100 && !settings.serial_port.empty())))
        return CatTarget{settings.rig_model, settings.serial_baud, settings.serial_port, {}};
    return std::nullopt;
}

bool App::cat_configured() const { return cat_target().has_value(); }

bool App::can_control_cat() const {
    return live && cat_configured() && !cat_busy && tx_phase == TxPhase::idle && !ptt_testing &&
           !schedule_armed && !scheduled_run && !ptt_warning && pending_ptt_releases_ == 0;
}

const App::CatReading* App::cat_reading() const {
    return last_cat_target_ && cat_target() == last_cat_target_ ? &cat_reading_ : nullptr;
}

void App::run_cat(int64_t hz, int mode, std::function<void()> completion) {
    if (!can_control_cat()) return;
    const auto target = *cat_target();
    const bool writing = hz != 0 || mode != 0;
    int expected = target.model;
    int receiver = 0;
    if (writing) {
        const auto* previous = cat_reading();
        if (!previous || previous->state.status != NBTV_CAT_OK || previous->state.model <= 0) return;
        if (hz != 0) {
            if (hz < 0 || mode || !previous->state.can_set_freq) return;
        } else if (mode <= 0 || !(previous->state.modes & mode) || (mode & (mode - 1))) return;
        expected = previous->state.model;
        receiver = previous->state.receiver;
    } else {
        last_cat_target_.reset();  // 重新讀取期間不顯示上一次開啟面板的讀值。
    }
    cancel_reporter_read();
    cancel_cat_mode_read();
    cat_busy = true;
    // 與 PTT 共用序列佇列，避免兩個 rigctld 同時開啟電台的序列埠。
    ptt_worker_->post([this, target, expected, receiver, hz, mode, writing, completion = std::move(completion)] {
        CatReading reply;
        auto& state = reply.state;
        if (target.model) {
            if (auto error = HamlibPTT::control(target.model, target.port, target.baud, hz, mode, state)) {
                state.status = NBTV_CAT_UNAVAILABLE;
                reply.message = error->message;
            }
        } else {
            nbtv_cat_run(target.host.c_str(), target.port.c_str(), expected, receiver, hz, mode, &state);
        }
        post_main([this, target, writing, reply = std::move(reply), completion]() mutable {
            cat_busy = false;
            if (target != cat_target()) return;
            if (reply.message.empty()) {
                switch (reply.state.status) {
                case NBTV_CAT_OK:
                    if (writing) reply.message = L("電台已確認設定。");
                    break;
                case NBTV_CAT_UNSUPPORTED: reply.message = L("電台不支援這項操作。"); break;
                case NBTV_CAT_MISMATCH: reply.message = L("電台或 Slice 已變更，請重新讀取。"); break;
                case NBTV_CAT_UNCONFIRMED:
                    reply.message = reply.state.receiver ? L("無法確認變更。請檢查 SmartSDR 的調頻權限，再重新讀取電台。")
                                                         : L("無法確認電台是否已套用設定，請重新讀取。");
                    break;
                case NBTV_CAT_TRANSMITTING: reply.message = L("電台正在發射，無法調整。"); break;
                default: reply.message = L("電台未回覆，請檢查 CAT 連線。"); break;
                }
            }
            if (writing) notice = reply.message;
            if (needs_dial_frequency()) reporter_read_done(target, reply.state.status == NBTV_CAT_OK ? reply.state.hz : 0);
            if (reply.state.status == NBTV_CAT_OK) accept_cat_mode(target, reply.state.mode, true);
            else if (!writing) accept_cat_mode(target, 0, false);
            last_cat_target_ = target;
            cat_reading_ = std::move(reply);
            if (completion) completion();
        });
    });
}

void App::test_ptt() {
    if (!can_test_ptt()) return;
    const std::shared_ptr<PTTDriver> driver = settings.make_ptt_driver();
    const bool external_daemon = settings.ptt_mode == PTTMode::rigctld;
    const std::shared_future<void> cancel = ptt_test_cancel_.emplace().get_future().share();
    cancel_reporter_read();
    cancel_cat_mode_read();
    ptt_testing = true;
    ptt_test_status = L("正在測試 CAT PTT…");
    ptt_worker_->post([this, driver, cancel, external_daemon] {
        std::optional<std::string> failure, warning;
        bool cancelled = cancel.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
        if (!cancelled) {
            if (const PTTResult error = driver->key(true)) {
                failure = LF("PTT 失敗：%@", {error->message});
                if (error->may_be_keyed) warning = error->message;
            } else {
                cancelled = cancel.wait_for(std::chrono::milliseconds(500)) == std::future_status::ready;
            }
            // 按下可能已經送到但沒有收到回覆，所以失敗也送放開。
            PTTResult release_error = driver->key(false);
            if (release_error && external_daemon) release_error = driver->key(false);
            if (release_error) {
                failure = LF("放開 PTT 失敗：%@", {release_error->message});
                warning = release_error->message;
            }
        }
        post_main([this, failure, warning, cancelled] {
            ptt_test_status = failure.value_or(cancelled ? L("測試已取消") : L("CAT PTT 測試成功，已放開"));
            notice = ptt_test_status;
            if (warning) warn_ptt_may_be_keyed(*warning);
            ptt_test_cancel_.reset();
            ptt_testing = false;
        });
    });
}

void App::cancel_ptt_test() {
    if (!ptt_test_cancel_) return;
    ptt_test_cancel_->set_value();
    ptt_test_cancel_.reset();
}

std::uint64_t App::demo_video_frame_version() const {
    std::uint64_t version = 0;
    return video_.current_frame(&version) ? version : 0;
}

bool App::demo_grab_video_frame() {
    const SourceFramePtr frame = video_.current_frame();
    if (!frame) return false;
    const Picture scaled = scale_frame(*frame, settings.scale_mode, tx_picture_size());
    last_source_rgb_ = scaled;
    source_preview = std::make_shared<Picture>(apply_canvas(scaled));
    source_size = std::make_pair(frame->shown_width(), frame->shown_height());
    video_position = video_.position();
    return true;
}

bool App::demo_load_image() {
    const std::optional<std::string> path = next_image();
    const SourceFramePtr frame = path ? ImageSequence::load(*path) : nullptr;
    if (!frame) return false;
    const Picture scaled = scale_frame(*frame, settings.scale_mode, tx_picture_size());
    last_source_rgb_ = scaled;
    source_preview = std::make_shared<Picture>(apply_canvas(scaled));
    source_size = std::make_pair(frame->shown_width(), frame->shown_height());
    return true;
}

void App::debug_set_source_frame(SourceFramePtr frame) {
    latest_frame_ = std::move(frame);
    ++latest_version_;
}

// ---------------------------------------------------------------- 發射
//
// 流程：取來源的一格 → 編碼（tx_worker_）→ 按下 PTT（ptt_worker_）→ 開輸出裝置、排入 0.3 秒靜音與第一張
// → 每張依來源準備下一張，緊接著排進去 → 按停止後送完目前這張、補上尾巴 → 放開 PTT → 回到接收。
// 這些步驟分散在幾條執行緒上，每一步回到主執行緒時都要先確認這次發射還沒被取消（tx_session_ 沒變）。

void App::toggle_transmit() {
    switch (tx_phase) {
    case TxPhase::idle:
        start_transmit();
        break;
    case TxPhase::starting:
    case TxPhase::transmitting:
        stop_transmit();
        break;
    case TxPhase::stopping:
        // 已經在收尾了又按一次：不等這一張送完，立刻停止
        if (uptime_seconds() - tx_stopping_at_ >= kAbortGuardSeconds) abort_transmit();
        break;
    }
}

/// 不等目前這張送完，立刻停止輸出、放開 PTT、回到接收。最後這一張不完整，對方解不出來。
/// 平常按停止是「送完目前這張」；這個是給等不及的時候用的（頻率不對、蓋到別人）。
void App::abort_transmit() {
    if (tx_phase != TxPhase::transmitting && tx_phase != TxPhase::stopping) return;
    note("立刻停止發射：最後一張沒有送完");
    end_transmit(L("按了立刻停止，最後一張沒有送完"));
}

void App::start_transmit(bool from_start) {
    const ModeInfo* mode = modes::find(settings.tx_mode_id);
    if (!live || !engine_ || ptt_testing || cat_busy || tx_phase != TxPhase::idle || (mode == nullptr && !(pure_voice_selected() && !scheduled_run))) return;
    if (settings.callsign.empty()) {
        notice = L("還沒設定呼號，不能發射");
        return;
    }
    if (decoding_recording()) {
        // 解錄音檔的時候不能發射；定時發射到了時間就先停下來（已經解出來的留著）
        if (!scheduled_run) {
            notice = L("正在解碼錄音檔，解完或按停止之後才能發射");
            return;
        }
        stop_recording_decode(L("定時發射開始"));
    }
    notice.reset();
    show_mode_menu = false;
    const int session = ++tx_session_;
    if (reporter_target_ && reporter_target_->model) cancel_reporter_read();
    if (cat_mode_target_ && cat_mode_target_->model) cancel_cat_mode_read();
    tx_phase = TxPhase::starting;
    tx_mode_id = settings.tx_mode_id;
    tx_elapsed = 0;
    tx_frames_sent = 0;
    tx_frame_number = 0;
    tx_frame_progress = 0;
    tx_preview.reset();
    tx_preview_waiting_.reset();
    tx_waveform.clear();
    tx_waveform_version_ = 0;
    on_air_.clear();
    tx_next_number_ = 1;
    tx_preparing_ = true;
    tx_dry_since_ = -1;
    tx_tail_state_ = 0;
    tx_display_.reset();
    tx_last_rgb_.reset();
    tx_pending_image_.reset();
    tx_last_image_queued_ = false;
    tx_image_style_.reset();
    // 這一次是不是和語音一起送，按下去的時候就定了：發射中改開關不影響這一次
    const auto layout = pure_voice_selected() ? settings.voice_only_layout : compatible_picture_voice_layout();
    const std::optional<VoiceLayout> duplex = voice_with_transmit() ? std::optional<VoiceLayout>(layout) : std::nullopt;
    if (voice_on() && !scheduled_run && voice::supports(mode, layout)) {
        if (const auto problem = video_voice_problem()) notice = *problem;
    }
    tx_voice_layout_ = duplex;
    tx_has_picture_session_ = !(duplex && voice_only(*duplex));
    tx_picture_voice_layout_ = tx_has_picture_session_ ? duplex : std::nullopt;
    tx_picture_voice_source_ = (!tx_has_picture_session_ || settings.source_kind == SourceKind::camera) ? VoiceSource::microphone : settings.voice_source;
    tx_has_hot_switched_ = false;
    hot_switch_target_.reset();
    hot_switch_transmitter_ready_ = true;
    tx_camera_warmup_attempts_ = 0;
    picture_pause_ = tx_has_picture_session_ ? PicturePause::off : PicturePause::paused;
    tx_standard_on_pause_ = duplex == VoiceLayout::hf_split_v2 && tx_picture_voice_source_ == VoiceSource::microphone && !scheduled_run && settings.standard_v2_on_pause;
    tx_voice_active_ = false;
    tx_video_voice_ = false;
    tx_voice_finished_ = false;
    if (!tx_has_picture_session_) {
        tx_preparing_ = false;
        key_transmitter(std::nullopt, session);
        return;
    }
    const ModelGeneration generation = settings.model_generation;
    tx_model_generation_ = generation;
    if (generation == ModelGeneration::legacy) check_legacy_model_notice();
    if (!mode) { fail_transmit(L("app 裡沒有這個模式的模型，不能發射")); return; }
    const std::string callsign = settings.callsign;
    const int mode_id = mode->id;
    const int hq_groups = settings.picture_groups(mode_id, hf_split(duplex));
    note("按下發射：模式 " + std::to_string(mode_id) + "、模型世代 " + to_string(generation) + (duplex ? "、和語音一起送" : ""));
    const std::function<void()> encode_first = [this, session, callsign, hq_groups, mode_id, duplex, generation] {
        if (session != tx_session_) return;
        capture_source_frame([this, session, callsign, hq_groups, mode_id, duplex, generation](SourceCapture capture) {
            if (session != tx_session_) return;
            if (!capture.rgb) {
                fail_transmit(L("沒有來源畫面可以發射"));
                return;
            }
            // 圖片序列只剩這一張要送（沒有勾循環播放）：它排進去之後就收尾（見 go_on_air）。
            // 影片不會在第一張就播完（停在結尾的影片，下面已經先回到開頭了）
            const bool ended = accept(capture);
            tx_last_image_queued_ = ended && capture.image.has_value();
            tx_last_rgb_ = capture.rgb;
            const Picture picture = apply_canvas(*capture.rgb);   // 畫布的字在這裡印上去；tx_last_rgb_ 留的是沒有印字的
            const ModeInfo* sending = modes::find(mode_id);
            const bool apart = sending != nullptr && sending->preview_apart();
            tx_worker_->post([this, session, callsign, hq_groups, mode_id, picture, apart, duplex, generation, tag = tx_contact_tag] {
                // 上一次若有編好卻沒送出去的幀（取消、PTT 失敗），先取消它，再把重取樣濾波器清乾淨
                CoreTransmitter& transmitter = engine_->transmitter;
                transmitter.discard_last();
                transmitter.finish();
                transmitter.set_model_generation(generation);
                transmitter.set_mode(mode_id);
                transmitter.set_duplex(duplex);
                if (mode_id >= 8 && mode_id <= 10) transmitter.set_picture_groups(mode_id, hq_groups);
                transmitter.set_callsign(callsign);
                transmitter.set_contact_tag(tag);
                const double began = uptime_seconds();
                std::optional<EncodedFrame> frame = transmitter.encode(picture, apart);
                const double spent = uptime_seconds() - began;
                post_main([this, session, frame, spent] {
                    if (session == tx_session_) tx_prepare_seconds_ = spent;
                    first_frame_ready(frame, session);
                });
            });
        });
    };
    // 要不要先回到開頭：影片上一次播完停在結尾；或是指定要從頭來，而影片不是停在開頭
    const bool is_video = settings.source_kind == SourceKind::video && video_.is_open() && !opening_video_ && !video_is_image;
    const bool rewind = is_video && (video_.has_ended() || (from_start && (video_.is_playing() || video_.position() > 0.01)));
    if (rewind) {
        // 先回到開頭，等開頭那一格出來，第一張才不會是原來那個位置的畫面
        note(video_.has_ended() ? "影片停在結尾：回到開頭再發射" : "影片回到開頭再發射");
        std::uint64_t since = 0;
        video_.current_frame(&since);
        video_.rewind();
        wait_for_video_frame(session, since, 150, encode_first);
    } else {
        encode_first();
    }
}

/// 影片的位置剛移過（rewind）：新位置的那一格要一點時間才解得出來（要重新開一個 ffmpeg）。
/// 每 20 毫秒看一次，拿到了（或等了三秒）就繼續。since：位置移過去那時候影片畫面的版本。
void App::wait_for_video_frame(int session, std::uint64_t since, int attempts, std::function<void()> then) {
    if (session != tx_session_) return;
    std::uint64_t version = 0;
    SourceFramePtr frame = video_.current_frame(&version);
    if (frame && version != since) {
        video_frame_version_ = version;
        latest_frame_ = frame;
        ++latest_version_;
        then();
    } else if (attempts <= 0) {
        then();
    } else {
        after(0.02, [this, session, since, attempts, then] { wait_for_video_frame(session, since, attempts - 1, then); });
    }
}

/// 來源是只播一次的影片（沒有勾循環播放，或這一次是定時發射），而且已經播完、停在最後一格。
bool App::video_finished() const {
    return settings.source_kind == SourceKind::video && video_.is_open() && !video_is_image && (!settings.loop_video || scheduled_run) && video_.has_ended();
}

void App::demo_set_pure_voice_transmit(VoiceLayout layout, const std::vector<float>& speech, double elapsed, double level_db) {
    settings.voice_only_layout = layout;
    settings.voice_only_enabled = true;
    tx_phase = TxPhase::transmitting;
    tx_voice_layout_ = layout;
    tx_has_picture_session_ = false;
    picture_pause_ = PicturePause::paused;
    tx_elapsed = elapsed;
    voice_tx_on = true;
    voice_tx_level_db = level_db;
    TxWaveformBuffer buf;
    buf.push(speech.data(), speech.size());
    tx_waveform.assign(buf.bins().begin(), buf.bins().end());
    tx_waveform_version_ = buf.version();
}

void App::debug_use_simulated_output(std::function<void(const std::vector<float>&)> sink, std::optional<double> stall_after) {
    if (!engine_) return;
    engine_->output.simulated = true;
    engine_->output.simulated_sink = std::move(sink);
    engine_->output.simulated_stall_after = stall_after;
}

void App::debug_begin_receiving() {
    if (!engine_) return;
    update_voice_reception();
    engine_->begin();
    // 喇叭只有換成模擬的才開（測試不碰真的裝置）
    if (voice::available() && engine_->speaker.simulated) engine_->start_speaker(0, nullptr);
}

void App::debug_stop_receiving() {
    if (engine_) engine_->stop_receiving();
}

void App::debug_feed_input(std::vector<float> samples) {
    if (engine_ && engine_->input.on_samples) engine_->input.on_samples(std::move(samples));
}

void App::debug_hold_decoder(bool hold) {
    if (engine_) engine_->test_hold.store(hold);
}

bool App::debug_decoder_held() const { return engine_ && engine_->test_held.load(); }

bool App::debug_speaker_on() const { return engine_ && engine_->speaker_on.load(); }

double App::debug_receive_backlog() const { return engine_ ? static_cast<double>(engine_->rx_waiting.load()) / kSampleRate : 0.0; }

void App::first_frame_ready(std::optional<EncodedFrame> frame, int session) {
    if (session != tx_session_ || tx_phase != TxPhase::starting) return;
    if (!frame) {
        // 畫面編碼失敗：畫面的大小和這個模式的不一樣時核心不收（不應該發生：來源的畫面都是照這個模式的大小縮的）
        fail_transmit(modes::find(tx_mode_id) == nullptr ? L("app 裡沒有這個模式的模型，不能發射") : L("畫面編碼失敗"));
        return;
    }
    key_transmitter(std::move(frame), session);
}

void App::key_transmitter(std::optional<EncodedFrame> frame, int session) {
    if (reporter_read_ || cat_mode_read_) {
        // 查頻／查模式回覆與下一個工作按順序回到主佇列。若等待中已取消，就連短按一次也不要。
        ptt_worker_->post([this, frame = std::move(frame), session]() mutable {
            post_main([this, frame = std::move(frame), session]() mutable {
                if (session == tx_session_ && tx_phase == TxPhase::starting) key_transmitter(std::move(frame), session);
            });
        });
        return;
    }
    note("按下 PTT（" + std::string(to_string(settings.ptt_mode)) + "）");
    // 先按下 PTT，再開始送音訊。driver 先登記起來：之後不論從哪裡取消，
    // 「放開」都會排在這個「按下」的後面（ptt_worker_ 一次只做一件），不會留下按著不放的 PTT。
    const std::shared_ptr<PTTDriver> driver = settings.make_ptt_driver();
    ptt_driver_ = driver;
    ptt_worker_->post([this, driver, frame, session] {
        if (const PTTResult error = driver->key(true)) {
            // 沒按成功也照樣放開一次。按下的指令可能其實到了電台（見 PTTError::may_be_keyed），放開也可能失敗：
            // 有一邊說不準，就要提醒使用者去看電台
            bool uncertain = error->may_be_keyed;
            if (driver->key(false)) uncertain = true;
            const std::string message = error->message;
            post_main([this, driver, session, uncertain, message] {
                if (ptt_driver_ == driver) ptt_driver_.reset();   // 上面已經放開了
                if (uncertain) warn_ptt_may_be_keyed(message);
                if (session != tx_session_ || tx_phase != TxPhase::starting) return;
                fail_transmit(LF("PTT 失敗：%@", {message}));
            });
            return;
        }
        post_main([this, frame, session] { go_on_air(frame, session); });
    });
}

static void set_voice_timing(AudioOutput& output, VoiceLayout layout) {
    const auto step = static_cast<std::size_t>(voice::gap_samples(layout));
    // 120 ms 的語音幀至少墊兩幀，避免麥克風回呼的小幅時間差反覆造成整幀空檔。
    const auto threshold = static_cast<std::size_t>(voice::kStartSeconds * kSampleRate);
    output.set_voice_timing(step, nora_or_mondrian(layout) ? std::max(threshold, 2 * step) : threshold);
}

void App::go_on_air(std::optional<EncodedFrame> first, int session) {
    // 等 PTT 的這段時間裡已經取消了：PTT 由取消的那一邊放開，這裡什麼都不用做
    if (session != tx_session_ || tx_phase != TxPhase::starting || !engine_) return;
    engine_->stop_receiving();
    clear_sync_state();
    clear_voice_state();
    engine_->reset_spectrum();
    std::optional<AudioDevice> device;
    if (!engine_->output.simulated) {
        device = resolve_audio_device(settings.output_device, false);
        if (!device) {
            fail_transmit(L("找不到音訊輸出裝置"));
            return;
        }
    }
    engine_->output.gain = settings.output_gain();
    set_voice_timing(engine_->output, tx_voice_layout_.value_or(VoiceLayout::voice_only_v2));
    engine_->output.keep_rendered = tx_voice_layout_.has_value() || (voice::available() && !scheduled_run);
    std::string error;
    if (!engine_->output.start(device ? device->id : 0, &error)) {
        fail_transmit(LF("無法開啟輸出裝置「%@」：%@", {device ? device->name : std::string("—"), error}));
        return;
    }
    if (device) output_device_name = device->name;
    tx_lead_ = static_cast<std::int64_t>(kPttLeadSeconds * kSampleRate);
    engine_->output.enqueue(std::vector<float>(static_cast<std::size_t>(tx_lead_), 0.0f));
    tx_end_ = tx_lead_;
    tx_monitored_ = tx_lead_;
    tx_pulled_frames_ = -1;
    tx_pulled_at_ = uptime_seconds();
    tx_phase = TxPhase::transmitting;
    update_spot_tx();
    if (first && !enqueue(*first)) return;
    if (tx_voice_layout_) {
        start_voice_path(*tx_voice_layout_);
        if (voice_only(*tx_voice_layout_)) {
            if (!tx_voice_active_) { fail_transmit(notice); return; }
            tx_voice_progress_at_ = tx_pulled_at_;
            tx_voice_played_ = 0;
        }
    }
    // 圖片序列只剩這一張：不再準備下一張，送完它就收尾
    if (tx_last_image_queued_) stop_after_queued_frames();
    // 來源是影片檔：開始送音訊的同時讓影片開始播放（已經在播的不動）。
    // 不循環的影片播完之後，再送出它的最後一格就自動停止（見 prepare_next_frame）。
    if (first && settings.source_kind == SourceKind::video && video_.is_open() && !opening_video_ && !video_is_image && !video_.is_playing()) {
        video_.play();
        video_playing = true;
        note("影片開始播放");
    }
    last_tx_tick_ = uptime_seconds();
    tx_tick();
    publish_transmit_display();   // 第一張的預覽馬上顯示，不等下一次 ui_tick
    note("開始送出音訊");
}

/// 把編好的一幀排進輸出佇列，接在目前排到的位置後面。
bool App::enqueue(const EncodedFrame& frame) {
    if (!engine_) return false;
    if (!engine_->output.enqueue(frame.samples)) {
        // 不應該發生：佇列的長度是照最長的模式配置的
        fail_transmit(L("輸出佇列放不下這一張，已停止發射"));
        return false;
    }
    OnAirFrame on_air;
    on_air.start = tx_end_;
    tx_end_ += static_cast<std::int64_t>(frame.samples.size());
    on_air.end = tx_end_;
    on_air.samples = frame.samples;
    on_air.preview = frame.preview;
    on_air.number = tx_next_number_;
    on_air.image = tx_pending_image_;
    tx_pending_image_.reset();
    on_air_.push_back(std::move(on_air));
    if (!frame.values.empty()) schedule_transmit_preview(frame.values, frame.mode_id, tx_next_number_);
    ++tx_next_number_;
    tx_preparing_ = false;
    return true;
}

/// 預覽另外解的那一張（ModeInfo::preview_apart）：排進去解。
void App::schedule_transmit_preview(std::vector<float> values, int mode_id, int number) {
    tx_preview_waiting_ = PendingPreview{std::move(values), mode_id, tx_model_generation_, number, tx_session_};
    if (!tx_preview_busy_) decode_next_transmit_preview();
}

/// 解等著的那一張，解好了補到它在 on_air_ 裡的那一筆上。它已經在播的話畫面上馬上換；還沒輪到它，輪到時 tx_tick 會帶著。
void App::decode_next_transmit_preview() {
    if (!tx_preview_waiting_) return;
    PendingPreview job = std::move(*tx_preview_waiting_);
    tx_preview_waiting_.reset();
    if (job.session != tx_session_) return;   // 那一次發射已經結束
    tx_preview_busy_ = true;
    tx_preview_active_number_ = job.number;
    tx_preview_worker_->post([this, job = std::move(job)] {
        const double began = uptime_seconds();
        PicturePtr picture = preview_from_values(job.values, job.mode_id, job.generation);
        const double spent = uptime_seconds() - began;
        post_main([this, picture, spent, number = job.number, session = job.session] {
            tx_preview_busy_ = false;
            if (session == tx_session_ && tx_preview_active_number_ == number && picture) {
                for (OnAirFrame& frame : on_air_) {
                    if (frame.number == number) frame.preview = picture;
                }
                const bool playing = number <= tx_frame_number;
                if (playing) tx_preview = picture;
                char text[160];
                std::snprintf(text, sizeof text, "第 %d 張的預覽另外解好了（%.0f 毫秒）%s", number, spent * 1000.0,
                              playing ? "，它已經在播" : "，它還沒開始播");
                note(text);
            }
            decode_next_transmit_preview();
        });
    });
}

double App::prepare_lead() const { return std::max(kPrepareLeadSeconds, tx_prepare_seconds_ * 1.5 + 0.25); }

void App::tx_tick() {
    if (!engine_ || (tx_phase != TxPhase::transmitting && tx_phase != TxPhase::stopping)) return;
    // 輸出裝置還有沒有來取取樣（佇列空了它也照樣來取，取到的是靜音）。USB 音效卡中途斷線、系統的音訊服務卡住時
    // 它就不來了：已經播到哪裡不會再前進，下面每一步（排下一張、收尾、定時發射的上限）都等不到。
    const std::int64_t pulled = engine_->output.rendered_frames();
    const double now = uptime_seconds();
    if (pulled != tx_pulled_frames_) {
        // 影片暫停（含播到結尾等待本張圖片送完）時，用輸出裝置的取樣時鐘補靜音。
        // 接收端可持續同步，重新播放與最後的結束標記都接得上。
        if (tx_voice_active_ && !tx_voice_finished_ && tx_voice_layout_ && !voice_only(*tx_voice_layout_) && tx_video_voice_ && !video_.is_playing() && tx_pulled_frames_ >= 0) {
            const auto quiet = std::min<std::int64_t>(pulled - tx_pulled_frames_, kSampleRate);
            if (quiet > 0) engine_->voice_path.speak(std::vector<float>(static_cast<std::size_t>(quiet), 0.0f));
        }
        tx_pulled_frames_ = pulled;
        tx_pulled_at_ = now;
    } else if (now - tx_pulled_at_ > output_stall_seconds) {
        fail_transmit(L("音訊輸出裝置沒有回應（可能被拔掉了），已停止發射並放開 PTT"));
        return;
    }
    const bool voice_stage = picture_pause_ == PicturePause::paused || switching_pause_voice();
    if (tx_phase == TxPhase::transmitting && tx_voice_active_ && !tx_voice_finished_ &&
        (picture_pause_ == PicturePause::paused || (switching_pause_voice() && (hot_switch_target_ != TransmitMode::picture || tx_picture_voice_layout_.has_value())))) {
        const auto played = engine_->output.voice_played_samples();
        if (played != tx_voice_played_) {
            tx_voice_played_ = played;
            tx_voice_progress_at_ = now;
        } else if (now - tx_voice_progress_at_ > dead_air_seconds) {
            fail_transmit(L("語音來源中斷，已停止發射並放開 PTT"));
            return;
        }
    }
    if (voice_stage) {
        auto samples = engine_->output.take_rendered();
        if (!samples.empty()) engine_->monitor(std::move(samples));
        if (engine_->voice_path.waveform_version() != tx_waveform_version_) {
            tx_waveform = engine_->voice_path.waveform_snapshot(tx_waveform_version_);
        }
        tx_elapsed = tx_has_picture_session_ ? std::max(0.0, static_cast<double>(pulled - tx_lead_) / kSampleRate)
                                             : static_cast<double>(pulled) / kSampleRate;
        if (tx_display_) tx_display_->elapsed = tx_elapsed;
        if (tx_phase == TxPhase::stopping) {
            if (tx_voice_active_ && !tx_voice_finished_) {
                tx_voice_finished_ = true;
                video_.set_audio_sink({});
                engine_->voice_path.finish();
            }
            // 純語音以實際佇列為準，包含 NORA V2 較長的結尾，不套用影像模式的 0.45 秒。
            if (engine_->output.voice_queued_samples() > 0 || engine_->output.played_samples() < tx_end_) tx_dry_since_ = -1;
            else if (tx_dry_since_ < 0) tx_dry_since_ = now;
            else if (now - tx_dry_since_ >= 0.1) finish_transmit();
            return;
        }
        if (switching_pause_voice() && engine_->output.voice_played_samples() >= tx_voice_switch_end_) {
            if (hot_switch_target_ == TransmitMode::picture) {
                if (hot_switch_transmitter_ready_) finish_enter_picture();
            } else if (hot_switch_target_) {
                tx_voice_layout_ = target_voice_layout(*hot_switch_target_);
                hot_switch_target_.reset();
                picture_pause_ = PicturePause::paused;
                publish_transmit_display();
                update_spot_tx();
            }
        }
        return;
    }
    const std::int64_t position = engine_->output.played_samples();

    // 手上的畫面都送完了，後面沒有東西接上：電台空著發射（PTT 按著、沒有訊號）。平常不會有——下一張在這一張
    // 送完之前就排進去了；會有的是讀圖的那一邊卡在系統裡回不來（檔案在斷了線的網路磁碟、還沒下載回來的雲端資料夾上）。
    // 不管是為什麼空的（還在準備、或每一次準備都沒有東西可送），記下從什麼時候開始，下面兩處用：
    // 發射中空太久就自己停，按了停止之後不再等還在準備的那一張
    if (position >= tx_end_) {
        if (tx_dry_since_ < 0) tx_dry_since_ = now;
    } else {
        tx_dry_since_ = -1;
    }

    // 定時發射：超過上限還沒結束（影片卡住、中途被換成別的來源）就自己停下來，和按下停止一樣收尾
    if (scheduled_run && tx_phase == TxPhase::transmitting && schedule_limit_ && static_cast<double>(position - tx_lead_) / kSampleRate > *schedule_limit_) {
        schedule_limit_.reset();
        if (!schedule_limit_is_normal_) {
            schedule_cut_short_ = true;
            notice = LF("定時發射 %@ 超過影片的長度還沒結束，已自動停止", {schedule_label_});
        }
        note("定時發射到了上限：自動停止");
        stop_transmit();
    }

    // 把已經送出去的部分交給頻譜分析
    if (engine_->output.keep_rendered) {
        // 和語音一起送或支援熱切換：顯示的是實際交給裝置的（畫面加語音），由輸出那邊留的那一份來
        tx_monitored_ = position;
        std::vector<float> chunk = engine_->output.take_rendered();
        if (!chunk.empty()) engine_->monitor(std::move(chunk));
    } else if (position > tx_monitored_) {
        std::vector<float> chunk;
        chunk.reserve(static_cast<std::size_t>(position - tx_monitored_));
        for (const OnAirFrame& frame : on_air_) {
            if (frame.end <= tx_monitored_ || frame.start >= position) continue;
            const std::int64_t from = std::max(tx_monitored_, frame.start) - frame.start;
            const std::int64_t to = std::min(position, frame.end) - frame.start;
            if (to > from) chunk.insert(chunk.end(), frame.samples.begin() + from, frame.samples.begin() + to);
        }
        tx_monitored_ = position;
        if (!chunk.empty()) engine_->monitor(std::move(chunk));
    }

    // 目前正在播的那一張（還在開頭的靜音時是第一張）。這裡只記下來，畫面上的數字由 ui_tick 更新。
    const OnAirFrame* current = nullptr;
    for (const OnAirFrame& frame : on_air_) {
        if (frame.start <= position) current = &frame;
    }
    if (current == nullptr && !on_air_.empty()) current = &on_air_.front();
    if (current != nullptr) {
        TransmitDisplay display;
        display.number = current->number;
        display.preview = current->preview;
        display.progress = static_cast<double>(std::max<std::int64_t>(0, std::min(position, current->end) - current->start)) / kSampleRate;
        display.sent = position >= current->end ? current->number : current->number - 1;
        // 暫停影像或熱切換時，計時跟著實際輸出前進。
        const auto elapsed_samples = (hf_split(tx_voice_layout_) || tx_has_hot_switched_) ? pulled : position;
        display.elapsed = std::max(0.0, static_cast<double>(elapsed_samples - tx_lead_) / kSampleRate);
        tx_display_ = display;
    } else if (tx_has_hot_switched_) {
        tx_elapsed = std::max(0.0, static_cast<double>(pulled - tx_lead_) / kSampleRate);
    }
    while (on_air_.size() > 1 && on_air_.front().end <= position) on_air_.pop_front();

    if (tx_phase == TxPhase::transmitting) {
        if (picture_pause_ == PicturePause::pending) {
            if (!tx_preparing_ && tx_tail_state_ == 0) queue_tail();
            if (tx_tail_state_ == 2 && position >= tx_end_) {
                if (hot_switch_target_ == TransmitMode::picture) reconfigure_picture_overlay();
                else enter_voice_target(hot_switch_target_.value_or(TransmitMode::voice_v2));
            }
            return;
        }
        if (tx_image_style_ && *tx_image_style_ != std::make_pair(settings.scale_mode, canvas_version_)) invalidate_image_lookahead(false);
        if (tx_last_image_queued_ && !settings.loop_images) {
            // 前一張還在播時，使用者仍可按停止並把已排好的最後一張退回。
            if (!on_air_.empty() && position >= on_air_.back().start) stop_after_queued_frames();
        } else if (!tx_preparing_) {
            // 檔案已知順序，目前這張開始播就能把下一張排好。只預排一張，按停止時才退得回去。
            // 影片和鏡頭要取新畫面，仍然在目前這張接近結尾時才取。
            const bool ready = on_air_.empty() || (settings.source_kind == SourceKind::images
                ? on_air_.size() == 1 && position >= on_air_.front().start
                : static_cast<double>(tx_end_ - position) / kSampleRate < prepare_lead());
            // 發射機只保留上一張的還原點，允許暫停時最多只預排一張。
            if (ready && (on_air_.size() <= 1 || !can_pause_picture())) prepare_next_frame();
        }
        // 空著發射太久：停止發射、放開 PTT。和語音一起送的時候語音還在送，不算空著
        if (tx_dry_since_ >= 0 && now - tx_dry_since_ > dead_air_seconds && !(tx_voice_active_ && !tx_voice_finished_)) {
            fail_transmit(L("來源一直沒有給下一張畫面，已停止發射並放開 PTT"));
            return;
        }
    } else if (tx_preparing_) {
        // 按了停止，手上的也都送完了，還在準備的那一張反正不會送出去：不等它，直接收尾
        // （它晚一點回來的時候會發現已經在收尾了，自己作罷）
        if (tx_dry_since_ >= 0 && now - tx_dry_since_ > kStopGraceSeconds) {
            note("停止時下一張一直沒有準備好：不等了，直接收尾");
            tx_preparing_ = false;
        }
    } else {
        if (tx_tail_state_ == 0) {
            queue_tail();
        } else if (tx_tail_state_ == 2) {
            // 一般停止有預留收尾靜音。等候暫停時按停止則送到畫面邊界才停麥克風；若語音處於 OFF 待機則直接收尾。
            const bool finish_voice = !voice_tx_on || (picture_pause_ == PicturePause::off
                ? static_cast<double>(tx_end_ - position) / kSampleRate < voice::end_seconds(tx_voice_layout_) : position >= tx_end_);
            if (tx_voice_active_ && !tx_voice_finished_ && finish_voice) {
                tx_voice_finished_ = true;
                video_.set_audio_sink({});
                engine_->voice_path.finish();
            }
            // 語音可能比畫面晚播（包括對齊語音數據幀的等待）。結束標記及保護靜音實際送完才放開 PTT。
            if (position >= tx_end_ && (!tx_voice_active_ || engine_->output.voice_queued_samples() == 0)) finish_transmit();
        }
    }
}

void App::prepare_next_frame() {
    tx_preparing_ = true;
    tx_capturing_ = true;
    const int session = tx_session_;
    const bool image = settings.source_kind == SourceKind::images;
    const int revision = image_selection_revision_;
    if (image) tx_image_style_ = std::make_pair(settings.scale_mode, canvas_version_);
    else tx_image_style_.reset();
    const double started = uptime_seconds();
    capture_source_frame([this, session, started, image, revision, generation = tx_capture_generation_](SourceCapture capture) {
        if (session != tx_session_ || generation != tx_capture_generation_) return;
        tx_capturing_ = false;
        if (tx_phase != TxPhase::transmitting || (image && !tx_image_style_)) {
            tx_preparing_ = false;
            return;
        }
        // 圖片序列已經沒有圖片可以送（剩下的都讀不到，底列有說明）：不重送上一張，目前這張送完就收尾
        if (!capture.rgb && capture.last) {
            tx_preparing_ = false;
            if (!image || revision == image_selection_revision_) stop_after_queued_frames();
            return;
        }
        // 來源一時沒有畫面（剛切換來源）：重送上一格，不要讓電台空著發射
        // （上一格是照另一種畫面大小縮的話，換成現在這個模式的大小）
        std::optional<Picture> rgb = capture.rgb;
        if (!rgb && tx_last_rgb_) rgb = resize_picture(*tx_last_rgb_, tx_picture_size());
        if (!rgb) {
            if (settings.source_kind == SourceKind::camera && tx_camera_warmup_attempts_ < 40) {
                ++tx_camera_warmup_attempts_;
                after(0.05, [this, session, generation] {
                    if (session == tx_session_ && generation == tx_capture_generation_ &&
                        tx_phase == TxPhase::transmitting && picture_pause_ == PicturePause::off) {
                        tx_preparing_ = false;
                    }
                });
                return;
            }
            tx_preparing_ = false;
            return;
        }
        // 來源到這一格為止（影片播完了，這是它的最後一格；不循環的圖片序列送到最後一張）：這一張排進去之後就收尾
        const bool same_selection = !image || revision == image_selection_revision_;
        const bool last_picture = same_selection && accept(capture);
        if (!same_selection) tx_pending_image_ = capture.image;  // 換圖已經太晚：這張照送，後續從使用者指定的位置接著送
        tx_last_rgb_ = rgb;
        const Picture picture = apply_canvas(*rgb);   // 發射中改了畫布的字，下一張就照新的印
        const ModeInfo* sending = modes::find(tx_mode_id);
        const bool apart = sending != nullptr && sending->preview_apart();
        tx_worker_->post([this, session, started, last_picture, picture, apart, image, revision, tag = tx_contact_tag] {
            engine_->transmitter.set_contact_tag(tag);
            std::optional<EncodedFrame> frame = engine_->transmitter.encode(picture, apart);
            post_main([this, session, started, last_picture, frame, image, revision] {
                if (session != tx_session_) return;
                // 下一次要提早多久：以這次從取畫面到編好的時間為準；比上次快的話慢慢降回來
                tx_prepare_seconds_ = std::max(uptime_seconds() - started, tx_prepare_seconds_ * 0.8);
                if (frame && tx_phase == TxPhase::transmitting && picture_pause_ == PicturePause::off && (!image || tx_image_style_)) {
                    if (!enqueue(*frame)) return;
                    tx_last_image_queued_ = revision == image_selection_revision_ && on_air_.back().image && !image_files.empty() && *on_air_.back().image == image_files.back();
                    if (!image && last_picture) stop_after_queued_frames();
                } else {
                    // 編好之後才發現已經按了停止：這張不送，發射機也回到編它之前的狀態（見 queue_tail）
                    if (frame) {
                        tx_worker_->post([this] { engine_->transmitter.discard_last(); });
                        note("停止時下一張剛編好：不送");
                    }
                    // 圖片序列：這一張沒有送出去，退回去（按停止的那一刻已經退過的話，這裡沒有東西可退）
                    put_back_image(tx_pending_image_);
                    tx_pending_image_.reset();
                    tx_preparing_ = false;
                }
            });
        });
    });
}

/// 手動改圖或樣式時，留足重新編碼的時間才撤回下一張；快到邊界時讓已準備的音訊接著播。
void App::invalidate_image_lookahead(bool selection_changed) {
    if (selection_changed) {
        ++image_selection_revision_;
        tx_last_image_queued_ = false;
    }
    if (tx_phase != TxPhase::transmitting || !tx_image_style_ || on_air_.empty()) return;
    if (static_cast<double>(on_air_.front().end - engine_->output.played_samples()) / kSampleRate <= prepare_lead()) return;
    if (tx_preparing_) {
        put_back_image(tx_pending_image_);
        tx_pending_image_.reset();
    } else {
        if (on_air_.size() != 2) return;
        const auto dropped = drop_queued_frame();
        if (!dropped) return;
        put_back_image(dropped->image);
    }
    tx_image_style_.reset();
    tx_last_image_queued_ = false;
}

bool App::can_pause_picture() const {
    return tx_phase == TxPhase::transmitting && !scheduled_run && tx_has_picture_session_ &&
           tx_picture_voice_layout_ && (hf_split(tx_picture_voice_layout_) || split_nora(*tx_picture_voice_layout_)) &&
           tx_picture_voice_source_ == VoiceSource::microphone &&
           tx_mic_ && tx_voice_active_ && !tx_voice_finished_ && engine_ && !on_air_.empty();
}

// 影像和語音各有自己的佇列。舊頻帶的語音和 EOO 仍在等待播放時，不能提早排入新影像。
void App::switch_pause_voice(bool standard) {
    const auto end = engine_->voice_path.switch_band(standard);
    if (!end) return fail_transmit(L("無法切換語音，已停止發射"));
    tx_voice_switch_end_ = *end;
    picture_pause_ = standard ? PicturePause::entering_standard : PicturePause::resuming;
}

void App::resume_pictures() {
    picture_pause_ = PicturePause::off;
    tx_tail_state_ = 0;
    tx_group_cut_ = false;
    tx_dry_since_ = -1;
    tx_camera_warmup_attempts_ = 0;
    if (tx_resume_video_ && settings.source_kind == SourceKind::video && !opening_video_ && video_.is_open() && !video_is_image) {
        video_.play();
        video_playing = true;
    }
    tx_resume_video_ = false;
    update_spot_tx();
}

void App::toggle_picture_pause() {
    if (!can_pause_picture() || picture_pause_ == PicturePause::pending || switching_pause_voice()) return;
    hot_switch_transmit(picture_pause_ == PicturePause::paused ? TransmitMode::picture : voice_target(*tx_picture_voice_layout_), false);
}

void App::hot_switch_transmit(TransmitMode target, bool sync_settings) {
    if (!can_hot_switch() || target == active_transmit_mode()) return;
    if (target == TransmitMode::picture && !can_hot_switch_to_picture()) {
        notice = L("等來源有畫面後才能發射");
        return;
    }
    tx_has_hot_switched_ = true;
    if (sync_settings) {
        const bool was_pure = pure_voice_selected();
        if (target == TransmitMode::picture) {
            settings.voice_only_enabled = false;
        } else {
            settings.voice_only_layout = target_voice_layout(target);
            settings.voice_only_enabled = true;
        }
        if (was_pure != pure_voice_selected() && started_ && settings.source_kind == SourceKind::camera) restart_source();
        settings.save();
    }
    if (picture_pause_ == PicturePause::off) {
        hot_switch_target_ = target;
        picture_pause_ = PicturePause::pending;
        tx_voice_played_ = engine_->output.voice_played_samples();
        tx_voice_progress_at_ = uptime_seconds();
        tx_resume_video_ = settings.source_kind == SourceKind::video && !opening_video_ && video_.is_playing();
        pause_source_video();
        // 網路磁碟等來源可能一直讀不回來；舊回呼即使在恢復後才抵達也不能再送。
        // 已經在編的則等它完成並回復編碼器，之後才取濾波器尾巴。
        if (tx_capturing_) {
            ++tx_capture_generation_;
            if (tx_image_style_) ++image_selection_revision_;
            tx_preparing_ = tx_capturing_ = false;
        }
        // 預排的下一張，包含已經取走還在編的，恢復時要從它開始。
        if (on_air_.size() > 1) {
            if (const auto dropped = drop_queued_frame()) put_back_image(dropped->image);
        }
        put_back_image(tx_pending_image_);
        tx_pending_image_.reset();
        tx_image_style_.reset();
        tx_last_image_queued_ = false;

        // HQ 每一組都能獨立解碼。保留濾波器延遲，最後 4 ms 淡出，末組則照常送完（含模式 9 的保護間隔）。
        if (const ModeInfo* mode = tx_mode(); mode && mode->progressive() && !on_air_.empty()) {
            auto& frame = on_air_.back();
            const double slow = tx_picture_voice_layout_ ? voice::slow_factor(*tx_picture_voice_layout_) : 1.0;
            const auto step = std::llround(mode->frame_seconds * kSampleRate * slow);
            for (auto edge = frame.start + step; edge + step <= frame.end; edge += step) {
                const auto end = edge + kSampleRate / 50;
                if (!engine_->output.discard_queued(end, kSampleRate / 250)) continue;
                tx_group_cut_ = true;
                frame.end = tx_end_ = end;
                break;
            }
        }
        if (!tx_preparing_) queue_tail();
        return;
    }
    if (target == TransmitMode::picture) enter_picture_from_voice();
    else enter_voice_target(target);
}

void App::hot_switch_picture_overlay() {
    if (!can_hot_switch() || picture_pause_ != PicturePause::off) return;
    const ModeInfo* mode = tx_mode();
    if (!mode) return;
    const VoiceSource desired_source = settings.source_kind == SourceKind::camera ? VoiceSource::microphone : settings.voice_source;
    std::optional<VoiceLayout> desired_overlay;
    if (voice::available() && settings.voice_enabled) {
        const VoiceLayout candidate = compatible_picture_voice_layout();
        if (desired_source == VoiceSource::video) {
            if (settings.source_kind != SourceKind::video || opening_video_ || !video_.is_open() || video_is_image) {
                notice = L("影片音軌需要選擇影片檔作為發射來源");
            } else if (!video_.has_audio()) {
                notice = L("這部影片沒有音軌，這次只送畫面");
            } else if (voice::supports(mode, candidate)) {
                desired_overlay = candidate;
            }
        } else if (voice::supports(mode, candidate)) {
            desired_overlay = candidate;
        }
    }
    if (desired_overlay == tx_picture_voice_layout_ && (!desired_overlay || desired_source == tx_picture_voice_source_)) return;
    tx_has_hot_switched_ = true;
    hot_switch_target_ = TransmitMode::picture;
    picture_pause_ = PicturePause::pending;
    tx_voice_played_ = engine_->output.voice_played_samples();
    tx_voice_progress_at_ = uptime_seconds();
    tx_resume_video_ = settings.source_kind == SourceKind::video && !opening_video_ && video_.is_playing();
    pause_source_video();
    if (tx_capturing_) {
        ++tx_capture_generation_;
        if (tx_image_style_) ++image_selection_revision_;
        tx_preparing_ = tx_capturing_ = false;
    }
    if (on_air_.size() > 1) {
        if (const auto dropped = drop_queued_frame()) put_back_image(dropped->image);
    }
    put_back_image(tx_pending_image_);
    tx_pending_image_.reset();
    tx_image_style_.reset();
    tx_last_image_queued_ = false;
    if (mode->progressive() && !on_air_.empty()) {
        auto& frame = on_air_.back();
        const double slow = tx_picture_voice_layout_ ? voice::slow_factor(*tx_picture_voice_layout_) : 1.0;
        const auto step = std::llround(mode->frame_seconds * kSampleRate * slow);
        for (auto edge = frame.start + step; edge + step <= frame.end; edge += step) {
            const auto end = edge + kSampleRate / 50;
            if (!engine_->output.discard_queued(end, kSampleRate / 250)) continue;
            tx_group_cut_ = true;
            frame.end = tx_end_ = end;
            break;
        }
    }
    if (!tx_preparing_) queue_tail();
}

void App::reconfigure_picture_overlay() {
    if (!engine_) return;
    const ModeInfo* mode = tx_mode();
    if (!mode) return;
    const double now = uptime_seconds();
    const int session = tx_session_;
    const VoiceSource voice_source = settings.source_kind == SourceKind::camera ? VoiceSource::microphone : settings.voice_source;
    std::optional<VoiceLayout> overlay;
    if (voice::available() && settings.voice_enabled) {
        const VoiceLayout candidate = compatible_picture_voice_layout();
        if (voice_source == VoiceSource::video) {
            if (settings.source_kind != SourceKind::video || opening_video_ || !video_.is_open() || video_is_image) {
                notice = L("影片音軌需要選擇影片檔作為發射來源");
            } else if (!video_.has_audio()) {
                notice = L("這部影片沒有音軌，這次只送畫面");
            } else if (voice::supports(mode, candidate)) {
                overlay = candidate;
            }
        } else if (voice::supports(mode, candidate)) {
            overlay = candidate;
        }
    }
    tx_picture_voice_layout_ = overlay;
    tx_picture_voice_source_ = voice_source;
    tx_standard_on_pause_ = overlay == VoiceLayout::hf_split_v2 && voice_source == VoiceSource::microphone && settings.standard_v2_on_pause;
    const std::string callsign = settings.callsign;
    const ModelGeneration generation = tx_model_generation_;
    const int hq_groups = settings.picture_groups(mode->id, hf_split(overlay));
    hot_switch_transmitter_ready_ = false;
    tx_worker_->post([this, session, callsign, hq_groups, id = mode->id, overlay, generation] {
        CoreTransmitter& transmitter = engine_->transmitter;
        transmitter.discard_last();
        transmitter.finish();
        transmitter.set_model_generation(generation);
        transmitter.set_mode(id);
        transmitter.set_duplex(overlay);
        if (id >= 8 && id <= 10) transmitter.set_picture_groups(id, hq_groups);
        transmitter.set_callsign(callsign);
        post_main([this, session] {
            if (session != tx_session_) return;
            hot_switch_transmitter_ready_ = true;
        });
    });
    if (overlay && voice_source == VoiceSource::microphone) {
        set_voice_timing(engine_->output, *overlay);
        if (engine_->voice_path.is_hot_switch_active()) {
            const auto end = engine_->voice_path.switch_mode(voice::pause_mode(*overlay));
            if (!end) return fail_transmit(L("無法切換語音，已停止發射"));
            tx_voice_switch_end_ = *end;
        } else if (tx_voice_active_ && !tx_voice_finished_) {
            video_.set_audio_sink({});
            const auto end = engine_->voice_path.finish_movie_for_hot_switch();
            tx_voice_switch_end_ = end.value_or(engine_->output.voice_played_samples());
            tx_voice_active_ = false;
            tx_video_voice_ = false;
            voice_tx_on = false;
        } else {
            tx_voice_switch_end_ = engine_->output.voice_played_samples();
        }
    } else {
        if (engine_->voice_path.is_hot_switch_active()) {
            const auto end = engine_->voice_path.switch_mode(NBTV_PAUSE_MODE_OFF);
            if (!end) return fail_transmit(L("無法切換語音，已停止發射"));
            tx_voice_switch_end_ = *end;
        } else if (tx_voice_active_ && !tx_voice_finished_) {
            video_.set_audio_sink({});
            const auto end = engine_->voice_path.finish_movie_for_hot_switch();
            tx_voice_switch_end_ = end.value_or(engine_->output.voice_played_samples());
            tx_voice_active_ = false;
            tx_video_voice_ = false;
            voice_tx_on = false;
        } else {
            tx_voice_switch_end_ = engine_->output.voice_played_samples();
        }
    }
    hot_switch_target_ = TransmitMode::picture;
    picture_pause_ = PicturePause::resuming;
    tx_voice_played_ = engine_->output.voice_played_samples();
    tx_voice_progress_at_ = now;
}

void App::enter_voice_target(TransmitMode target) {
    if (!engine_) return;
    const double now = uptime_seconds();
    // 暫停時 NORA V2 保持相同分頻，不插入結束標記，也不重設語音交錯器。
    const bool keep_split = tx_picture_voice_layout_ &&
        ((target == TransmitMode::voice_v2 && tx_picture_voice_layout_ == VoiceLayout::hf_split_v2 && !tx_standard_on_pause_) ||
         (target == TransmitMode::nora_v2 && split_nora(*tx_picture_voice_layout_)));
    if (keep_split && tx_has_picture_session_ && tx_voice_layout_ == tx_picture_voice_layout_ &&
        tx_picture_voice_source_ == VoiceSource::microphone && engine_->voice_path.is_hot_switch_active()) {
        hot_switch_target_.reset();
        picture_pause_ = PicturePause::paused;
        tx_voice_played_ = engine_->output.voice_played_samples();
        tx_voice_progress_at_ = now;
        publish_transmit_display();
        update_spot_tx();
        return;
    }
    const VoiceLayout target_layout = target_voice_layout(target);
    set_voice_timing(engine_->output, target_layout);
    if (engine_->voice_path.is_hot_switch_active()) {
        const auto end = engine_->voice_path.switch_mode(voice::pause_mode(target_layout));
        if (!end) return fail_transmit(L("無法切換語音，已停止發射"));
        hot_switch_target_ = target;
        tx_voice_switch_end_ = *end;
        picture_pause_ = PicturePause::entering_standard;
        tx_voice_played_ = engine_->output.voice_played_samples();
        tx_voice_progress_at_ = now;
        return;
    }
    // 從純影像（無語音）或影片音軌熱切到麥克風純語音
    std::optional<std::int64_t> boundary;
    if (tx_voice_active_ && !tx_voice_finished_) {
        video_.set_audio_sink({});
        boundary = engine_->voice_path.finish_movie_for_hot_switch();
        tx_voice_active_ = false;
        tx_video_voice_ = false;
        voice_tx_on = false;
    }
    start_voice_path(target_layout, true);
    if (!tx_voice_active_) return fail_transmit(notice.value_or(L("無法切換語音，已停止發射")));
    tx_voice_finished_ = false;
    tx_voice_played_ = engine_->output.voice_played_samples();
    tx_voice_progress_at_ = now;
    if (boundary) {
        hot_switch_target_ = target;
        tx_voice_switch_end_ = *boundary;
        picture_pause_ = PicturePause::entering_standard;
    } else {
        tx_voice_layout_ = target_layout;
        hot_switch_target_.reset();
        picture_pause_ = PicturePause::paused;
        publish_transmit_display();
        update_spot_tx();
    }
}

void App::enter_picture_from_voice() {
    if (!engine_) return;
    const int mode_id = tx_has_picture_session_ ? tx_mode_id : settings.tx_mode_id;
    const ModeInfo* mode = modes::find(mode_id);
    if (!mode) return;
    const double now = uptime_seconds();
    const int session = tx_session_;
    if (!tx_has_picture_session_) {
        const ModelGeneration generation = settings.model_generation;
        tx_mode_id = mode->id;
        tx_model_generation_ = generation;
        if (generation == ModelGeneration::legacy) check_legacy_model_notice();
        const VoiceSource voice_source = settings.source_kind == SourceKind::camera ? VoiceSource::microphone : settings.voice_source;
        std::optional<VoiceLayout> overlay;
        if (voice::available() && settings.voice_enabled) {
            const VoiceLayout candidate = compatible_picture_voice_layout();
            if (voice_source == VoiceSource::video) {
                if (settings.source_kind != SourceKind::video || opening_video_ || !video_.is_open() || video_is_image) {
                    notice = L("影片音軌需要選擇影片檔作為發射來源");
                } else if (!video_.has_audio()) {
                    notice = L("這部影片沒有音軌，這次只送畫面");
                } else if (voice::supports(mode, candidate)) {
                    overlay = candidate;
                }
            } else if (voice::supports(mode, candidate)) {
                overlay = candidate;
            }
        }
        tx_picture_voice_layout_ = overlay;
        tx_picture_voice_source_ = voice_source;
        tx_standard_on_pause_ = overlay == VoiceLayout::hf_split_v2 && voice_source == VoiceSource::microphone && settings.standard_v2_on_pause;
        const std::string callsign = settings.callsign;
        const int hq_groups = settings.picture_groups(mode->id, hf_split(overlay));
        hot_switch_transmitter_ready_ = false;
        tx_worker_->post([this, session, callsign, hq_groups, id = mode->id, overlay, generation] {
            CoreTransmitter& transmitter = engine_->transmitter;
            transmitter.discard_last();
            transmitter.finish();
            transmitter.set_model_generation(generation);
            transmitter.set_mode(id);
            transmitter.set_duplex(overlay);
            if (id >= 8 && id <= 10) transmitter.set_picture_groups(id, hq_groups);
            transmitter.set_callsign(callsign);
            post_main([this, session] {
                if (session != tx_session_) return;
                hot_switch_transmitter_ready_ = true;
            });
        });
        if (settings.source_kind == SourceKind::camera && started_) start_camera();
    }
    // 維持分頻暫停且已有影像發射機時，不需切換語音頻帶即可恢復影像
    if (tx_has_picture_session_ && tx_picture_voice_layout_ && tx_picture_voice_source_ == VoiceSource::microphone &&
        engine_->voice_path.is_hot_switch_active() && tx_voice_layout_ == tx_picture_voice_layout_) {
        finish_enter_picture();
        return;
    }
    int target_pause_mode = NBTV_PAUSE_MODE_OFF;
    if (tx_picture_voice_layout_ && tx_picture_voice_source_ == VoiceSource::microphone) {
        set_voice_timing(engine_->output, *tx_picture_voice_layout_);
        target_pause_mode = voice::pause_mode(*tx_picture_voice_layout_);
    }
    if (engine_->voice_path.is_hot_switch_active()) {
        const auto end = engine_->voice_path.switch_mode(target_pause_mode);
        if (!end) return fail_transmit(L("無法切換語音，已停止發射"));
        hot_switch_target_ = TransmitMode::picture;
        tx_voice_switch_end_ = *end;
        picture_pause_ = PicturePause::resuming;
        tx_voice_played_ = engine_->output.voice_played_samples();
        tx_voice_progress_at_ = now;
    } else {
        hot_switch_target_ = TransmitMode::picture;
        tx_voice_switch_end_ = engine_->output.voice_played_samples();
        picture_pause_ = PicturePause::resuming;
        tx_voice_played_ = engine_->output.voice_played_samples();
        tx_voice_progress_at_ = now;
    }
}

void App::finish_enter_picture() {
    if (!engine_) return;
    if (!tx_has_picture_session_) {
        tx_has_picture_session_ = true;
        on_air_.clear();
        tx_next_number_ = 1;
        tx_frames_sent = 0;
        tx_frame_number = 0;
        tx_frame_progress = 0;
        tx_preview.reset();
        tx_preview_waiting_.reset();
        if (settings.source_kind == SourceKind::video && video_.is_open() && !opening_video_ && !video_is_image && !video_.is_playing()) {
            video_.play();
            video_playing = true;
        }
    }
    tx_end_ = engine_->output.played_samples();
    tx_monitored_ = tx_end_;
    if (tx_picture_voice_layout_) {
        if (tx_picture_voice_source_ == VoiceSource::video) {
            engine_->voice_path.stop();
            set_voice_timing(engine_->output, *tx_picture_voice_layout_);
            tx_voice_active_ = false;
            tx_mic_ = false;
            voice_tx_on = false;
            tx_voice_finished_ = false;
            start_voice_path(*tx_picture_voice_layout_, false);
        } else if (!engine_->voice_path.is_hot_switch_active()) {
            tx_voice_finished_ = false;
            start_voice_path(*tx_picture_voice_layout_, true);
        } else {
            voice_tx_on = tx_voice_active_;
        }
        if (!tx_voice_active_) {
            tx_picture_voice_layout_.reset();
            tx_standard_on_pause_ = false;
        }
    } else {
        voice_tx_on = false;
        voice_tx_level_db.reset();
    }
    tx_voice_layout_ = tx_picture_voice_layout_;
    hot_switch_target_.reset();
    resume_pictures();
}

/// 停止發射：送完目前這張後放開 PTT、回到接收。
void App::stop_transmit() {
    switch (tx_phase) {
    case TxPhase::transmitting: {
        tx_phase = TxPhase::stopping;
        tx_stopping_at_ = uptime_seconds();
        if (picture_pause_ == PicturePause::paused || switching_pause_voice()) {
            if (tx_voice_active_ && !tx_voice_finished_) {
                tx_voice_finished_ = true;
                video_.set_audio_sink({});
                engine_->voice_path.finish();
            }
            tx_dry_since_ = -1;
            return;
        }
        if (picture_pause_ != PicturePause::off) return;   // 影像已在收尾，tx_tick 接著送語音結束標記
        pause_source_video();   // 之後不會再取新的畫面，影片不必等這一張送完才停
        const std::optional<OnAirFrame> dropped = drop_queued_frame();
        // 圖片序列：取走了卻不會送出去的退回去，下一次發射從它開始——已經排進佇列又被拿掉的那一張；
        // 沒有的話是正在編碼的那一張（兩張都有時，被拿掉的那一張在前面）
        put_back_image(dropped && dropped->image ? dropped->image : tx_pending_image_);
        tx_pending_image_.reset();
        if (!tx_preparing_) queue_tail();
        break;
    }
    case TxPhase::starting:
        // 還沒開始送：直接取消
        fail_transmit(std::nullopt);
        break;
    default:
        break;
    }
}

/// 來源的影片播完了（或圖片序列送到最後一張了），最後那一張也已經排進輸出佇列：和按下停止一樣收尾
/// （送完、補尾巴、放開 PTT、回到接收），差別是不拿掉已經排進去的那一張——對方要看得到結尾。
void App::stop_after_queued_frames() {
    if (tx_phase != TxPhase::transmitting) return;
    note(std::string(settings.source_kind == SourceKind::images ? "圖片序列送完" : "影片播完") + "：送完最後一張就停止發射");
    tx_phase = TxPhase::stopping;
    tx_stopping_at_ = uptime_seconds();
    if (!tx_preparing_) queue_tail();
}

/// 停止發射或切到純語音時暫停來源影片，下一次發射從停下的地方接著播（見 go_on_air）。
void App::pause_source_video() {
    if (settings.source_kind != SourceKind::video || !video_.is_open() || opening_video_ || video_is_image) return;
    const bool was_playing = video_.is_playing();
    video_.pause();
    video_playing = false;
    if (!was_playing) return;
    if (!scrubbing_) video_position = video_.position();
    note("來源影片暫停");
}

/// 「送完目前這張」就停：下一張如果已經排進輸出佇列、但還沒開始播，把它拿掉。回傳拿掉的那一張；沒有拿掉任何東西時是空的。
std::optional<App::OnAirFrame> App::drop_queued_frame() {
    if (!engine_ || on_air_.empty()) return std::nullopt;
    if (!engine_->output.discard_queued(on_air_.back().start)) return std::nullopt;
    OnAirFrame next = std::move(on_air_.back());
    on_air_.pop_back();
    if (tx_preview_waiting_ && tx_preview_waiting_->number == next.number) tx_preview_waiting_.reset();
    if (tx_preview_active_number_ == next.number) tx_preview_active_number_.reset();
    tx_end_ = next.start;
    tx_next_number_ = next.number;
    tx_worker_->post([this] { engine_->transmitter.discard_last(); });   // 發射機也回到編它之前的狀態（見 queue_tail）
    note("停止時下一張已經排進佇列但還沒開始播：拿掉");
    return next;
}

// 最後補上重取樣濾波器的尾巴與一小段靜音，確定整張都送出去了才放開 PTT。
//
// 核心的發射機在 48 kHz 時有一個串流式的重取樣濾波器：每一張輸出的最後約 0.5 毫秒留在濾波器裡，
// 接在下一張的開頭送出，最後一張的則由 nbtv_tx_finish 取出。如果有一張已經編好卻決定不送，
// 要先用 nbtv_tx_discard_last 取消它（見 drop_queued_frame 與 prepare_next_frame），
// 這裡取到的才是最後送出那一張的尾巴；一張都沒送的話，取到的是空的。
void App::queue_tail() {
    tx_tail_state_ = 1;
    const int session = tx_session_;
    tx_worker_->post([this, session] {
        std::vector<float> tail = engine_->transmitter.finish();   // 同時把發射機清回初始狀態
        post_main([this, session, tail] {
            if (session != tx_session_ || !engine_) return;
            const bool pausing = picture_pause_ == PicturePause::pending;
            if (!pausing && tx_phase != TxPhase::stopping) return;
            // 尾巴要緊接在最後一張後面才有意義；佇列已經空了（來不及）就只補靜音
            const bool late = engine_->output.played_samples() >= tx_end_;
            std::vector<float> block = late || tx_group_cut_ ? std::vector<float>() : tail;
            if (!pausing) {
                // 和語音一起送的時候留久一點：語音的「結束」標記要在放開 PTT 之前送完
                const double quiet = tx_voice_layout_ ? std::max(kTailSilenceSeconds, voice::end_seconds(tx_voice_layout_)) : kTailSilenceSeconds;
                block.insert(block.end(), static_cast<std::size_t>(quiet * kSampleRate), 0.0f);
            }
            if (!block.empty()) engine_->output.enqueue(block);
            tx_end_ += static_cast<std::int64_t>(block.size());
            tx_tail_state_ = 2;
        });
    });
}

void App::finish_transmit() {
    publish_transmit_display();
    note("發射結束：共送出 " + std::to_string(tx_frames_sent) + " 張");
    end_transmit(std::nullopt);
}

void App::fail_transmit(const std::optional<std::string>& message) {
    if (message) notice = *message;
    note(message ? "發射中止：" + *message : std::string("發射取消"));
    end_transmit(message ? *message : L("還沒開始送就取消了"));
}

/// 停止輸出、放開 PTT、回到接收。failure：不是正常送完的話，原因是什麼（定時發射記錄結果用）。
void App::end_transmit(const std::optional<std::string>& failure) {
    // 送到一半出錯才會在「發射中」直接走到這裡（按停止的話，當下就暫停過了；之後使用者自己又按播放的不再管）
    if (tx_phase == TxPhase::transmitting && !(tx_voice_layout_ && voice_only(*tx_voice_layout_))) pause_source_video();
    // 圖片序列：沒有完整送出去的第一張退回去，下一次發射從它開始——送到一半被切掉的（立刻停止、輸出裝置出問題）、
    // 排進去了還沒輪到的，或還沒開始送就取消的那一張。正常送完的話每一張都播完了，沒有東西要退。
    const std::int64_t played = engine_ ? engine_->output.played_samples() : 0;
    std::optional<std::string> unfinished = tx_pending_image_;
    for (const OnAirFrame& frame : on_air_) {
        if (frame.end > played && frame.image) {
            unfinished = frame.image;
            break;
        }
    }
    put_back_image(unfinished);
    tx_pending_image_.reset();
    ++tx_session_;
    tx_preparing_ = false;
    tx_capturing_ = false;
    tx_dry_since_ = -1;
    tx_last_rgb_.reset();
    tx_display_.reset();
    queued_monitor_rows_.clear();
    video_.set_audio_sink({});
    if (engine_) engine_->voice_path.stop();
    if (engine_) engine_->output.stop();
    release_ptt();
    tx_contact_tag = {};
    tx_voice_layout_.reset();
    tx_has_picture_session_ = false;
    tx_picture_voice_layout_.reset();
    tx_has_hot_switched_ = false;
    hot_switch_target_.reset();
    hot_switch_transmitter_ready_ = true;
    tx_camera_warmup_attempts_ = 0;
    tx_voice_active_ = false;
    tx_mic_ = false;
    tx_video_voice_ = false;
    picture_pause_ = PicturePause::off;
    tx_standard_on_pause_ = false;
    tx_voice_switch_end_ = 0;
    tx_group_cut_ = tx_resume_video_ = false;
    voice_tx_on = false;
    voice_tx_level_db.reset();
    tx_phase = TxPhase::idle;
    update_spot_tx();
    tx_mode_id = settings.tx_mode_id;
    on_air_.clear();
    tx_preview.reset();
    tx_preview_waiting_.reset();
    tx_waveform.clear();
    tx_waveform_version_ = 0;
    // 接收在開始送音訊時停掉了（還沒走到那一步就取消的話，接收一直沒停）
    if (engine_ && !engine_->is_receiving()) start_receiving();
    if (scheduled_run) finish_scheduled_run(failure);
}

void App::release_ptt() {
    if (!ptt_driver_) return;
    const std::shared_ptr<PTTDriver> driver = ptt_driver_;
    ptt_driver_.reset();
    ++pending_ptt_releases_;
    ptt_worker_->post([this, driver] {
        post_main([this, error = driver->key(false)] {
            --pending_ptt_releases_;
            if (error) {
                notice = LF("放開 PTT 失敗：%@", {error->message});
                warn_ptt_may_be_keyed(error->message);
            }
        });
    });
}

// ---------------------------------------------------------------- 定時發射
//
// 開著的時候，每到時鐘上對齊整點的時刻（每 15 分鐘就是每小時的 00、15、30、45 分整），自動把影片檔從頭發射一次：
// 來源不是影片檔的話先換過去 → 影片回到開頭 → 走和按下發射一樣的流程 → 影片播完自動停止（不管有沒有勾循環播放）
// → 換回原來的來源。到了時間卻不能發射（正在發射、沒有影片、沒有呼號、正在收別人的畫面）就跳過那一次，
// 原因寫在底列與面板裡。來源是圖片時沒有「播完」，改成送固定的一段時間。
//
// 時刻由每 0.1 秒一次的 ui_tick 對照時鐘，不另外設計時器：電腦睡過頭、時鐘被調整的時候，比一下現在的時間
// 就知道那一次該不該發，醒來之後不會補發。

void App::set_schedule_armed(bool on) {
    if (on == schedule_armed || (on && cat_busy)) return;
    schedule_armed = on;
    schedule_countdown.reset();
    schedule_next_fire = on ? std::optional<double>(schedule::next_fire(clock(), settings.schedule_interval_minutes)) : std::nullopt;
    note(on ? "打開定時發射：下一次 " + schedule::clock_text(*schedule_next_fire) : std::string("關掉定時發射"));
    // 開著的時候請系統不要因為閒置而睡眠：睡著了，到時間就不會發射
    if (on && live && !sleep_inhibited_) {
        SDL_DisableScreenSaver();
        sleep_inhibited_ = true;
    } else if (!on && sleep_inhibited_) {
        SDL_EnableScreenSaver();
        sleep_inhibited_ = false;
    }
}

void App::reschedule_next() {
    if (!schedule_armed) return;
    schedule_countdown.reset();
    schedule_next_fire = schedule::next_fire(clock(), settings.schedule_interval_minutes);
}

void App::schedule_interval_changed() { reschedule_next(); }

/// 每 0.1 秒一次（ui_tick）：到時間了嗎？
void App::schedule_tick() {
    if (!schedule_armed || !schedule_next_fire) return;
    const double due = *schedule_next_fire;
    const double now = clock();
    const double remaining = due - now;
    const int interval = settings.schedule_interval_minutes;
    if (remaining > interval * 60.0 + 1) {
        reschedule_next();   // 時鐘被往回調了：從現在的時間重新算
        return;
    }
    if (remaining > 0) {
        schedule_countdown = remaining <= 60 ? std::optional<int>(static_cast<int>(std::ceil(remaining))) : std::nullopt;
        return;
    }
    schedule_countdown.reset();
    schedule_next_fire = schedule::next_fire(now, interval);
    const std::string label = schedule::clock_text(due);
    if (-remaining > kScheduleLateLimit) skip_schedule(label, L("錯過了時間（電腦剛從睡眠醒來，或時鐘被調整過）"));
    else fire_schedule(label);
}

/// 到時間了：把影片檔從頭發射一次。不能發射就跳過這一次。
void App::fire_schedule(const std::string& label) {
    if (ptt_testing) return skip_schedule(label, L("正在測試 CAT PTT…"));
    if (tx_phase != TxPhase::idle) return skip_schedule(label, L("正在發射"));
    if (const std::optional<std::string> problem = schedule_problem()) return skip_schedule(label, *problem);
    if (settings.schedule_skip_when_busy && receiving_someone()) return skip_schedule(label, L("正在收別人的畫面"));
    const ModeInfo* mode = modes::find(settings.tx_mode_id);
    if (mode == nullptr) return skip_schedule(label, L("app 裡沒有這個發射模式的模型"));

    note("定時發射 " + label + "：開始");
    scheduled_run = true;
    schedule_label_ = label;
    schedule_cut_short_ = false;
    schedule_restore_source_.reset();
    if (settings.source_kind != SourceKind::video) {
        // 來源是鏡頭（或圖片序列）：這一次改用影片檔，結束後換回去（finish_scheduled_run）
        schedule_restore_source_ = settings.source_kind;
        settings.source_kind = SourceKind::video;
        source_message.reset();
        clear_source_frame();
        camera_.stop();
        // 影片目前位置的那一格
        std::uint64_t version = 0;
        if (SourceFramePtr frame = video_.current_frame(&version)) {
            video_frame_version_ = version;
            latest_frame_ = frame;
            ++latest_version_;
        }
    }
    video_.set_loop(false);   // 不管有沒有勾循環播放，定時發射只播一次；結束時改回來
    if (video_is_image) {
        schedule_limit_ = still_schedule_seconds;
        schedule_limit_is_normal_ = true;
    } else {
        schedule_limit_ = video_.duration() + 2 * mode->picture_seconds(settings.hq_groups) + schedule_margin_seconds;
        schedule_limit_is_normal_ = false;
    }
    start_transmit(true);
    // 不應該發生（能不能發射上面都檢查過了）：真的沒有開始的話，把狀態收乾淨
    if (tx_phase == TxPhase::idle) finish_scheduled_run(notice ? *notice : L("沒有開始"), 0);
}

/// 頻率上有人正在送這個 app 的訊號：接收機現在同步著，或 3 秒內還同步著
/// （連續送的時候，兩張之間同步會斷一下；只看這一瞬間的話，剛好落在空檔就會蓋到對方）。
bool App::receiving_someone() const {
    if (decoding_recording()) return false;   // 同步著的是錄音檔裡的訊號，不是頻率上有人
    const double since = clock() - last_signal_time_;
    return synced || (since >= 0 && since < 3);
}

void App::skip_schedule(const std::string& label, const std::string& reason) {
    schedule_last_event = LF("%@ 沒有發射：%@", {label, reason});
    notice = LF("定時發射 %@ 沒有發射：%@", {label, reason});
    note("定時發射 " + label + " 沒有發射：" + reason);
}

/// 定時發射的那一次結束了（送完、被停止，或沒送成）：記下結果，把借用的東西還回去。
void App::finish_scheduled_run(const std::optional<std::string>& failure, std::optional<int> sent_override) {
    scheduled_run = false;
    schedule_limit_.reset();
    video_.set_loop(settings.loop_video);
    const int sent = sent_override.value_or(tx_frames_sent);
    if (failure) {
        schedule_last_event = sent > 0 ? LF("%@ 送出 %d 張後中止：%@", {schedule_label_, sent, *failure}) : LF("%@ 沒有發射：%@", {schedule_label_, *failure});
    } else {
        schedule_last_event = schedule_cut_short_ ? LF("%@ 送出 %d 張（超過影片的長度，自動停止）", {schedule_label_, sent}) : LF("%@ 送出 %d 張", {schedule_label_, sent});
    }
    note("定時發射 " + *schedule_last_event);
    if (schedule_restore_source_) {
        settings.source_kind = *schedule_restore_source_;
        schedule_restore_source_.reset();
        restart_source();
    }
}

std::optional<std::string> App::schedule_problem() const {
    if (settings.callsign.empty()) return L("還沒設定呼號");
    if (!video_name) return L("還沒選擇影片檔");
    return std::nullopt;
}

std::string App::schedule_summary() const {
    if (scheduled_run) return L("定時發射中");
    if (!schedule_armed || !schedule_next_fire) return L("定時發射");
    if (const std::optional<std::string> problem = schedule_problem()) return LF("定時發射：%@", {*problem});
    if (schedule_countdown) return LF("%d 秒後發射", {*schedule_countdown});
    return LF("定時 %@", {schedule::clock_text(*schedule_next_fire)});
}

// ---------------------------------------------------------------- 顯示用的文字

bool App::video_plays_once() const {
    return settings.source_kind == SourceKind::video && video_name.has_value() && !video_is_image && (!settings.loop_video || scheduled_run);
}

bool App::images_play_once() const { return settings.source_kind == SourceKind::images && !image_files.empty() && !settings.loop_images; }

std::string App::clock_text(double seconds) {
    const int total = static_cast<int>(std::max(seconds, 0.0));
    char text[16];
    std::snprintf(text, sizeof text, "%02d:%02d", total / 60, total % 60);
    return text;
}

/// 音量條的長度：−50 dB 以下是空的，0 dB 是滿的。
double App::level_fraction(double db, double floor) { return std::min(std::max((db - floor) / -floor, 0.0), 1.0); }

/// 「12.3 dB」「−1.4 dB」：標在收到的畫面上的訊雜比，取到小數一位。
std::string App::snr_text(double db) {
    const long tenths = std::lround(std::fabs(db) * 10);
    return std::string(db < 0 && tenths > 0 ? "−" : "") + std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " dB";
}

std::string App::offset_text(double hz) {
    if (!std::isfinite(hz)) return "—";
    const long value = std::lround(hz);
    return (value < 0 ? "−" + std::to_string(-value) : "+" + std::to_string(value)) + " Hz";
}

std::string App::spot_snr_text(const nbtv_spot& row, SpotSource source) {
    // HamDV 的 RX 狀態只留 5 秒，最後一次收訊的 SNR 則由清單保留 5 分鐘。
    if (!row.has_snr || !std::isfinite(row.snr_db) ||
        (source == SpotSource::freedv && (row.transmitting || !row.receiving))) return "—";
    const long tenths = std::lround(row.snr_db * 10);
    if (tenths % 10 == 0) return std::to_string(tenths / 10);
    return (tenths < 0 ? "-" : "") + std::to_string(std::abs(tenths) / 10) + "." + std::to_string(std::abs(tenths) % 10);
}

/// 「−18 dB」：負號用數學的減號，與版面稿一致。
std::string App::db_text(double db) {
    const long value = std::lround(db);
    return (value < 0 ? "−" + std::to_string(-value) : std::to_string(value)) + " dB";
}

}  // namespace nbtvgui
