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

// 對齊後，雜訊的正負差大多互相抵消。物體移動或背景露出時，附近像素常一起偏向舊顏色。
// 在兩張圖的重疊部分計算 7×7 的平均色差，各色分開累加，避免只換顏色沒換亮度時漏判。
using Weights = std::array<std::uint8_t, kImagePixels>;
void local_weights(Picture current, Picture previous, Shift shift, Weights& weights) {
    const int left = std::max(0, -shift.x), right = std::min(W, W - shift.x);
    const int top = std::max(0, -shift.y), bottom = std::min(H, H - shift.y);
    const int offset = 3 * (shift.y * W + shift.x);
    int total = 0;
    for (int y = top; y < bottom; ++y)
        for (int p = 3 * (y * W + left); p < 3 * (y * W + right); ++p)
            total += std::abs(current[p] - previous[p + offset]);
    // 殘差較大的通道要容許較多隨機雜訊，另設上限以免大面積移動把門檻抬得太高。
    const float mean = static_cast<float>(total) / (3 * (right - left) * (bottom - top));
    const float limit = std::min(28.0f, 2.0f + 1.5f * mean);

    const int max_error = static_cast<int>(3 * std::min(90.0f, 50.0f + 2 * mean));
    constexpr int radius = 3;
    std::array<std::array<int, 4>, W> columns{};
    const auto update = [&](int y, int sign) {
        for (int x = left; x < right; ++x) {
            const int p = 3 * (y * W + x);
            for (int c = 0; c < 3; ++c) {
                const int d = current[p + c] - previous[p + offset + c];
                columns[x][c] += sign * d;
                columns[x][3] += sign * std::abs(d);
            }
        }
    };
    for (int y = top; y < std::min(top + radius, bottom); ++y) update(y, 1);
    for (int y = top; y < bottom; ++y) {
        if (y + radius < bottom) update(y + radius, 1);
        if (y - radius > top) update(y - radius - 1, -1);
        const int rows = std::min(bottom, y + radius + 1) - std::max(top, y - radius);
        for (int x = left; x < right; ++x) {
            const int lo = std::max(left, x - radius), hi = std::min(right, x + radius + 1);
            std::array<int, 4> sum{};
            for (int u = lo; u < hi; ++u)
                for (int c = 0; c < 4; ++c) sum[c] += columns[u][c];
            const int p = 3 * (y * W + x);
            int error = 0, pixel = 0;
            for (int c = 0; c < 3; ++c) {
                error += std::abs(sum[c]);
                pixel += std::abs(current[p + c] - previous[p + offset + c]);
            }
            // 孤立亮點或細字容易被周圍的平均值掩蓋。只有附近像素本身也很吵，才放寬單點門檻。
            const int count = rows * (hi - lo);
            const int outlier = std::clamp(3 * sum[3] / count, 150, max_error);
            const float ratio = error / (3 * count * limit);
            const float trust = pixel > outlier ? 0.0f : std::clamp(1.5f - ratio, 0.0f, 1.0f);
            weights[y * W + x] = static_cast<std::uint8_t>(255 * trust + 0.5f);
        }
    }
}

}  // namespace

bool compensate(Picture current, std::span<const Picture> history, std::vector<std::uint8_t>& output, bool local_motion) {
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

    std::array<Weights, kPrevious> weights;
    if (local_motion)
        for (std::size_t j = 0; j < count; ++j) local_weights(current, history[j], shifts[j], weights[j]);

    output.resize(current.size());
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const int p = 3 * (y * W + x);
            int sum[3] = {255 * current[p], 255 * current[p + 1], 255 * current[p + 2]};
            int n = 255;
            for (std::size_t j = 0; j < count; ++j) {
                const int u = x + shifts[j].x, v = y + shifts[j].y;
                if (u < 0 || u >= W || v < 0 || v >= H) continue;
                const auto* a = history[j].data() + 3 * (v * W + u);
                int weight = 255;
                if (local_motion) {
                    weight = weights[j][y * W + x];
                } else if (std::abs(current[p] - a[0]) + std::abs(current[p + 1] - a[1]) + std::abs(current[p + 2] - a[2]) > 150) {
                    continue;
                }
                for (int c = 0; c < 3; ++c) sum[c] += weight * a[c];
                n += weight;
            }
            for (int c = 0; c < 3; ++c) output[p + c] = static_cast<std::uint8_t>((sum[c] + n / 2) / n);
        }
    }
    return true;
}

}  // namespace nbtv::motion
