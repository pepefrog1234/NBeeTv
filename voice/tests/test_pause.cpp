// 送圖、暫停、恢復，仍在同一條 48 kHz 播放時間軸。各段以獨立的舊版發射器作對照。
#include "check.hpp"
#include "nbtv/nbtv.h"
#include "nbtv/voice.h"

#include <algorithm>
#include <cmath>
#include <span>
#include <vector>

namespace {
constexpr int rate = NBTV_VOICE_SPEECH_RATE;
constexpr int frame = rate / 25;
constexpr int tail = rate * 170 / 1000; // 120 ms EOO + 50 ms 濾波器尾端

std::vector<float> reference(std::span<const float> mic, bool standard) {
    auto* v = nbtv_voice_tx_create(NBTV_VOICE_RADE_V2);
    auto* m = nbtv_duplex_tx_create(standard ? NBTV_DUPLEX_OVERLAY_V2 : NBTV_DUPLEX_NARROW);
    nbtv_voice_tx_push(v, mic.data(), static_cast<int>(mic.size()));
    nbtv_voice_tx_finish(v);
    const int n = nbtv_voice_tx_available(v);
    std::vector<float> iq(2 * (n + 400));
    CHECK_EQ(nbtv_voice_tx_read(v, iq.data(), n), n);
    nbtv_duplex_tx_push_voice(m, iq.data(), n + 400);
    const int count = nbtv_duplex_tx_pending_voice(m);
    std::vector<float> out(count);
    nbtv_duplex_tx_read(m, out.data(), count);
    nbtv_duplex_tx_destroy(m);
    nbtv_voice_tx_destroy(v);
    return out;
}

void test_switch() {
    std::vector<float> mic(2 * rate);
    for (int i = 0; i < static_cast<int>(mic.size()); ++i)
        mic[i] = 0.24f * std::sin(0.047f * i) + 0.07f * std::sin(0.127f * i);
    auto* tx = nbtv_pause_tx_create();
    CHECK(tx);
    if (!tx) return;
    // 麥克風尚未送過資料，快速切回不應產生兩個孤立的結束標記。
    CHECK(nbtv_pause_tx_switch(tx, 1));
    CHECK(nbtv_pause_tx_switch(tx, 0));
    CHECK_EQ(nbtv_pause_tx_available(tx), 0);
    int clock = 0, generated = 0;
    std::vector<float> pending;
    for (int i = 0; i < 8; ++i) {
        const bool standard = i % 2 != 0;
        const int length = rate + 137 * i;
        const int skip = generated - clock;
        CHECK(skip >= 0 && skip < tail + frame);
        const auto expected = reference(std::span<const float>(mic).subspan(skip, length - skip), standard);
        for (int at = 0; at < length; at += 701) {
            nbtv_pause_tx_push(tx, mic.data() + at, std::min(701, length - at));
            CHECK(nbtv_pause_tx_switch(tx, standard)); // 冪等，不重置未送滿的語音幀。
        }
        if (i == 7) {
            nbtv_pause_tx_finish(tx); // 暫停時直接停止
            nbtv_pause_tx_finish(tx);
            nbtv_pause_tx_push(tx, mic.data(), rate);
            CHECK(!nbtv_pause_tx_switch(tx, 0));
        } else {
            CHECK(nbtv_pause_tx_switch(tx, !standard));
        }
        clock += length;
        generated += static_cast<int>(expected.size());
        CHECK(generated - clock >= tail && generated - clock < tail + frame);
        pending.insert(pending.end(), expected.begin(), expected.end());
        const int n = nbtv_pause_tx_available(tx);
        CHECK_EQ(n, pending.size());
        if (n != static_cast<int>(pending.size())) break;
        // 留一部分到下次切換後才讀，驗證尾巴沒有被丟棄、改頻或插隊。
        std::vector<float> got(i == 7 ? n : n - 173);
        CHECK_EQ(nbtv_pause_tx_read(tx, got.data(), static_cast<int>(got.size())), got.size());
        CHECK(std::equal(got.begin(), got.end(), pending.begin(),
                         [](float a, float b) { return std::abs(a - b) < 1e-5f; }));
        pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(got.size()));
    }
    CHECK_EQ(nbtv_pause_tx_available(tx), 0);
    nbtv_pause_tx_destroy(tx);
}
} // namespace

int main() {
    nbtv_pause_tx_destroy(nullptr);
    nbtv_pause_tx_finish(nullptr);
    nbtv_pause_tx_push(nullptr, nullptr, 0);
    CHECK(!nbtv_pause_tx_switch(nullptr, 1));
    CHECK_EQ(nbtv_pause_tx_available(nullptr), 0);
    float sample = 1;
    CHECK_EQ(nbtv_pause_tx_read(nullptr, &sample, 1), 0);
    if (nbtv_voice_available()) test_switch();
    else CHECK(nbtv_pause_tx_create() == nullptr);
    return check::finish("pause");
}
