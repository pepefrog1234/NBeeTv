// K=7（171、133）碼率 1/2 的咬尾迴旋碼：幀的標頭使用。
// 咬尾：編碼器的起始狀態取訊息的最後 6 個位元，所以不需要補尾位元，n 個位元編成 2n 個。
#pragma once

#include <cstdint>
#include <span>

namespace nbtv {

// info 長度 n（至少 6），coded 長度 2n。
void conv_encode_tailbiting(std::span<const std::uint8_t> info, std::span<std::uint8_t> coded);

// 軟判決 Viterbi 解碼。llr 長度 2n，正值表示位元較可能是 0；info 長度 n。
// 作法是把序列繞三圈解碼、取中間一圈的結果，接近最大概似。
void conv_decode_tailbiting(std::span<const float> llr, std::span<std::uint8_t> info);

// 依整個碼字的軟判決分數列出前四條起迄狀態相同的路徑。每條 n 個位元，依序寫入長度 4n 的緩衝區。
inline constexpr int kConvListSize = 4;
void conv_decode_tailbiting_list4(std::span<const float> llr, std::span<std::uint8_t> candidates);

// 給定 2n 個編碼位元 LLR 與部分已知資訊位元（fixed[i] 為 0 或 1，-1 表示未知），
// 若存在至少 6 個連續已知位元，計算符合這些固定位元的最佳咬尾路徑對數概似分數（nats + 常數）。
double conv_tailbiting_constrained_score(std::span<const float> llr, std::span<const std::int8_t> fixed);

}  // namespace nbtv
