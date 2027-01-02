#include "voice.hpp"

#include <algorithm>
#include <cmath>

#include "i18n.hpp"

namespace nbtvgui {

namespace voice {

bool available() { return nbtv_voice_available() != 0; }

std::string codec_name() { return nbtv_voice_description(); }

const char* receive_key(ReceiveMode mode) {
    if (mode == ReceiveMode::automatic) return "auto";
    if (mode == ReceiveMode::image) return "image";
    return layout_key(receive_layout(mode));
}

std::string receive_title(ReceiveMode mode) {
    if (mode == ReceiveMode::automatic) return L("自動");
    if (mode == ReceiveMode::image) return L("影像");
    return layout_title(receive_layout(mode));
}

const char* layout_key(VoiceLayout layout) {
    switch (layout) {
        case VoiceLayout::standard: return "standard";
        case VoiceLayout::narrow: return "narrow";
        case VoiceLayout::voice_only_v1: return "voice-only-v1";
        case VoiceLayout::voice_only_v2: return "voice-only-v2";
        case VoiceLayout::hf_split_v2: return "hf-split-v2";
        case VoiceLayout::hf_split_nora_v2: return "hf-split-nora-v2";
        case VoiceLayout::standard_nora_v2: return "standard-nora-v2";
        case VoiceLayout::narrow_nora_v2: return "narrow-nora-v2";
        case VoiceLayout::nora_v1: return "nora-v1";
        case VoiceLayout::nora_v2: return "nora-v2";
        case VoiceLayout::mondrian: return "mondrian";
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
        case VoiceLayout::standard: return "RADE V2 · " + L("標準");
        case VoiceLayout::narrow: return "RADE V2 · " + L("窄");
        case VoiceLayout::standard_nora_v2: return "NORA V2 · " + L("標準");
        case VoiceLayout::narrow_nora_v2: return "NORA V2 · " + L("窄");
        case VoiceLayout::hf_split_nora_v2: return L("短波分頻 NORA V2");
        case VoiceLayout::voice_only_v1: return "RADE V1";
        case VoiceLayout::voice_only_v2: return "RADE V2";
        case VoiceLayout::hf_split_v2: return L("短波分頻 V2");
        case VoiceLayout::nora_v1: return "NORA V1";
        case VoiceLayout::nora_v2: return "NORA V2";
        case VoiceLayout::mondrian: return "Mondrian";
    }
    return {};
}

bool supports(const ModeInfo* mode, VoiceLayout layout) {
    if (voice_only(layout)) return true;
    if (!mode) return false;
    return hf_split(layout) ? !mode->fm() : mode->fm();
}

VoiceLayout picture_layout(const ModeInfo* mode, VoiceLayout preferred) {
    if (!voice_only(preferred) && supports(mode, preferred)) return preferred;
    // 切換短波與 FM 時沿用語音編解碼器，舊設定維持 RADE V2。
    if (mode && mode->fm()) return split_nora(preferred) ? VoiceLayout::standard_nora_v2 : VoiceLayout::standard;
    return split_nora(preferred) ? VoiceLayout::hf_split_nora_v2 : VoiceLayout::hf_split_v2;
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

int pause_mode(VoiceLayout layout) {
    switch (layout) {
        case VoiceLayout::hf_split_v2:
        case VoiceLayout::narrow: return NBTV_PAUSE_MODE_SPLIT_V2;
        case VoiceLayout::voice_only_v2: return NBTV_PAUSE_MODE_STANDARD_V2;
        case VoiceLayout::standard: return NBTV_PAUSE_MODE_FM_STANDARD_V2;
        case VoiceLayout::standard_nora_v2: return NBTV_PAUSE_MODE_FM_STANDARD_NORA_V2;
        case VoiceLayout::hf_split_nora_v2:
        case VoiceLayout::narrow_nora_v2: return NBTV_PAUSE_MODE_SPLIT_NORA_V2;
        case VoiceLayout::voice_only_v1: return NBTV_PAUSE_MODE_PURE_V1;
        case VoiceLayout::nora_v1: return NBTV_PAUSE_MODE_NORA_V1;
        case VoiceLayout::nora_v2: return NBTV_PAUSE_MODE_NORA_V2;
        case VoiceLayout::mondrian: return NBTV_PAUSE_MODE_MONDRIAN;
    }
    return NBTV_PAUSE_MODE_SPLIT_V2;
}

double voice_low_hz(VoiceLayout layout) { return nbtv_duplex_voice_low_hz(duplex_code(layout)); }

double voice_high_hz(VoiceLayout layout) { return nbtv_duplex_voice_high_hz(duplex_code(layout)); }

std::string voice_band_text(VoiceLayout layout) {
    return std::to_string(static_cast<int>(std::lround(voice_low_hz(layout)))) + "–" +
           std::to_string(static_cast<int>(std::lround(voice_high_hz(layout)))) + " Hz";
}

}  // namespace voice

// ---------------------------------------------------------------- 發射調變波形緩衝

void TxWaveformBuffer::reset() {
    bins_.clear();
    cur_low_ = 0;
    cur_high_ = 0;
    cur_energy_ = 0;
    cur_count_ = 0;
    ++version_;
}

void TxWaveformBuffer::push(const float* samples, std::size_t count) {
    if (samples == nullptr || count == 0) return;
    bool appended = false;
    for (std::size_t i = 0; i < count; ++i) {
        const float raw = samples[i];
        const float v = std::isfinite(raw) ? std::clamp(raw, -1.0f, 1.0f) : 0.0f;
        if (cur_count_ == 0) {
            cur_low_ = v;
            cur_high_ = v;
            cur_energy_ = static_cast<double>(v) * static_cast<double>(v);
            cur_count_ = 1;
        } else {
            if (v < cur_low_) cur_low_ = v;
            if (v > cur_high_) cur_high_ = v;
            cur_energy_ += static_cast<double>(v) * static_cast<double>(v);
            ++cur_count_;
        }
        if (cur_count_ >= kSamplesPerBin) {
            const float rms = static_cast<float>(std::sqrt(cur_energy_ / static_cast<double>(cur_count_)));
            if (bins_.size() >= kBins) bins_.pop_front();
            bins_.push_back(TxWaveformBin{cur_low_, cur_high_, rms});
            cur_low_ = 0;
            cur_high_ = 0;
            cur_energy_ = 0;
            cur_count_ = 0;
            appended = true;
        }
    }
    if (appended) ++version_;
}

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

static double microphone_level(const float* speech, int count) {
    double energy = 0;
    for (int i = 0; i < count; ++i) {
        if (std::isfinite(speech[i])) energy += static_cast<double>(speech[i]) * speech[i];
    }
    return 10.0 * std::log10(std::max(energy / std::max(count, 1), 1e-12));
}

std::vector<float> VoiceSender::process(const float* speech, int count, double& input_level_db) {
    if (source_ == VoiceSource::video) {
        nbtv_voice_tx_push_movie(encoder_, speech, count);
        const double peak = nbtv_voice_tx_take_movie_peak(encoder_);
        input_level_db = 20.0 * std::log10(std::max(peak, 1e-6));
    } else {
        nbtv_voice_tx_push(encoder_, speech, count);
        input_level_db = microphone_level(speech, count);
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

std::unique_ptr<VoiceReceiver> VoiceReceiver::create(ReceiveMode mode) {
    if (mode != ReceiveMode::automatic) return create(voice::receive_layout(mode), true);
    auto* follower = nbtv_voice_follow_rx_create_auto();
    if (!follower) return nullptr;
    return std::unique_ptr<VoiceReceiver>(new VoiceReceiver(VoiceLayout::standard, nullptr, nullptr, follower));
}

std::unique_ptr<VoiceReceiver> VoiceReceiver::create(VoiceLayout layout, bool follow_pause) {
    if (follow_pause && !voice_only(layout) && nbtv_duplex_voice_codec(duplex_code(layout)) == NBTV_VOICE_RADE_V2) {
        auto* follower = nbtv_voice_follow_rx_create();
        if (!follower) return nullptr;
        return std::unique_ptr<VoiceReceiver>(new VoiceReceiver(layout, nullptr, nullptr, follower));
    }
    nbtv_voice_rx* decoder = nbtv_voice_rx_create(nbtv_duplex_voice_codec(duplex_code(layout)));
    if (decoder == nullptr) return nullptr;
    nbtv_duplex_rx* splitter = nbtv_duplex_rx_create(duplex_code(layout));
    if (splitter == nullptr) {
        nbtv_voice_rx_destroy(decoder);
        return nullptr;
    }
    nbtv_duplex_rx_enable(splitter, 0, 1);   // 畫面那一路由另一個接收機自己分
    return std::unique_ptr<VoiceReceiver>(new VoiceReceiver(layout, splitter, decoder, nullptr));
}

VoiceReceiver::VoiceReceiver(VoiceLayout layout, nbtv_duplex_rx* splitter, nbtv_voice_rx* decoder, nbtv_voice_follow_rx* follower)
    : layout_(layout), splitter_(splitter), decoder_(decoder), follower_(follower),
      iq_(splitter ? 2 * 2048 : 0), speech_(decoder ? 9600 : 0) {}

VoiceReceiver::~VoiceReceiver() {
    nbtv_voice_follow_rx_destroy(follower_);
    nbtv_duplex_rx_destroy(splitter_);
    nbtv_voice_rx_destroy(decoder_);
}

void VoiceReceiver::reset() {
    if (follower_) return nbtv_voice_follow_rx_reset(follower_);
    nbtv_duplex_rx_reset(splitter_);
    nbtv_voice_rx_reset(decoder_);
}

std::vector<float> VoiceReceiver::process(const float* samples, int count) {
    if (follower_) {
        nbtv_voice_follow_rx_push(follower_, samples, count);
        const int n = nbtv_voice_follow_rx_available(follower_);
        std::vector<float> out(static_cast<std::size_t>(n));
        nbtv_voice_follow_rx_read(follower_, out.data(), n);
        return out;
    }
    nbtv_duplex_rx_push(splitter_, samples, count);
    for (int n; (n = nbtv_duplex_rx_read_voice(splitter_, iq_.data(), static_cast<int>(iq_.size() / 2))) > 0;) nbtv_voice_rx_push(decoder_, iq_.data(), n);
    std::vector<float> out;
    for (int n; (n = nbtv_voice_rx_read(decoder_, speech_.data(), static_cast<int>(speech_.size()))) > 0;) out.insert(out.end(), speech_.begin(), speech_.begin() + n);
    return out;
}

bool VoiceReceiver::standard() const { return nbtv_voice_follow_rx_standard(follower_) != 0; }

VoiceReceiver::Status VoiceReceiver::status() const {
    nbtv_voice_rx_status raw{};
    if (follower_) nbtv_voice_follow_rx_get_status(follower_, &raw);
    else nbtv_voice_rx_get_status(decoder_, &raw);
    Status status;
    status.synced = raw.synced != 0;
    status.snr_db = raw.snr_db;
    status.overs_ended = raw.overs_ended;
    return status;
}

nbtv_voice_tuning VoiceReceiver::tuning() const {
    return follower_ ? nbtv_voice_follow_rx_get_tuning(follower_) : nbtv_voice_rx_get_tuning(decoder_);
}

std::optional<VoiceReceiver::Report> VoiceReceiver::report() const {
    if (!follower_) {
        const auto decoded = status();
        if (!voice_only(layout_) || !decoded.synced || !std::isfinite(decoded.snr_db)) return std::nullopt;
        const char* call = nbtv_voice_rx_callsign(decoder_);
        return Report{layout_, decoded.snr_db, call ? call : ""};
    }
    float db = 0;
    const int band = nbtv_voice_follow_rx_report(follower_, &db);
    if (!std::isfinite(db)) return std::nullopt;
    const char* call = nbtv_voice_follow_rx_callsign(follower_);
    switch (band) {
        case NBTV_VOICE_REPORT_SPLIT: return Report{VoiceLayout::standard, db};
        case NBTV_VOICE_REPORT_SPLIT_NORA_V2: return Report{VoiceLayout::standard_nora_v2, db};
        case NBTV_VOICE_REPORT_V1: return Report{VoiceLayout::voice_only_v1, db};
        case NBTV_VOICE_REPORT_STANDARD: return Report{VoiceLayout::voice_only_v2, db};
        case NBTV_VOICE_REPORT_NORA_V1: return Report{VoiceLayout::nora_v1, db, call ? call : ""};
        case NBTV_VOICE_REPORT_NORA_V2: return Report{VoiceLayout::nora_v2, db, call ? call : ""};
        case NBTV_VOICE_REPORT_MONDRIAN: return Report{VoiceLayout::mondrian, db, call ? call : ""};
        default: return std::nullopt;
    }
}

std::optional<VoiceReceiver::Report> VoiceReceiver::ending_report() const {
    // NORA V2 的最後一塊可能在失去同步時才解出呼號。
    if (!follower_ && layout_ != VoiceLayout::nora_v2) return std::nullopt;
    float db = 0;
    const char* call = follower_ ? nbtv_voice_follow_rx_ended_callsign(follower_, &db)
                                 : nbtv_voice_rx_ended_callsign(decoder_, &db);
    if (!call || !*call || !std::isfinite(db)) return std::nullopt;
    return Report{VoiceLayout::nora_v2, db, call};
}

void VoiceSnrHistory::append(int samples, VoiceReceiver::Status status, Band band) {
    const std::int64_t first = input_;
    input_ += samples;
    if (status.synced && std::isfinite(status.snr_db)) intervals_.push_back({first, input_, status.snr_db, band});
}

VoiceSnrHistory::Observation VoiceSnrHistory::observe(std::int64_t first, std::int64_t end, bool split_only) const {
    Observation result;
    for (auto it = intervals_.rbegin(); it != intervals_.rend() && it->end > first; ++it) {
        if (split_only && it->band == Band::pure) continue;
        const auto overlap = std::min(end, it->end) - std::max(first, it->first);
        if (overlap > 0) {
            // 切換編解碼器的邊界可能落在同一張圖內，不能合併不同波形的 SNR 或送出錯誤通報。
            if (split_only && result.samples && result.band != it->band) return {};
            result.band = it->band;
            result.sum += it->db * static_cast<double>(overlap);
            result.samples += overlap;
        }
    }
    return result;
}

std::optional<double> VoiceSnrHistory::average(std::int64_t first, std::int64_t end, bool* nora) const {
    const auto result = observe(first, end, true);
    if (nora) *nora = result.band == Band::split_nora;
    if (!result.samples) return std::nullopt;
    return result.sum / static_cast<double>(result.samples);
}

bool VoiceSnrHistory::mostly_synced(std::int64_t first, std::int64_t end) const {
    return first < end && observe(first, end, false).samples > (end - first) / 2;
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

std::uint64_t VoiceTransmitPath::waveform_version() const {
    std::lock_guard<std::mutex> lock(waveform_mutex_);
    return waveform_.version();
}

std::vector<TxWaveformBin> VoiceTransmitPath::waveform_snapshot(std::uint64_t& version) const {
    std::lock_guard<std::mutex> lock(waveform_mutex_);
    version = waveform_.version();
    return std::vector<TxWaveformBin>(waveform_.bins().begin(), waveform_.bins().end());
}

void VoiceTransmitPath::reset_metrics() {
    level_.store(-120.0);
    std::lock_guard<std::mutex> lock(waveform_mutex_);
    waveform_.reset();
}

bool VoiceTransmitPath::start(VoiceLayout layout, int mode_id, VoiceSource source, std::optional<SDL_AudioDeviceID> microphone,
                              AudioOutput* output, std::string* error, bool switch_on_pause) {
    bool ready = false;
    const bool use_pause = source == VoiceSource::microphone && switch_on_pause;
    worker_.sync([&] {
        pause_tx_.reset(use_pause ? nbtv_pause_tx_create() : nullptr);
        if (pause_tx_ && !nbtv_pause_tx_set_mode(pause_tx_.get(), voice::pause_mode(layout))) pause_tx_.reset();
        sender_ = use_pause ? nullptr : VoiceSender::create(layout, mode_id, source);
        output_ = output;
        active_ = sender_ != nullptr || pause_tx_ != nullptr;
        ready = active_;
    });
    reset_metrics();
    if (!ready) {
        if (error != nullptr) *error = L("語音的編解碼器開不起來");
        return false;
    }
    if (!microphone) return true;
    if (microphone_.start(*microphone, error)) return true;
    worker_.sync([this] {
        active_ = false;
        pause_tx_.reset();
        sender_.reset();
    });
    return false;
}

bool VoiceTransmitPath::is_hot_switch_active() const {
    bool active = false;
    const_cast<Worker&>(worker_).sync([&] { active = active_ && pause_tx_ != nullptr; });
    return active;
}

void VoiceTransmitPath::speak(std::vector<float> samples) {
    worker_.post([this, samples = std::move(samples)] { feed(samples); });
}

std::vector<float> VoiceTransmitPath::take_pause_audio() {
    const int n = nbtv_pause_tx_available(pause_tx_.get());
    if (n <= 0) return {};
    std::vector<float> samples(static_cast<std::size_t>(n));
    samples.resize(static_cast<std::size_t>(nbtv_pause_tx_read(pause_tx_.get(), samples.data(), n)));
    return samples;
}

std::optional<std::int64_t> VoiceTransmitPath::switch_mode(int mode) {
    std::optional<std::int64_t> end;
    worker_.sync([&] {
        if (active_ && pause_tx_ && output_ && nbtv_pause_tx_set_mode(pause_tx_.get(), mode)) {
            if (mode == NBTV_PAUSE_MODE_OFF) reset_metrics();
            end = output_->enqueue_voice_boundary(take_pause_audio());
        }
    });
    return end;
}

std::optional<std::int64_t> VoiceTransmitPath::switch_band(bool standard) {
    return switch_mode(standard ? NBTV_PAUSE_MODE_STANDARD_V2 : NBTV_PAUSE_MODE_SPLIT_V2);
}

std::optional<std::int64_t> VoiceTransmitPath::finish_movie_for_hot_switch() {
    std::optional<std::int64_t> end;
    worker_.sync([&] {
        if (active_ && sender_ && output_) {
            active_ = false;
            const auto tail = sender_->finish();
            sender_.reset();
            level_.store(-120.0);
            end = output_->enqueue_voice_boundary(tail);
        }
    });
    return end;
}

void VoiceTransmitPath::finish() {
    microphone_.stop();
    worker_.sync([this] {
        if (!active_) return;
        active_ = false;
        if (pause_tx_) nbtv_pause_tx_finish(pause_tx_.get());
        const auto tail = pause_tx_ ? take_pause_audio() : sender_->finish();
        if (output_ != nullptr) output_->finish_voice(tail);
    });
}

void VoiceTransmitPath::stop() {
    microphone_.stop();
    worker_.sync([this] {
        active_ = false;
        sender_.reset();
        pause_tx_.reset();
        output_ = nullptr;
    });
    reset_metrics();
}

void VoiceTransmitPath::feed(const std::vector<float>& samples) {
    if (!active_ || samples.empty()) return;
    double input_level_db = -120.0;
    const int count = static_cast<int>(samples.size());
    const bool muted_pause = pause_tx_ && nbtv_pause_tx_mode(pause_tx_.get()) == NBTV_PAUSE_MODE_OFF;
    std::vector<float> voice;
    if (pause_tx_) {
        nbtv_pause_tx_push(pause_tx_.get(), samples.data(), count);
        voice = take_pause_audio();
        if (!muted_pause) input_level_db = microphone_level(samples.data(), count);
    } else {
        voice = sender_->process(samples.data(), count, input_level_db);
    }
    if (!muted_pause) {
        level_.store(input_level_db);
        std::lock_guard<std::mutex> lock(waveform_mutex_);
        waveform_.push(samples.data(), samples.size());
    }
    if (!voice.empty() && output_ != nullptr) output_->enqueue_voice(voice.data(), voice.size());
}

}  // namespace nbtvgui
