// 學習式影像編碼的推論：編碼器、解碼器兩個卷積網路的前向計算。權重檔的解析與卷積這些零件在 learned_nn.hpp。
// 結構和 tools/learned/model.py 的 JSCC 一一對應；改了那邊，這裡和權重檔的結構編號都要跟著改。
#include "learned_codec.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <map>
#include <utility>
#include <vector>

#include "bits.hpp"
#include "learned_nn.hpp"
#include "modes.hpp"
#include "types.hpp"

namespace nbtv {

using namespace nn;

namespace {

constexpr char kMagic[8] = {'N', 'B', 'T', 'V', 'L', 'R', 'N', '1'};
constexpr std::uint32_t kFormatVersion = 1;
// 結構編號：1 的解碼器只吃訊雜比；2 的另外吃各個值的可靠程度（輸入的通道數加倍），訓練時涵蓋的訊雜比也比較低
constexpr std::uint32_t kMaxArchitecture = 2;

// 以下和 model.py 相同。各層的寬度（解析度每減半一次的通道數，共 kStages + 1 個）不是固定的，由權重檔看出來
constexpr int kStages = 3;
constexpr int kBlocksPerStage = 2;
constexpr int kSnrFeatures = 64;

float normalization_scale(std::span<const float> values) {
    double power = 0.0;
    for (float v : values) power += static_cast<double>(v) * static_cast<double>(v);
    power /= static_cast<double>(values.size());
    return static_cast<float>(std::sqrt(0.5 / (power + 1e-9)));
}

}  // namespace

// ---------------------------------------------------------------- 模型

struct LearnedCodec::Impl {
    std::uint32_t id = 0;
    int latent = 0;
    int architecture = 1;
    int widths[kStages + 1] = {};  // 解析度每減半一次的通道數
    int image_w = kImageWidth;     // 畫面大小；權重檔沒有記的是標準大小
    int image_h = kImageHeight;
    int grid_w() const { return image_w / 8; }  // 潛在張量的格子：畫面縮小 8 倍
    int grid_h() const { return image_h / 8; }

    // 編碼器：畫面（寬×高×3）→（每一級解析度減半）→ 格子×latent。96×72 的畫面是 12×9 的格子
    Conv enc_stem;
    Conv enc_down[kStages];
    Block enc_block[kStages][kBlocksPerStage];
    Conv enc_head;

    // 解碼器：格子×latent 與訊雜比 →（每一級解析度加倍）→ 畫面
    Linear snr1, snr2;
    Conv dec_inp;
    Block dec_block[kStages][kBlocksPerStage];
    Linear dec_film[kStages][kBlocksPerStage];
    Conv dec_up[kStages];
    Block dec_tail[kBlocksPerStage];
    Conv dec_out;
};

namespace {

// 編一張畫面、解一張畫面各要幾次乘加：照 encode、decode 的順序把各層走一遍（那兩個函式改了，這裡要跟著改）
double work_to_encode(const LearnedCodec::Impl& m) {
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

// 從解析好的張量組出模型：逐一核對名稱與形狀（Builder 在 learned_nn.hpp）
bool build(std::span<const std::uint8_t> file, LearnedCodec::Impl& m, std::string& error) {
    std::map<std::string, RawTensor> tensors;
    FileHeader header;
    const auto accept = [](const FileHeader& h, std::string& why) {
        if (h.version != kFormatVersion || h.structure == 0 || h.structure > kMaxArchitecture) {
            why = "權重檔的格式版本或模型結構不是這個版本認得的";
            return false;
        }
        return true;
    };
    if (!parse_file(file, kMagic, "不是學習式編碼的權重檔", accept, tensors, header, m.id, error)) return false;
    m.latent = static_cast<int>(header.latent);
    m.architecture = static_cast<int>(header.structure);
    // 標頭的最後一個數是畫面大小：0 是 96×72（這個欄位原本是保留的，模式 11–14 的權重檔都是 0），
    // 否則高 16 位元是寬、低 16 位元是高。網路把解析度減半三次，所以寬與高都要是 8 的倍數。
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

    // 各層的寬度不另外記在檔案裡：就是編碼器開頭的卷積，以及三個把解析度減半的卷積的輸出通道數。
    // 其餘的張量下面逐一核對，都要和這四個數對得上。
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
        // model.py 的 stages 是 [縮小的卷積、殘差塊、殘差塊] 重複三次
        const int first = s * (1 + kBlocksPerStage);
        ok = ok && b.conv("enc.stages." + std::to_string(first), m.widths[s + 1], m.widths[s], 3, 2, 1, m.enc_down[s]);
        for (int j = 0; j < kBlocksPerStage; ++j)
            ok = ok && b.block("enc.stages." + std::to_string(first + 1 + j), m.widths[s + 1], m.enc_block[s][j]);
    }
    ok = ok && b.conv("enc.head", m.latent, m.widths[3], 1, 1, 0, m.enc_head);

    ok = ok && b.linear("dec.snr_embed.0", kSnrFeatures, 1, m.snr1) && b.linear("dec.snr_embed.2", kSnrFeatures, kSnrFeatures, m.snr2);
    // 結構 2：輸入是「收到的值」接上「可靠程度」，通道數加倍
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
    // 每個張量都不大，整個模型算起來卻可以很久（見 kMaxForwardWork）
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

int LearnedCodec::value_count() const { return impl_->latent * impl_->grid_h() * impl_->grid_w(); }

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
        case kMode8SingleModelId:           // 261202-1，保留 36 個通道的網路結構，只傳第 0 組
        case kMode8CleanSingleModelId:      // 261226-21，Clean-Room 模式 8 單組（無彩色正交定稿）
        case kMode8PrevCleanSingleModelId:  // 261226-10，早期 Clean-Room 模式 8 單組
        case 0xE5475519u:                   // 261226-3，Clean-Room 模式 8（8-CR7）
        case 0xBC85E816u: mode = &kHq5sMode; break;
        case kMode9SingleModelId:           // 261202-2
        case kMode9CleanSingleModelId:      // 261226-22，Clean-Room 模式 9 單組（無彩色正交定稿）
        case kMode9PrevCleanSingleModelId:  // 261226-19，早期 Clean-Room 模式 9 單組
        case 0x1D71DFECu:                   // 261226-18，Clean-Room 模式 9
        case 0x7DE331E2u:                   // 261129-1，v0.4.0 的模式 9
        case 0xB5481D19u: mode = &kHq10sMode; break;
        case kMode10SingleModelId:           // 261202-3
        case kMode10CleanSingleModelId:      // 261226-20，Clean-Room 模式 10 單組（無彩色正交定稿）
        case kMode10PrevCleanSingleModelId:  // 261226-11，早期 Clean-Room 模式 10 單組
        case 0xFC4C3131u:                    // 261226-4，Clean-Room 模式 10（10-CR7）
        case 0x20FB1582u:                    // 261128-1，v0.4.0 的模式 10
        case 0x7E69D57Fu: mode = &kHqMode; break;
        default: return nullptr;
    }
    if (architecture() != 2 || image_width() != mode->image_width || image_height() != mode->image_height ||
        latent_channels() != mode->latent_channels() || base_width() != mode->learned_width) return nullptr;
    return mode;
}

float LearnedCodec::min_snr_db() const { return impl_->architecture >= 2 ? -6.0f : -2.0f; }

bool LearnedCodec::encode(std::span<const std::uint8_t> rgb, std::span<float> values) const {
    const Impl& m = *impl_;
    if (rgb.size() != static_cast<std::size_t>(rgb_bytes()) || values.size() != static_cast<std::size_t>(value_count())) return false;
    const int grid_h = m.grid_h(), grid_w = m.grid_w();

    Map x, a, t1, t2;
    x.shape(m.image_h, m.image_w, 3);
    for (std::size_t i = 0; i < rgb.size(); ++i) x.v[i] = static_cast<float>(rgb[i]) / 255.0f;

    conv2d(m.enc_stem, x, a);
    for (int s = 0; s < kStages; ++s) {
        conv2d(m.enc_down[s], a, t1);
        std::swap(a, t1);
        for (int j = 0; j < kBlocksPerStage; ++j) res_block(m.enc_block[s][j], a, nullptr, nullptr, t1, t2);
    }
    gelu_inplace(a.v);
    Map z;
    conv2d(m.enc_head, a, z);

    // 輸出 [通道][列][行]。單幀模型維持整張正規化；HQ 在轉成通道優先後逐塊計算。
    const Mode* hq = hq_mode();
    const float scale = hq ? 1.0f : normalization_scale(z.v);
    std::size_t n = 0;
    for (int c = 0; c < m.latent; ++c)
        for (int y = 0; y < grid_h; ++y)
            for (int col = 0; col < grid_w; ++col) values[n++] = z.at(y, col)[c] * scale;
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
    if (groups == total_groups) return decode(full_values, kLearnedMaxSnrDb, rgb);
    const auto received = static_cast<std::size_t>(groups * hq->group_values());
    std::vector<float> values(full_values.size(), 0.0f), reliability(full_values.size(), 0.0f);
    std::copy_n(full_values.begin(), received, values.begin());
    std::fill_n(reliability.begin(), received, 1.0f);
    return decode(values, reliability, kLearnedMaxSnrDb, rgb);
}

bool LearnedCodec::decode(std::span<const float> values, std::span<const float> reliability, float snr_db,
                          std::span<std::uint8_t> rgb) const {
    const Impl& m = *impl_;
    if (values.size() != static_cast<std::size_t>(value_count()) || rgb.size() != static_cast<std::size_t>(rgb_bytes())) return false;
    if (!reliability.empty() && reliability.size() != values.size()) return false;
    const int grid_h = m.grid_h(), grid_w = m.grid_w();

    // 訊雜比 → 一組特徵，用來調整每個殘差塊
    const float snr = std::isnan(snr_db) ? 10.0f : std::clamp(snr_db, min_snr_db(), kLearnedMaxSnrDb);
    const float scaled = (snr - 12.0f) / 12.0f;
    std::vector<float> e = apply(m.snr1, &scaled);
    gelu_inplace(e);
    e = apply(m.snr2, e.data());
    gelu_inplace(e);

    // 輸入：收到的值；結構 2 後面再接上各個值的可靠程度（順序和 PyTorch 的 cat([值, 可靠程度]) 相同）
    const bool with_reliability = m.architecture >= 2;
    Map z, a, t1, t2;
    z.shape(grid_h, grid_w, m.latent * (with_reliability ? 2 : 1));
    std::size_t n = 0;
    for (int c = 0; c < m.latent; ++c)
        for (int y = 0; y < grid_h; ++y)
            for (int col = 0; col < grid_w; ++col, ++n) {
                const float v = values[n];
                z.at(y, col)[c] = std::isfinite(v) ? v : 0.0f;
                if (with_reliability) {
                    const float w = reliability.empty() ? 1.0f : reliability[n];
                    z.at(y, col)[m.latent + c] = w >= 0.0f && w <= 1.0f ? w : (w > 1.0f ? 1.0f : 0.0f);  // 非數值當成 0
                }
            }

    conv2d(m.dec_inp, z, a);
    for (int s = 0; s < kStages; ++s) {
        for (int j = 0; j < kBlocksPerStage; ++j) {
            const std::vector<float> film = apply(m.dec_film[s][j], e.data());  // 前半是縮放、後半是位移
            res_block(m.dec_block[s][j], a, film.data(), film.data() + a.c, t1, t2);
        }
        gelu_inplace(a.v);
        conv2d(m.dec_up[s], a, t1);
        pixel_shuffle2(t1, a);
    }
    for (int j = 0; j < kBlocksPerStage; ++j) res_block(m.dec_tail[j], a, nullptr, nullptr, t1, t2);
    gelu_inplace(a.v);
    conv2d(m.dec_out, a, t1);

    for (std::size_t i = 0; i < rgb.size(); ++i) {
        float v = t1.v[i];
        v = !(v > 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);  // 非數值也歸零
        rgb[i] = static_cast<std::uint8_t>(std::nearbyint(v * 255.0f));
    }
    return true;
}

}  // namespace nbtv
