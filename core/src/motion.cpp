#include "motion.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include "types.hpp"

namespace nbtv::motion {

bool possible_cut(LearnedMerge::Earlier current, LearnedMerge::Earlier previous) {
    // 編碼器已將實數均方值正規化成 1/2。同一張圖的兩次獨立接收，兩倍內積的平均約為 1。
    // 兩邊都可靠的格點份量大。訊號很弱時再檢查差值能否由雜訊解釋，避免誤丟靜止幀。
    double dot = 0, weight = 0, error = 0;
    const auto n = current.values.size();
    if (!n || previous.values.size() != n || current.noise_var.size() != n || previous.noise_var.size() != n) return false;
    for (std::size_t i = 0; i < n; ++i) {
        const double a = current.values[i], b = previous.values[i];
        const double va = current.noise_var[i], vb = previous.noise_var[i];
        if (!(va > 0 && vb > 0)) return false;
        const double w = 1 / ((1 + va) * (1 + vb));
        dot += 2 * w * a * b;
        weight += w;
        error += 2 * (a - b) * (a - b) / (va + vb);
    }
    // 內積在 0.35–0.5 時，雜訊正規化的差值能量還需超過預期 12% 才當作切鏡候選。
    return dot < 0.5 * weight && (dot < 0.35 * weight || error > 1.12 * n);
}

namespace {

constexpr int W = kImageWidth, H = kImageHeight;
constexpr int kRange = 5;  // 每幀水平、垂直各最多 5 像素
static_assert(2 * kRange * kPrevious + 2 <= std::min(W, H));

struct Shift {
    int x = 0, y = 0;
};

// 以 2×2 平均灰階減少雜訊。保留每個起點，讓相差奇數像素的畫面也能對齊。
using Gray = std::array<std::uint8_t, W * H>;
void grayscale(Picture rgb, Gray& gray) {
    for (int y = 0; y < H - 1; ++y) {
        for (int x = 0; x < W - 1; ++x) {
            const int p = y * W + x;
            int sum = 0;
            for (int c = 0; c < 6; ++c) sum += rgb[3 * p + c] + rgb[3 * (p + W) + c];
            gray[p] = static_cast<std::uint8_t>((sum + 6) / 12);
        }
    }
}

// 每個候選用相同的中央區域評分，避免重疊愈少的位移愈有利。
bool estimate(const Gray& current, const Gray& previous, Shift center, Shift& shift) {
    const int radius = kRange + std::max(std::abs(center.x), std::abs(center.y));
    const auto cost = [&](int dx, int dy) {
        int sum = 0;
        for (int y = radius; y < H - 1 - radius; y += 2) {
            const int p = y * W;
            for (int x = radius; x < W - 1 - radius; x += 2)
                sum += std::abs(current[p + x] - previous[p + x + dy * W + dx]);
        }
        return sum;
    };
    const int stationary = cost(0, 0);
    // 相鄰兩幀的位移最多再差 kRange。對更早的幀也只搜尋 11×11 個候選。
    constexpr int side = 2 * kRange + 1;
    std::array<int, side * side> costs;
    int best = stationary;
    for (int y = 0; y < side; ++y) {
        for (int x = 0; x < side; ++x) {
            const Shift d{center.x + x - kRange, center.y + y - kRange};
            const int candidate = cost(d.x, d.y);
            costs[y * side + x] = candidate;
            if (candidate < best) {
                best = candidate;
                shift = d;
            }
        }
    }
    // 平移需使平均絕對差至少降低一成，且對齊後的殘差不能太大。
    const int samples = (W / 2 - radius) * (H / 2 - radius);
    if (best >= 28 * samples || best * 10 >= stationary * 9) return false;
    // 條紋、重複圖案可能有好幾個同樣好的位置。相距超過一格仍很接近時不猜。
    for (int y = 0; y < side; ++y) {
        for (int x = 0; x < side; ++x) {
            if (std::abs(center.x + x - kRange - shift.x) <= 1 && std::abs(center.y + y - kRange - shift.y) <= 1) continue;
            if (costs[y * side + x] * 100 <= best * 103) return false;
        }
    }
    return true;
}

}  // namespace

bool compensate(Picture current, std::span<const Picture> history, std::vector<std::uint8_t>& output) {
    if (current.size() != kImageRgbBytes || history.empty() || history.front().size() != current.size()) return false;
    Gray now, past;
    grayscale(current, now);
    std::array<Shift, kPrevious> shifts{};
    std::size_t count = 0;
    for (; count < std::min(shifts.size(), history.size()); ++count) {
        if (history[count].size() != current.size()) break;
        grayscale(history[count], past);
        // 上一次的位移只決定搜尋範圍，每張都直接和當幀比較。
        const Shift center = count ? shifts[count - 1] : Shift{};
        if (!estimate(now, past, center, shifts[count])) break;
    }
    if (!count) return false;

    output.resize(current.size());
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const int p = 3 * (y * W + x);
            int sum[3] = {current[p], current[p + 1], current[p + 2]};
            int n = 1;
            for (std::size_t j = 0; j < count; ++j) {
                const int u = x + shifts[j].x, v = y + shifts[j].y;
                if (u < 0 || u >= W || v < 0 || v >= H) continue;
                const auto* a = history[j].data() + 3 * (v * W + u);
                // 遮擋、字幕或局部移動時，色差太大的舊像素不混入。
                if (std::abs(current[p] - a[0]) + std::abs(current[p + 1] - a[1]) + std::abs(current[p + 2] - a[2]) > 150) continue;
                for (int c = 0; c < 3; ++c) sum[c] += a[c];
                ++n;
            }
            for (int c = 0; c < 3; ++c) output[p + c] = static_cast<std::uint8_t>((sum[c] + n / 2) / n);
        }
    }
    return true;
}

}  // namespace nbtv::motion
