// include/nbtv/voice.h 的實作：RADE、NORA、Mondrian 使用的 48 kHz 與 16 kHz 之間的重取樣、
// 把任意長度的輸入切成編解碼器要的大小、把輸出排好等人來取。
// 建置時沒有打開語音（NBTV_VOICE_RADE 是 0）的話，這裡只剩下「沒有」的那幾個函式。
#include "nbtv/voice.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <memory>
#include <numbers>
#include <span>
#include <vector>

#if NBTV_VOICE_RADE

#include "dsp.hpp"
#include "duplex.hpp"
#include "movie_level.hpp"
#include "nora_codec.hpp"
#include "rade_glue.h"

namespace {

constexpr int kCodecRate = 16000;  // 編解碼器用的語音取樣率
constexpr int kSpeechRatio = NBTV_VOICE_SPEECH_RATE / kCodecRate;
// 48 kHz 與 16 kHz 之間：留到 7.4 kHz，8.6 kHz 以上（會疊回 7.4 kHz 以下的部分）壓乾淨
constexpr double kSpeechPass = 7400.0, kSpeechStop = 8600.0;

// 等著被取走的資料：前面已經取走的夠多了就丟掉
void drop_consumed(std::vector<float>& buffer, std::size_t& read) {
    if (read >= 16384 && read * 2 >= buffer.size()) {
        buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(read));
        read = 0;
    }
}

}  // namespace

struct nbtv_voice_tx {
    nbtv_rade_tx* codec = nullptr;
    std::unique_ptr<nbtv::NoraModem> native;
    nbtv::duplex_detail::Resampler down{1, kSpeechRatio, NBTV_VOICE_SPEECH_RATE, kSpeechPass, kSpeechStop};
    std::vector<float> clean;
    std::vector<float> speech;  // 16 kHz、還沒湊滿一個語音幀的
    std::vector<float> block;   // 編解碼器一次寫出的訊號
    std::vector<float> iq;      // 等著被取走的訊號（I、Q 交錯）
    std::size_t iq_read = 0;
    nbtv::MovieVoiceLevel movie_level;
    int movie_peak_pcm = 0;
    bool movie_input = false;
    bool finished = false;

    void append_real(int n) {
        const auto pos = iq.size();
        iq.resize(pos + 2 * n, 0.0f);
        for (int i = 0; i < n; ++i) iq[pos + 2 * i] = block[i];
    }
};

static_assert(NBTV_VOICE_RADE_V1 == NBTV_RADE_V1 && NBTV_VOICE_RADE_V2 == NBTV_RADE_V2);
static_assert(NBTV_VOICE_RADE_V1 == nbtv::duplex_voice_codec(nbtv::DuplexLayout::Overlay) &&
              NBTV_VOICE_RADE_V2 == nbtv::duplex_voice_codec(nbtv::DuplexLayout::Standard));
static_assert(NBTV_VOICE_SIGNAL_RATE == nbtv::kDuplexVoiceRate);
static_assert(NBTV_VOICE_NORA_V1 == nbtv::duplex_voice_codec(nbtv::DuplexLayout::NoraV1) &&
              NBTV_VOICE_NORA_V2 == nbtv::duplex_voice_codec(nbtv::DuplexLayout::NoraV2) &&
              NBTV_VOICE_MONDRIAN == nbtv::duplex_voice_codec(nbtv::DuplexLayout::Mondrian));

int nbtv_voice_available(void) { return 1; }

const char* nbtv_voice_description(void) { return "FreeDV RADE V1 + V2 (rade_c " NBTV_VOICE_RADE_VERSION "), NORA V1 + V2, Mondrian"; }

const char* nbtv_voice_codec_name(int codec) {
    if (codec == NBTV_VOICE_NORA_V1) return "NORA V1";
    if (codec == NBTV_VOICE_NORA_V2) return "NORA V2";
    if (codec == NBTV_VOICE_MONDRIAN) return "Mondrian";
    return codec == NBTV_VOICE_RADE_V1 ? "FreeDV RADE V1" : codec == NBTV_VOICE_RADE_V2 ? "FreeDV RADE V2" : "";
}

int nbtv_voice_gap_samples(int codec) {
    return nbtv::NoraModem::supports(codec) ? nbtv::NoraModem::kRadioFrame : nbtv_rade_gap_samples(codec);
}

/* ---- 發射 ---- */

nbtv_voice_tx* nbtv_voice_tx_create(int codec) {
    auto tx = std::make_unique<nbtv_voice_tx>();
    if (nbtv::NoraModem::supports(codec)) {
        tx->native = nbtv::NoraModem::open(codec, true);
        if (!tx->native) return nullptr;
        tx->block.resize(6144); // nora2_tx_end includes a half-second closing sequence.
        return tx.release();
    }
    tx->codec = nbtv_rade_tx_open(codec);
    if (tx->codec == nullptr) return nullptr;
    tx->block.resize(2 * static_cast<std::size_t>(nbtv_rade_tx_max_samples(tx->codec)));
    return tx.release();
}

void nbtv_voice_tx_destroy(nbtv_voice_tx* tx) {
    if (tx == nullptr) return;
    if (tx->codec) nbtv_rade_tx_close(tx->codec);
    delete tx;
}

void nbtv_voice_tx_reset(nbtv_voice_tx* tx) {
    if (tx == nullptr) return;
    if (tx->native) tx->native->reset_tx();
    else nbtv_rade_tx_reset(tx->codec);
    tx->down.reset();
    tx->speech.clear();
    tx->iq.clear();
    tx->iq_read = 0;
    tx->movie_level = {};
    tx->movie_peak_pcm = 0;
    tx->movie_input = false;
    tx->finished = false;
}

namespace {

void encode_pending(nbtv_voice_tx* tx, bool finish) {
    constexpr std::size_t frame_size = NBTV_RADE_SPEECH_FRAME;
    if (finish && tx->speech.size() % frame_size != 0) {
        tx->speech.resize(tx->speech.size() + frame_size - tx->speech.size() % frame_size, 0.0f);
    }
    std::span<float> pending(tx->speech);
    // 以整個 120 ms 發送，避免把 V1 和 Mondrian 第一個符號多出的導頻誤認為超前的麥克風資料。
    const std::size_t batch = tx->native ? 2 * nbtv::NoraModem::kRadioFrame : frame_size;
    const std::size_t needed = finish ? frame_size : batch + (tx->movie_input ? frame_size : 0);
    while (pending.size() >= needed) {
        auto frame = pending.first(std::min(batch, pending.size()));
        if (tx->movie_input) {
            for (std::size_t j = 0; j < frame.size(); j += frame_size) {
                const auto rest = pending.subspan(j + frame_size);
                tx->movie_level.apply(frame.subspan(j, frame_size), rest.first(std::min(frame_size, rest.size())));
            }
        }
        pending = pending.subspan(frame.size());
        if (tx->native) {
            for (auto& sample : frame) {
                sample = std::clamp(sample, -1.0f, 1.0f);
                if (tx->movie_input) tx->movie_peak_pcm = std::max(tx->movie_peak_pcm, static_cast<int>(std::abs(sample) * 32768));
            }
            tx->append_real(tx->native->encode(frame.data(), static_cast<int>(frame.size()), tx->block.data()));
            continue;
        }
        const int n = nbtv_rade_tx_speech(tx->codec, frame.data(), tx->block.data(), tx->movie_input ? &tx->movie_peak_pcm : nullptr);
        tx->iq.insert(tx->iq.end(), tx->block.begin(), tx->block.begin() + 2 * n);
    }
    tx->speech.erase(tx->speech.begin(), tx->speech.end() - static_cast<std::ptrdiff_t>(pending.size()));
}

void push_speech(nbtv_voice_tx* tx, const float* speech, int count, bool movie) {
    if (tx == nullptr || speech == nullptr || count <= 0 || tx->finished) return;
    tx->movie_input = movie;
    drop_consumed(tx->iq, tx->iq_read);
    nbtv::clean_samples(std::span<const float>(speech, static_cast<std::size_t>(count)), tx->clean);
    if (!movie) {
        for (float& v : tx->clean) v = std::clamp(v, -1.0f, 1.0f);
    }
    tx->down.process(tx->clean, tx->speech);
    encode_pending(tx, false);
}

}  // namespace

void nbtv_voice_tx_push(nbtv_voice_tx* tx, const float* speech, int count) {
    push_speech(tx, speech, count, false);
}

void nbtv_voice_tx_push_movie(nbtv_voice_tx* tx, const float* speech, int count) {
    push_speech(tx, speech, count, true);
}

float nbtv_voice_tx_take_movie_peak(nbtv_voice_tx* tx) {
    if (tx == nullptr) return 0.0f;
    const float peak = tx->movie_peak_pcm / 32768.0f;
    tx->movie_peak_pcm = 0;
    return peak;
}

void nbtv_voice_tx_finish(nbtv_voice_tx* tx) {
    if (tx == nullptr || tx->finished) return;
    tx->finished = true;
    encode_pending(tx, true);
    if (tx->native) {
        tx->append_real(tx->native->finish(tx->block.data()));
        return;
    }
    const int n = nbtv_rade_tx_finish(tx->codec, tx->block.data());
    tx->iq.insert(tx->iq.end(), tx->block.begin(), tx->block.begin() + 2 * n);
}

int nbtv_voice_tx_available(const nbtv_voice_tx* tx) { return tx != nullptr ? static_cast<int>((tx->iq.size() - tx->iq_read) / 2) : 0; }

int nbtv_voice_tx_read(nbtv_voice_tx* tx, float* iq, int capacity) {
    if (tx == nullptr || iq == nullptr || capacity <= 0) return 0;
    const std::size_t count = std::min<std::size_t>(static_cast<std::size_t>(capacity), (tx->iq.size() - tx->iq_read) / 2);
    std::copy_n(tx->iq.begin() + static_cast<std::ptrdiff_t>(tx->iq_read), 2 * count, iq);
    tx->iq_read += 2 * count;
    return static_cast<int>(count);
}

/* ---- 接收 ---- */

namespace {

// V2 的循環字首每 128 個 8 kHz 取樣重複一次，原生頻偏追蹤涵蓋半個載波間距。
// 只在上游回報方向時補一個間距。查表的相位跨輸入區塊連續，沒有累積誤差。
constexpr int kPeriod = 128;
constexpr float kSpacingHz = static_cast<float>(NBTV_VOICE_SIGNAL_RATE) / kPeriod;
const auto kOscillator = [] {
    std::array<std::complex<float>, kPeriod> table;
    for (int i = 0; i < kPeriod; ++i) table[i] = std::polar(1.0f, -2 * std::numbers::pi_v<float> * i / kPeriod);
    return table;
}();

// 兩個數據機會各自調整取樣時脈，各自保留還不夠一個符號的取樣。
struct Decoder {
    std::unique_ptr<nbtv_rade_rx, decltype(&nbtv_rade_rx_close)> codec{nullptr, nbtv_rade_rx_close};
    std::vector<float> iq, decoded;
    int used = 0;
    int phase = 0;

    bool open(int version) {
        codec.reset(nbtv_rade_rx_open(version));
        if (!codec) return false;
        iq.resize(2 * nbtv_rade_rx_max_need(codec.get()));
        decoded.resize(nbtv_rade_rx_max_speech(codec.get()));
        return true;
    }

    void reset() {
        nbtv_rade_rx_reset(codec.get());
        used = phase = 0;
    }

    int remaining() const { return nbtv_rade_rx_need(codec.get()) - used; }
    bool synced() const { return nbtv_rade_rx_synced(codec.get()) != 0; }

    int feed(const float* samples, int count, int direction, int& ended) {
        float* dst = iq.data() + 2 * used;
        if (!direction) {
            std::transform(samples, samples + 2 * count, dst, nbtv::clean_sample);
        } else {
            for (int i = 0; i < count; ++i) {
                const std::complex<float> x(nbtv::clean_sample(samples[2 * i]), nbtv::clean_sample(samples[2 * i + 1]));
                const auto y = x * kOscillator[phase];
                phase = (phase + kPeriod + direction) % kPeriod;
                dst[2 * i] = y.real();
                dst[2 * i + 1] = y.imag();
            }
        }
        used += count;
        if (remaining()) return 0;
        used = 0;
        return nbtv_rade_rx_push(codec.get(), iq.data(), decoded.data(), &ended);
    }
};

}  // namespace

struct nbtv_voice_rx {
    std::unique_ptr<nbtv::NoraModem> native;
    std::vector<float> decoded;
    unsigned int modem_samples = 0;
    int quiet_samples = 0;
    static constexpr int kPreRoll = NBTV_VOICE_SIGNAL_RATE * 2 / 5;
    Decoder direct, shifted;
    nbtv::duplex_detail::Resampler up{kSpeechRatio, 1, kCodecRate, kSpeechPass, kSpeechStop};
    std::vector<float> speech;
    std::size_t speech_read = 0;
    int overs_ended = 0;
    int direction = 0;
    int trial_samples = 0;
    int trial_frames = 0;
    double trial_power = 0;
    std::complex<double> trial_correlation{};
    bool corrected = false;

    void reset_native() {
        native->reset_rx();
        // 起始訊號之前需要搜尋視窗。播放檔案或剛切換模式時也要能從第一個取樣開始收。
        constexpr std::array<float, nbtv::NoraModem::kChunk> quiet{};
        for (int i = 0; i < kPreRoll; i += quiet.size())
            native->decode(quiet.data(), static_cast<int>(quiet.size()), decoded.data());
        modem_samples = 0;
        quiet_samples = kPreRoll;
    }

    void receive_real(const float* iq, int count) {
        std::array<float, nbtv::NoraModem::kChunk> radio;
        while (count > 0) {
            const int n = std::min(count, static_cast<int>(radio.size()));
            for (int i = 0; i < n; ++i) radio[i] = nbtv::clean_sample(iq[2 * i]);
            iq += 2 * n;
            count -= n;
            // 長時間靜噪後突然恢復的底噪會讓導頻搜尋誤鎖。只略過完整的數位零，
            // 已收訊時仍解到尾端，保留結束標記與最後一幀。
            const bool silent = std::all_of(radio.begin(), radio.begin() + n, [](float v) { return v == 0; });
            if (silent && !modem_samples) continue;
            quiet_samples = silent ? std::min(quiet_samples + n, kPreRoll) : 0;
            modem_samples += n;
            const int m = native->decode(radio.data(), n, decoded.data());
            if (m > 0) up.process(std::span(decoded).first(m), speech);
            // Windows 的 long 是 32 位元，連續接收約 74.5 小時會超過上游的取樣索引範圍。
            constexpr unsigned hour = 3600u * NBTV_VOICE_SIGNAL_RATE;
            if (quiet_samples >= kPreRoll || (sizeof(long) == 4 && modem_samples >= 48 * hour)) {
                const auto state = native->status();
                if (!state.synced || modem_samples >= 70 * hour) {
                    overs_ended += state.overs_ended;
                    reset_native();
                }
            }
        }
    }

    nbtv_rade_rx* active() const { return (corrected ? shifted : direct).codec.get(); }

    void play(const Decoder& decoder, int count) {
        if (count) up.process(std::span(decoder.decoded).first(count), speech);
    }

    void tune(int next) {
        direction = next;
        trial_samples = trial_frames = 0;
        trial_power = 0;
        trial_correlation = {};
        corrected = false;
        if (direction) shifted.reset();
    }

    // 單音也可能讓錯誤的載波通過同步。以 2 ms 的間隔檢查整段試調資料：
    // 多載波的相位差會互相抵消，強單音則維持一致。只評估完整符號，與輸入分塊無關。
    void measure_trial(int size) {
        constexpr int lag = NBTV_VOICE_SIGNAL_RATE / 500;
        const auto& iq = shifted.iq;
        for (int i = 2 * lag; i < 2 * size; i += 2) {
            const std::complex<double> x(iq[i], iq[i + 1]);
            const std::complex<double> y(iq[i - 2 * lag], iq[i - 2 * lag + 1]);
            trial_correlation += x * std::conj(y);
            trial_power += (std::norm(x) + std::norm(y)) * 0.5;
        }
    }

    void step(const float* samples, int count) {
        int ended = 0;
        const int n = direct.feed(samples, count, 0, ended);
        if (!corrected && (direct.synced() || ended || n)) {
            // 原路正常時優先沿用，不為了試調頻打斷播放，也不重複計算結束標記。
            if (direction) tune(0);
            overs_ended += ended;
            play(direct, n);
            return;
        }
        if (!shifted.codec) return; // V1
        if (!direction) {
            if (direct.used) return; // 只在解完一個符號後檢查，不依賴輸入分塊的大小。
            const int hint = nbtv_rade_rx_mistune(direct.codec.get());
            if (hint) tune(hint);
            return;
        }

        int shifted_end = 0;
        const int symbol_size = shifted.used + count;
        const int m = shifted.feed(samples, count, direction, shifted_end);
        if (!corrected) {
            // 先在背景驗證。只有持續同步並解出兩個 40 ms 語音幀才改用校正路徑。
            trial_samples += count;
            if (!shifted.used) measure_trial(symbol_size);
            if (!shifted.synced()) trial_frames = 0;
            else if (m) ++trial_frames;
            if (shifted_end || trial_samples >= NBTV_VOICE_SIGNAL_RATE) {
                tune(0);
                return;
            }
            if (trial_frames < 2) return;
            if (std::abs(trial_correlation) >= 0.40 * trial_power) {
                tune(0);
                return;
            }
            corrected = true;
            up.reset();
        }
        play(shifted, m);
        overs_ended += shifted_end;
        if (shifted_end || !shifted.synced()) {
            // 不把上一段的頻移和偏移方向提示帶到下一台。
            tune(0);
            direct.reset();
            up.reset();
        }
    }
};

nbtv_voice_rx* nbtv_voice_rx_create(int codec) {
    auto rx = std::make_unique<nbtv_voice_rx>();
    if (nbtv::NoraModem::supports(codec)) {
        rx->native = nbtv::NoraModem::open(codec, false);
        if (!rx->native) return nullptr;
        rx->decoded.resize(rx->native->max_speech());
        rx->reset_native();
        return rx.release();
    }
    if (!rx->direct.open(codec)) return nullptr;
    if (codec == NBTV_VOICE_RADE_V2 && !rx->shifted.open(codec)) return nullptr;
    return rx.release();
}

void nbtv_voice_rx_destroy(nbtv_voice_rx* rx) { delete rx; }

void nbtv_voice_rx_reset(nbtv_voice_rx* rx) {
    if (!rx) return;
    if (rx->native) {
        rx->native->end_call.clear();
        rx->reset_native();
    } else rx->direct.reset();
    rx->tune(0);
    rx->up.reset();
    rx->speech.clear();
    rx->speech_read = 0;
    rx->overs_ended = 0;
}

void nbtv_voice_rx_push(nbtv_voice_rx* rx, const float* iq, int count) {
    if (rx && rx->native) rx->native->end_call.clear();
    if (!rx || !iq || count <= 0) return;
    drop_consumed(rx->speech, rx->speech_read);
    if (rx->native) {
        rx->receive_real(iq, count);
        return;
    }
    while (count > 0) {
        int n = std::min(count, rx->direct.remaining());
        if (rx->direction) n = std::min(n, rx->shifted.remaining());
        rx->step(iq, n);
        iq += 2 * n;
        count -= n;
    }
}

nbtv_voice_tuning nbtv_voice_rx_get_tuning(const nbtv_voice_rx* rx) {
    if (rx && rx->native) {
        nbtv_voice_tuning tuning{};
        rx->native->status(&tuning.offset_hz);
        return tuning;
    }
    if (!rx || !rx->shifted.codec) return {};
    auto* codec = rx->active();
    if (!nbtv_rade_rx_synced(codec)) return {0, 0, rx->direction};
    const float offset = nbtv_rade_rx_offset_hz(codec) + (rx->corrected ? kSpacingHz * rx->direction : 0);
    return {offset, rx->corrected, 0};
}

int nbtv_voice_rx_available(const nbtv_voice_rx* rx) { return rx != nullptr ? static_cast<int>(rx->speech.size() - rx->speech_read) : 0; }
int nbtv_voice_rx_tracking(const nbtv_voice_rx* rx) {
    if (rx && rx->native) return rx->native->status().synced;
    return rx && nbtv_rade_rx_tracking(rx->active());
}

const char* nbtv_voice_rx_callsign(const nbtv_voice_rx* rx) {
    if (!rx || !rx->native || rx->quiet_samples >= nbtv::NoraModem::kRadioFrame) return "";
    return rx->native->callsign();
}

const char* nbtv_voice_rx_ended_callsign(const nbtv_voice_rx* rx, float* snr_db) {
    const auto* modem = rx ? rx->native.get() : nullptr;
    if (snr_db) *snr_db = modem && !modem->end_call.empty() ? modem->end_snr : 0;
    return modem ? modem->end_call.c_str() : "";
}

int nbtv_voice_rx_read(nbtv_voice_rx* rx, float* speech, int capacity) {
    if (rx == nullptr || speech == nullptr || capacity <= 0) return 0;
    const std::size_t count = std::min<std::size_t>(static_cast<std::size_t>(capacity), rx->speech.size() - rx->speech_read);
    for (std::size_t i = 0; i < count; ++i) speech[i] = std::clamp(rx->speech[rx->speech_read + i], -1.0f, 1.0f);
    rx->speech_read += count;
    return static_cast<int>(count);
}

void nbtv_voice_rx_get_status(const nbtv_voice_rx* rx, nbtv_voice_rx_status* out) {
    if (out == nullptr) return;
    *out = nbtv_voice_rx_status{};
    if (rx == nullptr) return;
    if (rx->native) {
        *out = rx->native->status();
        out->overs_ended += rx->overs_ended;
        return;
    }
    auto* codec = rx->active();
    out->synced = nbtv_rade_rx_synced(codec);
    out->snr_db = nbtv_rade_rx_snr_db(codec);
    out->clock_ppm = nbtv_rade_rx_clock_ppm(codec);
    out->overs_ended = rx->overs_ended;
}

#else  // 沒有把編解碼器編進來

int nbtv_voice_available(void) { return 0; }
const char* nbtv_voice_description(void) { return ""; }
const char* nbtv_voice_codec_name(int) { return ""; }
int nbtv_voice_gap_samples(int) { return 0; }

nbtv_voice_tx* nbtv_voice_tx_create(int) { return nullptr; }
void nbtv_voice_tx_destroy(nbtv_voice_tx*) {}
void nbtv_voice_tx_reset(nbtv_voice_tx*) {}
void nbtv_voice_tx_push(nbtv_voice_tx*, const float*, int) {}
void nbtv_voice_tx_push_movie(nbtv_voice_tx*, const float*, int) {}
float nbtv_voice_tx_take_movie_peak(nbtv_voice_tx*) { return 0.0f; }
void nbtv_voice_tx_finish(nbtv_voice_tx*) {}
int nbtv_voice_tx_available(const nbtv_voice_tx*) { return 0; }
int nbtv_voice_tx_read(nbtv_voice_tx*, float*, int) { return 0; }

nbtv_voice_rx* nbtv_voice_rx_create(int) { return nullptr; }
void nbtv_voice_rx_destroy(nbtv_voice_rx*) {}
void nbtv_voice_rx_reset(nbtv_voice_rx*) {}
void nbtv_voice_rx_push(nbtv_voice_rx*, const float*, int) {}
int nbtv_voice_rx_available(const nbtv_voice_rx*) { return 0; }
int nbtv_voice_rx_tracking(const nbtv_voice_rx*) { return 0; }
const char* nbtv_voice_rx_callsign(const nbtv_voice_rx*) { return ""; }
const char* nbtv_voice_rx_ended_callsign(const nbtv_voice_rx*, float* snr_db) {
    if (snr_db) *snr_db = 0;
    return "";
}
int nbtv_voice_rx_read(nbtv_voice_rx*, float*, int) { return 0; }
nbtv_voice_tuning nbtv_voice_rx_get_tuning(const nbtv_voice_rx*) { return {}; }
void nbtv_voice_rx_get_status(const nbtv_voice_rx*, nbtv_voice_rx_status* out) {
    if (out != nullptr) *out = nbtv_voice_rx_status{};
}

#endif
