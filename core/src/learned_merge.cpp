// 接收端合併最近幾幀：解析權重檔，以及那個小網路的前向計算。
//   - 結構 1：對應 tools/learned/merge.py（96×72 標準畫面的 9×12 單尺度潛在格點）；
//   - 結構 2：對應 tools/learned/fast_hq/fast_hq_merge.py（模式 2 192×144 畫面的 18×24 多尺度金字塔潛在格點）。
#include "learned_merge.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <utility>
#include <vector>

#include "learned_nn.hpp"

namespace nbtv {

using namespace nn;

namespace {

constexpr char kMagic[8] = {'N', 'B', 'T', 'V', 'M', 'R', 'G', '1'};
constexpr std::uint32_t kFormatVersion = 1;
constexpr std::uint32_t kMaxMergeStructure = 2;

constexpr int kGrid1 = kGridH * kGridW;  // 結構 1：9×12 = 108 個位置
constexpr int kGrid2H = 18;              // 結構 2：18×24 = 432 個位置
constexpr int kGrid2W = 24;
constexpr int kGrid2 = kGrid2H * kGrid2W;
constexpr int kPyrReals2 = 1920;         // 模式 2：4@6×8 + 2@9×12 + 2@9×12 + 3@18×24 = 1920
constexpr int kPyrCh2 = 11;              // 對齊到 18×24 細格後的 11 個金字塔通道

constexpr int kPooled = 6;
constexpr int kRuleInputs = 4;
constexpr int kMaxFrames = 16;
constexpr int kMaxLayers = 16;
constexpr int kMaxRuleWidth = 256;
constexpr double kMaxMergeWork = 1.0e10;

inline float squash(float v) { return std::asinh(v / 0.02f) / 4.0f; }

const std::array<int, kPyrCh2 * kGrid2>& spec_b_gather_table() {
    static const std::array<int, kPyrCh2 * kGrid2> table = [] {
        std::array<int, kPyrCh2 * kGrid2> g{};
        auto set_at = [&](int ch, int y, int x, int flat_idx) { g[(ch * kGrid2H + y) * kGrid2W + x] = flat_idx; };
        // 1) 4 ch @ 6×8 (base 0)
        for (int c = 0; c < 4; ++c)
            for (int y = 0; y < kGrid2H; ++y)
                for (int x = 0; x < kGrid2W; ++x) set_at(c, y, x, c * 48 + (y / 3) * 8 + (x / 3));
        // 2) 2 ch @ 9×12 luma (base 192)
        for (int c = 0; c < 2; ++c)
            for (int y = 0; y < kGrid2H; ++y)
                for (int x = 0; x < kGrid2W; ++x) set_at(4 + c, y, x, 192 + c * 108 + (y / 2) * 12 + (x / 2));
        // 3) 2 ch @ 9×12 chroma (base 408)
        for (int c = 0; c < 2; ++c)
            for (int y = 0; y < kGrid2H; ++y)
                for (int x = 0; x < kGrid2W; ++x) set_at(6 + c, y, x, 408 + c * 108 + (y / 2) * 12 + (x / 2));
        // 4) 3 ch @ 18×24 fine luma (base 624)
        for (int c = 0; c < 3; ++c)
            for (int y = 0; y < kGrid2H; ++y)
                for (int x = 0; x < kGrid2W; ++x) set_at(8 + c, y, x, 624 + c * 432 + y * 24 + x);
        return g;
    }();
    return table;
}

}  // namespace

struct LearnedMerge::Impl {
    std::uint32_t id = 0;
    std::uint32_t model_id = 0;
    int structure = 1;
    int latent = 0;  // 結構 1 為通道數（總值數 = latent * 108）；結構 2 為總實數個數 1920
    int frames = 0;
    int width = 0;

    std::vector<Conv> layers;
    Conv last;
    Linear rule1, rule2, rule3;
};

namespace {

bool build(std::span<const std::uint8_t> file, LearnedMerge::Impl& m, std::string& error) {
    std::map<std::string, RawTensor> tensors;
    FileHeader header;
    const auto accept = [](const FileHeader& h, std::string& why) {
        if (h.version != kFormatVersion || h.structure == 0 || h.structure > kMaxMergeStructure) {
            why = "權重檔的格式版本或結構不是這個版本認得的";
            return false;
        }
        return true;
    };
    if (!parse_file(file, kMagic, "不是合併最近幾幀用的權重檔", accept, tensors, header, m.id, error)) return false;
    m.structure = static_cast<int>(header.structure);
    m.latent = static_cast<int>(header.latent);
    m.model_id = header.extra;

    if (m.structure == 1 && header.latent > 1024) {
        error = "權重檔的標頭不合理";
        return false;
    }
    if (m.structure == 2 && m.latent != kPyrReals2) {
        error = "結構 2 的多幀合併權重目前僅支援 1920 個實數的金字塔配置";
        return false;
    }

    const int feat_ch = (m.structure == 2) ? kPyrCh2 : m.latent;
    const auto first = tensors.find("estimator.0.weight");
    if (first == tensors.end() || first->second.dims.size() != 4 || first->second.dims[0] > kMaxWidth) {
        error = "權重檔缺少張量或形狀不符：estimator.0.weight";
        return false;
    }
    m.width = static_cast<int>(first->second.dims[0]);
    const int inputs = static_cast<int>(first->second.dims[1]);
    const int per_frame = 2 * feat_ch + kPooled + 1;
    const int earlier = (inputs - feat_ch) / per_frame;
    if (inputs <= feat_ch || (inputs - feat_ch) % per_frame != 0 || earlier < 1 || earlier >= kMaxFrames) {
        error = "權重檔缺少張量或形狀不符：estimator.0.weight";
        return false;
    }
    m.frames = earlier + 1;

    Builder b{tensors, error};
    bool ok = true;
    int index = 0;
    for (; ok && index < kMaxLayers; ++index) {
        const std::string name = "estimator." + std::to_string(2 * index);
        const auto it = tensors.find(name + ".weight");
        if (it == tensors.end() || it->second.dims.size() != 4) {
            error = "權重檔缺少張量或形狀不符：" + name + ".weight";
            return false;
        }
        if (it->second.dims[2] == 1) {
            ok = index > 0 && b.conv(name, earlier, m.width, 1, 1, 0, m.last);
            break;
        }
        m.layers.emplace_back();
        ok = b.conv(name, m.width, index == 0 ? inputs : m.width, 3, 1, 1, m.layers.back());
    }
    if (ok && index >= kMaxLayers) {
        error = "權重檔的結構不合理";
        return false;
    }
    const auto rule = tensors.find("rule.0.weight");
    if (ok && (rule == tensors.end() || rule->second.dims.size() != 2 || rule->second.dims[0] > kMaxRuleWidth)) {
        error = "權重檔缺少張量或形狀不符：rule.0.weight";
        return false;
    }
    if (ok) {
        const int rule_width = static_cast<int>(rule->second.dims[0]);
        ok = b.linear("rule.0", rule_width, kRuleInputs, m.rule1) && b.linear("rule.2", rule_width, rule_width, m.rule2) &&
             b.linear("rule.4", 1, rule_width, m.rule3);
    }
    if (!ok) return false;
    if (b.used != tensors.size()) {
        error = "權重檔裡有用不到的張量";
        return false;
    }

    const int gh = (m.structure == 2) ? kGrid2H : kGridH;
    const int gw = (m.structure == 2) ? kGrid2W : kGridW;
    const double n_vals = (m.structure == 2) ? static_cast<double>(kPyrReals2) : static_cast<double>(m.latent) * kGrid1;
    ForwardWork work{gh, gw};
    for (const Conv& layer : m.layers) work.conv(layer);
    work.conv(m.last);
    const double rule_width = static_cast<double>(m.rule1.out);
    work.total += n_vals * earlier * (rule_width * kRuleInputs + rule_width * rule_width + rule_width);
    if (work.total > kMaxMergeWork) {
        error = "權重檔的網路太大：合併一次的運算量超過這個版本的上限";
        return false;
    }
    return true;
}

float eval_rule_correction(const LearnedMerge::Impl& m, const Kernels& kernel, const float in[kRuleInputs],
                           std::vector<float>& h1, std::vector<float>& h2) {
    const std::size_t rw = static_cast<std::size_t>(m.rule1.out);
    for (std::size_t o = 0; o < rw; ++o) {
        const float* w = m.rule1.w.data() + o * kRuleInputs;
        h1[o] = m.rule1.b[o] + w[0] * in[0] + w[1] * in[1] + w[2] * in[2] + w[3] * in[3];
    }
    kernel.gelu(h1.data(), rw);
    for (std::size_t o = 0; o < rw; ++o) {
        const float* w = m.rule2.w.data() + o * rw;
        float s = m.rule2.b[o];
        for (std::size_t k = 0; k < rw; ++k) s += w[k] * h1[k];
        h2[o] = s;
    }
    kernel.gelu(h2.data(), rw);
    float correction = m.rule3.b[0];
    for (std::size_t k = 0; k < rw; ++k) correction += m.rule3.w[k] * h2[k];
    return correction;
}

bool merge_structure2(const LearnedMerge::Impl& m, std::span<const float> values, std::span<const float> noise_var,
                      std::span<const LearnedMerge::Earlier> earlier, const std::vector<char>& have,
                      std::span<float> merged_values, std::span<float> merged_noise_var, bool local_motion) {
    const int slots = m.frames - 1;
    const auto& gather = spec_b_gather_table();
    const int per_frame = 2 * kPyrCh2 + kPooled + 1;

    Map feats;
    feats.shape(kGrid2H, kGrid2W, per_frame * slots + kPyrCh2);
    std::array<float, kGrid2> mean_d2{}, mean_noise{}, excess{}, residual{};
    std::array<std::array<bool, kGrid2>, kMaxFrames> local_change{};

    for (int j = 0; j < slots; ++j) {
        if (have[static_cast<std::size_t>(j)] == 0) continue;
        const std::span<const float> yj = earlier[static_cast<std::size_t>(j)].values;
        const std::span<const float> vj = earlier[static_cast<std::size_t>(j)].noise_var;
        const int base = per_frame * j;
        for (int p = 0; p < kGrid2; ++p) {
            float* f = feats.v.data() + static_cast<std::size_t>(p * feats.c + base);
            float sum_d2 = 0.0f, sum_noise = 0.0f, normalized = 0.0f;
            for (int c = 0; c < kPyrCh2; ++c) {
                const auto idx = static_cast<std::size_t>(gather[static_cast<std::size_t>(c * kGrid2 + p)]);
                const float d = values[idx] - yj[idx];
                const float d2 = d * d;
                const float noise = std::max(0.5f * (noise_var[idx] + vj[idx]), 1e-12f);
                const float ratio = d2 / noise;
                f[c] = std::log1p(ratio);
                normalized += ratio;
                f[kPyrCh2 + c] = -std::log10(std::max(vj[idx], 1e-12f)) / 3.0f;
                sum_d2 += d2;
                sum_noise += noise;
            }
            const auto pk = static_cast<std::size_t>(p);
            if (local_motion) {
                residual[pk] = normalized;
                if (p >= kGrid2W && (p % kGrid2W) != 0 &&
                    residual[pk] + residual[pk - 1] + residual[pk - kGrid2W] + residual[pk - kGrid2W - 1] > 8.0f * kPyrCh2) {
                    auto& changed = local_change[static_cast<std::size_t>(j)];
                    changed[pk] = changed[pk - 1] = changed[pk - kGrid2W] = changed[pk - kGrid2W - 1] = true;
                }
            }
            mean_d2[pk] = sum_d2 / static_cast<float>(kPyrCh2);
            mean_noise[pk] = sum_noise / static_cast<float>(kPyrCh2);
            excess[pk] = mean_d2[pk] - mean_noise[pk];
        }

        float excess_all = 0.0f, noise_all = 0.0f;
        for (int p = 0; p < kGrid2; ++p) {
            excess_all += excess[static_cast<std::size_t>(p)];
            noise_all += mean_noise[static_cast<std::size_t>(p)];
        }
        excess_all /= static_cast<float>(kGrid2);
        noise_all /= static_cast<float>(kGrid2);

        for (int y = 0; y < kGrid2H; ++y)
            for (int x = 0; x < kGrid2W; ++x) {
                const auto pk = static_cast<std::size_t>(y * kGrid2W + x);
                float box = 0.0f;
                int count = 0;
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int yy = y + dy, xx = x + dx;
                        if (yy < 0 || yy >= kGrid2H || xx < 0 || xx >= kGrid2W) continue;
                        box += excess[static_cast<std::size_t>(yy * kGrid2W + xx)];
                        ++count;
                    }
                box /= static_cast<float>(count);
                float* f = feats.at(y, x) + base + 2 * kPyrCh2;
                f[0] = std::log10(mean_d2[pk] + 1e-4f);
                f[1] = std::log10(std::max(mean_noise[pk], 1e-12f));
                f[2] = squash(excess[pk]);
                f[3] = squash(box);
                f[4] = squash(excess_all);
                f[5] = std::log10(std::max(noise_all, 1e-12f));
                f[6] = 1.0f;
            }
    }

    for (int p = 0; p < kGrid2; ++p) {
        float* f = feats.v.data() + static_cast<std::size_t>(p * feats.c + per_frame * slots);
        for (int c = 0; c < kPyrCh2; ++c) {
            const auto idx = static_cast<std::size_t>(gather[static_cast<std::size_t>(c * kGrid2 + p)]);
            f[c] = -std::log10(std::max(noise_var[idx], 1e-12f)) / 3.0f;
        }
    }

    Map a, t;
    conv2d(m.layers[0], feats, a);
    gelu_inplace(a.v);
    for (std::size_t i = 1; i < m.layers.size(); ++i) {
        conv2d(m.layers[i], a, t);
        gelu_inplace(t.v);
        std::swap(a, t);
    }
    Map guess;
    conv2d(m.last, a, guess);
    for (float& g : guess.v) g = std::clamp(g, -4.0f, 0.7f);

    std::vector<float> guess_all(static_cast<std::size_t>(slots), 0.0f);
    std::vector<float> damp_18(static_cast<std::size_t>(kGrid2 * slots), 1.0f);
    for (int j = 0; j < slots; ++j) {
        const auto slot = static_cast<std::size_t>(j);
        float sum = 0.0f, peak = -4.0f;
        for (int p = 0; p < kGrid2; ++p) {
            const float g = guess.v[static_cast<std::size_t>(p * slots + j)];
            sum += g;
            peak = std::max(peak, g);
        }
        guess_all[slot] = sum / static_cast<float>(kGrid2);
        if (!local_motion || have[slot] == 0 || (peak - guess_all[slot] < 1.6f)) {
            local_change[slot].fill(false);
        } else {
            for (int p = 0; p < kGrid2; ++p) {
                if (local_change[slot][static_cast<std::size_t>(p)]) {
                    const float g = guess.v[static_cast<std::size_t>(p * slots + j)];
                    damp_18[static_cast<std::size_t>(p * slots + j)] = std::clamp((guess_all[slot] + 1.6f - g) / 0.9f, 0.0f, 1.0f);
                }
            }
        }
    }

    // 保守子區塊池化：6×8 (3×3) 與 9×12 (2×2) 巨集格取最大預估變動與最小局部衰減，防止移動邊緣在色度塊暈色
    const auto pooled_ld_and_damp = [&](std::size_t flat_i, int j, float& ld_out, float& damp_out) {
        if (flat_i < 192) {
            const int cell = static_cast<int>(flat_i % 48);
            const int y0 = (cell / 8) * 3, x0 = (cell % 8) * 3;
            float hi = -10.0f, lo = 1.0f;
            for (int dy = 0; dy < 3; ++dy)
                for (int dx = 0; dx < 3; ++dx) {
                    const std::size_t idx = static_cast<std::size_t>(((y0 + dy) * kGrid2W + (x0 + dx)) * slots + j);
                    hi = std::max(hi, guess.v[idx]);
                    lo = std::min(lo, damp_18[idx]);
                }
            ld_out = hi;
            damp_out = lo;
        } else if (flat_i < 624) {
            const int cell = static_cast<int>((flat_i - 192) % 108);
            const int y0 = (cell / 12) * 2, x0 = (cell % 12) * 2;
            float hi = -10.0f, lo = 1.0f;
            for (int dy = 0; dy < 2; ++dy)
                for (int dx = 0; dx < 2; ++dx) {
                    const std::size_t idx = static_cast<std::size_t>(((y0 + dy) * kGrid2W + (x0 + dx)) * slots + j);
                    hi = std::max(hi, guess.v[idx]);
                    lo = std::min(lo, damp_18[idx]);
                }
            ld_out = hi;
            damp_out = lo;
        } else {
            const int cell = static_cast<int>((flat_i - 624) % kGrid2);
            const std::size_t idx = static_cast<std::size_t>(cell * slots + j);
            ld_out = guess.v[idx];
            damp_out = damp_18[idx];
        }
    };

    const float ln10 = 2.302585092994046f;
    const float log10_8 = 0.9030899869919435f;
    const std::size_t rw = static_cast<std::size_t>(m.rule1.out);
    std::vector<float> h1(rw), h2(rw);
    const Kernels& kernel = kernels();

    for (std::size_t i = 0; i < kPyrReals2; ++i) {
        const float v0 = std::max(noise_var[i], 1e-12f);
        const float w0 = 1.0f / v0;
        const float l0 = std::log10(v0 / 2.0f);
        float total = w0, sum = w0 * values[i], spread = w0;

        for (int j = 0; j < slots; ++j) {
            const auto slot = static_cast<std::size_t>(j);
            if (have[slot] == 0) continue;
            const float vj = std::max(earlier[slot].noise_var[i], 1e-12f);
            const float ls = std::log10(vj / 2.0f);
            float ld = 0.0f, damp = 1.0f;
            pooled_ld_and_damp(i, j, ld, damp);
            const float in[kRuleInputs] = {ld / 2.0f, ls / 2.0f, l0 / 2.0f, guess_all[slot] / 2.0f};
            const float correction = eval_rule_correction(m, kernel, in, h1, h2);
            const float simple = ln10 * (ls - ld - log10_8);
            const float gate = (1.0f / (1.0f + std::exp(-(simple + correction)))) * damp;
            if (!(gate > 0.0f)) continue;
            const float wj = gate / vj;
            total += wj;
            sum += wj * earlier[slot].values[i];
            spread += gate * wj;
        }
        merged_values[i] = sum / total;
        merged_noise_var[i] = spread / (total * total);
    }
    return true;
}

}  // namespace

LearnedMerge::LearnedMerge(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
LearnedMerge::~LearnedMerge() = default;

std::unique_ptr<LearnedMerge> LearnedMerge::load(std::span<const std::uint8_t> file, std::string* error) {
    auto impl = std::make_unique<Impl>();
    std::string why;
    if (!build(file, *impl, why)) {
        if (error != nullptr) *error = why;
        return nullptr;
    }
    return std::unique_ptr<LearnedMerge>(new LearnedMerge(std::move(impl)));
}

std::uint32_t LearnedMerge::merge_id() const { return impl_->id; }
std::uint32_t LearnedMerge::model_id() const { return impl_->model_id; }
int LearnedMerge::value_count() const { return impl_->structure == 2 ? impl_->latent : impl_->latent * kGrid1; }
int LearnedMerge::frames() const { return impl_->frames; }

bool LearnedMerge::merge(std::span<const float> values, std::span<const float> noise_var, std::span<const Earlier> earlier,
                         std::span<float> merged_values, std::span<float> merged_noise_var, bool local_motion) const {
    const Impl& m = *impl_;
    const std::size_t n = static_cast<std::size_t>(value_count());
    if (values.size() != n || noise_var.size() != n || merged_values.size() != n || merged_noise_var.size() != n) return false;
    const int slots = m.frames - 1;

    const auto usable = [n](std::span<const float> v, std::span<const float> s) {
        if (v.size() != n || s.size() != n) return false;
        for (std::size_t i = 0; i < n; ++i)
            if (!std::isfinite(v[i]) || !(s[i] > 0.0f) || !std::isfinite(s[i])) return false;
        return true;
    };
    std::copy(values.begin(), values.end(), merged_values.begin());
    std::copy(noise_var.begin(), noise_var.end(), merged_noise_var.begin());
    if (!usable(values, noise_var)) return true;
    std::vector<char> have(static_cast<std::size_t>(slots), 0);
    bool any = false;
    for (int j = 0; j < slots && j < static_cast<int>(earlier.size()); ++j) {
        have[static_cast<std::size_t>(j)] = usable(earlier[static_cast<std::size_t>(j)].values, earlier[static_cast<std::size_t>(j)].noise_var);
        any = any || have[static_cast<std::size_t>(j)] != 0;
    }
    if (!any) return true;

    if (m.structure == 2) {
        return merge_structure2(m, values, noise_var, earlier, have, merged_values, merged_noise_var, local_motion);
    }

    const int latent = m.latent;
    const int per_frame = 2 * latent + kPooled + 1;
    Map feats;
    feats.shape(kGridH, kGridW, per_frame * slots + latent);
    std::vector<float> mean_d2(kGrid1), mean_noise(kGrid1), excess(kGrid1);
    std::array<std::array<bool, kGrid1>, kMaxFrames> local_change{};
    std::array<float, kGrid1> residual{};
    for (int j = 0; j < slots; ++j) {
        if (have[static_cast<std::size_t>(j)] == 0) continue;
        const std::span<const float> yj = earlier[static_cast<std::size_t>(j)].values;
        const std::span<const float> vj = earlier[static_cast<std::size_t>(j)].noise_var;
        const int base = per_frame * j;
        for (int p = 0; p < kGrid1; ++p) {
            float* f = feats.v.data() + static_cast<std::size_t>(p) * static_cast<std::size_t>(feats.c) + base;
            float sum_d2 = 0.0f, sum_noise = 0.0f, normalized = 0.0f;
            for (int c = 0; c < latent; ++c) {
                const std::size_t i = static_cast<std::size_t>(c) * kGrid1 + static_cast<std::size_t>(p);
                const float d = values[i] - yj[i];
                const float d2 = d * d;
                const float noise = 0.5f * (noise_var[i] + vj[i]);
                const float ratio = d2 / noise;
                f[c] = std::log1p(ratio);
                normalized += ratio;
                f[latent + c] = -std::log10(vj[i]) / 3.0f;
                sum_d2 += d2;
                sum_noise += noise;
            }
            if (local_motion) {
                const auto k = static_cast<std::size_t>(p);
                residual[k] = normalized;
                if (p >= kGridW && p % kGridW != 0 &&
                    residual[k] + residual[k - 1] + residual[k - kGridW] + residual[k - kGridW - 1] > 8 * latent) {
                    auto& changed = local_change[static_cast<std::size_t>(j)];
                    changed[k] = changed[k - 1] = changed[k - kGridW] = changed[k - kGridW - 1] = true;
                }
            }
            mean_d2[static_cast<std::size_t>(p)] = sum_d2 / static_cast<float>(latent);
            mean_noise[static_cast<std::size_t>(p)] = sum_noise / static_cast<float>(latent);
            excess[static_cast<std::size_t>(p)] = mean_d2[static_cast<std::size_t>(p)] - mean_noise[static_cast<std::size_t>(p)];
        }
        float excess_all = 0.0f, noise_all = 0.0f;
        for (int p = 0; p < kGrid1; ++p) {
            excess_all += excess[static_cast<std::size_t>(p)];
            noise_all += mean_noise[static_cast<std::size_t>(p)];
        }
        excess_all /= static_cast<float>(kGrid1);
        noise_all /= static_cast<float>(kGrid1);
        for (int y = 0; y < kGridH; ++y)
            for (int x = 0; x < kGridW; ++x) {
                const int p = y * kGridW + x;
                float box = 0.0f;
                int count = 0;
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int yy = y + dy, xx = x + dx;
                        if (yy < 0 || yy >= kGridH || xx < 0 || xx >= kGridW) continue;
                        box += excess[static_cast<std::size_t>(yy * kGridW + xx)];
                        ++count;
                    }
                box /= static_cast<float>(count);
                float* f = feats.at(y, x) + base + 2 * latent;
                f[0] = std::log10(mean_d2[static_cast<std::size_t>(p)] + 1e-4f);
                f[1] = std::log10(mean_noise[static_cast<std::size_t>(p)]);
                f[2] = squash(excess[static_cast<std::size_t>(p)]);
                f[3] = squash(box);
                f[4] = squash(excess_all);
                f[5] = std::log10(noise_all);
                f[6] = 1.0f;
            }
    }
    for (int p = 0; p < kGrid1; ++p) {
        float* f = feats.v.data() + static_cast<std::size_t>(p) * static_cast<std::size_t>(feats.c) + per_frame * slots;
        for (int c = 0; c < latent; ++c) f[c] = -std::log10(noise_var[static_cast<std::size_t>(c) * kGrid1 + static_cast<std::size_t>(p)]) / 3.0f;
    }

    Map a, t;
    conv2d(m.layers[0], feats, a);
    gelu_inplace(a.v);
    for (std::size_t i = 1; i < m.layers.size(); ++i) {
        conv2d(m.layers[i], a, t);
        gelu_inplace(t.v);
        std::swap(a, t);
    }
    Map guess;
    conv2d(m.last, a, guess);
    for (float& g : guess.v) g = std::clamp(g, -4.0f, 0.7f);
    std::vector<float> guess_all(static_cast<std::size_t>(slots), 0.0f);
    for (int j = 0; j < slots; ++j) {
        float sum = 0.0f, peak = -4.0f;
        for (int p = 0; p < kGrid1; ++p) {
            const float g = guess.v[static_cast<std::size_t>(p * slots + j)];
            sum += g;
            peak = std::max(peak, g);
        }
        const auto slot = static_cast<std::size_t>(j);
        guess_all[slot] = sum / static_cast<float>(kGrid1);
        if (peak - guess_all[slot] < 1.6f) local_change[slot].fill(false);
    }

    const float ln10 = 2.302585092994046f;
    const float log10_8 = 0.9030899869919435f;
    const std::size_t rule_width = static_cast<std::size_t>(m.rule1.out);
    std::vector<float> h1(rule_width), h2(rule_width);
    const Kernels& kernel = kernels();
    for (int c = 0; c < latent; ++c)
        for (int p = 0; p < kGrid1; ++p) {
            const std::size_t i = static_cast<std::size_t>(c) * kGrid1 + static_cast<std::size_t>(p);
            const float w0 = 1.0f / noise_var[i];
            const float l0 = std::log10(noise_var[i] / 2.0f);
            float total = w0, sum = w0 * values[i], spread = w0;
            for (int j = 0; j < slots; ++j) {
                if (have[static_cast<std::size_t>(j)] == 0) continue;
                const float vj = earlier[static_cast<std::size_t>(j)].noise_var[i];
                const float ls = std::log10(vj / 2.0f);
                const float ld = guess.v[static_cast<std::size_t>(p) * static_cast<std::size_t>(slots) + static_cast<std::size_t>(j)];
                const float in[kRuleInputs] = {ld / 2.0f, ls / 2.0f, l0 / 2.0f, guess_all[static_cast<std::size_t>(j)] / 2.0f};
                const float correction = eval_rule_correction(m, kernel, in, h1, h2);
                const float simple = ln10 * (ls - ld - log10_8);
                float gate = 1.0f / (1.0f + std::exp(-(simple + correction)));
                const auto slot = static_cast<std::size_t>(j);
                if (local_change[slot][static_cast<std::size_t>(p)])
                    gate *= std::clamp((guess_all[slot] + 1.6f - ld) / 0.9f, 0.0f, 1.0f);
                if (!(gate > 0.0f)) continue;
                const float wj = gate / vj;
                total += wj;
                sum += wj * earlier[static_cast<std::size_t>(j)].values[i];
                spread += gate * wj;
            }
            merged_values[i] = sum / total;
            merged_noise_var[i] = spread / (total * total);
        }
    return true;
}

}  // namespace nbtv
