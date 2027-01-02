// 使用者設定：存成一個文字檔（每行「名稱=值」），放在系統給這個 app 的設定目錄裡。對應 macOS 版的 Settings.swift。
// 另外還有定時發射的時刻怎麼算（macOS 版的 Schedule.swift）。
#pragma once

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "canvas.hpp"
#include "hotkeys.hpp"
#include "ptt.hpp"
#include "sources.hpp"
#include "voice.hpp"

namespace nbtvgui {

// 非空的配對識別碼表示已勾選通知。圖片、呼號授權不寫入設定檔。
struct MusePreferences {
    std::string pairing;
    bool signal = true;
    bool wait_for_hq = true;
    int interval = 30;
};

struct Settings {
    MusePreferences muse;
    bool setup_prompt_handled = false;
    bool mcp_enabled = false;
    bool mcp_images = false;
    bool mcp_callsigns = false;
    bool mcp_notify = true;
    // 只記住下次核准的期限。連接器、公開網址和授權本身仍限本次執行。
    static constexpr std::array<int, 4> claude_day_options{7, 30, 90, 365};
    int claude_days = 90;
    // 只延長 Claude 連接器的收圖範圍，與授權期限無關。
    static constexpr std::array<int, 6> claude_cache_options{10, 30, 60, 360, 720, 1440};
    int claude_cache_minutes = 10;
    /// 上回在精靈選的型號（Hamlib ID）。0 是其他型號，-1 表示還沒選過。
    int setup_model = -1;
    std::string setup_model_name;
    bool setup_other_builtin = false;
    bool setup_other_unsure = false;
    bool setup_network = false;
    /// 精靈讀到頻率的網路位址，可和正在控制 PTT 的電台不同。
    std::string setup_network_host;
    std::string setup_network_port;
    bool setup_icom_network = false;
    int setup_icom_model = 0;
    std::string setup_icom_host;
    std::string setup_icom_port;
    std::string setup_icom_user;
    /// 玩家透過拔插辨認的埠。CAT 還沒讀到電台回覆時，不套用到 PTT 的 serial_port。
    std::string setup_device_port;
    /// 我的呼號（寫進每張畫面的標頭）
    std::string callsign;
    /// 兩個公開地圖各自同意、預設不連線。只共用本台資料，不共用自訂訊息。
    bool reporter_enabled = false;
    bool hamdv_enabled = false;
    std::string reporter_grid;
    std::string reporter_khz;
    /// 音訊裝置的名稱；空字串表示用系統預設
    std::string input_device;
    std::string output_device;
    /// 輸出音量（dB，−40…0）
    double output_level_db = -6;
    PTTMode ptt_mode = PTTMode::none;
    std::string serial_port;
    SerialLine serial_line = SerialLine::rts;
    std::string rig_host = "127.0.0.1";
    std::string rig_port = "4532";
    /// 用電台的 CAT 指令控制 PTT 時的電台型號：Hamlib 的型號編號（0：還沒選）與選的時候看到的名稱（「Icom IC-7300」）。
    /// 名稱另外存一份，沒有裝 Hamlib 的時候畫面上才寫得出選的是哪一部
    int rig_model = 0;
    std::string rig_model_name;
    /// CAT 的序列速率（bps）；0：用 Hamlib 替那個型號定的預設
    int serial_baud = 0;
    /// 發射模式的編號
    int tx_mode_id = 11;
    int hq_groups = 11;
    int hf_split_groups = 2;  // 模式 8 使用短波分頻時每張的發送組數
    int hf_split_mode9_groups = 4;
    bool hf_split_mode10_single = false;

    int picture_groups(int mode_id, bool hf_split) const;
    void set_picture_groups(int mode_id, bool hf_split, int groups);
    /// 發射來源。第一次啟動時是影片檔（還沒選檔）：不會一打開就把鏡頭開起來
    SourceKind source_kind = SourceKind::video;
    ScaleMode scale_mode = ScaleMode::fill;
    std::string camera_name;
    bool loop_video = true;
    /// 上次選的影片檔（或圖片）的路徑。下次啟動時自動開啟；定時發射播的就是這個檔案
    std::string video_path;
    /// 圖片序列：送完最後一張要不要從第一張再來。沒有勾（預設）就是每張送一次，送完自動停止發射
    bool loop_images = false;
    /// 圖片序列：上次選的那一批圖片的路徑，照發射的順序。下次啟動時自動帶回來
    std::vector<std::string> image_paths;
    /// 定時發射：每隔幾分鐘一次，對齊整點（15 就是每小時的 00、15、30、45 分）。開關本身不存：每次開 app 都是關的
    int schedule_interval_minutes = 15;
    /// 定時發射：到了時間正在收別人的畫面時，那一次不發射
    bool schedule_skip_when_busy = true;
    /// 在收到的畫面與縮圖的左上角標出那一張的訊雜比
    bool show_frame_snr = false;
    /// 把一段畫面存成影片時，在每一張的左上角印上收到它當下的訊雜比（按「儲存影片」時的選項，勾了會記住）
    bool stamp_video_snr = false;
    /// 畫布：送出去的每一張畫面上要不要印字、印什麼、印在上面還是下面
    bool canvas_enabled = false;
    std::string canvas_text;
    CanvasPosition canvas_position = CanvasPosition::top;
    /// 即時收聽與匯入錄音共用的接收設定，獨立於下面的發射選項。
    ReceiveMode receive_mode = ReceiveMode::automatic;
    /// 發射時把麥克風或影片的語音和畫面一起送。預設關閉。
    bool voice_enabled = false;
    /// 和語音一起送時的版面：FM 分頻（標準或窄）或短波分頻 V2
    VoiceLayout voice_layout = VoiceLayout::standard;
    VoiceSource voice_source = VoiceSource::microphone;
    bool standard_v2_on_pause = true;
    /// 純語音另存開關和版本，切換時不動影像的語音版面、開關與來源。
    bool voice_only_enabled = false;
    VoiceLayout voice_only_layout = VoiceLayout::voice_only_v2;
    /// 語音用的麥克風與喇叭的名稱；空字串表示用系統預設
    std::string microphone;
    std::string speaker;
    /// 介面的語言；空字串表示跟著系統
    std::string language;
    /// 可自訂開始／停止發射快捷鍵（std::nullopt 表示使用者明確清除）。
    std::optional<KeyShortcut> transmit_hotkey = KeyShortcut::default_transmit();
    /// 發射使用的模型世代（新舊模型過渡期預設為舊版模型）。
    ModelGeneration model_generation = ModelGeneration::legacy;
    /// 是否已看過舊版模型過渡期一次性說明。
    bool legacy_model_notice_seen = false;
    /// 上次的視窗大小（0：用預設的）
    int window_width = 0;
    int window_height = 0;

    /// 測試用：有設定時，發射用它給的 PTT 驅動，不看 ptt_mode（自我測試用來確認 PTT 有按下、有放開）。
    std::function<std::unique_ptr<PTTDriver>()> debug_ptt_driver;

    /// 從檔案讀。path 是空字串時只存在記憶體裡（示範與測試用）。讀完會把不合理的值改回預設。
    static Settings load(const std::string& path);
    /// 和上次存的不一樣才寫檔。
    bool save();

    bool uses_cat() const { return ptt_mode == PTTMode::cat || ptt_mode == PTTMode::rigctld; }
    /// 底列與設定視窗顯示的 PTT 說明
    std::string ptt_summary() const;
    /// 選的電台型號的名稱；還沒選的時候是空的
    std::string rig_model_title() const;
    /// 畫布目前的內容；沒有打開（或沒有字）的時候是空的
    std::optional<CanvasStyle> canvas_style() const;
    std::unique_ptr<PTTDriver> make_ptt_driver() const;
    float output_gain() const;

private:
    std::string serialized() const;
    std::string path_;
    std::string saved_;
};

/// 定時發射的時刻：照時鐘、對齊整點的固定間隔（每 15 分鐘就是每小時的 00、15、30、45 分整）。時間都是「1970 年起的秒數」。
namespace schedule {
/// 可以選的間隔（分鐘）。都除得盡 60，所以每個小時的時刻都一樣。
const std::vector<int>& intervals();
inline constexpr int kDefaultInterval = 15;
/// time 之後最近的一個時刻（不含 time 本身）：分是 interval_minutes 的倍數、秒是 0。照本地時間的整點算。
double next_fire(double time, int interval_minutes);
/// 一小時裡是哪幾分：「00、15、30、45」。太多個時只列頭三個與最後一個：「00、05、10 … 55」。
std::string minutes_text(int interval_minutes);
/// 「12:15」：本地時間，24 小時制。
std::string clock_text(double time);
/// 「14:32:07」
std::string time_text(double time);
/// 接收日期（本地時間），例如「2026-12-12」。
std::string date_text(double time);
/// 存檔的檔名裡用的「20261125-143207」
std::string stamp_text(double time);
/// 現在的時間
double now();
}  // namespace schedule

}  // namespace nbtvgui
