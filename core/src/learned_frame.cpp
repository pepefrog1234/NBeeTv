#include "learned_frame.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <numeric>

#include "callsign.hpp"
#include "frame_map.hpp"
#include "rng.hpp"

namespace nbtv {

namespace {

// header_encode 會把前 88 個 QPSK 格重複一次。合併兩次觀測後，和任一候選碼字的
// 實內積就是依雜訊倒數加權的正規化相關；權重太集中、幾乎無能量的觀測不用。
std::vector<cf> soft_header(std::span<const cf> cells, std::span<const float> noise) {
    constexpr int copy = kHeaderCells / 2;
    std::array<std::complex<double>, copy> sum{};
    double weights = 0, squared_weights = 0, energy = 0;
    for (int i = 0; i < kHeaderCells; ++i) {
        const double w = 1.0 / std::max(noise[i], 1e-9f);
        const std::complex<double> y = cells[i];
        sum[i % copy] += w * y;
        weights += w;
        squared_weights += w * w;
        energy += w * std::norm(y);
    }
    // 權重的等效格數至少 32，且等化後 RMS 至少為單位振幅 QPSK 的 0.4。
    if (!std::isfinite(energy) || weights <= 0 || weights * weights < 32 * squared_weights || energy < 0.16 * weights) return {};
    const double scale = std::sqrt(weights * energy);
    std::vector<cf> soft;
    soft.reserve(copy);
    for (const auto& y : sum) soft.emplace_back(y / scale);
    return soft;
}

bool edge_header_matches(std::span<const cf> soft, const Mode& mode, const FrameHeader& anchor, int group) {
    if (soft.size() != kHeaderCells / 2 || anchor.callsign.empty()) return false;
    FrameHeader expected = anchor;
    expected.sequence = (anchor.sequence & 0xf0) | group;
    auto score = [&](const FrameHeader& h) {
        std::array<cf, kHeaderCells> word;
        header_encode(h, word);
        float total = 0;
        for (std::size_t i = 0; i < soft.size(); ++i)
            total += soft[i].real() * word[i].real() + soft[i].imag() * word[i].imag();
        return total;
    };
    const float match = score(expected);
    if (!(match >= 0.55f)) return false;
    // 相同呼號的鄰近碼字本來就有高度相關；逐一比較圖／組序號、模型標記、組數與相似呼號。
    const float limit = match - 0.065f;
    FrameHeader alt = expected;
    const int groups = hq_group_count(mode, expected);
    for (int seq = 0; seq < 256; ++seq) {
        alt.sequence = seq;
        if (seq != expected.sequence && (seq & 15) < groups && score(alt) >= limit) return false;
    }
    alt = expected;
    for (int tag = 0; tag < 256; ++tag) {
        alt.model_tag = tag;
        if (tag != expected.model_tag && score(alt) >= limit) return false;
    }
    // HQ 的鄰幀也可能是獨立的單組圖，版本、模型和序號會同時改變。
    for (std::uint32_t single_id : {mode.single_group_model_id, mode.alt_single_group_model_id, mode.prev_single_group_model_id}) {
        if (!single_id) continue;
        alt = expected;
        alt.version = mode.single_group_version;
        alt.model_tag = static_cast<int>(single_id & 0xffu);
        for (int picture = 0; picture < 16; ++picture) {
            alt.sequence = picture << 4;
            if (score(alt) >= limit) return false;
        }
    }
    alt = expected;
    if (mode.id == kHqMode.id) {
        for (int version = 0; version <= mode.groups - kMinHqGroups; ++version) {
            alt.version = version;
            if (version != expected.version && hq_group_count(mode, alt) && score(alt) >= limit) return false;
        }
    }
    alt = expected;
    // 48 位元呼號只差一個位元時尤其相似，實際字串不一定只差一個字元。
    const auto packed = encode_callsign(expected.callsign);
    for (int bit = 0; bit < 8 * kCallsignBytes; ++bit) {
        auto changed = packed;
        changed[bit / 8] ^= static_cast<std::uint8_t>(1u << (bit % 8));
        const auto call = decode_callsign(changed);
        if (call && encode_callsign(*call) == changed) {
            alt.callsign = *call;
            if (score(alt) >= limit) return false;
        }
    }
    for (std::size_t i = 0; i < kCallsignMaxChars && i <= expected.callsign.size(); ++i) {
        for (char ch : kCallsignAlphabet) {
            std::string call = expected.callsign;
            if (i == call.size()) call.push_back(ch);
            else call[i] = ch;
            if (normalize_callsign(call) == expected.callsign) continue;
            alt.callsign = std::move(call);
            if (score(alt) >= limit) return false;
        }
    }
    return true;
}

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
    // 標頭與前幾個通道全部放兩端；其餘通道先放中間，再用剩餘兩端格。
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

// 依反交錯後的順序記下標頭與畫面各格的實際載波，略過填充格。
std::vector<std::uint16_t> make_hq_bins(const Mode& mode) {
    if (mode.groups == 1) return {};
    const auto cells = data_cell_positions(mode);
    const auto& order = learned_cell_order(mode);
    std::vector<std::uint16_t> bins(kHeaderCells + mode.group_values() / 2);
    for (std::size_t i = 0; i < bins.size(); ++i) bins[i] = cells[order[i]].bin;
    return bins;
}

// 奇數載波沒有散佈導頻。單音只落在它上面時，兩側導頻仍然乾淨。
// 從同一組畫面估計各載波超出預期的能量，回傳標頭權重是否也受影響。
bool suppress_hq_tones(const Mode& mode, std::span<const cf> cells, std::span<float> noise) {
    const auto& bins = cached_order<make_hq_bins>(mode);
    std::array<double, kLastBin + 1> power{};
    std::array<int, kLastBin + 1> count{}, strong{};
    for (std::size_t i = kHeaderCells; i < bins.size(); ++i) {
        if (noise[i] >= kLostNoise) continue;
        const auto b = bins[i];
        const double ratio = std::norm(cells[i]) / (1.0 + noise[i]);
        power[b] += ratio;
        ++count[b];
        if (ratio > 4.0) ++strong[b];
    }
    for (int b = kFirstBin; b <= kLastBin; ++b) {
        if (count[b]) power[b] /= count[b];
    }
    // 至少四分之一個酬載的符號有異常，避免單次突波使整條載波失去權重。
    std::array<bool, kLastBin + 1> bad{};
    bool any = false;
    for (int b = kFirstBin + 1; b < kLastBin; b += 2) {
        if (4 * strong[b] < mode.payload_symbols || !count[b - 1] || !count[b + 1]) continue;
        if (power[b] > 8.0 && power[b] > 4.0 * std::max(power[b - 1], power[b + 1])) {
            bad[b] = true;
            any = true;
        }
    }
    if (!any) return false;
    bool header_changed = false;
    for (std::size_t i = 0; i < bins.size(); ++i) {
        const auto b = bins[i];
        if (!bad[b] || noise[i] >= kLostNoise) continue;
        noise[i] = static_cast<float>(power[b] * (1.0 + noise[i]) - 1.0);
        if (i < kHeaderCells) header_changed = true;
    }
    return header_changed;
}

}  // namespace

const std::vector<std::uint16_t>& learned_value_order(const Mode& mode) { return cached_order<make_order>(mode); }
const std::vector<std::uint16_t>& learned_cell_order(const Mode& mode) { return cached_order<make_cell_order>(mode); }

bool learned_model_fits(const Mode& mode, const LearnedCodec& codec) {
    const Mode* hq = codec.hq_mode();
    const bool layout_matches = hq ? hq->id == mode.id : mode.groups == 1;
    return layout_matches && codec.value_count() == mode.learned_values && codec.base_width() == mode.learned_width &&
           codec.image_width() == mode.image_width && codec.image_height() == mode.image_height;
}

void LearnedModels::set(std::shared_ptr<const LearnedCodec> model) {
    if (model == nullptr) {
        by_mode_.fill(nullptr);
        single_by_mode_.fill(nullptr);
        for (auto& list : all_by_mode_) list.clear();
        for (auto& list : all_single_by_mode_) list.clear();
        return;
    }
    for (const Mode& mode : kModes) {
        if (!learned_model_fits(mode, *model)) continue;
        const bool single = mode.is_single_group_model(model->model_id());
        auto& slots = single ? single_by_mode_ : by_mode_;
        slots[mode.id] = model;
        auto& list = (single ? all_single_by_mode_ : all_by_mode_)[mode.id];
        bool replaced = false;
        for (auto& existing : list) {
            if (existing->model_id() == model->model_id()) {
                existing = model;
                replaced = true;
                break;
            }
        }
        if (!replaced) list.push_back(model);
    }
}

const LearnedCodec* LearnedModels::find(const Mode& mode, int picture_groups) const {
    if (mode.id < 0 || mode.id >= kModeIdCount) return nullptr;
    if ((mode.single_group_model_id || mode.alt_single_group_model_id) && picture_groups == 1)
        return single_by_mode_[mode.id].get();
    return by_mode_[mode.id].get();
}

const std::vector<std::shared_ptr<const LearnedCodec>>& LearnedModels::candidates(const Mode& mode, int picture_groups) const {
    static const std::vector<std::shared_ptr<const LearnedCodec>> kEmpty;
    if (mode.id < 0 || mode.id >= kModeIdCount) return kEmpty;
    const bool single = (mode.single_group_model_id || mode.alt_single_group_model_id) && picture_groups == 1;
    return (single ? all_single_by_mode_ : all_by_mode_)[mode.id];
}

const LearnedCodec* LearnedModels::find_for_frame(const Mode& mode, const LearnedUnpacked& frame, int picture_groups,
                                                  int fallback_tag, std::uint32_t preferred_model_id) const {
    if (mode.id < 0 || mode.id >= kModeIdCount) return nullptr;
    const bool single = (mode.single_group_model_id || mode.alt_single_group_model_id) && picture_groups == 1;
    const auto& list = (single ? all_single_by_mode_ : all_by_mode_)[mode.id];
    if (frame.header_ok) {
        for (auto it = list.rbegin(); it != list.rend(); ++it) {
            if (learned_model_matches(frame, **it)) return it->get();
        }
        return nullptr;
    }
    if (preferred_model_id != 0) {
        for (auto it = list.rbegin(); it != list.rend(); ++it) {
            if ((*it)->model_id() == preferred_model_id) return it->get();
        }
    }
    if (fallback_tag >= 0) {
        for (auto it = list.rbegin(); it != list.rend(); ++it) {
            if (static_cast<int>((*it)->model_id() & 0xFFu) == fallback_tag) return it->get();
        }
    }
    return find(mode, picture_groups);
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

std::vector<cf> learned_pack_group(const Mode& mode, const FrameHeader& header, std::span<const float> values, nbtv_contact_tag tag) {
    if (static_cast<int>(values.size()) != mode.group_values()) return {};
    std::array<cf, kHeaderCells> encoded;
    header_encode(header, encoded);
    if (tag.id != NBTV_TAG_NONE) add_contact_tag(mode, header, tag, encoded);
    const auto& pos = learned_cell_order(mode);
    std::vector<cf> cells(pos.size());
    for (std::size_t i = 0; i < encoded.size(); ++i) cells[pos[i]] = encoded[i];
    const auto& order = learned_value_order(mode);
    for (std::size_t k = 0; k < values.size(); k += 2)
        cells[pos[kHeaderCells + k / 2]] = cf(values[order[k]], values[order[k + 1]]);
    return cells;
}

LearnedUnpacked learned_unpack(const Mode& mode, std::span<const cf> cells, std::span<const float> noise_var,
                              bool header_list, bool hq_tone_suppression) {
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
    const auto header_cells = std::span<const cf>(plain).first(kHeaderCells);
    const auto header_var = std::span<const float>(var).first(kHeaderCells);
    out.header_ok = header_decode(header_cells, header_var, out.header, header_list ? &mode : nullptr);
    // 保留已通過 CRC 的標頭。畫面一律用修正後的估計，只有標頭受影響且原本失敗才重試。
    if (mode.groups > 1 && hq_tone_suppression) {
        const bool header_changed = suppress_hq_tones(mode, plain, var);
        if (header_changed && !out.header_ok)
            out.header_ok = header_decode(header_cells, header_var, out.header, header_list ? &mode : nullptr);
    }
    if (out.header_ok && out.header.callsign_valid) out.tag = read_contact_tag(mode, out.header, header_cells, header_var);
    if (!out.header_ok) {
        header_soft_llr(header_cells, header_var, out.header_llr);
        out.has_header_llr = true;
        if (mode.groups > 1) out.header_soft = soft_header(header_cells, header_var);
    }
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

void HqPicture::set_mode(const Mode& mode) {
    if (mode_id_ == mode.id) return;
    *this = {};
    mode_id_ = mode.id;
}

bool HqPicture::receive(const Mode& mode, const LearnedUnpacked& frame, std::int64_t start, bool recover_edges, std::int64_t timing_step) {
    set_mode(mode);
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
        const int count = group_count(mode);
        if (on_grid && candidate < count) {
            pending_[static_cast<std::size_t>(candidate)] = {frame.values, frame.noise_var};
            if (recover_edges && slots == 1 && candidate == count - 1 && groups_[candidate].values.empty() &&
                edge_header_matches(frame.header_soft, mode, anchor_, static_cast<int>(candidate))) {
                add(static_cast<int>(candidate), frame.values, frame.noise_var);
                recovered_tail_start_ = start;
                return true;
            }
        }
        // 無錨點、已跨圖或上一張未收齊時，這一幀仍可能是下一張的第 0 組。
        // 只有緊接在後的 CRC 有效第 1 組，才可依其資料驗證這個單一暫存槽。
        if (recover_edges && !frame.header_soft.empty()) {
            before_anchor_ = frame;
            before_start_ = start;
        } else {
            before_anchor_ = {};
            before_start_ = -1;
        }
        return false;
    }
    const auto& h = frame.header;
    const int group = h.sequence & 15;
    const int groups = hq_group_count(mode, h);
    if (!groups || !h.callsign_valid) {
        *this = {};
        return false;
    }
    const bool same = groups > 1 && on_grid && h.callsign == anchor_.callsign && h.model_tag == anchor_.model_tag &&
                      h.version == anchor_.version && (h.sequence >> 4) == (anchor_.sequence >> 4);
    if (same && group - previous == slots) {
        for (int g = previous + 1; g < group; ++g) {
            const auto& p = pending_[g];
            if (!p.values.empty()) add(g, p.values, p.noise);
        }
    } else if (!same || group < previous || (group == previous && slots != 1)) {
        groups_ = {};
        tag_ = {};
        // 不同接收機或重設後可能在同一個取樣位置收到相同的四位圖號。
        static std::atomic<std::uint64_t> next_reception_id{1};
        reception_id_ = next_reception_id.fetch_add(1, std::memory_order_relaxed);
        picture_start_ = start - static_cast<std::int64_t>(group) * period;
    }
    if (recover_edges && group == 1 && groups_[0].values.empty() && before_start_ >= 0 &&
        std::abs((start - before_start_) - period) <= kSymbolSamples && edge_header_matches(before_anchor_.header_soft, mode, h, 0)) {
        add(0, before_anchor_.values, before_anchor_.noise_var);
    }
    before_anchor_ = {};
    before_start_ = -1;
    // 同一時槽若重新定時後得到有效標頭，以該觀測取代先前推定值，不能把一份能量算兩次。
    if (recovered_tail_start_ >= 0 && std::abs(recovered_tail_start_ - start) <= kSymbolSamples &&
        same && group == group_count(mode) - 1) groups_[group] = {};
    recovered_tail_start_ = -1;
    // 收音少了一整段時，兩個有效標頭仍可保留各自的組；中間沒有標頭的組一律不猜。
    pending_ = {};
    add(group, frame.values, frame.noise_var);
    start_ = start + timing_step;
    anchor_ = h;
    if (frame.tag.id != NBTV_TAG_NONE) tag_ = frame.tag;
    return true;
}

int HqPicture::received() const {
    return static_cast<int>(std::count_if(groups_.begin(), groups_.end(), [](const Group& g) { return !g.values.empty(); }));
}

bool HqPicture::expects_more(const Mode& mode, std::int64_t start) const {
    if (mode_id_ != mode.id || anchor_.format != kHqFrameFormat) return false;
    const int count = group_count(mode);
    if (count <= 1) return false;
    const int previous = anchor_.sequence & 15;
    const auto delta = start - start_;
    if (delta <= 0) return false;
    const int period = mode.frame_samples();
    const auto slots = (delta + period / 2) / period;
    return slots >= 1 && slots <= mode.groups &&
           std::abs(delta - slots * period) <= kSymbolSamples &&
           previous + slots < count;
}

float HqPicture::decoder_input(const Mode& mode, float min_snr_db, std::vector<float>& values, std::vector<float>& weight) const {
    values.assign(static_cast<std::size_t>(mode.learned_values), 0);
    weight.assign(values.size(), 0);
    if (mode_id_ != mode.id) return min_snr_db;
    std::vector<float> sorted;
    for (const auto& group : groups_) sorted.insert(sorted.end(), group.noise.begin(), group.noise.end());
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

float hq_single_decoder_input(const Mode& mode, const LearnedUnpacked& frame, float min_snr_db,
                              std::vector<float>& values, std::vector<float>& weight) {
    values.assign(static_cast<std::size_t>(mode.learned_values), 0);
    weight.assign(values.size(), 0);
    if (mode.groups <= 1 || static_cast<int>(frame.values.size()) != mode.group_values() ||
        frame.values.size() != frame.noise_var.size() || frame.noise_var.empty()) {
        return min_snr_db;
    }
    std::vector<float> sorted(frame.noise_var.begin(), frame.noise_var.end());
    auto q = sorted.begin() + static_cast<std::ptrdiff_t>(sorted.size() / 10);
    std::nth_element(sorted.begin(), q, sorted.end());
    const float ref = std::clamp(*q, std::pow(10.0f, -kLearnedMaxSnrDb / 10), std::pow(10.0f, -min_snr_db / 10));
    for (std::size_t i = 0; i < frame.values.size(); ++i) {
        weight[i] = std::min(1.0f, (1 + ref) / (1 + frame.noise_var[i]));
        values[i] = frame.values[i] * weight[i];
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
