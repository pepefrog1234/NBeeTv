#include "conv_code.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <functional>
#include <limits>
#include <numeric>
#include <vector>

namespace nbtv {

namespace {

constexpr int kStates = 64;
constexpr unsigned kPoly0 = 0171;  // 八進位
constexpr unsigned kPoly1 = 0133;

constexpr unsigned parity(unsigned v) {
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return v & 1u;
}

// 暫存器 reg：bit 6 是目前輸入的位元，bit 5..0 是之前的 6 個位元（愈高愈新）。
constexpr unsigned output_bits(unsigned reg) { return (parity(reg & kPoly0) << 1) | parity(reg & kPoly1); }

}  // namespace

void conv_encode_tailbiting(std::span<const std::uint8_t> info, std::span<std::uint8_t> coded) {
    const std::size_t n = info.size();
    assert(n >= 6 && coded.size() == 2 * n);
    unsigned state = 0;
    for (std::size_t i = n - 6; i < n; ++i) state = (state >> 1) | (static_cast<unsigned>(info[i] & 1) << 5);
    for (std::size_t i = 0; i < n; ++i) {
        const unsigned reg = (static_cast<unsigned>(info[i] & 1) << 6) | state;
        const unsigned out = output_bits(reg);
        coded[2 * i] = static_cast<std::uint8_t>(out >> 1);
        coded[2 * i + 1] = static_cast<std::uint8_t>(out & 1);
        state = reg >> 1;
    }
}

void conv_decode_tailbiting(std::span<const float> llr, std::span<std::uint8_t> info) {
    const std::size_t n = info.size();
    assert(n >= 6 && llr.size() == 2 * n);
    const std::size_t steps = 3 * n;
    std::array<float, kStates> metric{}, next{};
    std::vector<std::uint8_t> decision(steps * kStates);  // 每個新狀態選了哪個前一狀態（最低位元）

    for (std::size_t t = 0; t < steps; ++t) {
        const float l0 = llr[2 * (t % n)], l1 = llr[2 * (t % n) + 1];
        // 輸出位元 (o0, o1) 的分支量度：位元是 0 加上 LLR，是 1 減去 LLR
        const float bm[4] = {l0 + l1, l0 - l1, -l0 + l1, -l0 - l1};
        for (int ns = 0; ns < kStates; ++ns) {
            const unsigned bit = static_cast<unsigned>(ns) >> 5;       // 這一步的輸入位元
            const unsigned low = (static_cast<unsigned>(ns) & 31u) << 1;  // 前一狀態去掉最舊位元的部分
            float best = -1e30f;
            std::uint8_t choice = 0;
            for (unsigned x = 0; x < 2; ++x) {
                const unsigned prev = low | x;
                const float m = metric[prev] + bm[output_bits((bit << 6) | prev)];
                if (m > best) {
                    best = m;
                    choice = static_cast<std::uint8_t>(x);
                }
            }
            next[static_cast<std::size_t>(ns)] = best;
            decision[t * kStates + static_cast<std::size_t>(ns)] = choice;
        }
        // 量度減去最大值，避免繞很多圈後數值過大
        const float top = *std::max_element(next.begin(), next.end());
        for (int s = 0; s < kStates; ++s) metric[static_cast<std::size_t>(s)] = next[static_cast<std::size_t>(s)] - top;
    }

    unsigned state = static_cast<unsigned>(std::max_element(metric.begin(), metric.end()) - metric.begin());
    for (std::size_t t = steps; t-- > 0;) {
        if (t >= n && t < 2 * n) info[t - n] = static_cast<std::uint8_t>(state >> 5);
        state = ((state & 31u) << 1) | decision[t * kStates + state];
    }
}

void conv_decode_tailbiting_list4(std::span<const float> llr, std::span<std::uint8_t> candidates) {
    const std::size_t n = llr.size() / 2;
    assert(n >= 6 && llr.size() == 2 * n && candidates.size() == n * kConvListSize);
    std::fill(candidates.begin(), candidates.end(), 0);
    constexpr double unreachable = -std::numeric_limits<double>::infinity();
    std::vector<std::array<double, 4>> branch(n);
    for (std::size_t t = 0; t < n; ++t) {
        const double a = llr[2 * t], b = llr[2 * t + 1];
        branch[t] = {a + b, a - b, -a + b, -a - b};
    }

    // 每個可能的起點各做一次普通 Viterbi。把起點排在最內層可一起向量化；
    // 最後只取終點等於起點的分數，有了各起點的最佳分數就可排除無望擠進前四名的起點。
    using Matrix = std::array<std::array<double, kStates>, kStates>;
    // 外部程式可能從小堆疊的音訊執行緒呼叫。兩個矩陣共 64 KiB，放在本次解碼的堆積記憶體。
    std::vector<Matrix> metrics(2);
    auto* current = &metrics[0];
    auto* next = &metrics[1];
    for (int s = 0; s < kStates; ++s) {
        (*current)[s].fill(unreachable);
        (*current)[s][s] = 0;
    }
    for (const auto& bm : branch) {
        for (int s = 0; s < kStates; ++s) {
            const int p = (s & 31) << 1;
            const double a = bm[output_bits(s << 1)], b = bm[output_bits((s << 1) | 1)];
            for (int start = 0; start < kStates; ++start)
                (*next)[s][start] = std::max((*current)[p][start] + a, (*current)[p + 1][start] + b);
        }
        std::swap(current, next);
    }
    std::array<int, kStates> starts{};
    std::iota(starts.begin(), starts.end(), 0);
    std::stable_sort(starts.begin(), starts.end(), [&](int a, int b) { return (*current)[a][a] > (*current)[b][b]; });

    // 全部起點的前四條路徑一定出自至多前四個起點。對這幾個起點保留每個狀態前四名及其前驅；
    // 全部運算皆有固定上限，即使輸入全是雜訊、或很多條路徑完全同分也一樣。
    using Ranks = std::array<double, kConvListSize>;
    Ranks best;
    best.fill(unreachable);
    std::vector<std::array<std::uint8_t, kConvListSize>> previous(n * kStates);
    for (int k = 0; k < kConvListSize; ++k) {
        const int start = starts[k];
        if ((*current)[start][start] <= best.back()) break;
        std::array<Ranks, kStates> a_rows, b_rows;
        auto* scores = &a_rows;
        auto* following = &b_rows;
        for (auto& row : *scores) row.fill(unreachable);
        (*scores)[start][0] = 0;
        for (std::size_t t = 0; t < n; ++t) {
            for (int s = 0; s < kStates; ++s) {
                const int p = (s & 31) << 1;
                const double a = branch[t][output_bits(s << 1)], b = branch[t][output_bits((s << 1) | 1)];
                int left = 0, right = 0;
                for (int rank = 0; rank < kConvListSize; ++rank) {
                    const double x = (*scores)[p][left] + a, y = (*scores)[p + 1][right] + b;
                    const bool take_left = x >= y;
                    (*following)[s][rank] = take_left ? x : y;
                    previous[t * kStates + s][rank] = static_cast<std::uint8_t>(take_left ? left++ : kConvListSize + right++);
                }
            }
            std::swap(scores, following);
        }
        for (int r = 0; r < kConvListSize && (*scores)[start][r] > best.back(); ++r) {
            const double score = (*scores)[start][r];
            const auto where = std::upper_bound(best.begin(), best.end(), score, std::greater<double>());
            const auto offset = static_cast<std::size_t>(where - best.begin()) * n;
            std::move_backward(where, best.end() - 1, best.end());
            *where = score;
            std::move_backward(candidates.begin() + offset, candidates.end() - n, candidates.end());
            int s = start, rank = r;
            for (std::size_t t = n; t-- > 0;) {
                candidates[offset + t] = static_cast<std::uint8_t>(s >> 5);
                const int pred = previous[t * kStates + s][rank];
                s = ((s & 31) << 1) | (pred / kConvListSize);
                rank = pred % kConvListSize;
            }
            assert(s == start);
        }
    }
}

}  // namespace nbtv
