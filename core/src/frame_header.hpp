// 幀的標頭：每一幀開頭的 kHeaderCells 個資料格（交錯之前的順序），帶著呼號、幀序號，以及畫面是用哪一種排法、哪一份模型編的。
// 單幀模式的畫面不依賴標頭。HQ 用兩端載波傳標頭，組的歸屬要由有效標頭確認。
#pragma once

#include <array>
#include <span>
#include <string>

#include "modes.hpp"
#include "types.hpp"

namespace nbtv {

inline constexpr int kHeaderCodedBits = 176;

// 11 位元組：版本與格式 1、幀序號 1、呼號 6、模型識別碼的最低 8 位元 1、CRC-16 2。
struct FrameHeader {
    int version = 0;       // HQ 單組依 Mode::single_group_version；模式 10 多組為組數減 4（0..7）
    int format = 0;        // 0..15：畫面的值在幀裡的排法，見 kLearnedFrameFormat（learned_frame.hpp）
    int sequence = 0;      // 0..255；HQ 為高四位圖號、低四位組號，兩者都從 0 起算
    std::string callsign;
    bool callsign_valid = true;
    int model_tag = 0;     // 0..255：發射端所用模型的識別碼（LearnedCodec::model_id）的最低 8 位元
};

// 11 位元組 → K=7、碼率 1/2 的咬尾迴旋碼 → QPSK，整份重複兩次，共 kHeaderCells 格（平均功率 1）。
void header_encode(const FrameHeader& header, std::span<cf> cells);

// 合併兩份重複 QPSK 標頭的軟值（176 個編碼位元 LLR，正值表示位元較可能是 0）。
void header_soft_llr(std::span<const cf> cells, std::span<const float> noise_var, std::array<float, kHeaderCodedBits>& llr);

// cells、noise_var 是那 kHeaderCells 格等化後的值與複數雜訊變異數。兩份的軟值相加後解碼、檢查 CRC-16；
// 傳入 list_mode 時，原解碼的 CRC 失敗後再檢查精確的前四條閉合路徑，接受符合模式格式、CRC 及呼號編碼的候選。
// 有效的 model_tag 仍交給呼叫端比對。成功時填入 header 並回傳 true，失敗時 header 不動。
bool header_decode(std::span<const cf> cells, std::span<const float> noise_var, FrameHeader& header, const Mode* list_mode = nullptr);

// 標頭 CRC 失敗時，利用已知的格式位元與候選 8 位元 model_tag 計算精確咬尾迴旋碼最大概似分數，
// 供雙代模型共存的低訊雜比接收端辨識對方使用的模型世代。
double header_tag_score(std::span<const float> llr, const Mode& mode, int model_tag, bool single_group = false);

// 與單組 header_tag_score 固定完全相同的 16 個位元位置（第 0 與第 8 位元組），
// 計算多組 HQ（模式 8、9 版本 0；模式 10 版本 0..7 取最佳）的最大概似分數，供已鎖定單組狀態偵測是否切換回多組發射。
double header_multi_tag_score(std::span<const float> llr, const Mode& mode, int model_tag);

}  // namespace nbtv
