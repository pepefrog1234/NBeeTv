#include "motion.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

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
    return dot < 0.5 * weight && (dot < 0.35 * weight || error > 1.12 * n);
}

namespace {

struct Shift {
    int x = 0, y = 0;
};

template <int W, int H>
void grayscale_sized(Picture rgb, std::array<std::uint8_t, W * H>& gray) {
    for (int y = 0; y < H - 1; ++y) {
        for (int x = 0; x < W - 1; ++x) {
            const int p = y * W + x;
            int sum = 0;
            for (int c = 0; c < 6; ++c) sum += rgb[3 * p + c] + rgb[3 * (p + W) + c];
            gray[static_cast<std::size_t>(p)] = static_cast<std::uint8_t>((sum + 6) / 12);
        }
    }
}

template <int W, int H, int kRange>
bool estimate_sized(const std::array<std::uint8_t, W * H>& current, const std::array<std::uint8_t, W * H>& previous,
                    Shift center, Shift& shift) {
    static_assert(2 * kRange * kPrevious + 2 <= std::min(W, H));
    const int radius = kRange + std::max(std::abs(center.x), std::abs(center.y));
    const auto cost = [&](int dx, int dy) {
        int sum = 0;
        for (int y = radius; y < H - 1 - radius; y += 2) {
            const int p = y * W;
            for (int x = radius; x < W - 1 - radius; x += 2)
                sum += std::abs(current[static_cast<std::size_t>(p + x)] - previous[static_cast<std::size_t>(p + x + dy * W + dx)]);
        }
        return sum;
    };
    const int stationary = cost(0, 0);
    constexpr int side = 2 * kRange + 1;
    std::array<int, side * side> costs;
    int best = stationary;
    for (int y = 0; y < side; ++y) {
        for (int x = 0; x < side; ++x) {
            const Shift d{center.x + x - kRange, center.y + y - kRange};
            const int candidate = cost(d.x, d.y);
            costs[static_cast<std::size_t>(y * side + x)] = candidate;
            if (candidate < best) {
                best = candidate;
                shift = d;
            }
        }
    }
    const int samples = (W / 2 - radius) * (H / 2 - radius);
    if (best >= 28 * samples || best * 10 >= stationary * 9) return false;
    for (int y = 0; y < side; ++y) {
        for (int x = 0; x < side; ++x) {
            if (std::abs(center.x + x - kRange - shift.x) <= 1 && std::abs(center.y + y - kRange - shift.y) <= 1) continue;
            if (costs[static_cast<std::size_t>(y * side + x)] * 100 <= best * 103) return false;
        }
    }
    return true;
}

template <int W, int H>
void local_weights_sized(Picture current, Picture previous, Shift shift, std::vector<std::uint8_t>& weights) {
    weights.assign(static_cast<std::size_t>(W * H), 0);
    const int left = std::max(0, -shift.x), right = std::min(W, W - shift.x);
    const int top = std::max(0, -shift.y), bottom = std::min(H, H - shift.y);
    const int offset = 3 * (shift.y * W + shift.x);
    int total = 0;
    for (int y = top; y < bottom; ++y)
        for (int p = 3 * (y * W + left); p < 3 * (y * W + right); ++p)
            total += std::abs(current[static_cast<std::size_t>(p)] - previous[static_cast<std::size_t>(p + offset)]);
    const float mean = static_cast<float>(total) / static_cast<float>(3 * (right - left) * (bottom - top));
    const float limit = std::min(28.0f, 2.0f + 1.5f * mean);

    const int max_error = static_cast<int>(3 * std::min(90.0f, 50.0f + 2 * mean));
    constexpr int radius = 3 * (W / kImageWidth);
    std::array<std::array<int, 4>, W> columns{};
    const auto update = [&](int y, int sign) {
        for (int x = left; x < right; ++x) {
            const int p = 3 * (y * W + x);
            for (int c = 0; c < 3; ++c) {
                const int d = current[static_cast<std::size_t>(p + c)] - previous[static_cast<std::size_t>(p + offset + c)];
                columns[static_cast<std::size_t>(x)][static_cast<std::size_t>(c)] += sign * d;
                columns[static_cast<std::size_t>(x)][3] += sign * std::abs(d);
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
                for (int c = 0; c < 4; ++c) sum[static_cast<std::size_t>(c)] += columns[static_cast<std::size_t>(u)][static_cast<std::size_t>(c)];
            const int p = 3 * (y * W + x);
            int error = 0, pixel = 0;
            for (int c = 0; c < 3; ++c) {
                error += std::abs(sum[static_cast<std::size_t>(c)]);
                pixel += std::abs(current[static_cast<std::size_t>(p + c)] - previous[static_cast<std::size_t>(p + offset + c)]);
            }
            const int count = rows * (hi - lo);
            const int outlier = std::clamp(3 * sum[3] / count, 150, max_error);
            const float ratio = static_cast<float>(error) / (3.0f * static_cast<float>(count) * limit);
            const float trust = pixel > outlier ? 0.0f : std::clamp(1.5f - ratio, 0.0f, 1.0f);
            weights[static_cast<std::size_t>(y * W + x)] = static_cast<std::uint8_t>(255 * trust + 0.5f);
        }
    }
}

template <int W, int H, int kRange>
bool compensate_sized(Picture current, std::span<const Picture> history, std::vector<std::uint8_t>& output, bool local_motion) {
    if (history.empty() || history.front().size() != current.size()) return false;
    std::array<std::uint8_t, W * H> now{}, past{};
    grayscale_sized<W, H>(current, now);
    std::array<Shift, kPrevious> shifts{};
    std::size_t count = 0;
    for (; count < std::min(shifts.size(), history.size()); ++count) {
        if (history[count].size() != current.size()) break;
        grayscale_sized<W, H>(history[count], past);
        const Shift center = count ? shifts[count - 1] : Shift{};
        if (!estimate_sized<W, H, kRange>(now, past, center, shifts[count])) break;
    }
    if (!count) return false;

    std::array<std::vector<std::uint8_t>, kPrevious> weights;
    if (local_motion)
        for (std::size_t j = 0; j < count; ++j) local_weights_sized<W, H>(current, history[j], shifts[j], weights[j]);

    output.resize(current.size());
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const int p = 3 * (y * W + x);
            int sum[3] = {255 * current[static_cast<std::size_t>(p)], 255 * current[static_cast<std::size_t>(p + 1)],
                          255 * current[static_cast<std::size_t>(p + 2)]};
            int n = 255;
            for (std::size_t j = 0; j < count; ++j) {
                const int u = x + shifts[j].x, v = y + shifts[j].y;
                if (u < 0 || u >= W || v < 0 || v >= H) continue;
                const auto* a = history[j].data() + 3 * (v * W + u);
                int weight = 255;
                if (local_motion) {
                    weight = weights[j][static_cast<std::size_t>(y * W + x)];
                } else if (std::abs(current[static_cast<std::size_t>(p)] - a[0]) +
                               std::abs(current[static_cast<std::size_t>(p + 1)] - a[1]) +
                               std::abs(current[static_cast<std::size_t>(p + 2)] - a[2]) > 150) {
                    continue;
                }
                for (int c = 0; c < 3; ++c) sum[c] += weight * a[c];
                n += weight;
            }
            for (int c = 0; c < 3; ++c) output[static_cast<std::size_t>(p + c)] = static_cast<std::uint8_t>((sum[c] + n / 2) / n);
        }
    }
    return true;
}

template <int W, int H>
bool stabilize_sized(Picture current, std::span<const Picture> history, float snr_db, std::vector<std::uint8_t>& output) {
    constexpr int kPixels = W * H;
    constexpr int kRgbBytes = kPixels * 3;
    if (!std::isfinite(snr_db)) return false;
    std::size_t count = 0;
    while (count < std::min(history.size(), static_cast<std::size_t>(kPrevious)) &&
           history[count].size() == current.size()) ++count;
    if (count < 2) return false;

    const float noise = std::clamp((18.0f - snr_db) / 10.0f, 0.0f, 1.0f);
    const float limit = 8.0f + 4.0f * noise;
    const auto unit = [](float x) { return std::clamp(x, 0.0f, 1.0f); };

    int bias[3]{};
    for (std::size_t j = 0; j < count; ++j)
        for (int p = 0; p < kRgbBytes; p += 3)
            for (int c = 0; c < 3; ++c)
                bias[c] += current[static_cast<std::size_t>(p + c)] - history[j][static_cast<std::size_t>(p + c)];
    const float shift = std::max({std::abs(bias[0]), std::abs(bias[1]), std::abs(bias[2])}) /
                        static_cast<float>(count * kPixels);
    const float strength = unit((16 - shift) / 10);
    if (strength == 0) return false;

    struct Stats {
        int error[kPrevious]{};
        int change[3]{};
        int drift = 0;
    };
    std::array<Stats, W> columns{};
    const auto update = [&](int y, int sign) {
        for (int x = 0; x < W; ++x) {
            Stats& col = columns[static_cast<std::size_t>(x)];
            for (int c = 0; c < 3; ++c) {
                const auto p = static_cast<std::size_t>(3 * (y * W + x) + c);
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
            const auto p = static_cast<std::size_t>(3 * (y * W + x));
            const float area = static_cast<float>((hi - lo) * rows);
            Stats block;
            for (int xx = lo; xx < hi; ++xx) {
                for (std::size_t j = 0; j < count; ++j) block.error[j] += columns[static_cast<std::size_t>(xx)].error[j];
                for (int c = 0; c < 3; ++c) block.change[c] += columns[static_cast<std::size_t>(xx)].change[c];
                block.drift += columns[static_cast<std::size_t>(xx)].drift;
            }

            float sum[3]{}, support = 0, worst = 0;
            for (std::size_t j = 0; j < count; ++j) {
                int point = 0, peak = 0;
                for (std::size_t c = 0; c < 3; ++c) {
                    const int d = std::abs(current[p + c] - history[j][p + c]);
                    point += d;
                    peak = std::max(peak, d);
                }
                const float patch = static_cast<float>(block.error[j]) / (3.0f * area);
                const float w = unit(1.6f - std::max({patch, point / 6.0f, peak / 3.0f}) / limit);
                for (std::size_t c = 0; c < 3; ++c) sum[c] += w * static_cast<float>(history[j][p + c] - current[p + c]);
                worst = std::max(worst, patch);
                support += w;
            }
            const float change = static_cast<float>(std::abs(block.change[0]) + std::abs(block.change[1]) +
                                                    std::abs(block.change[2])) / (3.0f * static_cast<float>(count) * area);
            const float drift = static_cast<float>(block.drift) / (3.0f * static_cast<float>(count - 1) * area);
            const float agreement = std::max(unit(2 - worst / limit), unit((support - 0.8f) * 1.4f));
            const float stable = agreement * unit(1.2f - change / limit) * unit(1.6f - drift / limit);

            float gain = 0;
            if (count == kPrevious) {
                const float contrast = unit((change - 14) / 22) * unit((108 - change) / 48);
                gain = (0.05f + 0.2f * noise) * contrast * unit((change - 1.5f * drift) / 20);
            }
            for (std::size_t c = 0; c < 3; ++c) {
                float correction = stable * sum[c] / (1 + support);
                if (gain > 0) {
                    int center = 0;
                    for (std::size_t j = 0; j < count; ++j) center += current[p + c] - history[j][p + c];
                    const float delta = static_cast<float>(block.change[c]) / (static_cast<float>(kPrevious) * area);
                    if (static_cast<float>(center) * delta > 0)
                        correction += gain * unit((std::abs(center) / static_cast<float>(kPrevious) - 8) / 22) *
                                      std::clamp(delta, -40.0f, 40.0f);
                }
                const float v = static_cast<float>(current[p + c]) + strength * correction;
                output[p + c] = static_cast<std::uint8_t>(std::clamp(v + 0.5f, 0.0f, 255.0f));
            }
        }
    }
    return true;
}

}  // namespace

bool compensate(Picture current, std::span<const Picture> history, std::vector<std::uint8_t>& output, bool local_motion) {
    if (current.size() == kImageRgbBytes) return compensate_sized<96, 72, 5>(current, history, output, local_motion);
    if (current.size() == 192 * 144 * 3) return compensate_sized<192, 144, 10>(current, history, output, local_motion);
    return false;
}

bool stabilize(Picture current, std::span<const Picture> history, float snr_db, std::vector<std::uint8_t>& output) {
    if (current.size() == kImageRgbBytes) return stabilize_sized<96, 72>(current, history, snr_db, output);
    if (current.size() == 192 * 144 * 3) return stabilize_sized<192, 144>(current, history, snr_db, output);
    return false;
}

}  // namespace nbtv::motion
