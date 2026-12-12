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

// 沒有可信的整體平移時才用。相鄰兩張的雜訊部分相關，比較兩到三張歷史才能分辨短暫變動。
// 歷史都是接收器保存的補償前 RGB，這裡的結果不會再送回歷史。
bool stabilize(Picture current, std::span<const Picture> history, float snr_db, std::vector<std::uint8_t>& output) {
    if (current.size() != kImageRgbBytes || !std::isfinite(snr_db)) return false;
    std::size_t count = 0;
    while (count < std::min(history.size(), static_cast<std::size_t>(kPrevious)) &&
           history[count].size() == current.size()) ++count;
    if (count < 2) return false;

    // 依實際送進解碼器的訊雜比調整容許的色差。8 到 18 dB 之間平滑切換。
    const float noise = std::clamp((18.0f - snr_db) / 10.0f, 0.0f, 1.0f);
    const float limit = 8.0f + 4.0f * noise;
    const auto unit = [](float x) { return std::clamp(x, 0.0f, 1.0f); };

    // 曝光或白平衡改變時，全圖會一起偏向同一顏色。逐色看平均差，避免把它當成局部移動。
    int bias[3]{};
    for (std::size_t j = 0; j < count; ++j)
        for (int p = 0; p < kImageRgbBytes; p += 3)
            for (int c = 0; c < 3; ++c) bias[c] += current[p + c] - history[j][p + c];
    const float shift = std::max({std::abs(bias[0]), std::abs(bias[1]), std::abs(bias[2])}) /
                        static_cast<float>(count * kImagePixels);
    const float strength = unit((16 - shift) / 10);
    if (strength == 0) return false;

    // 用滑動欄和計算 3×3 鄰域。邊界只算實際存在的像素。
    struct Stats {
        int error[kPrevious]{};  // 各舊幀的絕對色差
        int change[3]{};         // 各色相對歷史的有號差
        int drift = 0;           // 舊幀之間的絕對色差
    };
    std::array<Stats, W> columns{};
    const auto update = [&](int y, int sign) {
        for (int x = 0; x < W; ++x) {
            Stats& col = columns[x];
            for (int c = 0; c < 3; ++c) {
                const int p = 3 * (y * W + x) + c;
                for (std::size_t j = 0; j < count; ++j) {
                    const int d = current[p] - history[j][p];
                    col.error[j] += sign * std::abs(d);
                    col.change[c] += sign * d;
                    if (j) col.drift += sign * std::abs(history[j - 1][p] - history[j][p]);
                }
            }
        }
    };
    output.resize(current.size());
    update(0, 1);
    for (int y = 0; y < H; ++y) {
        if (y + 1 < H) update(y + 1, 1);
        if (y >= 2) update(y - 2, -1);
        const int rows = 1 + (y > 0) + (y + 1 < H);
        for (int x = 0; x < W; ++x) {
            const int lo = std::max(0, x - 1), hi = std::min(W, x + 2);
            const int p = 3 * (y * W + x);
            const float area = static_cast<float>((hi - lo) * rows);
            Stats block;
            for (int xx = lo; xx < hi; ++xx) {
                for (std::size_t j = 0; j < count; ++j) block.error[j] += columns[xx].error[j];
                for (int c = 0; c < 3; ++c) block.change[c] += columns[xx].change[c];
                block.drift += columns[xx].drift;
            }

            // 點和鄰域都相近才平滑。若其中一張曾被遮住，另外兩張一致時仍能幫忙還原背景。
            float sum[3]{}, support = 0, worst = 0;
            for (std::size_t j = 0; j < count; ++j) {
                int point = 0, peak = 0;
                for (int c = 0; c < 3; ++c) {
                    const int d = std::abs(current[p + c] - history[j][p + c]);
                    point += d;
                    peak = std::max(peak, d);
                }
                const float patch = block.error[j] / (3 * area);
                // 單點可容許兩倍平均色差，單一色版差異特別大的細點也要保留。
                const float w = unit(1.6f - std::max({patch, point / 6.0f, peak / 3.0f}) / limit);
                for (int c = 0; c < 3; ++c) sum[c] += w * (history[j][p + c] - current[p + c]);
                worst = std::max(worst, patch);
                support += w;
            }
            // 慢移物體在相鄰兩張仍可能很像。鄰域持續往同方向變化、或舊圖彼此不穩時，減少平滑。
            const float change = (std::abs(block.change[0]) + std::abs(block.change[1]) +
                                  std::abs(block.change[2])) / (3 * count * area);
            const float drift = block.drift / (3 * (count - 1) * area);
            const float agreement = std::max(unit(2 - worst / limit), unit((support - 0.8f) * 1.4f));
            const float stable = agreement * unit(1.2f - change / limit) * unit(1.6f - drift / limit);

            // 三張舊圖彼此穩定，當幀整小塊一起改變時，稍微補回合併壓低的對比。
            // 限制每色修正幅度，且中心像素變化方向須和鄰域一致，避免在物體外圍加上光暈。
            float gain = 0;
            if (count == kPrevious) {
                // 色差很大時輪廓已經清楚，繼續加強反而會使剛露出的背景過亮或過暗。
                const float contrast = unit((change - 14) / 22) * unit((108 - change) / 48);
                gain = (0.05f + 0.2f * noise) * contrast * unit((change - 1.5f * drift) / 20);
            }
            for (int c = 0; c < 3; ++c) {
                float correction = stable * sum[c] / (1 + support);
                if (gain > 0) {
                    int center = 0;
                    for (std::size_t j = 0; j < count; ++j) center += current[p + c] - history[j][p + c];
                    const float delta = block.change[c] / (kPrevious * area);
                    if (center * delta > 0)
                        correction += gain * unit((std::abs(center) / static_cast<float>(kPrevious) - 8) / 22) *
                                      std::clamp(delta, -40.0f, 40.0f);
                }
                const float v = current[p + c] + strength * correction;
                output[p + c] = static_cast<std::uint8_t>(std::clamp(v + 0.5f, 0.0f, 255.0f));
            }
        }
    }
    return true;
}

}  // namespace nbtv::motion
