// include/nbtv/nbtv.h 的實作。
#include "nbtv/nbtv.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "callsign.hpp"
#include "dsp.hpp"
#include "duplex.hpp"
#include "learned_codec.hpp"
#include "learned_frame.hpp"
#include "learned_kernels.hpp"
#include "learned_merge.hpp"
#include "modes.hpp"
#include "parallel.hpp"
#include "receiver.hpp"
#include "spectrum.hpp"
#include "transmitter.hpp"

#define NBTV_STR_(x) #x
#define NBTV_STR(x) NBTV_STR_(x)

static_assert(NBTV_IMAGE_RGB_BYTES == nbtv::kImageRgbBytes);
static_assert(NBTV_IMAGE_MAX_RGB_BYTES == nbtv::kMaxImageRgbBytes);
static_assert(NBTV_IMAGE_MAX_WIDTH == nbtv::kMaxImageWidth && NBTV_IMAGE_MAX_HEIGHT == nbtv::kMaxImageHeight);
static_assert(NBTV_CALLSIGN_MAX == nbtv::kCallsignMaxChars);
static_assert(NBTV_MODE8_SINGLE_MODEL_ID == nbtv::kMode8SingleModelId);
static_assert(NBTV_MODE9_SINGLE_MODEL_ID == nbtv::kMode9SingleModelId);
static_assert(NBTV_MODE10_SINGLE_MODEL_ID == nbtv::kMode10SingleModelId);
static_assert(NBTV_MODE8_CLEAN_SINGLE_MODEL_ID == nbtv::kMode8CleanSingleModelId);
static_assert(NBTV_MODE9_CLEAN_SINGLE_MODEL_ID == nbtv::kMode9CleanSingleModelId);
static_assert(NBTV_MODE10_CLEAN_SINGLE_MODEL_ID == nbtv::kMode10CleanSingleModelId);
static_assert(NBTV_SPECTRUM_BINS == nbtv::kSpectrumBins);
static_assert(NBTV_DUPLEX_STANDARD == static_cast<int>(nbtv::DuplexLayout::Standard) && NBTV_DUPLEX_NARROW == static_cast<int>(nbtv::DuplexLayout::Narrow));
static_assert(NBTV_DUPLEX_OVERLAY == static_cast<int>(nbtv::DuplexLayout::Overlay));
static_assert(NBTV_DUPLEX_OVERLAY_V2 == static_cast<int>(nbtv::DuplexLayout::OverlayV2));
static_assert(NBTV_DUPLEX_NORA_V1 == static_cast<int>(nbtv::DuplexLayout::NoraV1));
static_assert(NBTV_DUPLEX_NORA_V2 == static_cast<int>(nbtv::DuplexLayout::NoraV2));
static_assert(NBTV_DUPLEX_MONDRIAN == static_cast<int>(nbtv::DuplexLayout::Mondrian));
static_assert(NBTV_DUPLEX_STANDARD_NORA_V2 == static_cast<int>(nbtv::DuplexLayout::StandardNoraV2));
static_assert(NBTV_DUPLEX_NARROW_NORA_V2 == static_cast<int>(nbtv::DuplexLayout::NarrowNoraV2));
static_assert(NBTV_DUPLEX_RATE == nbtv::kDuplexRate && NBTV_DUPLEX_PICTURE_RATE == nbtv::kDuplexPictureRate && NBTV_DUPLEX_VOICE_RATE == nbtv::kDuplexVoiceRate);
static_assert(NBTV_DUPLEX_PICTURE_RATE == nbtv::kSampleRate);

namespace {

using nbtv::Mode;

void fill(const Mode& m, nbtv_mode_info* out) {
    *out = nbtv_mode_info{};
    out->id = m.id;
    out->payload_symbols = m.payload_symbols;
    out->frame_symbols = m.frame_symbols();
    out->frame_samples = m.frame_samples();
    out->frame_seconds = m.frame_seconds();
    out->data_cells = m.data_cells();
    out->header_cells = nbtv::kHeaderCells;
    out->value_capacity = m.value_capacity();
    out->learned_values = m.learned_values;
    out->learned_width = m.learned_width;
    out->image_width = m.image_width;
    out->image_height = m.image_height;
    out->scattered_pilots = m.scattered_pilots ? 1 : 0;
}

constexpr bool valid_rate(int sample_rate) { return sample_rate == 12000 || sample_rate == 48000; }

constexpr bool valid_picture_layout(int layout) {
    const auto type = static_cast<nbtv::DuplexLayout>(layout);
    return layout == NBTV_DUPLEX_STANDARD || layout == NBTV_DUPLEX_NARROW ||
           nbtv::duplex_split_nora(type) || nbtv::duplex_overlay(type);
}

constexpr bool valid_layout(int layout) {
    return valid_picture_layout(layout) || nbtv::duplex_voice_only(static_cast<nbtv::DuplexLayout>(layout));
}

static_assert(!valid_layout(NBTV_DUPLEX_OFF));

// 這個模式的一張畫面
std::span<const std::uint8_t> rgb_span(const std::uint8_t* rgb, const Mode& mode) {
    return {rgb, static_cast<std::size_t>(mode.image_rgb_bytes())};
}

}  // namespace

struct nbtv_model {
    std::shared_ptr<const nbtv::LearnedCodec> codec;
};

struct nbtv_merge {
    std::shared_ptr<const nbtv::LearnedMerge> merge;
};

struct nbtv_tx {
    int rate = nbtv::kSampleRate;
    const Mode* mode = &nbtv::kModes.front();
    nbtv::Transmitter tx;
    nbtv::Interpolator4 up;
    // 和語音一起送（nbtv_tx_set_duplex）：打開時取代上面那個重取樣，只推畫面、不推語音
    std::optional<nbtv::DuplexTx> duplex;
    bool need_flush = false;
    std::vector<float> last_values;  // 最近編的那一張畫面的通道值（nbtv_tx_last_values）；沒有、或那一幀取消了就是空的

    // 編最近那一幀之前的狀態，供 nbtv_tx_discard_last 還原
    struct Undo {
        bool valid = false;
        int sequence = 0;
        nbtv::Interpolator4 up;
        std::optional<nbtv::DuplexTx> duplex;
        bool need_flush = false;
    } undo;

    // 每次編碼之前呼叫
    void remember() {
        undo.valid = true;
        undo.sequence = tx.sequence();
        undo.up = up;
        undo.duplex = duplex;
        undo.need_flush = need_flush;
    }

    // 12 kHz 的 n 個取樣，送出去時最多變成幾個
    int out_samples(std::size_t n) const {
        if (duplex && (!mode->picture_guard_samples || !nbtv::duplex_overlay(duplex->layout())))
            return static_cast<int>(std::ceil(static_cast<double>(n) * 4.0 * nbtv::duplex_slow_factor(duplex->layout()))) + 8;
        return static_cast<int>(n) * (rate / nbtv::kSampleRate);
    }

    // 12 kHz 的一幀 → 輸出取樣率，寫進 samples
    int deliver(const std::vector<float>& frame, float* samples, int capacity) {
        if (rate == nbtv::kSampleRate) {
            std::copy(frame.begin(), frame.end(), samples);
            return static_cast<int>(frame.size());
        }
        // 模式 9 的 960 個零已排空濾波器，結束發射時不需要再加一段取樣。
        need_flush = mode->picture_guard_samples == 0;
        if (duplex) {
            duplex->push_picture(frame);
            const int n = std::min(static_cast<int>(duplex->pending_picture()), capacity);
            duplex->read(std::span<float>(samples, static_cast<std::size_t>(n)));
            if (!need_flush) duplex->reset();
            return n;
        }
        std::vector<float> out;
        out.reserve(frame.size() * 4);
        up.process(frame, out);
        if (!need_flush) up.reset();
        std::copy(out.begin(), out.end(), samples);
        return static_cast<int>(out.size());
    }
};

struct nbtv_rx {
    int rate = nbtv::kSampleRate;
    nbtv::Receiver rx;
    nbtv::Decimator4 down;
    // 語音與畫面共用 FM 語音通道（nbtv_rx_set_duplex）：打開時取代上面那個重取樣，只分出畫面那一路。
    // 疊加的版面用不到：畫面沒有動過，照平常收
    std::optional<nbtv::DuplexRx> duplex;
    std::vector<float> clean;    // 重取樣之前先整理過的取樣（非有限值換成 0，見 dsp.hpp 的 clean_sample）
    std::vector<float> scratch;
};

struct nbtv_duplex_tx {
    explicit nbtv_duplex_tx(nbtv::DuplexLayout layout) : tx(layout) {}
    nbtv::DuplexTx tx;
    std::vector<float> clean;
    std::vector<nbtv::cf> voice;
};

struct nbtv_duplex_rx {
    explicit nbtv_duplex_rx(nbtv::DuplexLayout layout) : rx(layout) {}
    nbtv::DuplexRx rx;
    std::vector<nbtv::cf> voice;
};

struct nbtv_spectrum {
    int rate = nbtv::kSampleRate;
    nbtv::Spectrum spectrum;
    nbtv::Decimator4 down;
    std::vector<float> clean;
    std::vector<float> scratch;
};

extern "C" {

const char* nbtv_version_string(void) {
    return NBTV_STR(NBTV_VERSION_MAJOR) "." NBTV_STR(NBTV_VERSION_MINOR) "." NBTV_STR(NBTV_VERSION_PATCH);
}

/* ---- 模式 ---- */

int nbtv_mode_picture_samples(int mode_id, int hq_groups) {
    const Mode* mode = nbtv::find_mode(mode_id);
    if (mode == nullptr || (mode_id == nbtv::kHqMode.id && !mode->accepts_hq_groups(hq_groups))) return 0;
    return mode->picture_samples(hq_groups);
}

int nbtv_mode_count(void) { return static_cast<int>(nbtv::kModes.size()); }

int nbtv_mode_at(int index, nbtv_mode_info* out) {
    if (out == nullptr || index < 0 || index >= nbtv_mode_count()) return -1;
    fill(nbtv::kModes[static_cast<std::size_t>(index)], out);
    return 0;
}

int nbtv_mode_by_id(int id, nbtv_mode_info* out) {
    const Mode* m = nbtv::find_mode(id);
    if (out == nullptr || m == nullptr) return -1;
    fill(*m, out);
    return 0;
}

/* ---- 模型 ---- */

nbtv_model* nbtv_model_load(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0) return nullptr;
    std::unique_ptr<nbtv::LearnedCodec> codec = nbtv::LearnedCodec::load({data, size});
    if (codec == nullptr) return nullptr;
    nbtv_model* model = new nbtv_model;
    model->codec = std::move(codec);
    return model;
}

void nbtv_model_destroy(nbtv_model* model) { delete model; }

uint32_t nbtv_model_id(const nbtv_model* model) { return model != nullptr ? model->codec->model_id() : 0; }

int nbtv_model_supports_mode(const nbtv_model* model, int mode_id) {
    const Mode* mode = nbtv::find_mode(mode_id);
    return model != nullptr && mode != nullptr && nbtv::learned_model_fits(*mode, *model->codec);
}

int nbtv_model_values(const nbtv_model* model) { return model != nullptr ? model->codec->value_count() : 0; }

int nbtv_model_width(const nbtv_model* model) { return model != nullptr ? model->codec->base_width() : 0; }

int nbtv_model_image_width(const nbtv_model* model) { return model != nullptr ? model->codec->image_width() : 0; }

int nbtv_model_image_height(const nbtv_model* model) { return model != nullptr ? model->codec->image_height() : 0; }

int nbtv_model_has_progressive_merge(const nbtv_model* model) {
    return (model != nullptr && model->codec->has_progressive_subspace()) ? 1 : 0;
}

int nbtv_model_decode(const nbtv_model* model, const float* values, int count, uint8_t* rgb) {
    if (model == nullptr || values == nullptr || rgb == nullptr || count != model->codec->value_count()) return -1;
    const std::span<const float> in(values, static_cast<std::size_t>(count));
    const std::span<std::uint8_t> out(rgb, static_cast<std::size_t>(model->codec->rgb_bytes()));
    return model->codec->decode(in, model->codec->max_snr_db(), out) ? 0 : -1;
}

int nbtv_model_decode_prefix(const nbtv_model* model, const float* values, int count, int groups, uint8_t* rgb) {
    if (model == nullptr || values == nullptr || rgb == nullptr || count != model->codec->value_count()) return -1;
    return model->codec->decode_prefix({values, static_cast<std::size_t>(count)}, groups,
                                       {rgb, static_cast<std::size_t>(model->codec->rgb_bytes())}) ? 0 : -1;
}

/* ---- 合併最近幾幀 ---- */

nbtv_merge* nbtv_merge_load(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0) return nullptr;
    std::unique_ptr<nbtv::LearnedMerge> loaded = nbtv::LearnedMerge::load({data, size});
    if (loaded == nullptr) return nullptr;
    nbtv_merge* merge = new nbtv_merge;
    merge->merge = std::move(loaded);
    return merge;
}

void nbtv_merge_destroy(nbtv_merge* merge) { delete merge; }

uint32_t nbtv_merge_model_id(const nbtv_merge* merge) { return merge != nullptr ? merge->merge->model_id() : 0; }

int nbtv_merge_frames(const nbtv_merge* merge) { return merge != nullptr ? merge->merge->frames() : 0; }

/* ---- 運算 ---- */

int nbtv_inference_threads(void) { return nbtv::parallel_threads(); }

void nbtv_set_inference_threads(int threads) { nbtv::set_parallel_threads(threads); }

const char* nbtv_inference_kernel(void) { return nbtv::nn::kernels().name; }

/* ---- 呼號 ---- */

int nbtv_callsign_normalize(const char* text, char* out) {
    if (out == nullptr) return 0;
    const std::string call = nbtv::normalize_callsign(text != nullptr ? text : "");
    std::memcpy(out, call.c_str(), call.size() + 1);
    return static_cast<int>(call.size());
}

/* ---- 發射 ---- */

nbtv_tx* nbtv_tx_create(int sample_rate) {
    if (!valid_rate(sample_rate)) return nullptr;
    nbtv_tx* tx = new nbtv_tx;
    tx->rate = sample_rate;
    return tx;
}

void nbtv_tx_destroy(nbtv_tx* tx) { delete tx; }

int nbtv_tx_set_mode(nbtv_tx* tx, int mode_id) {
    const Mode* m = nbtv::find_mode(mode_id);
    if (tx == nullptr || m == nullptr) return -1;
    tx->mode = m;
    return 0;
}

int nbtv_tx_mode(const nbtv_tx* tx) { return tx != nullptr ? tx->mode->id : -1; }

int nbtv_tx_set_hq_groups(nbtv_tx* tx, int groups) {
    return tx != nullptr && tx->tx.set_hq_groups(groups) ? 0 : -1;
}

int nbtv_tx_set_mode8_groups(nbtv_tx* tx, int groups) {
    return tx != nullptr && tx->tx.set_mode8_groups(groups) ? 0 : -1;
}

int nbtv_tx_set_picture_groups(nbtv_tx* tx, int mode_id, int groups) {
    return tx != nullptr && tx->tx.set_picture_groups(mode_id, groups) ? 0 : -1;
}

void nbtv_tx_set_callsign(nbtv_tx* tx, const char* callsign) {
    if (tx != nullptr) tx->tx.set_callsign(nbtv::normalize_callsign(callsign != nullptr ? callsign : ""));
}

int nbtv_tx_set_tag(nbtv_tx* tx, int id, uint64_t frequency_hz) {
    if (tx == nullptr || !nbtv::valid_contact_tag({id, frequency_hz})) return -1;
    tx->tx.set_tag({id, frequency_hz});
    return 0;
}

void nbtv_tx_set_model(nbtv_tx* tx, const nbtv_model* model) {
    if (tx != nullptr) tx->tx.set_model(model != nullptr ? model->codec : nullptr);
}

void nbtv_tx_set_papr_db(nbtv_tx* tx, float papr_db) {
    if (tx != nullptr) tx->tx.set_papr_db(papr_db);
}

int nbtv_tx_frame_samples(const nbtv_tx* tx) {
    if (tx == nullptr) return 0;
    return tx->out_samples(tx->mode->picture_samples(tx->tx.picture_groups(*tx->mode)));
}

int nbtv_tx_encode_image(nbtv_tx* tx, const uint8_t* rgb, float* samples, int capacity, uint8_t* preview_rgb,
                         nbtv_tx_frame_info* info) {
    if (tx == nullptr || rgb == nullptr || samples == nullptr || capacity < nbtv_tx_frame_samples(tx)) return -1;
    const Mode& mode = *tx->mode;
    if (tx->tx.model_for(mode) == nullptr) return -1;
    nbtv_tx_frame_info local{};
    local.mode_id = mode.id;
    local.sequence = mode.groups > 1 ? (tx->tx.sequence() & 15) << 4 : tx->tx.sequence();
    std::vector<std::uint8_t> preview;
    tx->remember();
    const std::vector<float> frame =
        tx->tx.learned_frame(mode, rgb_span(rgb, mode), preview_rgb != nullptr ? &preview : nullptr, &tx->last_values);
    if (frame.empty()) {
        tx->undo.valid = false;
        tx->last_values.clear();
        return -1;
    }
    if (preview_rgb != nullptr) std::copy(preview.begin(), preview.end(), preview_rgb);
    if (info != nullptr) *info = local;
    return tx->deliver(frame, samples, capacity);
}

int nbtv_tx_last_values(const nbtv_tx* tx, float* values, int capacity) {
    if (tx == nullptr || values == nullptr || tx->last_values.empty()) return -1;
    const int count = static_cast<int>(tx->last_values.size());
    if (capacity < count) return -1;
    std::copy(tx->last_values.begin(), tx->last_values.end(), values);
    return count;
}

int nbtv_tx_discard_last(nbtv_tx* tx) {
    if (tx == nullptr || !tx->undo.valid) return -1;
    tx->tx.set_sequence(tx->undo.sequence);
    tx->up = tx->undo.up;
    tx->duplex = tx->undo.duplex;
    tx->need_flush = tx->undo.need_flush;
    tx->undo.valid = false;
    tx->last_values.clear();  // 那一幀不算數了，它的通道值也不再給
    return 0;
}

int nbtv_tx_tail_samples(const nbtv_tx* tx) {
    if (tx == nullptr) return 0;
    return tx->duplex ? 2048 : 64;
}

int nbtv_tx_set_duplex(nbtv_tx* tx, int layout, float voice_gain_db) {
    if (tx == nullptr) return -1;
    if (layout == NBTV_DUPLEX_OFF) {
        tx->duplex.reset();
    } else {
        if (!valid_picture_layout(layout) || tx->rate != NBTV_DUPLEX_RATE) return -1;
        tx->duplex.emplace(static_cast<nbtv::DuplexLayout>(layout));
        tx->duplex->set_voice_gain_db(voice_gain_db);
    }
    tx->up.reset();
    tx->need_flush = false;
    tx->undo.valid = false;
    return 0;
}

int nbtv_tx_finish(nbtv_tx* tx, float* samples, int capacity) {
    if (tx == nullptr) return 0;
    tx->undo.valid = false;
    tx->tx.set_tag({});
    if (samples == nullptr || !tx->need_flush) return 0;
    if (tx->duplex) {
        tx->duplex->flush_picture();
        const int n = std::min(static_cast<int>(tx->duplex->pending_picture()), capacity);
        tx->duplex->read(std::span<float>(samples, static_cast<std::size_t>(n)));
        tx->duplex->reset();
        tx->need_flush = false;
        return n;
    }
    // 推入足夠的 0，把濾波器裡的尾巴擠出來
    const std::size_t zeros = static_cast<std::size_t>(tx->up.delay_samples() + 3) / 4 + 1;
    std::vector<float> out;
    tx->up.process(std::vector<float>(zeros, 0.0f), out);
    tx->up.reset();
    tx->need_flush = false;
    const int n = std::min(static_cast<int>(out.size()), capacity);
    std::copy_n(out.begin(), n, samples);
    return n;
}

/* ---- 接收 ---- */

nbtv_rx* nbtv_rx_create(int sample_rate) {
    if (!valid_rate(sample_rate)) return nullptr;
    nbtv_rx* rx = new nbtv_rx;
    rx->rate = sample_rate;
    return rx;
}

void nbtv_rx_destroy(nbtv_rx* rx) { delete rx; }

void nbtv_rx_finish(nbtv_rx* rx) {
    if (rx != nullptr) rx->rx.finish();
}

int nbtv_rx_set_mode_family(nbtv_rx* rx, int family) {
    static_assert(NBTV_MODE_FAMILY_ALL == static_cast<int>(nbtv::ModeFamily::All) &&
                  NBTV_MODE_FAMILY_SHORTWAVE == static_cast<int>(nbtv::ModeFamily::Shortwave) &&
                  NBTV_MODE_FAMILY_FM == static_cast<int>(nbtv::ModeFamily::FM));
    if (!rx || family < NBTV_MODE_FAMILY_ALL || family > NBTV_MODE_FAMILY_FM) return -1;
    if (rx->rx.set_mode_family(static_cast<nbtv::ModeFamily>(family))) {
        rx->down.reset();
        if (rx->duplex) rx->duplex->reset();
    }
    return 0;
}

void nbtv_rx_reset(nbtv_rx* rx) {
    if (rx == nullptr) return;
    rx->rx.reset();
    rx->down.reset();
    if (rx->duplex) rx->duplex->reset();
}

int nbtv_rx_set_duplex(nbtv_rx* rx, int layout) {
    if (rx == nullptr) return -1;
    if (layout == NBTV_DUPLEX_OFF || nbtv::duplex_overlay(static_cast<nbtv::DuplexLayout>(layout))) {
        // 疊加的版面：畫面沒有放慢也沒有搬過，照平常收就是了（語音疊在上面，接收機把它當成雜訊）
        rx->duplex.reset();
        rx->rx.tuning().band_shift_hz = 0.0;
    } else {
        if (!valid_picture_layout(layout) || rx->rate != NBTV_DUPLEX_RATE) return -1;
        rx->duplex.emplace(static_cast<nbtv::DuplexLayout>(layout));
        rx->duplex->enable(true, false);
        rx->rx.tuning().band_shift_hz = nbtv::duplex_band_shift_hz(static_cast<nbtv::DuplexLayout>(layout));
    }
    rx->rx.reset();
    rx->down.reset();
    return 0;
}

void nbtv_rx_set_model(nbtv_rx* rx, const nbtv_model* model) {
    if (rx != nullptr) rx->rx.set_model(model != nullptr ? model->codec : nullptr);
}

void nbtv_rx_set_merge(nbtv_rx* rx, const nbtv_merge* merge) {
    if (rx != nullptr) rx->rx.set_merge(merge != nullptr ? merge->merge : nullptr);
}

void nbtv_rx_set_merging(nbtv_rx* rx, int enabled) {
    if (rx != nullptr) rx->rx.tuning().learned_merge = enabled != 0;
}

void nbtv_rx_set_decode_pictures(nbtv_rx* rx, int enabled) {
    if (rx != nullptr) rx->rx.tuning().skip_pictures = enabled == 0;
}

void nbtv_rx_set_band_shift_hz(nbtv_rx* rx, double hz) {
    if (rx != nullptr) rx->rx.tuning().band_shift_hz = std::isfinite(hz) ? hz : 0.0;
}

void nbtv_rx_push(nbtv_rx* rx, const float* samples, int count) {
    if (rx == nullptr || samples == nullptr || count <= 0) return;
    const std::span<const float> in(samples, static_cast<std::size_t>(count));
    if (rx->duplex) {
        // 先分出畫面那一段（DuplexRx 自己會整理壞掉的取樣），還原成 12 kHz 的取樣
        rx->duplex->push(in);
        rx->scratch.resize(rx->duplex->available_picture());
        rx->duplex->read_picture(rx->scratch);
        rx->rx.push(rx->scratch);
    } else if (rx->rate == nbtv::kSampleRate) {
        rx->rx.push(in);
    } else {
        // 先整理再重取樣：不然一個壞掉的取樣會被重取樣濾波器抹開成一小段
        nbtv::clean_samples(in, rx->clean);
        rx->scratch.clear();
        rx->down.process(rx->clean, rx->scratch);
        rx->rx.push(rx->scratch);
    }
}

void nbtv_rx_get_status(const nbtv_rx* rx, nbtv_rx_status* out) {
    if (rx == nullptr || out == nullptr) return;
    const nbtv::RxStatus s = rx->rx.status();
    *out = nbtv_rx_status{};
    out->synced = s.synced ? 1 : 0;
    out->mode_id = s.mode_id;
    out->snr_valid = s.snr_valid ? 1 : 0;
    out->snr_db = s.snr_db;
    out->freq_offset_hz = s.freq_offset_hz;
    out->frame_symbols_done = s.symbols_done;
    out->frame_symbols_total = s.symbols_total;
    out->input_level_db = s.input_level_db;
    out->frames_decoded = static_cast<int>(s.frames_decoded);
    out->frames_failed = static_cast<int>(s.frames_failed);
    out->frames_skipped = static_cast<int>(s.frames_skipped);
}

int nbtv_rx_poll_frame(nbtv_rx* rx, nbtv_rx_frame* out) {
    return nbtv_rx_poll_frame_with_hq_id(rx, out, nullptr);
}

int nbtv_rx_poll_frame_with_hq_id(nbtv_rx* rx, nbtv_rx_frame* out, nbtv_hq_picture_id* hq_id) {
    return nbtv_rx_poll_frame_with_tag(rx, out, hq_id, nullptr);
}

int nbtv_rx_poll_frame_with_tag(nbtv_rx* rx, nbtv_rx_frame* out, nbtv_hq_picture_id* hq_id, nbtv_contact_tag* tag) {
    if (rx == nullptr || out == nullptr) return 0;
    nbtv::RxFrame f;
    if (!rx->rx.poll(f)) return 0;
    if (tag) *tag = f.tag;
    if (hq_id) {
        *hq_id = {};
        hq_id->reception_id = f.hq_reception_id;
        hq_id->picture_number = f.hq_picture_number;
        std::strncpy(hq_id->callsign, f.hq_callsign.c_str(), NBTV_CALLSIGN_MAX);
    }
    std::memset(out, 0, sizeof *out);
    out->mode_id = f.mode_id;
    out->model_missing = f.model_missing ? 1 : 0;
    out->skipped = f.skipped ? 1 : 0;
    out->header_ok = f.header_ok ? 1 : 0;
    std::strncpy(out->callsign, f.callsign.c_str(), NBTV_CALLSIGN_MAX);
    out->sequence = f.header_ok ? f.sequence : -1;
    out->hq_groups = f.hq_groups;
    out->hq_received = f.hq_received;
    out->start_sample = f.start_sample;
    out->picture_start_sample = f.hq_reception_id ? f.hq_picture_start_sample : f.start_sample;
    out->snr_db = f.snr_db;
    out->freq_offset_hz = f.freq_offset_hz;
    out->image_width = f.image_width;
    out->image_height = f.image_height;
    // 畫面比緩衝區大是不會發生的（模式表在編譯期檢查過），多一道保險：放不下就當成沒有畫面
    if (f.decoded && !f.rgb.empty() && f.rgb.size() <= sizeof out->rgb &&
        f.rgb.size() == static_cast<std::size_t>(f.image_width) * static_cast<std::size_t>(f.image_height) * 3) {
        std::copy(f.rgb.begin(), f.rgb.end(), out->rgb);
        out->decoded = 1;
        out->decoded_model_id = f.decoded_model_id;
    }
    return 1;
}

/* ---- 頻譜 ---- */

nbtv_spectrum* nbtv_spectrum_create(int sample_rate) {
    if (!valid_rate(sample_rate)) return nullptr;
    nbtv_spectrum* sp = new nbtv_spectrum;
    sp->rate = sample_rate;
    return sp;
}

void nbtv_spectrum_destroy(nbtv_spectrum* sp) { delete sp; }

void nbtv_spectrum_reset(nbtv_spectrum* sp) {
    if (sp == nullptr) return;
    sp->spectrum.reset();
    sp->down.reset();
}

void nbtv_spectrum_push(nbtv_spectrum* sp, const float* samples, int count) {
    if (sp == nullptr || samples == nullptr || count <= 0) return;
    const std::span<const float> in(samples, static_cast<std::size_t>(count));
    if (sp->rate == nbtv::kSampleRate) {
        sp->spectrum.push(in);
    } else {
        nbtv::clean_samples(in, sp->clean);
        sp->scratch.clear();
        sp->down.process(sp->clean, sp->scratch);
        sp->spectrum.push(sp->scratch);
    }
}

int nbtv_spectrum_poll(nbtv_spectrum* sp, float* db) {
    if (sp == nullptr || db == nullptr) return 0;
    return sp->spectrum.poll({db, static_cast<std::size_t>(nbtv::kSpectrumBins)}) ? 1 : 0;
}

}  // extern "C"

/* ---- 語音與畫面一起送 ---- */

double nbtv_duplex_slow_factor(int layout) { return valid_layout(layout) ? nbtv::duplex_slow_factor(static_cast<nbtv::DuplexLayout>(layout)) : 0.0; }

double nbtv_duplex_picture_low_hz(int layout) { return valid_layout(layout) ? nbtv::duplex_picture_low(static_cast<nbtv::DuplexLayout>(layout)) : 0.0; }

double nbtv_duplex_picture_high_hz(int layout) { return valid_layout(layout) ? nbtv::duplex_picture_high(static_cast<nbtv::DuplexLayout>(layout)) : 0.0; }

double nbtv_duplex_voice_low_hz(int layout) { return valid_layout(layout) ? nbtv::duplex_voice_low(static_cast<nbtv::DuplexLayout>(layout)) : 0.0; }

double nbtv_duplex_voice_high_hz(int layout) { return valid_layout(layout) ? nbtv::duplex_voice_high(static_cast<nbtv::DuplexLayout>(layout)) : 0.0; }

double nbtv_duplex_band_shift_hz(int layout) { return valid_layout(layout) ? nbtv::duplex_band_shift_hz(static_cast<nbtv::DuplexLayout>(layout)) : 0.0; }

int nbtv_duplex_voice_codec(int layout) { return valid_layout(layout) ? nbtv::duplex_voice_codec(static_cast<nbtv::DuplexLayout>(layout)) : 0; }

nbtv_duplex_tx* nbtv_duplex_tx_create(int layout) {
    return valid_layout(layout) ? new nbtv_duplex_tx(static_cast<nbtv::DuplexLayout>(layout)) : nullptr;
}

void nbtv_duplex_tx_destroy(nbtv_duplex_tx* tx) { delete tx; }

void nbtv_duplex_tx_reset(nbtv_duplex_tx* tx) {
    if (tx != nullptr) tx->tx.reset();
}

void nbtv_duplex_tx_set_voice_gain_db(nbtv_duplex_tx* tx, float db) {
    if (tx != nullptr) tx->tx.set_voice_gain_db(db);
}

void nbtv_duplex_tx_push_picture(nbtv_duplex_tx* tx, const float* samples, int count) {
    if (tx == nullptr || samples == nullptr || count <= 0) return;
    nbtv::clean_samples(std::span<const float>(samples, static_cast<std::size_t>(count)), tx->clean);
    tx->tx.push_picture(tx->clean);
}

void nbtv_duplex_tx_push_voice(nbtv_duplex_tx* tx, const float* iq, int count) {
    if (tx == nullptr || iq == nullptr || count <= 0) return;
    tx->voice.resize(static_cast<std::size_t>(count));
    for (std::size_t i = 0; i < tx->voice.size(); ++i) tx->voice[i] = nbtv::cf(nbtv::clean_sample(iq[2 * i]), nbtv::clean_sample(iq[2 * i + 1]));
    tx->tx.push_voice(tx->voice);
}

int nbtv_duplex_tx_pending_picture(const nbtv_duplex_tx* tx) {
    return tx != nullptr ? static_cast<int>(std::min<std::size_t>(tx->tx.pending_picture(), INT_MAX)) : 0;
}

int nbtv_duplex_tx_pending_voice(const nbtv_duplex_tx* tx) {
    return tx != nullptr ? static_cast<int>(std::min<std::size_t>(tx->tx.pending_voice(), INT_MAX)) : 0;
}

void nbtv_duplex_tx_read(nbtv_duplex_tx* tx, float* samples, int count) {
    if (samples == nullptr || count <= 0) return;
    if (tx == nullptr) {
        std::fill_n(samples, count, 0.0f);
        return;
    }
    tx->tx.read(std::span<float>(samples, static_cast<std::size_t>(count)));
}

nbtv_duplex_rx* nbtv_duplex_rx_create(int layout) {
    return valid_layout(layout) ? new nbtv_duplex_rx(static_cast<nbtv::DuplexLayout>(layout)) : nullptr;
}

void nbtv_duplex_rx_destroy(nbtv_duplex_rx* rx) { delete rx; }

void nbtv_duplex_rx_reset(nbtv_duplex_rx* rx) {
    if (rx != nullptr) rx->rx.reset();
}

void nbtv_duplex_rx_enable(nbtv_duplex_rx* rx, int picture, int voice) {
    if (rx != nullptr) rx->rx.enable(picture != 0, voice != 0);
}

void nbtv_duplex_rx_push(nbtv_duplex_rx* rx, const float* samples, int count) {
    if (rx == nullptr || samples == nullptr || count <= 0) return;
    rx->rx.push(std::span<const float>(samples, static_cast<std::size_t>(count)));
}

int nbtv_duplex_rx_available_picture(const nbtv_duplex_rx* rx) {
    return rx != nullptr ? static_cast<int>(std::min<std::size_t>(rx->rx.available_picture(), INT_MAX)) : 0;
}

int nbtv_duplex_rx_available_voice(const nbtv_duplex_rx* rx) {
    return rx != nullptr ? static_cast<int>(std::min<std::size_t>(rx->rx.available_voice(), INT_MAX)) : 0;
}

int nbtv_duplex_rx_read_picture(nbtv_duplex_rx* rx, float* samples, int capacity) {
    if (rx == nullptr || samples == nullptr || capacity <= 0) return 0;
    return static_cast<int>(rx->rx.read_picture(std::span<float>(samples, static_cast<std::size_t>(capacity))));
}

int nbtv_duplex_rx_read_voice(nbtv_duplex_rx* rx, float* iq, int capacity) {
    if (rx == nullptr || iq == nullptr || capacity <= 0) return 0;
    rx->voice.resize(static_cast<std::size_t>(capacity));
    const std::size_t count = rx->rx.read_voice(rx->voice);
    for (std::size_t i = 0; i < count; ++i) {
        iq[2 * i] = rx->voice[i].real();
        iq[2 * i + 1] = rx->voice[i].imag();
    }
    return static_cast<int>(count);
}
