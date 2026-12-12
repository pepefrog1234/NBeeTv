// 模式 14 的接收端切鏡判斷與全畫面整數平移補償與局部殘影抑制。
#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "learned_merge.hpp"

namespace nbtv::motion {

// 只比較尚未合併的通道值。疑似切鏡時先解單幀，再用畫面確認是否為平移。
bool possible_cut(LearnedMerge::Earlier current, LearnedMerge::Earlier previous);

inline constexpr int kPrevious = 3;
using Picture = std::span<const std::uint8_t>;

// 由近到遠，最多前三幀。只用連續的畫面；可信的平移才寫入 output 並回傳 true。
// local_motion 開啟時，對齊後再用周圍的色差判斷各個舊像素能否採用。
bool compensate(Picture current, std::span<const Picture> history, std::vector<std::uint8_t>& output, bool local_motion = false);

}  // namespace nbtv::motion
