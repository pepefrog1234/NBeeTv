#include "voice.hpp"

#include <algorithm>
#include <cmath>

#include "i18n.hpp"
#include "nbtv/voice.h"

namespace nbtvgui {

namespace voice {

bool available() { return nbtv_voice_available() != 0; }

std::string codec_name() { return nbtv_voice_description(); }

const char* layout_key(VoiceLayout layout) {
    switch (layout) {
        case VoiceLayout::standard: return "standard";
        case VoiceLayout::narrow: return "narrow";
        case VoiceLayout::voice_only_v1: return "voice-only-v1";
        case VoiceLayout::voice_only_v2: return "voice-only-v2";
        case VoiceLayout::hf_split_v2: return "hf-split-v2";
    }
    return "standard";
}

VoiceLayout layout_from_key(std::string_view key) {
    for (const auto layout : kLayouts) {
        if (key == layout_key(layout)) return layout;
    }
    // 拿掉的短波疊加 V1、V2：一樣是給短波的模式，換成短波分頻 V2
    if (key == "overlay" || key == "overlay-v2") return VoiceLayout::hf_split_v2;
    return VoiceLayout::standard;
}

std::string layout_title(VoiceLayout layout) {
    switch (layout) {
        case VoiceLayout::standard: return L("標準");
        case VoiceLayout::narrow: return L("窄");
        case VoiceLayout::voice_only_v1: return L("純語音 V1");
        case VoiceLayout::voice_only_v2: return L("純語音 V2");
        case VoiceLayout::hf_split_v2: return L("短波分頻 V2");
    }
    return {};
}

bool supports(const ModeInfo* mode, VoiceLayout layout) {
    if (voice_only(layout)) return true;
    if (!mode) return false;
    return layout == VoiceLayout::hf_split_v2 ? !mode->fm() : mode->fm();
}

double slow_factor(VoiceLayout layout) { return nbtv_duplex_slow_factor(duplex_code(layout)); }

double slowest_factor(const ModeInfo& mode) {
    double slowest = 1.0;
    for (VoiceLayout layout : kLayouts) {
        if (supports(&mode, layout)) slowest = std::max(slowest, slow_factor(layout));
    }
    return slowest;
}

int gap_samples(VoiceLayout layout) {
    return nbtv_voice_gap_samples(nbtv_duplex_voice_codec(duplex_code(layout))) * (kSampleRate / NBTV_VOICE_SIGNAL_RATE);
}

}  // namespace voice

// ---------------------------------------------------------------- 發射端

std::unique_ptr<VoiceSender> VoiceSender::create(VoiceLayout layout, int /*mode_id*/, VoiceSource source) {
    nbtv_voice_tx* encoder = nbtv_voice_tx_create(nbtv_duplex_voice_codec(duplex_code(layout)));
    if (encoder == nullptr) return nullptr;
    // 語音和畫面一樣大（核心預設的 0 dB，和 CoreTransmitter::set_duplex 給的同一個值）
    nbtv_duplex_tx* mixer = nbtv_duplex_tx_create(duplex_code(layout));
    if (mixer == nullptr) {
        nbtv_voice_tx_destroy(encoder);
        return nullptr;
    }
    return std::unique_ptr<VoiceSender>(new VoiceSender(encoder, mixer, source));
}

VoiceSender::VoiceSender(nbtv_voice_tx* encoder, nbtv_duplex_tx* mixer, VoiceSource source)
    : encoder_(encoder), mixer_(mixer), source_(source), iq_(2 * 2048) {}

VoiceSender::~VoiceSender() {
    nbtv_voice_tx_destroy(encoder_);
    nbtv_duplex_tx_destroy(mixer_);
}

std::vector<float> VoiceSender::process(const float* speech, int count, double& input_level_db) {
    if (source_ == VoiceSource::video) {
        nbtv_voice_tx_push_movie(encoder_, speech, count);
        const double peak = nbtv_voice_tx_take_movie_peak(encoder_);
        input_level_db = 20.0 * std::log10(std::max(peak, 1e-6));
    } else {
        nbtv_voice_tx_push(encoder_, speech, count);
        double energy = 0;
        for (int i = 0; i < count; ++i) {
            if (std::isfinite(speech[i])) energy += static_cast<double>(speech[i]) * speech[i];
        }
        input_level_db = 10.0 * std::log10(std::max(energy / std::max(count, 1), 1e-12));
    }
    return drain();
}

std::vector<float> VoiceSender::finish() {
    nbtv_voice_tx_finish(encoder_);
    std::vector<float> out = drain();
    const std::vector<float> quiet(2 * 400, 0.0f);   // 50 毫秒的靜音
    nbtv_duplex_tx_push_voice(mixer_, quiet.data(), 400);
    const std::vector<float> rest = take();
    out.insert(out.end(), rest.begin(), rest.end());
    return out;
}

std::vector<float> VoiceSender::drain() {
    for (int n; (n = nbtv_voice_tx_read(encoder_, iq_.data(), static_cast<int>(iq_.size() / 2))) > 0;) nbtv_duplex_tx_push_voice(mixer_, iq_.data(), n);
    return take();
}

std::vector<float> VoiceSender::take() {
    const int pending = nbtv_duplex_tx_pending_voice(mixer_);
    std::vector<float> out(static_cast<std::size_t>(std::max(pending, 0)));
    if (pending > 0) nbtv_duplex_tx_read(mixer_, out.data(), pending);
    return out;
}

// ---------------------------------------------------------------- 接收端

std::unique_ptr<VoiceReceiver> VoiceReceiver::create(VoiceLayout layout) {
    nbtv_voice_rx* decoder = nbtv_voice_rx_create(nbtv_duplex_voice_codec(duplex_code(layout)));
    if (decoder == nullptr) return nullptr;
    nbtv_duplex_rx* splitter = nbtv_duplex_rx_create(duplex_code(layout));
    if (splitter == nullptr) {
        nbtv_voice_rx_destroy(decoder);
        return nullptr;
    }
    nbtv_duplex_rx_enable(splitter, 0, 1);   // 畫面那一路由另一個接收機自己分
    return std::unique_ptr<VoiceReceiver>(new VoiceReceiver(layout, splitter, decoder));
}

VoiceReceiver::VoiceReceiver(VoiceLayout layout, nbtv_duplex_rx* splitter, nbtv_voice_rx* decoder)
    : layout_(layout), splitter_(splitter), decoder_(decoder), iq_(2 * 2048), speech_(9600) {}

VoiceReceiver::~VoiceReceiver() {
    nbtv_duplex_rx_destroy(splitter_);
    nbtv_voice_rx_destroy(decoder_);
}

void VoiceReceiver::reset() {
    nbtv_duplex_rx_reset(splitter_);
    nbtv_voice_rx_reset(decoder_);
}

std::vector<float> VoiceReceiver::process(const float* samples, int count) {
    nbtv_duplex_rx_push(splitter_, samples, count);
    for (int n; (n = nbtv_duplex_rx_read_voice(splitter_, iq_.data(), static_cast<int>(iq_.size() / 2))) > 0;) nbtv_voice_rx_push(decoder_, iq_.data(), n);
    std::vector<float> out;
    for (int n; (n = nbtv_voice_rx_read(decoder_, speech_.data(), static_cast<int>(speech_.size()))) > 0;) out.insert(out.end(), speech_.begin(), speech_.begin() + n);
    return out;
}

VoiceReceiver::Status VoiceReceiver::status() const {
    nbtv_voice_rx_status raw{};
    nbtv_voice_rx_get_status(decoder_, &raw);
    Status status;
    status.synced = raw.synced != 0;
    status.snr_db = raw.snr_db;
    status.overs_ended = raw.overs_ended;
    return status;
}

void VoiceSnrHistory::append(int samples, VoiceReceiver::Status status) {
    const std::int64_t first = input_;
    input_ += samples;
    if (status.synced && std::isfinite(status.snr_db)) intervals_.push_back({first, input_, status.snr_db});
}

VoiceSnrHistory::Observation VoiceSnrHistory::observe(std::int64_t first, std::int64_t end) const {
    Observation result;
    for (auto it = intervals_.rbegin(); it != intervals_.rend() && it->end > first; ++it) {
        const auto overlap = std::min(end, it->end) - std::max(first, it->first);
        if (overlap > 0) {
            result.sum += it->db * static_cast<double>(overlap);
            result.samples += overlap;
        }
    }
    return result;
}

std::optional<double> VoiceSnrHistory::average(std::int64_t first, std::int64_t end) const {
    const auto result = observe(first, end);
    if (!result.samples) return std::nullopt;
    return result.sum / static_cast<double>(result.samples);
}

bool VoiceSnrHistory::mostly_synced(std::int64_t first, std::int64_t end) const {
    return first < end && observe(first, end).samples > (end - first) / 2;
}

void VoiceSnrHistory::trim() {
    // 最長的 HQ 圖（11 組，短波分頻）約 50 秒；再留一張的餘裕給延遲交付的畫面。
    const auto oldest = input_ - 120 * kSampleRate;
    while (!intervals_.empty() && intervals_.front().end <= oldest) intervals_.pop_front();
}

// ---------------------------------------------------------------- 發射時語音走的那一條路

VoiceTransmitPath::VoiceTransmitPath() {
    microphone_.on_samples = [this](std::vector<float> samples) {
        worker_.post([this, samples = std::move(samples)] { feed(samples); });
    };
}

VoiceTransmitPath::~VoiceTransmitPath() { stop(); }

bool VoiceTransmitPath::start(VoiceLayout layout, int mode_id, VoiceSource source, std::optional<SDL_AudioDeviceID> microphone, AudioOutput* output, std::string* error) {
    bool ready = false;
    worker_.sync([&] {
        sender_ = VoiceSender::create(layout, mode_id, source);
        output_ = output;
        active_ = sender_ != nullptr;
        ready = active_;
    });
    level_.store(-120.0);
    if (!ready) {
        if (error != nullptr) *error = L("語音的編解碼器開不起來");
        return false;
    }
    if (!microphone) return true;
    if (microphone_.start(*microphone, error)) return true;
    worker_.sync([this] { active_ = false; });
    return false;
}

void VoiceTransmitPath::speak(std::vector<float> samples) {
    worker_.post([this, samples = std::move(samples)] { feed(samples); });
}

void VoiceTransmitPath::finish() {
    microphone_.stop();
    worker_.sync([this] {
        if (!active_ || !sender_) return;
        active_ = false;
        const std::vector<float> tail = sender_->finish();
        if (output_ != nullptr) output_->finish_voice(tail);
    });
}

void VoiceTransmitPath::stop() {
    microphone_.stop();
    worker_.sync([this] {
        active_ = false;
        sender_.reset();
        output_ = nullptr;
    });
    level_.store(-120.0);
}

void VoiceTransmitPath::feed(const std::vector<float>& samples) {
    if (!active_ || !sender_ || samples.empty()) return;
    double input_level_db;
    const std::vector<float> voice = sender_->process(samples.data(), static_cast<int>(samples.size()), input_level_db);
    level_.store(input_level_db);
    if (!voice.empty() && output_ != nullptr) output_->enqueue_voice(voice.data(), voice.size());
}

}  // namespace nbtvgui
