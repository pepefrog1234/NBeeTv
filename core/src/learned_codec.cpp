// 學習式影像編碼的推論：
//   - 結構 1、2：對應 tools/learned/model.py 的 JSCC；
//   - 結構 3：對應 tools/learned/fast_hq/fast_hq_model.py 的 FastHQJSCC（見 fast_hq_nn.hpp）。
#include "learned_codec.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <map>
#include <utility>
#include <vector>

#include "bits.hpp"
#include "fast_hq_nn.hpp"
#include "learned_nn.hpp"
#include "modes.hpp"
#include "types.hpp"

namespace nbtv {

using namespace nn;

namespace {

constexpr char kMagic[8] = {'N', 'B', 'T', 'V', 'L', 'R', 'N', '1'};
constexpr std::uint32_t kFormatVersion = 1;
// 結構編號：1 的解碼器只吃訊雜比；2 的另外吃各個值的可靠程度；3 是多尺度 4:2:0 金字塔與混合全域注意力架構（FastHQJSCC）；
// 4 是四相位正交子空間漸進補細節架構（FastHQSubspaceJSCC）。
constexpr std::uint32_t kMaxArchitecture = 4;

constexpr int kStages = 3;
constexpr int kBlocksPerStage = 2;
constexpr int kSnrFeatures = 64;

float normalization_scale(std::span<const float> values) {
    double power = 0.0;
    for (float v : values) power += static_cast<double>(v) * static_cast<double>(v);
    power /= static_cast<double>(values.size());
    return static_cast<float>(std::sqrt(0.5 / (power + 1e-9)));
}

struct LegacyScratch {
    Map x, z, a, t1, t2;
};

}  // namespace

// ---------------------------------------------------------------- 模型

struct LearnedCodec::Impl {
    std::uint32_t id = 0;
    int latent = 0;
    int architecture = 1;
    int widths[kStages + 1] = {};  // 解析度每減半一次的通道數（結構 3 取前四級 48/96/192/384）
    int image_w = kImageWidth;
    int image_h = kImageHeight;
    int grid_w() const { return image_w / 8; }
    int grid_h() const { return image_h / 8; }

    // 結構 1、2 的層
    Conv enc_stem;
    Conv enc_down[kStages];
    Block enc_block[kStages][kBlocksPerStage];
    Conv enc_head;

    Linear snr1, snr2;
    Conv dec_inp;
    Block dec_block[kStages][kBlocksPerStage];
    Linear dec_film[kStages][kBlocksPerStage];
    Conv dec_up[kStages];
    Block dec_tail[kBlocksPerStage];
    Conv dec_out;

    // 結構 3 的模型（預排 FP16 常駐）
    std::unique_ptr<FastHQModel> fast_hq;
};

namespace {

double work_to_encode(const LearnedCodec::Impl& m) {
    if (m.architecture >= 3 && m.fast_hq != nullptr) return m.fast_hq->enc_work;
    ForwardWork work{m.image_h, m.image_w};
    work.conv(m.enc_stem);
    for (int s = 0; s < kStages; ++s) {
        work.conv(m.enc_down[s]);
        for (int j = 0; j < kBlocksPerStage; ++j) work.block(m.enc_block[s][j]);
    }
    work.conv(m.enc_head);
    return work.total;
}

double work_to_decode(const LearnedCodec::Impl& m) {
    if (m.architecture >= 3 && m.fast_hq != nullptr) return m.fast_hq->dec_work;
    ForwardWork work{m.grid_h(), m.grid_w()};
    work.conv(m.dec_inp);
    for (int s = 0; s < kStages; ++s) {
        for (int j = 0; j < kBlocksPerStage; ++j) work.block(m.dec_block[s][j]);
        work.conv(m.dec_up[s]);
        work.shuffle2();
    }
    for (int j = 0; j < kBlocksPerStage; ++j) work.block(m.dec_tail[j]);
    work.conv(m.dec_out);
    return work.total;
}

bool build(std::span<const std::uint8_t> file, LearnedCodec::Impl& m, std::string& error) {
    const auto accept = [](const FileHeader& h, std::string& why) {
        if (h.version != kFormatVersion || h.structure == 0 || h.structure > kMaxArchitecture) {
            why = "權重檔的格式版本或模型結構不是這個版本認得的";
            return false;
        }
        return true;
    };

    // 先以零複製切片讀標頭與驗證 CRC-32；若為結構 3，直接串流打包成預排 FP16，免去 250+ MB 單精度展開峰值
    std::map<std::string, RawTensorSlice> slices;
    FileHeader header;
    if (!parse_file_slices(file, kMagic, "不是學習式編碼的權重檔", accept, slices, header, m.id, error)) return false;

    m.latent = static_cast<int>(header.latent);
    m.architecture = static_cast<int>(header.structure);

    if (m.architecture >= 3) {
        m.fast_hq = std::make_unique<FastHQModel>();
        if (!build_fast_hq(slices, header, *m.fast_hq, error)) return false;
        m.image_w = m.fast_hq->image_w;
        m.image_h = m.fast_hq->image_h;
        for (int i = 0; i <= kStages; ++i) m.widths[i] = m.fast_hq->widths[i];
        return true;
    }

    // 結構 1、2：單尺度模型，標頭 latent 上限維持 1024
    if (header.latent > 1024) {
        error = "權重檔的標頭不合理";
        return false;
    }
    std::map<std::string, RawTensor> tensors;
    for (auto& [name, s] : slices) {
        RawTensor t;
        t.dims = std::move(s.dims);
        t.data.resize(s.count);
        if (s.dtype == 1) {
            for (std::size_t i = 0; i < s.count; ++i) t.data[i] = half_to_float(le16(s.bytes + 2 * i));
        } else {
            for (std::size_t i = 0; i < s.count; ++i) {
                const std::uint32_t bits = le32(s.bytes + 4 * i);
                std::memcpy(&t.data[i], &bits, sizeof(float));
            }
        }
        tensors.emplace(name, std::move(t));
    }
    slices.clear();

    if (header.extra != 0) {
        const std::uint32_t w = header.extra >> 16, h = header.extra & 0xFFFFu;
        if (w == 0 || h == 0 || w % 8 != 0 || h % 8 != 0 || w > static_cast<std::uint32_t>(kMaxImageWidth) ||
            h > static_cast<std::uint32_t>(kMaxImageHeight)) {
            error = "權重檔記的畫面大小不是這個版本認得的";
            return false;
        }
        m.image_w = static_cast<int>(w);
        m.image_h = static_cast<int>(h);
    }

    for (int i = 0; i <= kStages; ++i) {
        const std::string name = i == 0 ? "enc.stem.weight" : "enc.stages." + std::to_string((i - 1) * (1 + kBlocksPerStage)) + ".weight";
        const auto it = tensors.find(name);
        if (it == tensors.end() || it->second.dims[0] > kMaxWidth) {
            error = "權重檔缺少張量或形狀不符：" + name;
            return false;
        }
        m.widths[i] = static_cast<int>(it->second.dims[0]);
    }

    Builder b{tensors, error};
    bool ok = b.conv("enc.stem", m.widths[0], 3, 5, 1, 2, m.enc_stem);
    for (int s = 0; s < kStages; ++s) {
        const int first = s * (1 + kBlocksPerStage);
        ok = ok && b.conv("enc.stages." + std::to_string(first), m.widths[s + 1], m.widths[s], 3, 2, 1, m.enc_down[s]);
        for (int j = 0; j < kBlocksPerStage; ++j)
            ok = ok && b.block("enc.stages." + std::to_string(first + 1 + j), m.widths[s + 1], m.enc_block[s][j]);
    }
    ok = ok && b.conv("enc.head", m.latent, m.widths[3], 1, 1, 0, m.enc_head);

    ok = ok && b.linear("dec.snr_embed.0", kSnrFeatures, 1, m.snr1) && b.linear("dec.snr_embed.2", kSnrFeatures, kSnrFeatures, m.snr2);
    ok = ok && b.conv("dec.inp", m.widths[3], m.latent * (m.architecture >= 2 ? 2 : 1), 1, 1, 0, m.dec_inp);
    for (int s = 0; s < kStages; ++s) {
        const int channels = m.widths[3 - s], next = m.widths[2 - s];
        const std::string stage = std::to_string(s);
        for (int j = 0; j < kBlocksPerStage; ++j) {
            const std::string which = stage + "." + std::to_string(j);
            ok = ok && b.block("dec.blocks." + which, channels, m.dec_block[s][j]);
            ok = ok && b.linear("dec.films." + which, 2 * channels, kSnrFeatures, m.dec_film[s][j]);
        }
        ok = ok && b.conv("dec.ups." + stage + ".0", next * 4, channels, 3, 1, 1, m.dec_up[s]);
    }
    for (int j = 0; j < kBlocksPerStage; ++j) ok = ok && b.block("dec.tail." + std::to_string(j), m.widths[0], m.dec_tail[j]);
    ok = ok && b.conv("dec.out", 3, m.widths[0], 5, 1, 2, m.dec_out);
    if (!ok) return false;
    if (b.used != tensors.size()) {
        error = "權重檔裡有這個模型用不到的張量";
        return false;
    }
    if (std::max(work_to_encode(m), work_to_decode(m)) > kMaxForwardWork) {
        error = "權重檔的模型太大：一張畫面的運算量超過這個版本的上限";
        return false;
    }
    return true;
}

}  // namespace

LearnedCodec::LearnedCodec(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
LearnedCodec::~LearnedCodec() = default;

std::unique_ptr<LearnedCodec> LearnedCodec::load(std::span<const std::uint8_t> file, std::string* error) {
    auto impl = std::make_unique<Impl>();
    std::string why;
    if (!build(file, *impl, why)) {
        if (error != nullptr) *error = why;
        return nullptr;
    }
    return std::unique_ptr<LearnedCodec>(new LearnedCodec(std::move(impl)));
}

std::uint32_t LearnedCodec::model_id() const { return impl_->id; }

int LearnedCodec::image_width() const { return impl_->image_w; }

int LearnedCodec::image_height() const { return impl_->image_h; }

int LearnedCodec::value_count() const {
    if (impl_->architecture >= 3) return impl_->latent;
    return impl_->latent * impl_->grid_h() * impl_->grid_w();
}

int LearnedCodec::latent_channels() const { return impl_->latent; }

std::array<int, 4> LearnedCodec::widths() const {
    static_assert(kStages + 1 == 4);
    return {impl_->widths[0], impl_->widths[1], impl_->widths[2], impl_->widths[3]};
}

int LearnedCodec::architecture() const { return impl_->architecture; }

double LearnedCodec::encode_work() const { return work_to_encode(*impl_); }

double LearnedCodec::decode_work() const { return work_to_decode(*impl_); }

const Mode* LearnedCodec::hq_mode() const {
    const Mode* mode = nullptr;
    switch (model_id()) {
        case kMode8SingleModelId:
        case kMode8CleanSingleModelId:
        case kMode8PrevCleanSingleModelId:
        case 0xE5475519u:
        case 0xBC85E816u: mode = &kHq5sMode; break;
        case kMode9SingleModelId:
        case kMode9CleanSingleModelId:
        case kMode9PrevCleanSingleModelId:
        case 0x1D71DFECu:
        case 0x7DE331E2u:
        case 0xB5481D19u: mode = &kHq10sMode; break;
        case kMode10SingleModelId:
        case kMode10CleanSingleModelId:
        case kMode10PrevCleanSingleModelId:
        case 0xFC4C3131u:
        case 0x20FB1582u:
        case 0x7E69D57Fu: mode = &kHqMode; break;
        default: return nullptr;
    }
    if (architecture() != 2 || image_width() != mode->image_width || image_height() != mode->image_height ||
        latent_channels() != mode->latent_channels() || base_width() != mode->learned_width) return nullptr;
    return mode;
}

float LearnedCodec::min_snr_db() const { return impl_->architecture >= 2 ? -6.0f : -2.0f; }

float LearnedCodec::max_snr_db() const { return impl_->architecture >= 3 ? kFastHqMaxSnrDb : kLearnedMaxSnrDb; }

bool LearnedCodec::encode(std::span<const std::uint8_t> rgb, std::span<float> values, int phase) const {
    const Impl& m = *impl_;
    if (rgb.size() != static_cast<std::size_t>(rgb_bytes()) || values.size() != static_cast<std::size_t>(value_count())) return false;
    if (m.architecture >= 3 && m.fast_hq != nullptr) {
        fast_hq_encode(*m.fast_hq, rgb, values, phase);
        return true;
    }

    const int grid_h = m.grid_h(), grid_w = m.grid_w();
    thread_local LegacyScratch sc;
    sc.x.shape(m.image_h, m.image_w, 3, Map::Init::overwrite);
    for (std::size_t i = 0; i < rgb.size(); ++i) sc.x.v[i] = static_cast<float>(rgb[i]) / 255.0f;

    conv2d(m.enc_stem, sc.x, sc.a);
    for (int s = 0; s < kStages; ++s) {
        conv2d(m.enc_down[s], sc.a, sc.t1);
        std::swap(sc.a, sc.t1);
        for (int j = 0; j < kBlocksPerStage; ++j) res_block(m.enc_block[s][j], sc.a, nullptr, nullptr, sc.t1, sc.t2);
    }
    gelu_inplace(sc.a.v);
    conv2d(m.enc_head, sc.a, sc.z);

    const Mode* hq = hq_mode();
    const float scale = hq ? 1.0f : normalization_scale(sc.z.v);
    std::size_t n = 0;
    for (int c = 0; c < m.latent; ++c)
        for (int y = 0; y < grid_h; ++y)
            for (int col = 0; col < grid_w; ++col) values[n++] = sc.z.at(y, col)[c] * scale;
    if (hq) {
        const auto group_size = static_cast<std::size_t>(hq->group_values());
        const auto clean_size = static_cast<std::size_t>(hq->clean_channels * grid_h * grid_w);
        for (std::size_t start = 0; start < values.size(); start += group_size) {
            const auto group = values.subspan(start, group_size);
            for (const auto block : {group.first(clean_size), group.subspan(clean_size)}) {
                const float block_scale = normalization_scale(block);
                for (float& value : block) value *= block_scale;
            }
        }
    }
    return true;
}

bool LearnedCodec::decode_prefix(std::span<const float> full_values, int groups, std::span<std::uint8_t> rgb) const {
    const Mode* hq = hq_mode();
    const int total_groups = hq ? hq->groups : 1;
    if (groups < 1 || groups > total_groups || full_values.size() != static_cast<std::size_t>(value_count())) return false;
    if (groups == total_groups) return decode(full_values, max_snr_db(), rgb);
    const auto received = static_cast<std::size_t>(groups * hq->group_values());
    std::vector<float> values(full_values.size(), 0.0f), reliability(full_values.size(), 0.0f);
    std::copy_n(full_values.begin(), received, values.begin());
    std::fill_n(reliability.begin(), received, 1.0f);
    return decode(values, reliability, max_snr_db(), rgb);
}

bool LearnedCodec::has_progressive_subspace() const {
    return impl_->architecture == 4 && impl_->fast_hq != nullptr && impl_->fast_hq->is_subspace;
}

int LearnedCodec::detect_phase(std::span<const float> values, std::span<const float> noise_var) const {
    if (!has_progressive_subspace() || values.size() != static_cast<std::size_t>(value_count())) return 0;
    return fast_hq_detect_phase(values, noise_var);
}

bool LearnedCodec::decode_progressive(const SubspaceFrame& current, std::span<const SubspaceFrame> earlier,
                                      std::span<std::uint8_t> rgb, float* out_snr_db) const {
    if (!has_progressive_subspace()) return false;
    const std::size_t n = static_cast<std::size_t>(value_count());
    if (current.values.size() != n || (!current.noise_var.empty() && current.noise_var.size() != n) ||
        rgb.size() != static_cast<std::size_t>(rgb_bytes())) {
        return false;
    }
    FastHQSubspaceFrame cur_f{current.values, current.noise_var, current.phase};
    std::array<FastHQSubspaceFrame, 3> prev_f{};
    std::size_t prev_cnt = 0;
    for (const auto& e : earlier) {
        if (prev_cnt >= prev_f.size()) break;
        if (e.values.empty()) continue;
        if (e.values.size() != n || (!e.noise_var.empty() && e.noise_var.size() != n)) return false;
        prev_f[prev_cnt++] = FastHQSubspaceFrame{e.values, e.noise_var, e.phase};
    }
    fast_hq_decode_subspace(*impl_->fast_hq, cur_f, std::span<const FastHQSubspaceFrame>(prev_f.data(), prev_cnt), rgb, out_snr_db);
    return true;
}

bool LearnedCodec::decode(std::span<const float> values, std::span<const float> reliability, float snr_db,
                          std::span<std::uint8_t> rgb, std::span<const float> noise_var) const {
    const Impl& m = *impl_;
    if (values.size() != static_cast<std::size_t>(value_count()) || rgb.size() != static_cast<std::size_t>(rgb_bytes())) return false;
    if (!reliability.empty() && reliability.size() != values.size()) return false;
    if (!noise_var.empty() && noise_var.size() != values.size()) return false;
    if (m.architecture >= 3 && m.fast_hq != nullptr) {
        fast_hq_decode(*m.fast_hq, values, reliability, snr_db, noise_var, rgb);
        return true;
    }

    const int grid_h = m.grid_h(), grid_w = m.grid_w();
    const float snr = std::isnan(snr_db) ? 10.0f : std::clamp(snr_db, min_snr_db(), kLearnedMaxSnrDb);
    const float scaled = (snr - 12.0f) / 12.0f;
    std::vector<float> e = apply(m.snr1, &scaled);
    gelu_inplace(e);
    e = apply(m.snr2, e.data());
    gelu_inplace(e);

    const bool with_reliability = m.architecture >= 2;
    thread_local LegacyScratch sc;
    sc.z.shape(grid_h, grid_w, m.latent * (with_reliability ? 2 : 1), Map::Init::overwrite);
    std::size_t n = 0;
    for (int c = 0; c < m.latent; ++c)
        for (int y = 0; y < grid_h; ++y)
            for (int col = 0; col < grid_w; ++col, ++n) {
                const float v = values[n];
                sc.z.at(y, col)[c] = std::isfinite(v) ? v : 0.0f;
                if (with_reliability) {
                    const float w = reliability.empty() ? 1.0f : reliability[n];
                    sc.z.at(y, col)[m.latent + c] = w >= 0.0f && w <= 1.0f ? w : (w > 1.0f ? 1.0f : 0.0f);
                }
            }

    conv2d(m.dec_inp, sc.z, sc.a);
    for (int s = 0; s < kStages; ++s) {
        for (int j = 0; j < kBlocksPerStage; ++j) {
            const std::vector<float> film = apply(m.dec_film[s][j], e.data());
            res_block(m.dec_block[s][j], sc.a, film.data(), film.data() + sc.a.c, sc.t1, sc.t2);
        }
        gelu_inplace(sc.a.v);
        conv2d(m.dec_up[s], sc.a, sc.t1);
        pixel_shuffle2(sc.t1, sc.a);
    }
    for (int j = 0; j < kBlocksPerStage; ++j) res_block(m.dec_tail[j], sc.a, nullptr, nullptr, sc.t1, sc.t2);
    gelu_inplace(sc.a.v);
    conv2d(m.dec_out, sc.a, sc.t1);

    for (std::size_t i = 0; i < rgb.size(); ++i) {
        float v = sc.t1.v[i];
        v = !(v > 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);
        rgb[i] = static_cast<std::uint8_t>(std::nearbyint(v * 255.0f));
    }
    return true;
}

}  // namespace nbtv
