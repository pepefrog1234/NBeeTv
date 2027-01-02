// 介面的狀態與收發流程，照 macOS 版的 AppModel.swift 與 RadioEngine.swift。這個物件只在主執行緒上使用；
// 花時間的事（解調、影像編碼、PTT、縮圖、開檔）丟到各自的 Worker，做完再用 post_main 回主執行緒。
// 主迴圈每一圈呼叫一次 tick()：畫面的更新、發射的排程、定時發射都在裡面照時間做。
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "audio.hpp"
#include "canvas.hpp"
#include "core_bridge.hpp"
#include "freedv_reporter.h"
#include "muse.hpp"
#include "ptt.hpp"
#include "receive_mcp.h"
#include "settings.hpp"
#include "sources.hpp"
#include "tasks.hpp"
#include "waterfall.hpp"

namespace nbtvgui {

class RecordingReader;
class SpeechTrack;

/// 接收端的一次更新，在主執行緒上交給介面。
struct RxUpdate {
    /// 第幾次開始接收的結果。重新開始接收（換裝置、發射結束）之後，先前那一次晚到的更新要丟掉。
    int generation = 0;
    int reception_revision = 0;
    /// 這一份有沒有接收機的狀態（下面六項）與解出來的幀；只帶頻譜列的更新沒有。
    bool has_status = false;
    bool synced = false;
    int mode_id = -1;
    bool snr_valid = false;
    double snr_db = 0;
    double offset_hz = 0;
    double input_level_db = -120;
    std::vector<DecodedFrame> frames;
    std::vector<std::array<float, kSpectrumBins>> spectrum_rows;
    /// 這幾列頻譜進來的時候接收機是不是同步中（同步中瀑布圖的參考位準不跟著訊號動）。
    bool rows_synced = false;
    /// 語音接收機的同步與訊雜比。這一份更新沒有語音狀態時是空的。
    std::optional<bool> voice_synced;
    double voice_snr_db = 0;
    std::optional<nbtv_voice_tuning> voice_tuning;  // 只跟隨即時 V2 收聽的頻帶，與通報及圖片頻偏各自獨立
    std::optional<VoiceReceiver::Report> voice_report;
    // 同一批最後一個有效的通報，NORA V2 在失鎖前一個區塊才可能解到呼號。
    std::optional<VoiceReceiver::Report> hamdv_report;
    double hamdv_at = 0;
    double received_at = 0;   // 輸入裝置收到這批取樣的單調時鐘，包含解碼和介面佇列的等待時間
    /// 這一份來自錄音檔（App::decode_recordings），不是輸入裝置
    bool recording = false;
    struct Spot {
        std::string call;
        double snr_db;
        int mode = NBTV_REPORTER_MODE_NBEETV;
        bool operator==(const Spot&) const = default;
    };
    std::vector<Spot> voice_spots(VoiceLayout layout, double now) const;
    std::optional<Spot> hamdv_spot(double now) const;
};

class App {
public:
    enum class LastResult { none, ok, failed, model_missing, skipped };
    enum class TxPhase { idle, starting, transmitting, stopping };

    /// 收到的一張畫面。
    struct ReceivedFrame {
        std::uint64_t id = 0;
        PicturePtr picture;
        int mode_id = 0;
        std::string callsign;
        int sequence = -1;    // 幀序號；不知道時是 -1
        double time = 0;      // 收到的時刻（1970 年起的秒數）
        double snr_db = 0;    // 收到這一張時接收機量到的訊雜比（3 kHz 雜訊頻寬）
        int hq_groups = 0, hq_received = 0;
        std::uint64_t hq_reception_id = 0;
        double air_time_factor = 1.0;
        std::uint32_t decoded_model_id = 0;  // 實際產生畫面的權重 CRC32，沒有時為 0
        /// 從哪一個錄音檔解出來的（解錄音檔時每個檔案一個編號，見 decode_recordings）；即時收到的是 0
        int recording = 0;
        int rx_session = 0;
        std::optional<double> air_start;  // seconds on this session’s RF input clock
        std::shared_ptr<const SpeechWindow> speech;
        nbtv_contact_tag contact_tag{};
        std::optional<double> voice_snr_db;  // 這張圖傳送期間已同步的分頻語音訊雜比
        bool voice_nora = false;
    };

    /// live 是 false 時不碰任何裝置（算示範圖用）。
    App(Settings initial, bool live);
    ~App();
    App(const App&) = delete;
    App& operator=(const App&) = delete;

    Settings settings;
    const bool live;

    // ---- 接收
    bool synced = false;
    std::string sync_callsign;
    std::optional<double> snr_db;
    std::optional<double> offset_hz;
    std::optional<int> rx_mode_id;
    LastResult last_result = LastResult::none;
    /// 這次執行以來，因為這台電腦來不及解而略過的畫面數（幀有收到，只是沒有解成畫面）。
    int skipped_frames = 0;
    double input_level_db = -120;
    std::deque<ReceivedFrame> history;      // 新的在前
    std::optional<std::uint64_t> selected_id;
    bool selecting_video_frames = false;
    std::set<std::uint64_t> video_frame_ids;
    WaterfallStore waterfall;
    MuseNotifier muse;
    bool exporting_video = false;

    // ---- 發射
    TxPhase tx_phase = TxPhase::idle;
    int tx_mode_id = 11;
    double tx_elapsed = 0;
    int tx_frames_sent = 0;
    int tx_frame_number = 0;
    double tx_frame_progress = 0;
    PicturePtr tx_preview;
    std::vector<TxWaveformBin> tx_waveform;

    // ---- 發射來源
    PicturePtr source_preview;
    std::optional<std::pair<int, int>> source_size;
    std::optional<std::string> source_message;
    std::vector<CameraInfo> cameras;
    std::optional<std::string> video_name;
    bool video_is_image = false;
    double video_duration = 0;
    double video_position = 0;
    bool video_playing = false;
    /// 圖片序列：要送的圖片檔（路徑），照發射的順序。空的就是還沒選。要換一批請用 open_images
    std::vector<std::string> image_files;
    /// 圖片序列：下一張要送的是第幾張（0 起算）。右側欄的預覽就是這一張。要改請用 select_image
    int image_index = 0;

    // ---- 定時發射
    bool schedule_armed = false;                       // 不存進設定：每次開 app 都是關的
    std::optional<double> schedule_next_fire;
    std::optional<int> schedule_countdown;            // 只在最後一分鐘裡有值
    std::optional<std::string> schedule_last_event;
    bool scheduled_run = false;
    bool show_schedule_menu = false;

    // ---- 裝置
    std::vector<AudioDevice> input_devices;
    std::vector<AudioDevice> output_devices;
    std::vector<std::string> serial_ports;
    std::string input_device_name = "—";
    std::string output_device_name = "—";
    // ---- 同時送語音（見 voice.hpp）
    std::string microphone_name = "—";
    bool voice_rx_synced = false;                // 收到的訊號裡有語音，而且同步到了
    std::optional<double> voice_rx_snr_db;       // 那時候語音的訊雜比
    std::optional<nbtv_voice_tuning> voice_rx_tuning;
    std::string voice_tuning_text() const;
    std::optional<std::string> speaker_warning;  // 喇叭故障持續到路由恢復，與可關閉的一般訊息分開
    bool show_speaker_warning() const;
    bool voice_tx_on = false;
    bool tx_using_video_voice() const { return tx_video_voice_; }
    /// 鏡頭模式固定鎖定語音來源為麥克風。
    bool voice_source_locked_to_microphone() const { return settings.source_kind == SourceKind::camera; }
    VoiceSource effective_voice_source() const { return voice_source_locked_to_microphone() ? VoiceSource::microphone : settings.voice_source; }
    void set_voice_source(VoiceSource source);
    std::optional<double> voice_tx_level_db;     // 影片送入編碼器的峰值或麥克風的均方根（dBFS）
    /// 「同時送語音」現在有沒有作用：程式裡有語音的編解碼器，而且開關開著。
    bool voice_on() const;
    nbtv_contact_tag tx_contact_tag{};
    /// 現在按下發射時，模式、版面與語音來源是否相容。
    /// 定時發射一律不送語音：沒有人在的時候不開麥克風。
    bool voice_with_transmit() const;
    bool pure_voice_selected() const;  // 發射來源
    VoiceLayout reception_layout() const;
    bool receiving_voice_only() const { return voice_only(reception_layout()); }
    bool can_select_receive_mode() const;
    void select_receive_mode(ReceiveMode mode);
    bool can_switch_voice() const;
    enum class TransmitMode { picture, voice_v1, voice_v2, nora_v1, nora_v2, mondrian };
    inline static constexpr std::array kVoiceTargets{
        std::pair{TransmitMode::voice_v1, VoiceLayout::voice_only_v1},
        std::pair{TransmitMode::voice_v2, VoiceLayout::voice_only_v2},
        std::pair{TransmitMode::nora_v1, VoiceLayout::nora_v1},
        std::pair{TransmitMode::nora_v2, VoiceLayout::nora_v2},
        std::pair{TransmitMode::mondrian, VoiceLayout::mondrian},
    };
    enum class PicturePause { off, pending, entering_standard, paused, resuming };
    PicturePause picture_pause() const { return picture_pause_; }
    bool switching_pause_voice() const { return picture_pause_ == PicturePause::entering_standard || picture_pause_ == PicturePause::resuming; }
    bool standard_pause_voice() const { return tx_standard_on_pause_; }
    bool can_pause_picture() const;
    void toggle_picture_pause();
    bool can_hot_switch() const;
    bool can_hot_switch_to_picture() const;
    bool can_edit_picture_overlay() const;
    bool is_reconfiguring_picture_overlay() const;
    TransmitMode active_transmit_mode() const;
    std::optional<VoiceLayout> tx_voice_layout() const { return tx_voice_layout_; }
    bool tx_has_picture_session() const { return tx_has_picture_session_; }
    void select_transmit_mode(TransmitMode mode);
    void hot_switch_transmit(TransmitMode target, bool sync_settings);
    void set_picture_voice_enabled(bool enabled);
    void set_picture_voice_layout(VoiceLayout layout);
    void hot_switch_picture_overlay();
    VoiceLayout compatible_picture_voice_layout() const;
    void select_pure_voice(bool enabled);
    void set_pure_voice_layout(VoiceLayout layout);
    void select_pure_voice_layout(VoiceLayout layout);
    void update_voice_reception();
    std::optional<std::string> video_voice_problem() const;
    void choose_mode(int mode_id);

    // FreeDV Reporter。通報的頻率只用來標示自己的電台，不會調整電台。
    enum class ReporterActivity { off, receiving, transmitting };
    ReporterActivity reporter_activity(bool receiving) const;
    ReporterActivity hamdv_activity(bool receiving) const;
    std::optional<int> hamdv_mode() const;
    int hamdv_status() const;
    bool reporter_editing = false;
    bool reporter_settings_open = false;
    bool reporter_suspended = false;
    int reporter_status() const;
    std::optional<int> reporter_mode() const;
    const char* reporter_mode_label() const;
    static std::string format_khz(std::int64_t hz);
    std::string reporter_frequency() const;
    void set_reporter_frequency(std::string khz);
    bool reporter_uses_cat() const;
    static std::string trim_reporter_message(const std::string& draft);
    const std::string& reporter_message() const { return reporter_message_; }
    bool set_reporter_message(const std::string& draft);

    // 兩個清單只在各自的視窗開啟時匿名讀取，與自行通報的開關分開。
    enum class SpotSource { freedv, hamdv };
    struct SpotList {
        int status = NBTV_REPORTER_OFF;
        std::span<const nbtv_spot> rows;
    };
    void set_spots_open(bool open, SpotSource source = SpotSource::freedv);
    SpotList spot_list(SpotSource source = SpotSource::freedv);
    bool can_tune_spot() const;
    void tune_spot(std::uint64_t id, std::int64_t hz, SpotSource source = SpotSource::freedv);
    const std::string& spot_notice(SpotSource source = SpotSource::freedv) const;
    /// Spots 右鍵點擊呼號直接開啟 QRZ.com（保留可攜呼號的斜線，例如 W1AW/4）。
    static std::optional<std::string> qrz_url(const std::string& callsign);
    static std::function<bool(const std::string&)> open_external_url;
    static bool open_spot_qrz(const std::string& callsign);

    /// 由 CAT 偵測到的電台目前模式（NBTV_CAT_*）；停用 CAT 或切換目標時歸零。
    int cat_rig_mode = 0;
    static bool is_lsb_mode(int mode) { return mode == NBTV_CAT_LSB || mode == NBTV_CAT_PKTLSB; }
    /// 偵測到電台為 LSB／LSB-D 時，於主視窗下方顯示的提醒文字。
    std::optional<std::string> lsb_warning_text() const;
    void poll_cat_mode_monitor(bool force_in_tests = false);

    /// 新舊模型過渡期：發射使用的模型世代與一次性取代預告橫幅（非阻塞）。
    bool show_legacy_model_notice = false;
    ModelGeneration tx_model_generation() const { return tx_phase == TxPhase::idle ? settings.model_generation : tx_model_generation_; }
    void set_model_generation(ModelGeneration generation);
    void check_legacy_model_notice();
    void dismiss_legacy_model_notice();
    void switch_to_clean_room_models();

    /// 快捷鍵觸發開始／停止發射。
    bool handle_transmit_hotkey();

    /// 要讓使用者看到的訊息（裝置或 PTT 出錯等），顯示在底列。
    std::optional<std::string> notice;
    /// PTT 的指令沒有成功、電台可能還按著發射時的警告（主視窗疊一條顯示，要使用者自己按掉）。
    std::optional<std::string> ptt_warning;
    bool ptt_testing = false;
    std::optional<std::string> ptt_test_status;
    bool cat_busy = false;
    struct CatTarget {
        int model, baud;
        std::string port, host;
        bool operator==(const CatTarget&) const = default;
    };
    std::optional<CatTarget> cat_target() const;
    struct CatReading {
        nbtv_cat_state state{};
        std::string message;
    };
    const CatReading* cat_reading() const;
    bool cat_configured() const;
    bool can_control_cat() const;
    void run_cat(int64_t set_hz = 0, int set_mode = 0, std::function<void()> completion = {});
    bool show_mode_menu = false;

    /// 開發用：重要的流程轉折會經由它印出來。
    static std::function<void(const std::string&)> trace;
    /// 現在幾點（1970 年起的秒數）。測試時換成假的時鐘，不必真的等到整點。
    std::function<double()> clock;

    // 流程裡的幾個時間；測試時改小
    static double output_stall_seconds;      // 輸出裝置超過這麼久沒有來取取樣，就當成它壞了：立刻停止發射、放開 PTT
    static double dead_air_seconds;          // 手上的畫面都送完了、下一張卻這麼久還沒準備好（讀圖卡住）：停止發射、放開 PTT
    static double schedule_margin_seconds;   // 定時發射最多送「影片的長度＋兩張＋這麼多秒」
    static double still_schedule_seconds;    // 定時發射的來源是圖片時送多久
    static constexpr double kPttLeadSeconds = 0.3;      // 按下 PTT 後等多久才開始送音訊
    static constexpr double kAbortGuardSeconds = 0.5;   // 「結束發射中」要過這麼久，再按一次才算「立刻停止」
    static constexpr double kStopGraceSeconds = 1.0;    // 按了停止、手上的也送完了，還在準備的那一張最多再等這麼久
    static constexpr double kPrepareLeadSeconds = 0.6;  // 目前這張剩多久時開始準備下一張（至少）
    static constexpr double kScheduleLateLimit = 5.0;   // 到了時間卻晚了這麼久才輪到：那一次不發射
    static constexpr double kSequenceGapSeconds = 10.0; // 兩張畫面之間的空檔要小於這麼多秒，才算同一段
    static constexpr std::size_t kHistoryLimit = 5000;  // 「最近收到」最多留幾張
    /// 最後一張後面補多長的靜音才放開 PTT：音效卡手上還有一小段沒播完的聲音，等它出去
    static constexpr double kTailSilenceSeconds = 0.25;

    // ---- 啟動與結束
    /// 開始接收、打開發射來源。app 啟動後呼叫一次。
    void start(bool allow_reporting = false);
    /// app 結束前呼叫：停止輸出並放開 PTT（同步做完才回來），存設定，再把接收、來源收起來。
    void shutdown();
    /// 電台那一邊先收好：停止輸出、放開 PTT，同步做完才回來。可以重複呼叫。app 要結束時最先做這一件，
    /// 後面的收尾再慢（甚至回不來）都不影響電台。
    void release_radio();
    /// 排著或正在做的存檔工作有幾件（存影片、存語音）。app 結束時要等它們做完，不算卡住；
    /// 給結束時的期限看的（ExitDeadline，見 tasks.hpp），所以別的執行緒也可以讀、app 不在了也還可以讀。
    std::shared_ptr<std::atomic<int>> saving_jobs() const { return saving_jobs_; }
    /// 主迴圈每一圈呼叫。
    void tick();

    // ---- 裝置
    void refresh_devices();
    /// 設定裡的輸入或輸出裝置改了
    void devices_changed();

    // ---- 接收
    void apply(const RxUpdate& update);
    /// recording：從哪一個錄音檔解出來的（ReceivedFrame::recording）；即時收到的是 0
    void add(const DecodedFrame& frame, double time, int recording = 0, int rx_session = 0);
    const ReceivedFrame* displayed_frame() const;
    void select(const ReceivedFrame& frame);
    bool is_displayed(const ReceivedFrame& frame) const;
    bool can_clear_recent() const { return !history.empty() && tx_phase == TxPhase::idle && !decoding_recording() && !exporting_video; }
    void clear_recent(const std::set<std::uint64_t>& ids);
    void update_mcp();
    bool mcp_active() const { return mcp_ != nullptr; }
    int mcp_clients() const { return mcp_ ? nbtv_mcp_clients(mcp_.get()) : 0; }
    int mcp_subscribers() const { return mcp_ ? nbtv_mcp_subscribers(mcp_.get()) : 0; }
    int mcp_http_port() const { return mcp_ ? nbtv_mcp_http_port(mcp_.get()) : 0; }
    bool start_mcp_http(int port);
    void stop_mcp_http();
    bool rotate_mcp_http_token();
    bool copy_mcp_http_token();
    // Claude 使用獨立的本機連接埠與 OAuth，不能沿用一般 HTTP 的 Bearer Token。
    int mcp_claude_port() const { return mcp_claude_port_; }
    bool set_mcp_claude_days(int days);
    bool set_mcp_claude_cache_minutes(int minutes);
    bool start_mcp_claude(int port);
    bool publish_mcp_claude(const std::string& origin);
    void stop_mcp_claude();
    bool renew_mcp_claude();
    bool mcp_claude_connected() const;
    std::int64_t mcp_claude_remaining_seconds() const {
        return mcp_claude_port_ ? nbtv_mcp_claude_remaining_seconds(mcp_.get()) : 0;
    }
    std::string mcp_claude_url() const;
    std::string mcp_claude_code() const;
    void test_mcp_notification();
    /// 一張收到的畫面存檔時預設的檔名
    static std::string export_file_name(const ReceivedFrame& frame);
    /// 把主畫面顯示的那一張存成 PNG：和收到的畫面一樣大（96×72，模式 4–7 與 15 是 192×144），像素完全相同。
    void save_displayed_frame(const std::string& path);
    /// 那一張畫面所在的「一段」：同一個呼號、一張接一張，中間的空檔都不到 10 秒。回傳的順序由舊到新。
    static std::vector<ReceivedFrame> sequence(std::uint64_t id, const std::deque<ReceivedFrame>& history);
    std::vector<ReceivedFrame> displayed_sequence() const;
    std::vector<ReceivedFrame> video_frames() const;
    static std::string frame_model_name(const ReceivedFrame& frame);
    static std::string frame_stamp(const ReceivedFrame& frame, bool for_video = false);
    static std::string video_file_name(const std::vector<ReceivedFrame>& frames);
    /// 影片裡的一張畫面：從影片的第幾秒開始顯示，顯示到下一張開始為止。label 不是空的話，印在這一張的左上角（例如「SNR 12.3 dB · 261129-1」）。
    struct VideoPicture {
        PicturePtr picture;
        double start = 0;
        std::string label;
        std::shared_ptr<const SpeechWindow> speech;
        std::int64_t speech_limit = 0;
    };
    struct VideoTimeline {
        std::vector<VideoPicture> pictures;
        double last_hold = 0;   // 最後一張停留幾秒
    };
    /// 影片的時間軸：每一張從它收到的時刻開始顯示，到下一張收到為止，所以影片的快慢和當時收到的一樣；
    /// 最後一張停留它那個模式一張的長度（至少一秒）。
    /// stamp_snr：每張左上角印上接收日期、訊雜比、模型及可用的語音 SNR。手選片段略去超過該張傳送時長的空檔。
    static VideoTimeline video_timeline(const std::vector<ReceivedFrame>& frames, bool stamp_snr = false, bool selected_only = false);
    /// 把一段畫面存成影片檔（.mp4，靠 ffmpeg）。completion 在主執行緒上呼叫（測試用）。
    /// 要不要在每一張的左上角印上訊雜比，照設定（settings.stamp_video_snr，按「儲存影片」時的那個選項）。
    void export_sequence(const std::vector<ReceivedFrame>& frames, const std::string& path, std::function<void(bool)> completion = {}, bool selected_only = false);

    // ---- 發射來源
    void set_source_kind(SourceKind kind);
    void select_camera(const std::string& name);
    std::string camera_name() const;
    void restart_source();
    /// 開啟一個影片檔或圖片。remember：記下來，下次啟動時自動開啟。
    void open_video(const std::string& path, bool remember, std::optional<bool> autoplay = std::nullopt, std::function<void(bool)> completion = {});
    void toggle_video_playback();
    void scrub_video(double seconds, bool editing);
    /// 圖片序列：換一批圖片。選到的資料夾換成它裡面的圖片，照檔名排好，從第一張開始。回傳有幾張；
    /// 一張圖片都沒有的話維持原來那一批，在底列說明。remember：記下來，下次啟動時自動帶回來。
    int open_images(const std::vector<std::string>& selection, bool remember);
    /// 圖片序列：改「下一張要送的」是第幾張（0 起算；超出範圍就停在第一張或最後一張）。
    void select_image(int index);
    /// 下一張要送的那個圖片檔；還沒選圖片時是空的。
    std::optional<std::string> next_image() const;
    /// 拖進視窗的檔案：一個影片檔（或一張圖片）當成在「影片檔」那裡選了它；好幾張圖片、資料夾，
    /// 或來源已經是圖片序列時拖進來的圖片，當成選了一批圖片序列。發射來源也換過去。
    void open_dropped(const std::vector<std::string>& paths);

    // ---- 解錄音檔：錄下來的空中訊號（電台 SD 卡裡的錄音、網路 SDR 錄的 WAV…）當成收到的音訊，直接解出畫面與語音
    struct RecordingResult {
        std::string name;                     // 檔名
        double seconds = 0;                   // 錄音的長度
        int pictures = 0;                     // 進了「最近收到」的張數
        std::shared_ptr<SpeechTrack> voice;   // 解出來的語音（有收語音、而且真的解出來時才有）
        std::optional<std::string> error;     // 讀不了、或讀到一半出錯的原因
        double voice_seconds() const;
    };
    struct RecordingDecode {
        std::vector<std::string> pending;     // 還沒開始解的（路徑）
        std::optional<std::string> current;   // 正在解的那一個的檔名；全部解完（或停了）之後是空的
        int number = 0;                       // 正在解的是第幾個（1 起算）
        int total = 0;                        // 一共幾個
        double progress = 0;                  // 正在解的那一個解到哪裡（0–1）
        std::vector<RecordingResult> results;
        std::optional<std::string> stopped;   // 停下來的原因（按了停止、定時發射開始）；照常解完是空的
        bool running() const { return current.has_value(); }
        int pictures() const;
        double voice_seconds() const;
        int voices() const;                   // 幾個錄音檔有解出語音
    };
    /// 解錄音檔的進度與結果；沒有在解、也沒有結果要顯示時是空的
    std::optional<RecordingDecode> recording_decode;
    /// 解錄音檔沿用接收模式。畫面進「最近收到」，時間照錄音的時間，解出的語音可另存 WAV。
    /// 解的時候輸入裝置暫停、不能發射（定時發射到了時間會先停下來）；解完回到接收。可以給資料夾；正在解的時候再給的排在後面。
    void decode_recordings(const std::vector<std::string>& selection);
    bool decoding_recording() const { return recording_decode && recording_decode->running(); }
    /// 解錄音檔到現在為止進了「最近收到」的張數（包含正在解的這一個）
    int recording_pictures() const;
    /// 「停止」：目前這個檔案解到哪裡就到哪裡（已經解出來的留著），後面排著的不解了。reason 空的是「按了停止」。
    void stop_recording_decode(const std::string& reason = std::string());
    /// 結果看過了：拿掉那一條。解出來的語音沒有存的話就沒了。
    void dismiss_recording_decode();
    /// 把解出來的語音存成 WAV（16 kHz、單聲道；時間和錄音檔對得上）。只有一個錄音檔有語音時 path 是要存的檔案，
    /// 好幾個時是資料夾（每個錄音檔一個 WAV，同名的不蓋掉）。completion 在主執行緒上呼叫（出錯時帶著原因）。
    bool recording_signal(bool transmit) const;
    void start_signal_recording(bool transmit, const std::string& path);
    void stop_signal_recording(bool transmit);
    void save_recording_voice(const std::string& path, std::function<void(std::optional<std::string>)> completion = {});
    /// 存語音的預設檔名：錄音檔的名字加上「-voice」
    static std::string recording_voice_file_name(const std::string& recording_name);
    void set_canvas_enabled(bool on);
    /// 送出的畫面多大：跟著發射模式（模式 3 與 11–14 是 96×72，模式 4–7 與 15 是 192×144）。
    /// 沒在發射時是設定裡選的模式，發射中是這一次發射用的模式。
    PictureSize tx_picture_size() const;
    /// 把畫布的字印到一張來源畫面上（畫布沒開就原樣回傳）。發射前的每一張與右側欄的預覽都經過這裡。
    /// 畫面要是送出的大小（tx_picture_size）；大小不對的原樣回傳。
    Picture apply_canvas(const Picture& picture);
    /// 有來源畫面可以發射嗎？
    bool can_transmit() const;
    bool can_test_ptt() const;
    void test_ptt();
    void cancel_ptt_test();

    // ---- 發射
    void toggle_transmit();
    /// from_start：來源是影片檔時先回到開頭再開始（定時發射用）。
    void start_transmit(bool from_start = false);
    void stop_transmit();
    void abort_transmit();
    /// 測試用：之後的發射不開音訊裝置，改由模擬的輸出照實際的時間把取樣取走。
    void debug_use_simulated_output(std::function<void(const std::vector<float>&)> sink, std::optional<double> stall_after = std::nullopt);
    /// 只讓自測的本機假電台回答讀頻，不開啟公開通報。
    int debug_reporter_cat_port = 0;
    /// 離屏測試用，正式連線不讀取這份列表。
    std::vector<nbtv_spot> debug_spots;
    std::vector<nbtv_spot> debug_hamdv_spots;
    /// 測試用：正在和語音一起送時，當成麥克風收到了這一段語音（48 kHz）。
    void debug_speak(std::vector<float> samples);
    /// 測試用：最近這一次發射，語音中途停下來又接回去幾次（電腦忙不過來的時候才會有）。
    int debug_voice_gaps() const;
    bool debug_voice_starved() const;
    /// 測試用：喇叭換成模擬的（解出來的語音交給 sink，在別的執行緒上呼叫）。要在 debug_begin_receiving 之前呼叫。
    void debug_use_simulated_speaker(std::function<void(const std::vector<float>&)> sink);
    /// 測試用：不開音訊裝置就開始（或結束）一次接收；音訊由 debug_feed_input 一段一段交進來，像音訊的執行緒那樣。
    void debug_begin_receiving();
    void debug_stop_receiving();
    void debug_feed_input(std::vector<float> samples);
    /// 測試用：開著的時候，接收的那條執行緒每解出一張畫面就停住（debug_decoder_held 變成 true），到關掉為止——
    /// 等於一台解一張畫面要很久的電腦（停止或重新開始接收也打斷不了它，和真的解碼一樣）。
    void debug_hold_decoder(bool hold);
    bool debug_decoder_held() const;
    /// 測試用：解出來的語音現在有沒有裝置在播。
    bool debug_speaker_on() const;
    /// 測試用：交進來、接收機還沒處理的音訊有幾秒。
    double debug_receive_backlog() const;

    // ---- 示範圖與測試用
    /// 當成來源已經有畫面：live 是 false 的示範圖裡，發射鈕才是可以按的樣子。
    bool demo_source_ready = false;
    /// 影片目前那一格是第幾格（每換一格加一）；還沒有任何一格時是 0。
    std::uint64_t demo_video_frame_version() const;
    /// 把影片目前那一格縮成預覽（live 是 false 時 ui_tick 不跑，示範圖要自己取）。還沒有任何一格時回傳 false。
    bool demo_grab_video_frame();
    /// 把「下一張要送的」那一張圖片直接讀進來當預覽（同樣是給示範圖用的）。讀到了回傳 true。
    bool demo_load_image();
    /// 示範圖用：直接設成純語音發射狀態與調變波形。
    void demo_set_pure_voice_transmit(VoiceLayout layout, const std::vector<float>& speech, double elapsed, double level_db);
    /// 測試用：把一張畫面直接當成來源目前的那一格（不經過鏡頭或檔案）。
    void debug_set_source_frame(SourceFramePtr frame);

    // ---- 定時發射
    void set_schedule_armed(bool on);
    void schedule_interval_changed();
    /// 定時發射到了時間也發射不了的原因；沒有問題時是空的。
    std::optional<std::string> schedule_problem() const;
    /// 頂列「定時發射」鈕上的字。
    std::string schedule_summary() const;

    // ---- 顯示用的文字
    const ModeInfo* tx_mode() const { return modes::find(tx_mode_id); }
    bool is_on_air() const { return tx_phase == TxPhase::transmitting || tx_phase == TxPhase::stopping; }
    /// 發射來源是只播一次的影片檔（沒有勾循環播放，或這一次是定時發射）
    bool video_plays_once() const;
    /// 發射來源是沒有勾循環播放的圖片序列：從預覽的那一張送到最後一張，送完自動停止發射。
    bool images_play_once() const;
    static std::string clock_text(double seconds);         // 「00:23」
    static double level_fraction(double db, double floor = -50);
    static std::string snr_text(double db);                // 「12.3 dB」
    static std::string offset_text(double hz);             // 「+12 Hz」
    static std::string spot_snr_text(const nbtv_spot& row, SpotSource source = SpotSource::freedv);
    static std::string db_text(double db);                 // 「−18 dB」

private:
    struct Engine;
    struct OnAirFrame {
        std::int64_t start = 0;
        std::int64_t end = 0;
        std::vector<float> samples;
        PicturePtr preview;                 // 預覽另外解的模式（ModeInfo::preview_apart）排進來時還沒有，解好了才補上
        int number = 0;
        std::optional<std::string> image;   // 來源是圖片序列時，這一張是哪一個圖片檔
    };
    /// 預覽另外解的那一張，等著解（見 schedule_transmit_preview）。
    struct PendingPreview {
        std::vector<float> values;
        int mode_id = 0;
        ModelGeneration generation = ModelGeneration::legacy;
        int number = 0;
        int session = 0;
    };
    /// 取來源的一格的結果（見 capture_source_frame）。
    struct SourceCapture {
        std::optional<Picture> rgb;         // 縮成送出的大小的畫面，還沒有印上畫布的字；來源沒有畫面時是空的
        bool last = false;                  // 來源到此為止：只播一次的影片播完了（這是它的最後一格），或圖片序列已經沒有圖片可以送（這時 rgb 是空的）
        std::optional<std::string> image;   // 圖片序列：這一格是哪一個圖片檔
    };
    /// 圖片序列的預覽是照什麼算出來的：哪一張、哪一種縮放方式、哪一版的畫布、送出的畫面多大（跟著發射模式）。
    /// 和現在該有的不同就重算（見 refresh_image_preview）
    struct ImagePreviewKey {
        std::string path;
        ScaleMode scale = ScaleMode::fill;
        int canvas = 0;
        PictureSize size;
        bool operator==(const ImagePreviewKey& other) const { return path == other.path && scale == other.scale && canvas == other.canvas && size == other.size; }
    };
    struct TransmitDisplay {
        int number = 0;
        PicturePtr preview;
        double progress = 0;
        int sent = 0;
        double elapsed = 0;
    };

    void post_main(std::function<void()> job);
    /// 過這麼多秒之後在主執行緒上做（由 tick 照時間取出來做）。
    void after(double seconds, std::function<void()> job);
    void warn_ptt_may_be_keyed(const std::string& reason);
    void start_receiving();
    void start_speaker();
    std::optional<AudioDevice> selected_speaker() const;
    std::string speaker_route() const;
    void start_voice_path(VoiceLayout layout, bool force_mic = false);
    void stop_video_voice(const std::string& problem);
    void clear_sync_state();
    void clear_voice_state();
    void append_spectrum(const std::vector<std::array<float, kSpectrumBins>>& rows, WaterfallStore::Reference reference);

    std::shared_ptr<const CanvasLayer> current_canvas();
    void clear_source_frame();
    void start_camera();
    void reopen_last_video();
    void ui_tick();
    void publish_transmit_display();
    void refresh_preview();
    void capture_source_frame(std::function<void(SourceCapture)> completion);

    void set_images(std::vector<std::string> files);
    void reopen_last_images();
    void refresh_image_preview();
    void remove_unreadable_images(const std::vector<std::string>& unreadable);
    void capture_next_image(std::function<void(SourceCapture)> completion);
    bool accept(const SourceCapture& capture);
    void put_back_image(const std::optional<std::string>& path);
    void invalidate_image_lookahead(bool selection_changed);

    void wait_for_video_frame(int session, std::uint64_t since, int attempts, std::function<void()> then);
    bool video_finished() const;
    void first_frame_ready(std::optional<EncodedFrame> frame, int session);
    void key_transmitter(std::optional<EncodedFrame> frame, int session);
    void go_on_air(std::optional<EncodedFrame> first, int session);
    bool enqueue(const EncodedFrame& frame);
    void schedule_transmit_preview(std::vector<float> values, int mode_id, int number);
    void decode_next_transmit_preview();
    void tx_tick();
    void prepare_next_frame();
    void stop_after_queued_frames();
    void pause_source_video();
    std::optional<OnAirFrame> drop_queued_frame();
    void queue_tail();
    void finish_transmit();
    void fail_transmit(const std::optional<std::string>& message);
    void end_transmit(const std::optional<std::string>& failure);
    void release_ptt();

    void reschedule_next();
    void schedule_tick();
    void fire_schedule(const std::string& label);
    bool receiving_someone() const;
    // 解錄音檔（見 decode_recordings）
    void start_next_recording();
    void recording_opened(const std::string& path, std::shared_ptr<RecordingReader> reader, int ticket);
    void recording_finished(int ticket, const std::string& name, double seconds, const std::string& error);
    void finish_recording_decode();
    /// 錄音檔裡的一張畫面「收到的時刻」：照錄音的時間，是它送完的那一刻
    double recording_time(const DecodedFrame& frame) const;
    void skip_schedule(const std::string& label, const std::string& reason);
    void finish_scheduled_run(const std::optional<std::string>& failure, std::optional<int> sent = std::nullopt);

    std::array<std::string, 2> signal_paths_;
    void check_signal_recordings();
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    std::shared_ptr<std::atomic<int>> saving_jobs_ = std::make_shared<std::atomic<int>>(0);
    std::unique_ptr<Engine> engine_;
    CameraSource camera_;
    FileSource video_;
    ImageSequence images_;   // 只在 preview_worker_ 上使用
    std::optional<ImagePreviewKey> image_preview_key_;
    bool image_preview_loading_ = false;
    std::uint64_t next_frame_id_ = 1;
    std::unique_ptr<nbtv_mcp, decltype(&nbtv_mcp_stop)> mcp_{nullptr, nbtv_mcp_stop};
    int mcp_claude_port_ = 0;
    std::string mcp_prefix_;
    double mcp_clipboard_until_ = 0;
    void clear_mcp_clipboard();
    void publish_mcp_status();

    // 來源目前的那一格
    SourceFramePtr latest_frame_;
    std::uint64_t latest_version_ = 0;
    std::uint64_t video_frame_version_ = 0;
    std::uint64_t preview_version_ = static_cast<std::uint64_t>(-1);
    std::optional<ScaleMode> preview_scale_;
    std::optional<PictureSize> preview_picture_;   // 預覽是照多大的畫面算的：換到畫面大小不同的模式時要重算
    // 畫布：圖層照設定與畫面的大小算好留著，改了才重算
    std::shared_ptr<const CanvasLayer> canvas_layer_;
    std::optional<CanvasStyle> canvas_built_;
    PictureSize canvas_built_picture_;
    bool canvas_ever_built_ = false;
    int canvas_version_ = 0;
    int preview_canvas_version_ = 0;
    double preview_time_ = -1e9;
    int source_epoch_ = 0;   // 每換一次來源加一；換來源之前開始算的預覽晚到時靠它認出來
    std::optional<Picture> last_source_rgb_;
    bool scrubbing_ = false;
    bool opening_video_ = false;
    double last_seek_time_ = -1e9;
    std::vector<std::pair<double, std::function<void()>>> timers_;   // 延後的工作：到時間的時刻與要做的事

    std::vector<std::array<float, kSpectrumBins>> queued_monitor_rows_;
    std::optional<TransmitDisplay> tx_display_;
    double last_ui_tick_ = -1e9;
    double last_tx_tick_ = -1e9;
    double last_device_refresh_ = -1e9;
    bool started_ = false;
    bool receive_wanted_ = false;
    bool heard_voice_ = false;
    std::optional<double> voice_status_expiry_; // 輸入裝置停止送資料時清除過期的同步與頻偏
    SDL_AudioDeviceID speaker_device_ = 0;       // 裝置插回來時可能同名、編號不同
    std::string speaker_route_;   // 上一次決定喇叭能不能播的時候，喇叭與電台的輸出各是系統上的哪一個裝置
    std::optional<std::string> active_input_;   // 目前收音的裝置的名稱；沒有開成功時是空的

    // 發射流程
    std::shared_ptr<PTTDriver> ptt_driver_;
    std::optional<std::promise<void>> ptt_test_cancel_;
    int pending_ptt_releases_ = 0;
    std::optional<CatTarget> last_cat_target_;
    CatReading cat_reading_;
    std::optional<CatTarget> cat_mode_target_;
    bool cat_mode_needs_read_ = false;
    double cat_mode_next_read_ = 0;
    std::shared_ptr<std::atomic_bool> cat_mode_read_;
    void cancel_cat_mode_read();
    void accept_cat_mode(const CatTarget& target, int mode, bool ok);
    // 通報頻率不依賴 CAT 面板。這部電台的首次查詢完成後才可用手動頻率通報。
    std::optional<CatTarget> reporter_target_;
    std::int64_t reporter_cat_hz_ = 0;
    bool reporter_needs_read_ = false;
    bool reporter_voice_ = false;
    double reporter_next_read_ = 0;
    std::shared_ptr<std::atomic_bool> reporter_read_;
    bool viewing_spots() const { return spots_.open || hamdv_spots_.open; }
    bool needs_dial_frequency() const { return settings.reporter_enabled || settings.hamdv_enabled || viewing_spots(); }
    void cancel_reporter_read();
    void poll_reporter_frequency();
    void reporter_read_done(const CatTarget& target, std::int64_t hz);
    std::int64_t reporter_hz() const;
    bool reporting_allowed_ = false;
    int reporter_status_ = NBTV_REPORTER_OFF;
    // 僅啟動時帶入目前版本。自訂或清除後，本次執行都沿用已套用的訊息。
    std::string reporter_message_ = nbtv_reporter_default_message();
    std::unique_ptr<nbtv_reporter, decltype(&nbtv_reporter_destroy)> reporter_{nullptr, nbtv_reporter_destroy};
    std::unique_ptr<nbtv_reporter, decltype(&nbtv_reporter_destroy)> hamdv_{nullptr, nbtv_reporter_destroy};
    int hamdv_status_ = NBTV_REPORTER_OFF;
    // 自動模式只短暫保留收到的波形，不快取對方的呼號或 SNR。
    std::optional<VoiceLayout> hamdv_recent_;
    double hamdv_since_ = 0, hamdv_until_ = 0;
    void clear_hamdv_reception();
    void update_hamdv(bool enabled);
    void report_hamdv_reception(const RxUpdate& update);
    void update_reporter();
    struct SpotViewer {
        std::unique_ptr<nbtv_spots, decltype(&nbtv_spots_destroy)> client{nullptr, nbtv_spots_destroy};
        bool open = false;
        double next_read = 0;
        SpotList list;
        std::string notice;
        std::uint64_t generation = 0;
    };
    SpotViewer spots_, hamdv_spots_;
    void update_spot_tx();
    void update_spot_tx(SpotViewer& viewer);
    bool spot_current(SpotSource source, std::uint64_t id, std::int64_t hz) const;
    std::deque<OnAirFrame> on_air_;
    int tx_session_ = 0;            // 每次開始或結束發射就加一；晚到的非同步結果靠它認出自己已經過期
    std::int64_t tx_lead_ = 0;      // 開頭的靜音（等電台切到發射）
    std::int64_t tx_end_ = 0;       // 已排進輸出佇列的最後位置
    std::int64_t tx_monitored_ = 0; // 已交給頻譜分析的位置
    int tx_next_number_ = 1;
    bool tx_preparing_ = false;
    bool tx_capturing_ = false;    // 還沒交給編碼器的畫面，暫停時不必等它讀回來
    int tx_capture_generation_ = 0;
    PicturePause picture_pause_ = PicturePause::off;
    bool tx_standard_on_pause_ = false;    // 以這次發射開始時的設定為準
    bool tx_has_picture_session_ = false;
    std::optional<VoiceLayout> tx_picture_voice_layout_;
    VoiceSource tx_picture_voice_source_ = VoiceSource::microphone;
    bool tx_has_hot_switched_ = false;
    std::optional<TransmitMode> hot_switch_target_;
    bool hot_switch_transmitter_ready_ = true;
    int tx_camera_warmup_attempts_ = 0;
    std::int64_t tx_voice_switch_end_ = 0;
    void enter_voice_target(TransmitMode target);
    void enter_picture_from_voice();
    void reconfigure_picture_overlay();
    void finish_enter_picture();
    void switch_pause_voice(bool standard);
    void resume_pictures();
    bool tx_group_cut_ = false;   // HQ 只送前幾組，不附上原圖最後一組的濾波器尾巴
    bool tx_resume_video_ = false;
    ReceiveMode receive_mode_ = ReceiveMode::automatic;
    VoiceLayout detected_layout_ = VoiceLayout::standard;
    int reception_revision_ = 0;
    std::int64_t tx_voice_played_ = 0;
    double tx_voice_progress_at_ = 0;
    double tx_dry_since_ = -1;      // 手上的畫面都送完了、後面沒有東西接上：從什麼時候開始的（沒有這回事時是負的）
    // 預覽另外解（ModeInfo::preview_apart）：一次只解一張。上一張還沒解完又排進新的一張，等著的那一張就換成新的
    // （電腦慢的時候預覽跳著更新，發射不受影響）。
    bool tx_preview_busy_ = false;
    std::optional<int> tx_preview_active_number_;   // 撤回預排的圖片時清掉，避免同號的新圖拿到舊預覽
    std::optional<PendingPreview> tx_preview_waiting_;
    int tx_tail_state_ = 0;         // 0：還沒排尾巴，1：正在取，2：已排入
    std::optional<Picture> tx_last_rgb_;   // 這次發射最近送出的那一格；來源一時沒有畫面時重送它
    std::optional<std::string> tx_pending_image_;   // 圖片序列：已經取走、正在編碼，還沒排進輸出佇列的那一張（見 put_back_image）
    bool tx_last_image_queued_ = false;             // 圖片序列最後一張排好了，輪到它播時自動收尾
    int image_selection_revision_ = 0;             // 使用者更換位置或檔案時更新；自動前進不算
    std::optional<std::pair<ScaleMode, int>> tx_image_style_;  // 預排圖片的縮放與畫布版本，清空可取消還在編的圖片
    std::int64_t tx_pulled_frames_ = -1;
    double tx_pulled_at_ = 0;
    double tx_stopping_at_ = 0;
    double tx_prepare_seconds_ = 0;        // 最近準備一張（取畫面＋編碼）花了多久
    std::optional<VoiceLayout> tx_voice_layout_;   // 這一次發射是和語音一起送的話，用的是哪一種版面
    bool tx_voice_active_ = false;
    std::uint64_t tx_waveform_version_ = 0;         // 語音那一條路真的開起來了（麥克風開不了的話畫面照送，只是沒有語音）
    bool tx_mic_ = false;                  // 這次實際開的是麥克風；切換畫面來源可能改到下一次的設定
    bool tx_video_voice_ = false;          // 這次實際送的是影片音軌
    bool tx_voice_finished_ = false;       // 這一次發射的語音已經收尾了
    ModelGeneration tx_model_generation_ = ModelGeneration::legacy;
    double prepare_lead() const;

    // 定時發射
    std::string schedule_label_;
    std::optional<SourceKind> schedule_restore_source_;
    std::optional<double> schedule_limit_;
    bool schedule_limit_is_normal_ = false;   // 到了上限是正常結束（來源是圖片），不算「超過影片的長度」
    bool schedule_cut_short_ = false;
    bool sleep_inhibited_ = false;
    double last_signal_time_ = -1e18;

    // 各自一條執行緒；宣告在最後，解構時最先結束（它們的工作會用到上面的成員）
    std::unique_ptr<Worker> tx_worker_;
    std::unique_ptr<Worker> tx_preview_worker_;   // 預覽另外解的模式（現在是模式 4）：「對方看到的畫面」在這裡解，不擋住編碼
    std::unique_ptr<Worker> ptt_worker_;
    std::unique_ptr<Worker> preview_worker_;
    std::unique_ptr<Worker> io_worker_;
    std::unique_ptr<Worker> recording_worker_;          // 讀錄音檔、一段一段交給接收端
    std::shared_ptr<std::atomic<bool>> recording_stop_;  // 讀檔的那一邊看的「停下來」
    int recording_ticket_ = 0;                          // 每開始一個錄音檔加一：晚到的回報認得出來
    int recording_tag_ = 0;                             // 現在這個錄音檔解出來的畫面帶的編號（ReceivedFrame::recording）
    double recording_epoch_ = 0;                        // 這個錄音檔的開頭是幾點（1970 年起的秒數）
    std::shared_ptr<SpeechTrack> recording_track_;      // 這個錄音檔解出來的語音（沒有收語音時是空的）
};

}  // namespace nbtvgui
