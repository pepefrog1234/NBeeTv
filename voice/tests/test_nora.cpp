// Offline microphone → real SSB audio → manual and automatic decoders.
#include "check.hpp"
#include "duplex.hpp"
#include "link_util.hpp"
#include "nbtv/nbtv.h"
#include "nbtv/voice.h"
#include "wav.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <random>
#include <span>
#include <vector>

namespace {
constexpr int rate = NBTV_VOICE_SPEECH_RATE;
struct Mode {
    int layout, codec, hot, report;
    int low, high;
};
constexpr Mode modes[]{
    {NBTV_DUPLEX_NORA_V1, NBTV_VOICE_NORA_V1, NBTV_PAUSE_MODE_NORA_V1, NBTV_VOICE_REPORT_NORA_V1, 800, 2200},
    {NBTV_DUPLEX_NORA_V2, NBTV_VOICE_NORA_V2, NBTV_PAUSE_MODE_NORA_V2, NBTV_VOICE_REPORT_NORA_V2, 1100, 1900},
    {NBTV_DUPLEX_MONDRIAN, NBTV_VOICE_MONDRIAN, NBTV_PAUSE_MODE_MONDRIAN, NBTV_VOICE_REPORT_MONDRIAN, 350, 2650},
};

void manual(Mode mode, std::span<const float> mic) {
    CHECK_EQ(nbtv_duplex_voice_codec(mode.layout), mode.codec);
    CHECK_EQ(nbtv_duplex_voice_low_hz(mode.layout), mode.low);
    CHECK_EQ(nbtv_duplex_voice_high_hz(mode.layout), mode.high);
    CHECK_EQ(nbtv_duplex_picture_high_hz(mode.layout), 0);
    CHECK_EQ(nbtv_voice_gap_samples(mode.codec), 960);
    auto* tx = nbtv_voice_tx_create(mode.codec);
    auto* rx = nbtv_voice_rx_create(mode.codec);
    auto* mixer = nbtv_duplex_tx_create(mode.layout);
    auto* splitter = nbtv_duplex_rx_create(mode.layout);
    CHECK(tx && rx && mixer && splitter);
    if (!tx || !rx || !mixer || !splitter) return;
    nbtv_duplex_tx_push_picture(mixer, mic.data(), 1200);
    CHECK_EQ(nbtv_duplex_tx_pending_picture(mixer), 0);
    nbtv_voice_tx_push(tx, mic.data(), 7351);
    nbtv_voice_tx_reset(tx);
    CHECK_EQ(nbtv_voice_tx_available(tx), 0);
    while (!mic.empty()) {
        const int n = static_cast<int>(std::min<std::size_t>(mic.size(), 1139));
        nbtv_voice_tx_push(tx, mic.data(), n);
        mic = mic.subspan(n);
    }
    nbtv_voice_tx_finish(tx);
    const int count = nbtv_voice_tx_available(tx);
    nbtv_voice_tx_finish(tx);
    CHECK_EQ(nbtv_voice_tx_available(tx), count);
    std::vector<float> data(2 * count);
    CHECK_EQ(nbtv_voice_tx_read(tx, data.data(), count), count);
    for (int i = 0; i < count; ++i) CHECK(std::isfinite(data[2*i]) && data[2*i+1] == 0);
    nbtv_duplex_tx_push_voice(mixer, data.data(), count);
    std::vector<float> radio(count * 6 + rate);
    CHECK_EQ(nbtv_duplex_tx_pending_voice(mixer), count * 6);
    nbtv_duplex_tx_read(mixer, radio.data(), count * 6);
    nbtv_duplex_rx_push(splitter, radio.data(), static_cast<int>(radio.size()));
    CHECK_EQ(nbtv_duplex_rx_read_picture(splitter, data.data(), 1), 0);
    bool synced = false;
    nbtv_voice_rx_status status{};
    while (int n = nbtv_duplex_rx_read_voice(splitter, data.data(), 271)) {
        nbtv_voice_rx_push(rx, data.data(), n);
        nbtv_voice_rx_get_status(rx, &status);
        if (status.synced) {
            synced = true;
            CHECK(std::isfinite(status.snr_db) && std::isfinite(nbtv_voice_rx_get_tuning(rx).offset_hz));
        }
    }
    const int samples = nbtv_voice_rx_available(rx);
    std::printf("%s manual %.3fs ends %d\n", nbtv_voice_codec_name(mode.codec), double(samples)/rate, status.overs_ended);
    CHECK(synced && !status.synced);
    CHECK_EQ(status.overs_ended, 1);
    CHECK(samples > 3 * rate && samples < 5 * rate);
    // 包含從第一個取樣開始發射的起始幀，以及與結束標記同時到達的尾音。
    auto* automatic = nbtv_voice_follow_rx_create_auto();
    CHECK(automatic);
    nbtv_voice_follow_rx_push(automatic, radio.data(), static_cast<int>(radio.size()));
    CHECK_EQ(nbtv_voice_follow_rx_available(automatic), samples);
    nbtv_voice_follow_rx_get_status(automatic, &status);
    CHECK_EQ(status.overs_ended, 1);
    nbtv_voice_follow_rx_destroy(automatic);
    std::vector<float> heard(samples);
    CHECK_EQ(nbtv_voice_rx_read(rx, heard.data(), samples), samples);
    CHECK(std::all_of(heard.begin(), heard.end(), [](float x){ return std::isfinite(x) && std::abs(x) <= 1; }));
    CHECK(std::any_of(heard.begin(), heard.end(), [](float x){ return std::abs(x) > .01f; }));
    nbtv_voice_rx_reset(rx);
    nbtv_voice_rx_get_status(rx, &status);
    CHECK(!status.synced && status.overs_ended == 0 && !nbtv_voice_rx_available(rx));
    nbtv_voice_rx_destroy(rx);
    nbtv_voice_tx_destroy(tx);
    nbtv_duplex_rx_destroy(splitter);
    nbtv_duplex_tx_destroy(mixer);
}

// Use the same two independent TX queues as the apps. A legacy picture
// receiver must still decode every frame while both voice followers hear NORA.
void with_picture(std::span<const float> mic, bool narrow) {
    const int layout = narrow ? NBTV_DUPLEX_NARROW_NORA_V2 : NBTV_DUPLEX_STANDARD_NORA_V2;
    const int picture_layout = narrow ? NBTV_DUPLEX_NARROW : NBTV_DUPLEX_STANDARD;
    const int hot = narrow ? NBTV_PAUSE_MODE_SPLIT_NORA_V2 : NBTV_PAUSE_MODE_FM_STANDARD_NORA_V2;
    CHECK_EQ(nbtv_duplex_voice_codec(layout), NBTV_VOICE_NORA_V2);
    CHECK_EQ(nbtv_duplex_voice_low_hz(layout), 390);
    CHECK_EQ(nbtv_duplex_voice_high_hz(layout), 1190);
    CHECK_EQ(nbtv_duplex_slow_factor(layout), nbtv_duplex_slow_factor(picture_layout));
    CHECK_EQ(nbtv_duplex_band_shift_hz(layout), nbtv_duplex_band_shift_hz(picture_layout));
    const auto& mode = *nbtv::find_mode(narrow ? 14 : 3);
    constexpr int frames = 3;
    const auto& picture = link_util::burst(mode, frames, "N0CALL");
    auto* mux = nbtv_duplex_tx_create(layout);
    auto* tx = nbtv_pause_tx_create();
    CHECK(mux && tx);
    CHECK(nbtv_pause_tx_set_mode(tx, hot));
    nbtv_pause_tx_push(tx, mic.data(), static_cast<int>(mic.size()));
    nbtv_pause_tx_finish(tx);
    nbtv_duplex_tx_push_picture(mux, picture.data(), static_cast<int>(picture.size()));
    const int picture_count = nbtv_duplex_tx_pending_picture(mux);
    const int voice_count = nbtv_pause_tx_available(tx);
    std::vector<float> air(std::max(picture_count, voice_count) + rate), speech(voice_count);
    nbtv_duplex_tx_read(mux, air.data(), picture_count);
    CHECK_EQ(nbtv_pause_tx_read(tx, speech.data(), voice_count), voice_count);
    nbtv_duplex_tx_destroy(mux);
    nbtv_pause_tx_destroy(tx);
    const int overlap = std::min(picture_count, voice_count);
    const double ratio = 10 * std::log10(link_util::mean_power(std::span(speech).first(overlap)) /
                                        link_util::mean_power(std::span(air).first(overlap)));
    CHECK(std::abs(ratio) < 1.0);
    for (int i = 0; i < voice_count; ++i) air[i] += speech[i];
    CHECK(std::all_of(air.begin(), air.end(), [](float x) { return std::isfinite(x) && std::abs(x) < 1; }));
    nbtv::DuplexRx splitter(static_cast<nbtv::DuplexLayout>(picture_layout));
    splitter.push(air);
    std::vector<float> rx_picture(splitter.available_picture());
    splitter.read_picture(rx_picture);
    nbtv::Receiver rx;
    link_util::attach_models(rx);
    rx.tuning().band_shift_hz = nbtv_duplex_band_shift_hz(picture_layout);
    int good = 0;
    for (const auto& frame : link_util::run_receiver(rx, rx_picture)) {
        if (frame.decoded && frame.header_ok && frame.mode_id == mode.id && frame.callsign == "N0CALL") ++good;
    }
    CHECK_EQ(good, frames);
    for (bool automatic : {false, true}) {
        auto* follow = automatic ? nbtv_voice_follow_rx_create_auto() : nbtv_voice_follow_rx_create();
        bool heard = false;
        int bad = 0;
        for (int i = 0; i < static_cast<int>(air.size()); i += 961) {
            nbtv_voice_follow_rx_push(follow, air.data() + i, std::min(961, static_cast<int>(air.size()) - i));
            const int report = nbtv_voice_follow_rx_report(follow, nullptr);
            if (report == NBTV_VOICE_REPORT_SPLIT_NORA_V2) heard = true;
            else if (report != NBTV_VOICE_REPORT_NONE) ++bad;
        }
        nbtv_voice_rx_status status{};
        nbtv_voice_follow_rx_get_status(follow, &status);
        const int samples = nbtv_voice_follow_rx_available(follow);
        std::printf("NORA V2 + mode %d (%s) %d/%d frames, speech %.3fs, ratio %.2f dB, wrong reports %d\n",
                    mode.id, automatic ? "auto" : "image", good, frames, double(samples)/rate, ratio, bad);
        CHECK(heard && bad == 0);
        CHECK_EQ(status.overs_ended, 1);
        CHECK(samples > 3 * rate && samples < 5 * rate);
        nbtv_voice_follow_rx_destroy(follow);
    }
}

void automatic(std::span<const float> mic) {
    auto* tx = nbtv_pause_tx_create();
    auto* rx = nbtv_voice_follow_rx_create_auto();
    CHECK(tx && rx);
    if (!tx || !rx) return;
    // 開啟靜噪後突然出現的寬頻底噪不能觸發語音播放。
    std::mt19937 rng(66);
    std::normal_distribution<float> dist(0, 0.03f);
    const std::vector<float> quiet(8 * rate);
    nbtv_voice_follow_rx_push(rx, quiet.data(), static_cast<int>(quiet.size()));
    std::vector<float> noise(3 * rate);
    for (float& x : noise) x = dist(rng);
    nbtv_voice_follow_rx_push(rx, noise.data(), static_cast<int>(noise.size()));
    CHECK_EQ(nbtv_voice_follow_rx_available(rx), 0);
    for (auto m : modes) {
        CHECK(nbtv_pause_tx_set_mode(tx, m.hot));
        CHECK_EQ(nbtv_pause_tx_mode(tx), m.hot);
        for (int i = 0; i < static_cast<int>(mic.size()); i += 563)
            nbtv_pause_tx_push(tx, mic.data() + i, std::min(563, static_cast<int>(mic.size()) - i));
    }
    nbtv_pause_tx_finish(tx);
    const int n = nbtv_pause_tx_available(tx);
    std::vector<float> radio(n + rate);
    CHECK_EQ(nbtv_pause_tx_read(tx, radio.data(), n), n);
    std::vector<int> reports;
    for (int i = 0; i < n + rate; i += 677) {
        nbtv_voice_follow_rx_push(rx, radio.data() + i, std::min(677, n + rate - i));
        const int report = nbtv_voice_follow_rx_report(rx, nullptr);
        if (report && (reports.empty() || reports.back() != report)) {
            reports.push_back(report);
            std::printf("auto %.3fs mode %d\n", double(i)/rate, report);
        }
    }
    nbtv_voice_rx_status status{};
    nbtv_voice_follow_rx_get_status(rx, &status);
    CHECK(reports == std::vector<int>({modes[0].report, modes[1].report, modes[2].report}));
    CHECK_EQ(status.overs_ended, 3);
    CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_NONE);
    const int speech = nbtv_voice_follow_rx_available(rx);
    std::printf("auto total %.3fs ends %d\n", double(speech)/rate, status.overs_ended);
    CHECK(speech > 9 * rate && speech < 13 * rate);
    nbtv_voice_follow_rx_reset(rx);
    CHECK_EQ(nbtv_voice_follow_rx_available(rx), 0);
    nbtv_pause_tx_destroy(tx);
    nbtv_voice_follow_rx_destroy(rx);
}
} // namespace

int main() {
    std::vector<float> file, mic;
    int sr = 0;
    CHECK(nbtv::tools::read_wav(NBTV_VOICE_SAMPLE, file, sr));
    CHECK_EQ(sr, 16000);
    nbtv::duplex_detail::Resampler(3, 1, 16000.0, 7400.0, 8600.0).process(file, mic);
    CHECK(mic.size() >= 4 * rate);
    if (mic.size() >= 4 * rate) {
        mic.resize(4 * rate - 29);
        for (auto m : modes) manual(m, mic);
        automatic(mic);
        if (link_util::have_models()) {
            with_picture(mic, true);
            with_picture(mic, false);
        }
    }
    return check::finish("nora");
}
