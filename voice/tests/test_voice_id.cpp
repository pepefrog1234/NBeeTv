// Upstream digital IDs, received through both the manual and the automatic
// NBeeTV paths. No radio, station configuration or network is involved.
#include "check.hpp"
#include "nbtv/nbtv.h"
#include "nbtv/voice.h"
#include <mondrian.h>
#include <nora.h>
#include <nora2.h>

#include <array>
#include <cmath>
#include <numbers>
#include <string_view>
#include <vector>

namespace {
constexpr std::string_view call = "N0ABC";
constexpr int step = NBTV_VOICE_SIGNAL_RATE / 50;

template<class Handle, class SetId, class Tx, class End>
std::vector<float> signal(Handle* tx, SetId set_id, Tx encode, End finish, bool identify) {
    CHECK_EQ(set_id(tx, identify ? call.data() : "", ""), 0);
    // Uninterrupted tone leaves no speech pauses for NORA V2 to send its ID.
    std::vector<float> speech(6 * 16000);
    for (std::size_t i = 0; i < speech.size(); ++i) {
        const double t = 2 * std::numbers::pi * i / 16000;
        speech[i] = static_cast<float>((8000 * std::sin(220 * t) + 4000 * std::cos(713 * t)) / 32768);
    }
    std::vector<float> modem(speech.size() / 2 + 1024 + 6144);
    int n = encode(tx, speech.data(), static_cast<int>(speech.size()), modem.data());
    n += finish(tx, modem.data() + n);
    modem.resize(n);
    modem.resize(((n + step - 1) / step + 10) * step);
    return modem;
}

template<class Open, class Close, class SetId, class Tx, class End>
void exercise(int mode, int report, Open open, Close close, SetId set_id, Tx encode, End finish) {
    auto* rx = nbtv_voice_rx_create(mode);
    auto* automatic = nbtv_voice_follow_rx_create_auto();
    auto* mixer = nbtv_duplex_tx_create(mode);
    CHECK(rx && automatic && mixer);
    // Do not reset either receiver between the two stations. In particular,
    // no ID or soft data from the first over may leak into the next one.
    for (bool identify : {true, false}) {
        if (!rx || !automatic || !mixer) break;
        auto* tx = open(nullptr);
        CHECK(tx);
        if (!tx) break;
        const auto radio = signal(tx, set_id, encode, finish, identify);
        close(tx);
        std::array<int, 2> live{}, ending{};
        for (std::size_t i = 0; i < radio.size(); i += step) {
            float iq[2 * step]{}, audio[6 * step];
            for (int j = 0; j < step; ++j) iq[j * 2] = radio[i + j];
            nbtv_voice_rx_push(rx, iq, step);
            nbtv_duplex_tx_push_voice(mixer, iq, step);
            nbtv_duplex_tx_read(mixer, audio, 6 * step);
            nbtv_voice_follow_rx_push(automatic, audio, 6 * step);
            for (int path = 0; path < 2; ++path) {
                float snr = 42;
                const std::string_view id = path ? nbtv_voice_follow_rx_callsign(automatic) : nbtv_voice_rx_callsign(rx);
                const std::string_view last = path ? nbtv_voice_follow_rx_ended_callsign(automatic, &snr) :
                                                    nbtv_voice_rx_ended_callsign(rx, &snr);
                if (!id.empty()) {
                    CHECK(identify && id == call);
                    CHECK(path ? nbtv_voice_follow_rx_report(automatic, nullptr) == report : nbtv_voice_rx_tracking(rx));
                    ++live[path];
                }
                if (!last.empty()) {
                    CHECK(identify && last == call && mode == NBTV_VOICE_NORA_V2);
                    CHECK(id.empty() && std::isfinite(snr) && snr > 0);
                    CHECK(path ? !nbtv_voice_follow_rx_report(automatic, nullptr) : !nbtv_voice_rx_tracking(rx));
                    ++ending[path];
                } else CHECK_EQ(snr, 0);
            }
        }
        for (int path = 0; path < 2; ++path) {
            CHECK_EQ(live[path] > 0, identify && mode != NBTV_VOICE_NORA_V2);
            CHECK_EQ(ending[path], identify && mode == NBTV_VOICE_NORA_V2);
        }
        CHECK(!*nbtv_voice_rx_callsign(rx) && !*nbtv_voice_follow_rx_callsign(automatic));
        CHECK(!*nbtv_voice_rx_ended_callsign(rx, nullptr) && !*nbtv_voice_follow_rx_ended_callsign(automatic, nullptr));
    }
    nbtv_voice_rx_destroy(rx);
    nbtv_voice_follow_rx_destroy(automatic);
    nbtv_duplex_tx_destroy(mixer);
}
} // namespace

int main() {
    float snr = 42;
    CHECK(!*nbtv_voice_rx_callsign(nullptr) && !*nbtv_voice_follow_rx_callsign(nullptr));
    CHECK(!*nbtv_voice_rx_ended_callsign(nullptr, &snr) && snr == 0);
    CHECK(!*nbtv_voice_follow_rx_ended_callsign(nullptr, &snr) && snr == 0);
    exercise(NBTV_VOICE_NORA_V1, NBTV_VOICE_REPORT_NORA_V1, nora_open, nora_close, nora_tx_set_id, nora_tx, nora_tx_end);
    exercise(NBTV_VOICE_NORA_V2, NBTV_VOICE_REPORT_NORA_V2, nora2_open_tx, nora2_close, nora2_tx_set_id, nora2_tx, nora2_tx_end);
    exercise(NBTV_VOICE_MONDRIAN, NBTV_VOICE_REPORT_MONDRIAN, mondrian_open, mondrian_close,
             mondrian_tx_set_id, mondrian_tx, mondrian_tx_end);
    return check::finish("voice_id");
}
