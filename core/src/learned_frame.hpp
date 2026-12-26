// 畫面 ↔ 一幀的資料格。
//
// 邏輯順序前 kHeaderCells 格是標頭（frame_header.hpp），之後每格放兩個實數。learned_cell_order 決定
// 在無線幀中的位置；HQ 的標頭與各組前兩通道都放在頻帶兩端。每幀 mode.group_values() 個值，多出來的格點是 0。
//
// 實數放進格點之前先照一個固定的亂數排列打散（learned_value_order）。編碼器的輸出是「通道 × 列 × 行」，
// 照原來的順序放的話，衰落抹掉的一片格點會集中落在畫面的某幾行上：那一塊在每個通道都沒有資料，
// 解碼器就在那裡畫出黑塊與點陣。打散之後，同樣的衰落在每個位置只抹掉差不多比例的通道，畫面是整體變糊。
//
// 標頭：「格式」那 4 個位元是 kLearnedFrameFormat（排法改了就換一個數字），另有一個位元組放
// 模型識別碼的最低 8 位元。兩者有一個對不上，接收端就知道解不出來，不交出畫面。
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "frame_header.hpp"
#include "contact_tag.hpp"
#include "learned_codec.hpp"
#include "modes.hpp"
#include "types.hpp"

namespace nbtv {

// 標頭的「格式」欄：1 是「實數先照 learned_value_order 打散」的排法。（0 是打散之前的試作，已經不用。）
inline constexpr int kLearnedFrameFormat = 1;
inline constexpr int kHqFrameFormat = 2;
inline constexpr int kMaxHqGroups = kHqMode.groups;
inline constexpr float kLostNoise = 1e6f;  // 音訊中斷時用來標記缺失的格點

// CRC 已驗證的 HQ 標頭宣告幾組；格式或組號不合法時為 0。
// 原版 8、9 用版本 0，10 用組數減 4。單組三者各用專用的版本、模型標記與組號 0。
inline int hq_group_count(const Mode& mode, const FrameHeader& h) {
    if (h.format != kHqFrameFormat || mode.groups <= 1) return 0;
    if (mode.is_single_group_tag(h.model_tag))
        return h.version == mode.single_group_version && (h.sequence & 15) == 0 ? 1 : 0;
    const int groups = mode.id == kHqMode.id ? kMinHqGroups + h.version : (h.version == 0 ? mode.groups : 0);
    const int min_groups = mode.id == kHqMode.id ? kMinHqGroups : mode.groups;
    if (groups < min_groups || groups > mode.groups || (h.sequence & 15) >= groups) return 0;
    return groups;
}

// 實數在幀裡的順序：第 k 個傳送位置（兩個一格，接在標頭後面）放的是編碼器輸出的第 order[k] 個實數。
// 是 0..group_values()−1 的一個排列，由固定種子的亂數洗牌產生，收發兩端算出來的相同。
const std::vector<std::uint16_t>& learned_value_order(const Mode& mode);

// 傳送順序的資料格編號：標頭、兩端的值、中間的值、空格。舊模式沿用原有交錯。
const std::vector<std::uint16_t>& learned_cell_order(const Mode& mode);

// 填入一幀的格點；header 已帶格式與模型標記。group_values 是一組、依通道排列的實數。
std::vector<cf> learned_pack_group(const Mode& mode, const FrameHeader& header, std::span<const float> group_values,
                                   nbtv_contact_tag tag = {});

// 模型的實數個數、寬度與畫面大小須符合模式。HQ 另核對已發布的權重版本與分組配置。
bool learned_model_fits(const Mode& mode, const LearnedCodec& codec);

// 註冊時就把模型對到相容的模式；收到前導符號後直接按模式編號取用。
struct LearnedUnpacked;

class LearnedModels {
public:
    // 各模式分別登錄原版與 HQ 單組分頻權重。5、15 共用權重，空指標清除全部。
    // 同一模式可先後登錄多份不同識別碼的模型（例如新舊模型過渡期），接收端會依標頭的 model_tag 自動匹配；
    // 發射端（find）固定取最後登錄的那一份。
    void set(std::shared_ptr<const LearnedCodec> model);
    // 這個模式用的主要模型；沒有的話是空指標。
    const LearnedCodec* find(const Mode& mode, int picture_groups = 0) const;
    // 依收到的標頭 model_tag（或既有的錨點／歷史識別碼）挑選相符的模型。
    const LearnedCodec* find_for_frame(const Mode& mode, const LearnedUnpacked& frame, int picture_groups = 0,
                                       int fallback_tag = -1, std::uint32_t preferred_model_id = 0) const;
    // 該模式目前登錄的全部候選模型（單組／非單組分開）。
    const std::vector<std::shared_ptr<const LearnedCodec>>& candidates(const Mode& mode, int picture_groups = 0) const;

private:
    std::array<std::shared_ptr<const LearnedCodec>, kModeIdCount> by_mode_{};
    std::array<std::shared_ptr<const LearnedCodec>, kModeIdCount> single_by_mode_{};
    std::array<std::vector<std::shared_ptr<const LearnedCodec>>, kModeIdCount> all_by_mode_{};
    std::array<std::vector<std::shared_ptr<const LearnedCodec>>, kModeIdCount> all_single_by_mode_{};
};

// 單幀模式：畫面（mode.image_rgb_bytes() 個位元組）→ mode.data_cells() 個格點。HQ 由 TX 編碼一次再分組傳送。
// values 不是空指標時，另外交出編碼器產生的實數（發射端做預覽用）。模型和模式不合時回傳空的。
std::vector<cf> learned_encode(const Mode& mode, const LearnedCodec& codec, const FrameHeader& header,
                               std::span<const std::uint8_t> rgb, std::vector<float>* values = nullptr);

// 還原交錯、解出標頭之後的一幀
struct LearnedUnpacked {
    bool header_ok = false;
    FrameHeader header;            // header_ok 時有效；model_tag 是對方模型識別碼的最低 8 位元
    nbtv_contact_tag tag{};
    std::vector<float> values;     // mode.group_values() 個實數，依組內的通道排列
    std::vector<float> noise_var;  // 各實數所在格點的複數雜訊變異數
    // HQ 標頭解不出來時，兩份 QPSK 依雜訊倒數合併並正規化。只用於對照已有錨點的候選組。
    std::vector<cf> header_soft;
    // 標頭 CRC 失敗時保留合併後的 176 個編碼位元 LLR，供多代模型共存時以咬尾迴旋碼最大概似辨識 model_tag。
    std::array<float, kHeaderCodedBits> header_llr{};
    bool has_header_llr = false;
};

// cells 是等化後的資料格（mode.data_cells() 個，依傳送順序），noise_var 是各格點等化後的複數雜訊變異數。
LearnedUnpacked learned_unpack(const Mode& mode, std::span<const cf> cells, std::span<const float> noise_var,
                              bool header_list = false, bool hq_tone_suppression = true);

// 標頭說的排法與模型是不是手上這一份。標頭沒解出來時無從比對，當成是。
bool learned_model_matches(const LearnedUnpacked& frame, const LearnedCodec& codec);

// 只留一張 HQ 圖。中間缺標頭的組由兩端確認，首尾組可另由相鄰有效標頭和碼字證據確認。
class HqPicture {
public:
    // 模式改變時捨棄先前的組，包括尚在等標頭確認的部分。
    void set_mode(const Mode& mode);
    int mode_id() const { return mode_id_; }
    // frame 來自同一模式與本機模型；傳入 CRC 正確但格式／模型不符的幀前，呼叫端須清除此物件。
    // true 表示本次已確認一組，可產生新的漸進畫面。
    // timing_step 是本組內已確認的取樣增減，只修正推算下一組用的基準。
    bool receive(const Mode& mode, const LearnedUnpacked& frame, std::int64_t start, bool recover_edges = false,
                 std::int64_t timing_step = 0);
    int received() const;
    int group_count(const Mode& mode) const { return hq_group_count(mode, anchor_); }
    bool expects_more(const Mode& mode, std::int64_t start) const;
    const FrameHeader& anchor() const { return anchor_; }
    nbtv_contact_tag tag() const { return tag_; }
    std::uint64_t reception_id() const { return reception_id_; }
    std::int64_t picture_start_sample() const { return picture_start_; }
    // 依實收各組的第 10 百分位雜訊及可靠度產生完整的解碼器輸入，未收到的組填 0。
    float decoder_input(const Mode& mode, float min_snr_db, std::vector<float>& values, std::vector<float>& weight) const;

private:
    nbtv_contact_tag tag_{};
    struct Group {
        std::vector<float> values, noise;
    };
    void add(int group, std::span<const float> values, std::span<const float> noise);
    std::array<Group, kMaxHqGroups> groups_{}, pending_{};
    int mode_id_ = -1;
    FrameHeader anchor_;
    std::uint64_t reception_id_ = 0;  // 本機此張組圖的識別碼；收到同一張的後續組時維持不變
    std::int64_t picture_start_ = 0;  // 此次組圖的第 0 組在取樣軸上的估計起點
    std::int64_t start_ = -1;
    // 第一組還沒有右側錨點時僅留一個時槽。推定的尾組不能作為後續推定的錨點。
    LearnedUnpacked before_anchor_;
    std::int64_t before_start_ = -1, recovered_tail_start_ = -1;
};

// 模型訓練時，一張畫面的每個格點雜訊一樣大；實際上各格點的雜訊不同（衰落、窄頻干擾）。
// 這裡是交給解碼器之前的處理方式，公開出來讓模擬工具可以比較。
struct LearnedRxOptions {
    // 告訴解碼器的訊雜比由各格點雜訊的中位數算；false 的話用平均值（少數很差的格點會把它拉得很低）。
    bool median_snr = true;
    // 雜訊比參考值大的格點，把收到的值按比例壓小（雜訊極大時趨近於 0）。
    // 不壓的話，落在衰落谷底的格點等化後是很大的亂數，解碼器沒見過這種輸入。
    bool attenuate = true;
    // 訊雜比比解碼器認得的下限（LearnedCodec::min_snr_db）還低時，參考值停在下限，超過的雜訊同樣用壓小的方式處理。
    // 不這樣做的話，解碼器拿到的值比它見過的都大，會畫出不存在的紋理與顏色。
    bool floor = true;
};

// 取出的實數 → 畫面（rgb 要有 codec.rgb_bytes() 個位元組）。回傳告訴解碼器的訊雜比（dB）。
float learned_picture(const LearnedCodec& codec, const LearnedUnpacked& frame, const LearnedRxOptions& options,
                      std::span<std::uint8_t> rgb);

// 單組 HQ（模式 8s、9s、10s）在已鎖定狀態下的無標頭單幀解碼輸入：沿用 HqPicture 第 10 百分位雜訊參考與第 0 組權重配置，不更動既有錨點。
float hq_single_decoder_input(const Mode& mode, const LearnedUnpacked& frame, float min_snr_db,
                              std::vector<float>& values, std::vector<float>& weight);

}  // namespace nbtv
