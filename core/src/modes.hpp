// 模式表與幀結構算術。
// OFDM 參數、前導符號與導頻沿用規格草案；模式本身都是學習式的（畫面由類神經網路變成通道上的實數，見 learned_frame.hpp）。
// 草案裡的數位與類比模式已經移除；部分編號已分配給新的學習式模式。
#pragma once

#include <array>
#include <numeric>

#include "ofdm_params.hpp"
#include "types.hpp"

namespace nbtv {

inline constexpr int kHeaderCells = 176;  // 標頭 11 位元組，迴旋碼 r=1/2 後重複兩次，QPSK（見 frame_header.hpp）
inline constexpr int kModeIdCount = 16;   // S1 能表示的模式編號 0..15
inline constexpr int kMinHqGroups = 4;    // 模式 10 使用原版權重時的組數下限
inline constexpr std::uint32_t kMode8SingleModelId = 0x45470107u;
inline constexpr std::uint32_t kMode9SingleModelId = 0x0CF4BF95u;
inline constexpr std::uint32_t kMode10SingleModelId = 0xE07E4DB5u;
inline constexpr std::uint32_t kMode8CleanSingleModelId = 0x855D822Eu;   // 261226-21，Clean-Room 模式 8 單組分頻權重（無彩色零色度正交定稿）
inline constexpr std::uint32_t kMode9CleanSingleModelId = 0xFE77F958u;   // 261226-22，Clean-Room 模式 9 單組分頻權重（無彩色零色度正交定稿）
inline constexpr std::uint32_t kMode10CleanSingleModelId = 0x6915F401u;  // 261226-20，Clean-Room 模式 10 單組分頻權重（無彩色零色度正交定稿）
inline constexpr std::uint32_t kMode8PrevCleanSingleModelId = 0xF44C82BEu;   // 261226-10（早期 OTA 錄音向下相容解碼）
inline constexpr std::uint32_t kMode9PrevCleanSingleModelId = 0x3A955D0Bu;   // 261226-19（早期 OTA 錄音向下相容解碼）
inline constexpr std::uint32_t kMode10PrevCleanSingleModelId = 0xA40A0F99u;  // 261226-11（早期 OTA 錄音向下相容解碼）

struct Mode {
    int id;                  // 空中的模式編號，由 S1 參考符號採用的序列表示
    int payload_symbols;     // 每幀的酬載符號數
    int cell_multiplier;     // 格點交錯的乘數 a：第 i 個格點放到位置 a·i mod N（N 是資料格數）
    int learned_values;      // 一張畫面變成幾個實數；模型的輸出要一樣多
    int learned_width;       // 模型第一層的通道數：實數個數相同、大小不同的模型各用一個模式
    int image_width;         // 畫面的寬與高（像素）；模型是照這個大小訓練的（權重檔裡記著，見 learned_codec.hpp）
    int image_height;
    // 酬載裡有沒有散佈導頻。沒有的是給 FM 語音通道用的幀：FM 的音訊通道在一幀之內不變，導頻（17% 的格點、29% 的功率）
    // 可以省。酬載的每個載波都放資料，酬載之後多一個已知的符號（結尾的參考符號，見 frame_map.hpp）；接收端靠頭尾兩個參考符號
    // 估通道與取樣時脈的漂移，每個符號的雜訊改聽頻帶上方沒用到的頻率（receiver.cpp 的 process_frame_free）。
    // 這種幀不能有頻偏（FM 解調出來的音訊沒有），也禁不起一幀之內就變的通道，所以不適合短波。
    bool scattered_pilots = true;
    int groups = 1;          // 一張畫面有幾組；每幀傳一組，通道順序與編碼器輸出相同
    int clean_channels = 0;  // 各組前面幾個通道優先使用頻帶兩端的資料格

    int picture_guard_samples = 0;  // 每張圖最後一個空中幀之後的靜音，12 kHz 取樣
    std::uint32_t single_group_model_id = 0;       // HQ 的單組專用權重（舊版），與原版分別登錄
    int single_group_version = 0;                  // 單組標頭的版本，避開該模式原有的組數編碼
    std::uint32_t alt_single_group_model_id = 0;   // HQ 的單組專用權重（新版 Clean-Room 定稿）
    std::uint32_t prev_single_group_model_id = 0;  // HQ 的早期 Clean-Room 單組權重（供錄音回放相容）

    constexpr bool is_single_group_model(std::uint32_t model_id) const {
        return model_id != 0 && (model_id == single_group_model_id || model_id == alt_single_group_model_id ||
                                 model_id == prev_single_group_model_id);
    }
    constexpr bool is_single_group_tag(int model_tag) const {
        return (single_group_model_id != 0 && model_tag == static_cast<int>(single_group_model_id & 0xffu)) ||
               (alt_single_group_model_id != 0 && model_tag == static_cast<int>(alt_single_group_model_id & 0xffu)) ||
               (prev_single_group_model_id != 0 && model_tag == static_cast<int>(prev_single_group_model_id & 0xffu));
    }

    constexpr int picture_groups(int requested) const {
        if (id == 10) return requested;
        return single_group_model_id && requested == 1 ? 1 : groups;
    }
    constexpr bool accepts_hq_groups(int requested) const {
        if (requested == 1) return single_group_model_id != 0;
        return id == 10 ? requested >= kMinHqGroups && requested <= groups
                        : groups > 1 && requested == groups;
    }
    constexpr int picture_samples(int requested) const {
        return picture_groups(requested) * frame_samples() + picture_guard_samples;
    }
    constexpr int tail_symbols() const { return scattered_pilots ? 0 : 1; }  // 結尾的參考符號
    constexpr int frame_symbols() const { return kPreambleSymbols + payload_symbols + tail_symbols(); }
    constexpr int frame_samples() const { return frame_symbols() * kSymbolSamples; }
    constexpr double frame_seconds() const {
        return static_cast<double>(frame_samples()) / kSampleRate;
    }
    constexpr int data_cells() const { return scattered_pilots ? nbtv::data_cells(payload_symbols) : payload_symbols * kCarriers; }

    // 標頭之外的格數；每格放兩個實數
    constexpr int value_cells() const { return data_cells() - kHeaderCells; }
    constexpr int value_capacity() const { return 2 * value_cells(); }

    // 一張畫面的位元組數（8 位元 RGB）
    constexpr int image_rgb_bytes() const { return image_width * image_height * 3; }
    // 模型的潛在通道數：單尺度模型為 實數個數 ÷ 畫面縮小 8 倍的格子數；多尺度金字塔模型（如模式 2）標頭直接記總實數個數
    constexpr int latent_channels() const {
        const int grid8 = (image_height / 8) * (image_width / 8);
        return (learned_values % grid8 == 0) ? (learned_values / grid8) : learned_values;
    }
    constexpr int group_channels() const { return latent_channels() / groups; }
    constexpr int group_values() const { return learned_values / groups; }

    // 交錯前的第 i 個格點（標頭在前、畫面的值在後）在酬載資料格裡的位置。
    constexpr int interleaved_position(int i) const {
        return static_cast<int>(static_cast<long long>(cell_multiplier) * i % data_cells());
    }
};

// 每個模式各有自己的模型，實數的個數是「潛在通道數 × 畫面縮小 8 倍的格子數」。11–14 的畫面是 96×72（格子 9×12）：
// 72、24 與 14 個通道。
// 13 的幀和 11 完全相同，只是模型的每一層加寬一倍（運算量約四倍）。
// 14 是最快的：23 個酬載符號、每張 0.667 秒；14 個通道，用的也是加寬的模型。
// 15 是給 VHF／UHF 的 FM 語音通道用的大畫面：幀也和 11 完全相同（同樣 7776 個實數、每張 2.72 秒），
// 畫面是 192×144（格子 18×24、18 個通道）。它的模型只照 10 dB 以上的訊雜比訓練（FM 的音訊訊雜比高、不像短波那樣衰落），
// 訊號弱時比 11 差，不適合短波。來歷與量到的結果見 tools/learned/README.md。
// 5、6、7 也是給 FM 用的大畫面（192×144），但酬載裡沒有導頻（見 Mode::scattered_pilots），同樣的時間多 2 成的資料格：
//   5 用的模型和 15 相同（18 個通道、7776 個實數）：83 個酬載符號，資料格數剛好和 15 一樣（4067），每張 2.29 秒；
//   6 是 23 個通道（9936 個實數）、每張 2.88 秒；7 是 36 個通道（15552 個實數）、每張 4.43 秒。
// 3、4 是同一種幀（給 FM 用、沒有導頻）裡快的兩個，用的都是加寬的模型：
//   3 的畫面是 96×72：22 個酬載符號、每張 0.667 秒，和 14 一樣快；省下導頻之後放得下 16 個通道（1728 個實數，14 是 14 個通道）；
//   4 的畫面是 192×144：35 個酬載符號、每張 1.013 秒；7 個通道（3024 個實數）。加寬的模型配上大畫面，運算量約是其他大畫面模式的四倍
//   （M4 Max：分給八條執行緒時解一張約 0.13 秒，只用一條是 0.67 秒）。核心少、比較慢的電腦可能跟不上，
//   所以外殼把這個模式發射端的預覽另外解（見 nbtv_model_decode），不接在編碼後面。
// 編號只能是 0..15（S1 只有 16 條序列），11–15 用掉了，所以用前面空著的；這幾個編號草案裡原來的模式早就移除了。
// 乘數取約 0.31·N、與 N 互質的數（模式 14 的 N = 935 = 5·11·17；模式 6 的 N = 5145 = 3·5·7³，模式 7 的 N = 7987 = 7²·163；
// 模式 3 的 N = 1078 = 2·7²·11，模式 4 的 N = 1715 = 5·7³）。
inline constexpr Mode kHqMode{10, 100, 1255, 85536, 32, 288, 216, true, 11, 2, 0, kMode10SingleModelId, 8, kMode10CleanSingleModelId, kMode10PrevCleanSingleModelId};
// 十秒短波：4 × 2.48 秒的空中幀，最後再送 80 ms 靜音。標頭與每組前 2 個通道放在頻帶兩端。
inline constexpr Mode kHq10sMode{9, 91, 1147, 27216, 32, 288, 216, true, 4, 2, 960, kMode9SingleModelId, 1, kMode9CleanSingleModelId, kMode9PrevCleanSingleModelId};
// 五秒級短波高畫質：2 × 2.72 秒的空中幀（共 5.44 秒），192×144、每組 18 個通道；標頭與每組前 5 個通道放在頻帶兩端。
inline constexpr Mode kHq5sMode{8, 100, 1255, 15552, 32, 192, 144, true, 2, 5, 0, kMode8SingleModelId, 1, kMode8CleanSingleModelId, kMode8PrevCleanSingleModelId};
inline constexpr std::array<Mode, 14> kModes{{
    // id  酬載符號  乘數  實數個數  模型寬度  畫面寬  畫面高
    {11, 100, 1255, 7776, 32, 96, 72},
    {12, 37, 464, 2592, 32, 96, 72},
    {13, 100, 1255, 7776, 64, 96, 72},
    {14, 23, 291, 1512, 64, 96, 72},
    {15, 100, 1255, 7776, 32, 192, 144},
    {5, 83, 1255, 7776, 32, 192, 144, false},
    {6, 105, 1594, 9936, 32, 192, 144, false},
    {7, 163, 2476, 15552, 32, 192, 144, false},
    {3, 22, 335, 1728, 64, 96, 72, false},
    {4, 35, 531, 3024, 64, 192, 144, false},
    kHqMode,  // 短波高畫質：每幀 8 個通道，共 11 幀
    kHq10sMode,
    kHq5sMode,
    {2, 28, 353, 1920, 48, 192, 144},
}};

constexpr const Mode* find_mode(int id) {
    for (const Mode& m : kModes) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

enum class ModeFamily { All, Shortwave, FM };

// 全部模式也比對未登錄的 S1，避免把其他版本的發射誤認為自己的模式。
// FM 的 15 有導頻，仍屬於給 FM 訓練的模型。
constexpr std::uint16_t mode_search_mask(ModeFamily family) {
    if (family == ModeFamily::All) return 0xffffu;
    std::uint16_t mask = 0;
    for (const Mode& mode : kModes) {
        const bool fm = !mode.scattered_pilots || mode.id == 15;
        if (fm == (family == ModeFamily::FM)) mask |= static_cast<std::uint16_t>(1u << mode.id);
    }
    return mask;
}

// 編譯期檢查：扣掉標頭後還有空間、畫面的實數放得下、交錯乘數與格數互質、畫面大小合理。
constexpr bool mode_table_is_consistent() {
    std::array<bool, kModeIdCount> seen{};
    for (const Mode& m : kModes) {
        if (m.id < 0 || m.id >= kModeIdCount || seen[m.id]) return false;
        seen[m.id] = true;
        if (std::gcd(m.cell_multiplier, m.data_cells()) != 1) return false;
        if (m.value_cells() <= 0) return false;
        if (m.groups <= 0 || m.groups > 16 || m.learned_values <= 0 || m.learned_values % m.groups != 0) return false;
        if (m.group_values() % 2 != 0 || m.group_values() > m.value_capacity()) return false;
        if (m.learned_width <= 0) return false;
        // 畫面的寬與高是 8 的倍數、不超過核心處理的最大畫面，而且實數個數剛好是整數個潛在通道
        if (m.image_width <= 0 || m.image_height <= 0 || m.image_width % 8 != 0 || m.image_height % 8 != 0) return false;
        if (m.image_width > kMaxImageWidth || m.image_height > kMaxImageHeight) return false;
        const int grid8 = (m.image_height / 8) * (m.image_width / 8);
        const bool single_scale = (m.learned_values % grid8 == 0);
        const bool pyramid_scale = (m.groups == 1 && m.clean_channels == 0 && m.image_width % 24 == 0 && m.image_height % 24 == 0 &&
                                    m.learned_values % ((m.image_height / 24) * (m.image_width / 24)) == 0);
        if (!single_scale && !pyramid_scale) return false;
        if (m.latent_channels() % m.groups != 0 || m.clean_channels < 0 || m.clean_channels > m.group_channels()) return false;
    }
    return true;
}
static_assert(mode_table_is_consistent());

}  // namespace nbtv
