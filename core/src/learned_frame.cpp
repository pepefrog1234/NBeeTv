#include "learned_frame.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <numeric>

#include "frame_map.hpp"
#include "rng.hpp"

namespace nbtv {

namespace {

// 0..n−1 的亂數排列：Fisher–Yates 洗牌，亂數是核心自己的 Rng（各平台算出來的相同）。種子是 "LRN1"。
void shuffle(std::span<std::uint16_t> order, Rng& rng) {
    for (std::uint32_t k = static_cast<std::uint32_t>(order.size()); k > 1; --k)
        std::swap(order[k - 1], order[rng.below(k)]);
}

std::vector<std::uint16_t> make_order(const Mode& mode) {
    std::vector<std::uint16_t> order(static_cast<std::size_t>(mode.group_values()));
    std::iota(order.begin(), order.end(), std::uint16_t{0});
    Rng rng(0x4C524E31ULL);
    const auto clean = static_cast<std::size_t>(mode.clean_channels * (mode.image_width / 8) * (mode.image_height / 8));
    auto indices = std::span<std::uint16_t>(order);
    shuffle(indices.first(clean), rng);
    shuffle(indices.subspan(clean), rng);
    return order;
}

std::vector<std::uint16_t> make_cell_order(const Mode& mode) {
    std::vector<std::uint16_t> order(static_cast<std::size_t>(mode.data_cells()));
    for (int i = 0; i < mode.data_cells(); ++i) order[i] = static_cast<std::uint16_t>(mode.interleaved_position(i));
    if (mode.groups == 1) return order;

    const auto pos = data_cell_positions(mode);
    std::vector<std::uint16_t> edge, middle;
    for (auto i : order) {
        const int bin = pos[i].bin;
        (bin < 16 || bin >= 48 ? edge : middle).push_back(i);
    }
    const int clean_cells = mode.clean_channels * (mode.image_width / 8) * (mode.image_height / 8) / 2;
    // 176 標頭＋972 格兩端類；中間類用 2667 格中間載波＋249 格兩端載波，最末三格留空。
    auto split = edge.begin() + kHeaderCells + clean_cells;
    order.assign(edge.begin(), split);
    order.insert(order.end(), middle.begin(), middle.end());
    order.insert(order.end(), split, edge.end());
    return order;
}

template<auto MakeOrder>
const std::vector<std::uint16_t>& cached_order(const Mode& mode) {
    static const std::array<std::vector<std::uint16_t>, kModes.size()> tables = [] {
        std::array<std::vector<std::uint16_t>, kModes.size()> t;
        for (std::size_t i = 0; i < kModes.size(); ++i) t[i] = MakeOrder(kModes[i]);
        return t;
    }();
    for (std::size_t i = 0; i < kModes.size(); ++i) {
        if (kModes[i].id == mode.id) return tables[i];
    }
    assert(false && "不是模式表裡的模式");
    return tables[0];
}

}  // namespace

const std::vector<std::uint16_t>& learned_value_order(const Mode& mode) { return cached_order<make_order>(mode); }
const std::vector<std::uint16_t>& learned_cell_order(const Mode& mode) { return cached_order<make_cell_order>(mode); }

bool learned_model_fits(const Mode& mode, const LearnedCodec& codec) {
    return codec.is_hq() == (mode.groups > 1) && codec.value_count() == mode.learned_values && codec.base_width() == mode.learned_width &&
           codec.image_width() == mode.image_width && codec.image_height() == mode.image_height;
}

void LearnedModels::set(std::shared_ptr<const LearnedCodec> model) {
    if (model == nullptr) {
        models_.clear();
        return;
    }
    for (std::shared_ptr<const LearnedCodec>& held : models_) {
        if (held->is_hq() == model->is_hq() && held->value_count() == model->value_count() && held->base_width() == model->base_width() &&
            held->image_width() == model->image_width() && held->image_height() == model->image_height()) {
            held = std::move(model);
            return;
        }
    }
    models_.push_back(std::move(model));
}

const LearnedCodec* LearnedModels::find(const Mode& mode) const {
    for (const std::shared_ptr<const LearnedCodec>& held : models_) {
        if (learned_model_fits(mode, *held)) return held.get();
    }
    return nullptr;
}

std::vector<cf> learned_encode(const Mode& mode, const LearnedCodec& codec, const FrameHeader& header,
                               std::span<const std::uint8_t> rgb, std::vector<float>* values) {
    if (mode.groups != 1 || !learned_model_fits(mode, codec)) return {};
    std::vector<float> v(static_cast<std::size_t>(mode.learned_values));
    if (!codec.encode(rgb, v)) return {};

    FrameHeader h = header;
    h.format = kLearnedFrameFormat;
    h.model_tag = static_cast<int>(codec.model_id() & 0xFFu);
    auto cells = learned_pack_group(mode, h, v);
    if (values != nullptr) *values = std::move(v);
    return cells;
}

std::vector<cf> learned_pack_group(const Mode& mode, const FrameHeader& header, std::span<const float> values) {
    if (static_cast<int>(values.size()) != mode.group_values()) return {};
    std::array<cf, kHeaderCells> encoded;
    header_encode(header, encoded);
    const auto& pos = learned_cell_order(mode);
    std::vector<cf> cells(pos.size());
    for (std::size_t i = 0; i < encoded.size(); ++i) cells[pos[i]] = encoded[i];
    const auto& order = learned_value_order(mode);
    for (std::size_t k = 0; k < values.size(); k += 2)
        cells[pos[kHeaderCells + k / 2]] = cf(values[order[k]], values[order[k + 1]]);
    return cells;
}

LearnedUnpacked learned_unpack(const Mode& mode, std::span<const cf> cells, std::span<const float> noise_var) {
    assert(static_cast<int>(cells.size()) == mode.data_cells() && noise_var.size() == cells.size());

    std::vector<cf> plain(cells.size());
    std::vector<float> var(cells.size());
    const auto& positions = learned_cell_order(mode);
    for (int i = 0; i < mode.data_cells(); ++i) {
        const std::size_t pos = positions[i];
        plain[static_cast<std::size_t>(i)] = cells[pos];
        var[static_cast<std::size_t>(i)] = std::max(noise_var[pos], 1e-12f);
    }

    LearnedUnpacked out;
    out.header_ok = header_decode(std::span<const cf>(plain.data(), static_cast<std::size_t>(kHeaderCells)),
                                  std::span<const float>(var.data(), static_cast<std::size_t>(kHeaderCells)), out.header);
    const std::size_t n = static_cast<std::size_t>(mode.group_values());
    out.values.resize(n);
    out.noise_var.resize(n);
    const std::vector<std::uint16_t>& order = learned_value_order(mode);
    for (std::size_t k = 0; k < n; ++k) {
        const std::size_t cell = static_cast<std::size_t>(kHeaderCells) + k / 2;
        out.values[order[k]] = (k % 2 == 0) ? plain[cell].real() : plain[cell].imag();
        out.noise_var[order[k]] = var[cell];
    }
    return out;
}

bool learned_model_matches(const LearnedUnpacked& frame, const LearnedCodec& codec) {
    if (!frame.header_ok) return true;
    return frame.header.format == (codec.is_hq() ? kHqFrameFormat : kLearnedFrameFormat) &&
           frame.header.model_tag == static_cast<int>(codec.model_id() & 0xFFu);
}

void HqPicture::add(int group, std::span<const float> values, std::span<const float> noise) {
    Group& saved = groups_[group];
    if (saved.values.empty()) {
        saved.values.assign(values.begin(), values.end());
        saved.noise.assign(noise.begin(), noise.end());
        return;
    }
    // 同一組在兩個不同時間收到，依精確度（1/雜訊變異數）加權；只計為一組。
    for (std::size_t i = 0; i < values.size(); ++i) {
        const double a = std::max(saved.noise[i], 1e-12f), b = std::max(noise[i], 1e-12f);
        saved.values[i] = static_cast<float>((b * saved.values[i] + a * values[i]) / (a + b));
        saved.noise[i] = static_cast<float>(a * b / (a + b));
    }
}

bool HqPicture::receive(const Mode& mode, const LearnedUnpacked& frame, std::int64_t start) {
    if (static_cast<int>(frame.values.size()) != mode.group_values() || frame.values.size() != frame.noise_var.size()) return false;
    const bool anchored = anchor_.format == kHqFrameFormat;
    const int previous = anchor_.sequence & 15;
    // 推算組號只容許整數幀距；一個符號的誤差留給時脈漂移及重新捕獲的定時修正。
    const auto delta = start - start_;
    if (anchored && delta <= 0) return false;
    const int period = mode.frame_samples();
    const auto slots = (delta + period / 2) / period;
    const bool on_grid = anchored && slots >= 1 && slots <= mode.groups && std::abs(delta - slots * period) <= kSymbolSamples;

    if (!frame.header_ok) {
        const auto candidate = previous + slots;
        if (on_grid && candidate < hq_group_count(anchor_))
            pending_[static_cast<std::size_t>(candidate)] = {frame.values, frame.noise_var};
        return false;
    }
    const auto& h = frame.header;
    const int group = h.sequence & 15;
    if (!hq_group_count(h) || !h.callsign_valid) {
        *this = {};
        return false;
    }
    const bool same = on_grid && h.callsign == anchor_.callsign && h.model_tag == anchor_.model_tag &&
                      h.version == anchor_.version && (h.sequence >> 4) == (anchor_.sequence >> 4);
    if (same && group - previous == slots) {
        for (int g = previous + 1; g < group; ++g) {
            const auto& p = pending_[g];
            if (!p.values.empty()) add(g, p.values, p.noise);
        }
    } else if (!same || group < previous || (group == previous && slots != 1)) {
        groups_ = {};
    }
    // 收音少了一整段時，兩個有效標頭仍可保留各自的組；中間沒有標頭的組一律不猜。
    pending_ = {};
    add(group, frame.values, frame.noise_var);
    start_ = start;
    anchor_ = h;
    return true;
}

int HqPicture::received() const {
    return static_cast<int>(std::count_if(groups_.begin(), groups_.end(), [](const Group& g) { return !g.values.empty(); }));
}

float HqPicture::decoder_input(const Mode& mode, float min_snr_db, std::vector<float>& values, std::vector<float>& weight) const {
    std::vector<float> sorted;
    for (const auto& group : groups_) sorted.insert(sorted.end(), group.noise.begin(), group.noise.end());
    values.assign(static_cast<std::size_t>(mode.learned_values), 0);
    weight.assign(values.size(), 0);
    if (sorted.empty()) return min_snr_db;
    auto q = sorted.begin() + static_cast<std::ptrdiff_t>(sorted.size() / 10);
    std::nth_element(sorted.begin(), q, sorted.end());
    const float ref = std::clamp(*q, std::pow(10.0f, -kLearnedMaxSnrDb / 10), std::pow(10.0f, -min_snr_db / 10));
    for (std::size_t g = 0; g < groups_.size(); ++g) {
        const Group& data = groups_[g];
        const std::size_t offset = g * static_cast<std::size_t>(mode.group_values());
        for (std::size_t i = 0; i < data.values.size(); ++i) {
            weight[offset + i] = std::min(1.0f, (1 + ref) / (1 + data.noise[i]));
            values[offset + i] = data.values[i] * weight[offset + i];
        }
    }
    return -10.0f * std::log10(ref);
}

float learned_picture(const LearnedCodec& codec, const LearnedUnpacked& frame, const LearnedRxOptions& options,
                      std::span<std::uint8_t> rgb) {
    const std::size_t n = frame.values.size();
    std::vector<float> v = frame.values;
    std::vector<float> weight(n, 1.0f);  // 各個值的可靠程度

    // 參考的雜訊變異數：解碼器會被告知「每個格點的雜訊都是這麼大」
    double ref = 0.0;
    if (n > 0 && options.median_snr) {
        std::vector<float> sorted = frame.noise_var;
        std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(n / 2), sorted.end());
        ref = sorted[n / 2];
    } else if (n > 0) {
        for (float s : frame.noise_var) ref += s;
        ref /= static_cast<double>(n);
    }
    // 參考值不低於解碼器認得的最高訊雜比對應的雜訊（和訓練時的 reference_noise 相同）
    ref = std::max(ref, std::pow(10.0, -static_cast<double>(kLearnedMaxSnrDb) / 10.0));
    // 解碼器認得的最低訊雜比對應的雜訊變異數。比它還吵的時候參考值停在這裡，下面的壓小會接手。
    if (options.floor) ref = std::min(ref, std::pow(10.0, -static_cast<double>(codec.min_snr_db()) / 10.0));

    if (options.attenuate) {
        // 每個實數的訊號變異數是 1/2、雜訊變異數是 σ²/2，最小均方誤差的權重是 1/(1+σ²)。
        // 雜訊等於參考值的格點解碼器自己會處理，所以只把更差的格點壓到相對於參考值的權重；
        // 比參考值好的格點不動（放大它會讓訊號的幅度不對）。
        // 壓了多少也交給解碼器（結構 2 的模型會用）：它知道哪些值不可信，就不會把被壓成接近 0 的值當真。
        for (std::size_t i = 0; i < n; ++i) {
            const double s = frame.noise_var[i];
            if (s > ref) {
                weight[i] = static_cast<float>((1.0 + ref) / (1.0 + s));
                v[i] *= weight[i];
            }
        }
    }

    const float snr_db = static_cast<float>(-10.0 * std::log10(ref));
    codec.decode(v, weight, snr_db, rgb);
    return snr_db;
}

}  // namespace nbtv
