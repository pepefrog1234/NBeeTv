// 核心 C API（nbtv.h）的 C++ 包裝，對應 macOS 版的 CoreBridge.swift。
// 這裡的物件都不是執行緒安全的：同一個物件只能在同一條執行緒（Worker）上使用，由呼叫端負責。
// 模型載入之後不會再改動，可以同時被不同執行緒上的發射機、接收機使用。
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "nbtv/nbtv.h"

namespace nbtvgui {

inline const std::string& window_title() {
    static const std::string title = std::string("NBeeTV ") + nbtv_version_string();
    return title;
}

inline constexpr int kImageWidth = NBTV_IMAGE_WIDTH;     // 標準的畫面大小（模式 11–14）
inline constexpr int kImageHeight = NBTV_IMAGE_HEIGHT;
inline constexpr int kRgbBytes = NBTV_IMAGE_RGB_BYTES;
inline constexpr int kSpectrumBins = NBTV_SPECTRUM_BINS;   // 0–3000 Hz
inline constexpr double kSpectrumMaxHz = NBTV_SPECTRUM_MAX_HZ;
inline constexpr int kSampleRate = 48000;                   // 外殼與核心之間一律用 48 kHz
inline constexpr double kBandLowHz = 352.0;                 // 訊號頻帶
inline constexpr double kBandHighHz = 2648.0;

/// 畫面的大小（像素）。由模式決定：模式 3 與 11–14 是 96×72，模式 4–7 與 15（給 FM 用的大畫面）是 192×144。
struct PictureSize {
    int width = kImageWidth;
    int height = kImageHeight;

    /// 一張畫面的位元組數（8 位元 RGB）
    constexpr int rgb_bytes() const { return width * height * 3; }
    /// 相對於標準大小放大幾倍：96×72 是 1，192×144 是 2。畫布的字、內附的測試圖照這個倍數放大。
    constexpr int scale() const { return width / kImageWidth > 1 ? width / kImageWidth : 1; }
    /// 「192×144」
    std::string text() const { return std::to_string(width) + "×" + std::to_string(height); }
    constexpr bool operator==(const PictureSize& other) const { return width == other.width && height == other.height; }
    constexpr bool operator!=(const PictureSize& other) const { return !(*this == other); }
};
/// 模式 11–14 的畫面
inline constexpr PictureSize kStandardPicture{};

/// 一張畫面：RGB，每個像素三個位元組，由左上角開始逐列排列。大小跟著模式（沒有指定就是標準的 96×72）；
/// rgb 一定剛好是 size.rgb_bytes() 個位元組。
struct Picture {
    PictureSize size;
    std::vector<std::uint8_t> rgb;

    /// 每個值都是 level 的一張（預設全黑）。
    explicit Picture(PictureSize picture_size = kStandardPicture, std::uint8_t level = 0)
        : size(picture_size), rgb(static_cast<std::size_t>(picture_size.rgb_bytes()), level) {}
    int width() const { return size.width; }
    int height() const { return size.height; }
};
using PicturePtr = std::shared_ptr<const Picture>;

/// 同時送語音（見 voice.hpp）的版面：語音與畫面怎麼放在同一個音訊通道裡。
/// 核心另有短波疊加的版面（NBTV_DUPLEX_OVERLAY、NBTV_DUPLEX_OVERLAY_V2），app 不提供（2026-12 拿掉：實測效果不好）。
enum class VoiceLayout {
    standard,      // 畫面放慢 1.5 倍，佔到 2866 Hz
    narrow,        // 畫面放慢 1.8 倍，只佔到 2611 Hz：給音訊上緣比較窄的電台
    voice_only_v1, voice_only_v2,
    hf_split_v2,   // 短波模式 8–14 分頻，沿用窄版面的空中頻帶
    nora_v1, nora_v2, mondrian,   // 僅純語音
    standard_nora_v2, narrow_nora_v2, hf_split_nora_v2,
};
constexpr bool split_nora(VoiceLayout layout) {
    return layout == VoiceLayout::standard_nora_v2 || layout == VoiceLayout::narrow_nora_v2 || layout == VoiceLayout::hf_split_nora_v2;
}
constexpr bool hf_split(std::optional<VoiceLayout> layout) {
    return layout == VoiceLayout::hf_split_v2 || layout == VoiceLayout::hf_split_nora_v2;
}
constexpr bool nora_or_mondrian(VoiceLayout layout) {
    return split_nora(layout) || layout == VoiceLayout::nora_v1 || layout == VoiceLayout::nora_v2 || layout == VoiceLayout::mondrian;
}
constexpr bool voice_only(VoiceLayout layout) {
    return layout == VoiceLayout::voice_only_v1 || layout == VoiceLayout::voice_only_v2 ||
           layout == VoiceLayout::nora_v1 || layout == VoiceLayout::nora_v2 || layout == VoiceLayout::mondrian;
}
/// 核心的 C API 用的版面代碼
constexpr int duplex_code(VoiceLayout layout) {
    if (layout == VoiceLayout::voice_only_v1) return NBTV_DUPLEX_OVERLAY;
    if (layout == VoiceLayout::voice_only_v2) return NBTV_DUPLEX_OVERLAY_V2;
    if (layout == VoiceLayout::nora_v1) return NBTV_DUPLEX_NORA_V1;
    if (layout == VoiceLayout::nora_v2) return NBTV_DUPLEX_NORA_V2;
    if (layout == VoiceLayout::mondrian) return NBTV_DUPLEX_MONDRIAN;
    if (layout == VoiceLayout::standard_nora_v2) return NBTV_DUPLEX_STANDARD_NORA_V2;
    if (split_nora(layout)) return NBTV_DUPLEX_NARROW_NORA_V2;
    return layout == VoiceLayout::standard ? NBTV_DUPLEX_STANDARD : NBTV_DUPLEX_NARROW;
}

/// 把輸入整理成可以傳送的呼號（轉大寫、去掉不能用的字元、最多 9 個字元）。
std::string normalize_callsign(const std::string& text);
std::optional<std::uint64_t> qsy_frequency_hz(const std::string& khz);
std::string contact_tag_text(nbtv_contact_tag tag);

/// 影像模型世代（新舊模型過渡期）：
/// 過渡期預設發射沿用舊版權重以相容現有軟體，同時接收端會自動辨識並解碼新舊兩套模型；
/// 使用者隨時可切換為新版無版權模型，舊版模型未來將被取代移除。
enum class ModelGeneration { legacy, clean_room };
const char* to_string(ModelGeneration generation);
ModelGeneration model_generation_from(const std::string& text);
std::string title(ModelGeneration generation);

/// 各個模式用的模型與「合併最近幾幀」用的權重：從 models/ 載入一次，之後大家共用。
/// 哪個模式用哪一份權重檔，照命令列工具的那一份對照（tools/model_file.hpp 的 default_model_path、default_merge_path、
/// clean_model_path、clean_merge_path；找檔案的地方也見那裡）。
/// 找不到或損壞的那一份不在裡面：對應的模式不會列在選單裡，收到那種幀也不會有畫面。
struct LoadedModel {
    std::string name;   // 模型的名稱（訓練完成的年月日-當天第幾個），例如「261123-1」
    nbtv_model* handle = nullptr;
};
struct LoadedMerge {
    std::string name;
    nbtv_merge* handle = nullptr;
};
class Models {
public:
    /// 第一次呼叫時載入（新舊兩代模型與合併權重，之後所有發射機與接收機共用）。
    static const Models& shared();

    /// 舊版模型清單（向下相容）。
    const std::vector<LoadedModel>& models() const { return legacy_models_; }
    const std::vector<LoadedModel>& clean_models() const { return clean_models_; }
    /// 全部載入成功的模型（先新版、再舊版，讓接收端兩代皆可依標頭與弱訊號似然自動解碼，無證據時退回舊版預設）。
    const std::vector<LoadedModel>& all_models() const { return all_models_; }
    const std::vector<LoadedModel>& models_for(ModelGeneration generation) const {
        return generation == ModelGeneration::clean_room ? clean_models_ : legacy_models_;
    }
    bool has_clean_room_models() const { return !clean_models_.empty(); }

    const std::vector<LoadedMerge>& merges() const { return legacy_merges_; }
    const std::vector<LoadedMerge>& clean_merges() const { return clean_merges_; }
    const std::vector<LoadedMerge>& all_merges() const { return all_merges_; }

    /// 核心能用於該模式與模型世代的模型；沒有的話是 nullptr。
    const LoadedModel* find(int mode_id, int groups = 0, ModelGeneration generation = ModelGeneration::legacy) const;
    /// 以模型 CRC32 識別碼查詢權重檔名稱（含新舊兩代）；查不到回傳空字串。
    std::string name_by_id(std::uint32_t model_id) const;
    /// 這個畫面模型（以識別碼表示）有沒有配合併用的權重（192×144 的大畫面沒有）
    bool merge_covers(std::uint32_t model_id) const;

private:
    Models();
    std::vector<LoadedModel> legacy_models_;
    std::vector<LoadedModel> clean_models_;
    std::vector<LoadedModel> all_models_;
    std::vector<LoadedMerge> legacy_merges_;
    std::vector<LoadedMerge> clean_merges_;
    std::vector<LoadedMerge> all_merges_;
    std::map<std::uint32_t, std::string> names_by_id_;
};

/// 一個傳輸模式，資料取自 nbtv_mode_at()。
struct ModeInfo {
    int id = 0;
    double frame_seconds = 0;
    int frame_samples = 0;
    int frame_symbols = 0;
    int payload_symbols = 0;
    int learned_values = 0;   // 一張畫面變成幾個實數
    int learned_width = 0;    // 模型第一層的通道數
    PictureSize picture;      // 畫面的大小：96×72、192×144 或 288×216
    bool scattered_pilots = true;   // 酬載裡有沒有散佈導頻；沒有的是給 FM 用的幀（模式 3–7），同樣的時間多送 2 成的資料
    std::string model_name;   // 用的模型的名稱，例如「261123-1」
    std::string model_name_for_groups(int groups, ModelGeneration generation = ModelGeneration::legacy) const;
    bool large_model = false; // 用的是加寬的大型網路（運算量約四倍）

    bool progressive() const { return id == 8 || id == 9 || id == 10; }
    bool fm() const { return !progressive() && (pilot_free() || id == 15); }
    double picture_seconds(int groups) const { return nbtv_mode_picture_samples(id, groups) / 12000.0; }
    bool large_picture() const { return picture != kStandardPicture; }
    /// 幀裡沒有導頻（模式 3–7）。這種幀只能用在訊號穩定、沒有頻偏的 FM 語音通道。
    bool pilot_free() const { return !scattered_pilots; }
    /// 發射時「對方看到的畫面」要不要另外解（不接在編碼後面）。編碼和預覽的解碼原本是一口氣做完的；
    /// 加寬的模型配上大畫面（模式 4）只用一條執行緒時編一張約 0.4 秒、解一張約 0.7 秒（M4 Max），接在一起比一幀還長。
    /// 核心會把推論分給幾條執行緒，快的電腦上不成問題（那台是 0.08 與 0.13 秒）；核心少、比較慢的電腦上發射就會接不上。
    /// 這裡用模型的大小估「只用一條執行緒」解一張的時間（一般的模型、96×72 約 0.054 秒；寬一倍或畫面大一倍各是四倍），
    /// 超過半幀就分開：編碼的那條執行緒只做編碼，預覽晚一點才出來（見 App::schedule_transmit_preview）。
    bool preview_apart() const;

    std::string name() const;          // 「模式 11」
    std::string quality() const;       // 快速／粗略／中等／細緻，依每幀的長短
    std::string detail() const;        // 「中等」；幀裡沒有導頻的模式是「FM 無導頻」，其餘的大畫面模式是「FM 大畫面」
    std::string menu_detail() const;   // 模式選單裡那一列的說明（見 core_bridge.cpp）
    std::string label() const;         // 「模式 11 · 中等」「模式 15 · FM 大畫面」
    std::string seconds_text(int groups = 11, double slow = 1.0) const;  // 「2.72 秒」
    std::string content_text() const;  // 「類神經網路」或「大型網路」；大畫面的模式是畫面的大小「192×144」
    std::string summary(int groups = 11, double slow = 1.0, ModelGeneration generation = ModelGeneration::legacy) const;  // 右側欄模式鈕下面的說明
};

namespace modes {
/// 有模型的模式，依核心模式表的順序。少了哪一份權重檔，那個模式就不在裡面（選單不列、也不能發射）。
const std::vector<ModeInfo>& all();
/// 選單的順序：依每幀的長短由快到慢；一樣長的，模型小的在前（模式編號是 14、12、11、13）。
/// 給 FM 用的模式是另外一類，排在後面：畫面 96×72、沒有導頻的（3）；大畫面有導頻的（15）；
/// 大畫面沒有導頻的（4、5、6、7，由快到慢）。選單裡各自成一組，見 menu_groups。
std::vector<ModeInfo> menu_order();
/// 模式選單的四組，各組裡照 menu_order 的順序；每個模式剛好在其中一組。空的那一組選單不畫。
/// 有導頻的短波模式（含 HQ）列在第一組，FM 模式再按畫面大小與有無導頻分組。
struct MenuGroups {
    std::vector<ModeInfo> standard;     // 短波 96×72 的模式 11–14 與 288×216 的模式 9、10
    std::vector<ModeInfo> quick;        // 畫面 96×72、幀裡沒有導頻：給 FM 用的快速模式（模式 3）
    std::vector<ModeInfo> large;        // 大畫面、幀裡有導頻（模式 15）
    std::vector<ModeInfo> pilot_free;   // 大畫面、幀裡沒有導頻（模式 4、5、6、7）
};
MenuGroups menu_groups();
/// 核心的模式表裡有、但這裡沒有模型（所以不在 all() 裡）的模式編號。權重檔都在的話是空的。
std::vector<int> without_model();
const ModeInfo* find(int id);
/// 沒有選過（或原本選的模式已經不存在）時用的模式：模式 11；沒有它的模型的話，用手上有的第一個。
int default_id();
/// 權重檔原本該在的資料夾：執行檔旁邊的 models（給人看的寫法，Windows 上是反斜線）。
/// 一個模式都沒有的時候（all() 是空的）介面用它告訴使用者去哪裡看——最常見的原因是下載的壓縮檔沒有整個解開。
std::string model_folder();
}  // namespace modes

struct SpeechWindow;

/// 接收機交出來的一幀。
struct DecodedFrame {
    int mode_id = 0;
    bool decoded = false;        // 有畫面
    bool model_missing = false;  // 收到了一幀，但權重和對方的不同（或沒有那個模式的權重檔），所以沒有畫面
    bool skipped = false;        // 收到了一幀，但那時候來不及解畫面（CoreReceiver::set_decode_pictures），所以沒有畫面
    bool header_ok = false;
    std::string callsign;
    int sequence = -1;
    double snr_db = 0;
    double offset_hz = 0;
    PicturePtr picture;          // 有畫面時才有；大小跟著那一幀的模式（96×72，模式 4–7 與 15 是 192×144）
    int hq_groups = 0, hq_received = 0;
    nbtv_hq_picture_id hq_id{};
    nbtv_contact_tag contact_tag{};
    double air_time_factor = 1.0;
    std::uint32_t decoded_model_id = 0;  // 實際產生畫面的模型 CRC32，沒有畫面時為 0
    /// 這一幀（HQ 是那張圖的第 0 組）從哪裡開始：從接收機上次重設起算的 12 kHz 取樣（和語音一起送的放慢之前）
    std::int64_t picture_start_sample = 0;
    std::shared_ptr<const SpeechWindow> speech;  // Split-band picture, on the receive session clock.
    std::int64_t frame_start_sample = 0;  // HQ 是這次收到的那一組
    std::optional<double> voice_snr_db;   // 分頻接收時由 Engine 依畫面空中時段填入
    bool voice_nora = false;             // 圖片交付時語音可能已結束，保留該時段的編解碼器供通報判斷
};

class CoreReceiver {
public:
    explicit CoreReceiver(int sample_rate = kSampleRate);
    ~CoreReceiver();
    CoreReceiver(const CoreReceiver&) = delete;
    CoreReceiver& operator=(const CoreReceiver&) = delete;

    void reset();
    void set_mode_family(int family);
    /// 語音＋畫面：打開之後收的是合成訊號裡的畫面（先分出畫面那一段、還原成原來的樣子才解），平常的訊號收不到；
    /// 給空的關掉。切換時接收機回到初始狀態。
    bool set_duplex(std::optional<VoiceLayout> layout);
    /// 要不要把最近幾幀合起來解（預設不要）。只對有配合併用權重的模型有作用；重設不會改變這個設定。
    void set_merging(bool on);
    /// 要不要解畫面（預設要）。關掉時幀照樣收、照樣回報，只是沒有畫面（DecodedFrame::skipped）：
    /// 電腦來不及的時候先關掉、消化完積著的音訊再打開，只少幾張畫面，同步不會斷。重設不會改變這個設定。
    void set_decode_pictures(bool on);
    void push(const float* samples, int count);
    /// 音訊到此為止（讀完一個錄音檔）：接收機留著、等下一幀的位置確定才交的那一幀，之後可以用 poll_frame 取出來。
    void finish();
    nbtv_rx_status status() const;
    std::optional<DecodedFrame> poll_frame();

private:
    nbtv_rx* handle_;
    std::unique_ptr<nbtv_rx_frame> frame_;
};

/// 發射端做好的一幀。
struct EncodedFrame {
    std::vector<float> samples;  // 48 kHz
    PicturePtr preview;          // 沒有雜訊時對方看到的畫面，和送進去的那一張一樣大；預覽另外解的時候是空的
    int mode_id = 0;
    int sequence = 0;
    std::vector<float> values;   // 預覽另外解的時候：這張畫面的通道值，交給 preview_from_values
};

/// 沒有雜訊時對方看到的畫面：把一張畫面的通道值（EncodedFrame::values）用那個模式的模型解回來。
/// 和發射機編碼時順便給的預覽是同一個結果；分開來是為了放到別的執行緒上做（見 ModeInfo::preview_apart）。
/// 模型載入之後不會被改動，所以可以和發射、接收同時進行。個數對不上、沒有那個模式的模型回傳空的。
PicturePtr preview_from_values(const std::vector<float>& values, int mode_id, ModelGeneration generation = ModelGeneration::legacy);

class CoreTransmitter {
public:
    explicit CoreTransmitter(int sample_rate = kSampleRate, ModelGeneration generation = ModelGeneration::legacy);
    ~CoreTransmitter();
    CoreTransmitter(const CoreTransmitter&) = delete;
    CoreTransmitter& operator=(const CoreTransmitter&) = delete;

    /// 切換發射使用的模型世代（新舊模型過渡期）。
    void set_model_generation(ModelGeneration generation);
    ModelGeneration model_generation() const { return active_generation_; }

    /// 換模式，下一幀生效。模式編號沒有定義時回傳 false，模式與畫面的大小都不變。
    bool set_mode(int id);
    bool set_hq_groups(int groups);
    bool set_picture_groups(int mode_id, int groups);
    void set_callsign(const std::string& callsign);
    bool set_contact_tag(nbtv_contact_tag tag);
    /// 一幀最多有幾個取樣（語音＋畫面打開時，實際的個數可能少幾個）
    int frame_samples() const;
    /// 語音＋畫面：打開之後給的是「畫面那一半」（放慢、搬到畫面的頻段、音量照比例調好），每一幀在空中的時間是原來的
    /// voice::slow_factor 倍；語音那一半另外做（VoiceSender），播放時加上去。給空的關掉。
    /// 在兩次發射之間、選定這次的模式後呼叫。
    bool set_duplex(std::optional<VoiceLayout> layout);
    /// 目前這個模式的畫面大小：encode 只收這個大小的畫面
    PictureSize picture_size() const { return picture_size_; }
    /// 把一張畫面做成一幀音訊。畫面要是目前這個模式的大小（picture_size）。
    /// 失敗（大小不對、目前的模式沒有模型）回傳空的。
    /// preview_apart：不在這裡解預覽，改給這張畫面的通道值，之後由 preview_from_values 在別的執行緒上解
    /// （模型大、幀又短的模式用，見 ModeInfo::preview_apart）。
    std::optional<EncodedFrame> encode(const Picture& picture, bool preview_apart = false);
    /// 取消最近編好、但決定不送的那一幀：發射機回到編它之前的狀態。沒有可以取消的幀時回傳 false。
    bool discard_last();
    /// 發射結束時取出重取樣濾波器裡剩下的尾巴。
    std::vector<float> finish();

private:
    nbtv_tx* handle_;
    ModelGeneration active_generation_ = ModelGeneration::legacy;
    PictureSize picture_size_;
};

class CoreSpectrum {
public:
    explicit CoreSpectrum(int sample_rate = kSampleRate);
    ~CoreSpectrum();
    CoreSpectrum(const CoreSpectrum&) = delete;
    CoreSpectrum& operator=(const CoreSpectrum&) = delete;

    void reset();
    void push(const float* samples, int count);
    /// 取出一列頻譜（dBFS，257 點）；沒有的話回傳 false。
    bool poll(std::array<float, kSpectrumBins>& row);

private:
    nbtv_spectrum* handle_;
};

}  // namespace nbtvgui
