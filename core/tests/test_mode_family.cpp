// 各接收機自行選擇慢掃的 S1 類別；同一族有導頻與無導頻的 FM 都要認得。
#include <algorithm>
#include <bit>

#include "check.hpp"
#include "link_util.hpp"
#include "nbtv/nbtv.h"
#include "ofdm_tx.hpp"

using namespace nbtv;
using namespace link_util;

namespace {

std::vector<float> two_frames(const Mode& mode) {
    std::vector<float> audio(1200);
    Rng rng(1700 + mode.id);
    for (int i = 0; i < 2; ++i) {
        std::vector<float> values(mode.group_values());
        for (float& x : values) x = static_cast<float>(rng.gauss() * 0.70710678);
        FrameHeader header;
        header.format = mode.groups > 1 ? kHqFrameFormat : kLearnedFrameFormat;
        header.sequence = i;
        header.callsign = "MODE";
        const auto frame = ofdm_modulate(mode, learned_pack_group(mode, header, values), kDefaultPaprDb);
        audio.insert(audio.end(), frame.begin(), frame.end());
    }
    audio.resize(audio.size() + 6000);
    return audio;
}

void test_search_families() {
    CHECK_EQ(std::popcount(mode_search_mask(ModeFamily::All)), 16);
    CHECK_EQ(std::popcount(mode_search_mask(ModeFamily::Shortwave)), 8);
    CHECK_EQ(std::popcount(mode_search_mask(ModeFamily::FM)), 6);
    CHECK_EQ(mode_search_mask(ModeFamily::Shortwave) & mode_search_mask(ModeFamily::FM), 0);
    for (const Mode& mode : kModes) {
        const auto audio = two_frames(mode);
        for (ModeFamily family : {ModeFamily::Shortwave, ModeFamily::FM}) {
            Receiver rx;
            CHECK(rx.set_mode_family(family));
            const bool included = (mode.id == 2 || (mode.id >= 8 && mode.id <= 14)) == (family == ModeFamily::Shortwave);
            bool synchronized = false;
            for (std::size_t i = 0; i < audio.size(); i += 240) {
                rx.push(std::span(audio).subspan(i, std::min<std::size_t>(240, audio.size() - i)));
                synchronized |= rx.status().synced;
            }
            rx.finish();
            CHECK_EQ(synchronized, included);
            int count = 0;
            RxFrame f;
            while (rx.poll(f)) {
                CHECK(f.header_ok && f.mode_id == mode.id && f.callsign == "MODE");
                ++count;
            }
            CHECK_EQ(count, included ? 2 : 0);
        }
    }
}

void test_family_switch() {
    // 11 與 15 的前導長度、載波排法和符號數完全一樣，分屬短波與 FM。
    const auto hf = two_frames(*find_mode(11)), fm = two_frames(*find_mode(15));
    nbtv_rx* rx = nbtv_rx_create(12000);
    CHECK_EQ(nbtv_rx_set_mode_family(nullptr, NBTV_MODE_FAMILY_ALL), -1);
    CHECK_EQ(nbtv_rx_set_mode_family(rx, NBTV_MODE_FAMILY_SHORTWAVE), 0);
    nbtv_rx_push(rx, hf.data(), static_cast<int>(hf.size()));
    CHECK_EQ(nbtv_rx_set_mode_family(rx, -1), -1);
    CHECK_EQ(nbtv_rx_set_mode_family(rx, NBTV_MODE_FAMILY_SHORTWAVE), 0);
    nbtv_rx_frame f{};
    CHECK(nbtv_rx_poll_frame(rx, &f) && f.header_ok && f.mode_id == 11);
    // 另一個已排隊的短波幀在改類別時捨棄。reset() 留下選擇的類別。
    CHECK_EQ(nbtv_rx_set_mode_family(rx, NBTV_MODE_FAMILY_FM), 0);
    CHECK_EQ(nbtv_rx_poll_frame(rx, &f), 0);
    nbtv_rx_reset(rx);
    nbtv_rx_push(rx, hf.data(), static_cast<int>(hf.size()));
    CHECK_EQ(nbtv_rx_poll_frame(rx, &f), 0);
    nbtv_rx_push(rx, fm.data(), static_cast<int>(fm.size()));
    CHECK(nbtv_rx_poll_frame(rx, &f) && f.header_ok && f.mode_id == 15);
    CHECK_EQ(nbtv_rx_set_mode_family(rx, NBTV_MODE_FAMILY_ALL), 0);
    nbtv_rx_push(rx, hf.data(), static_cast<int>(hf.size()));
    CHECK(nbtv_rx_poll_frame(rx, &f) && f.header_ok && f.mode_id == 11);
    nbtv_rx_destroy(rx);
}

void test_short_hq_radio() {
    Transmitter tx;
    attach_models(tx);
    CHECK(tx.model_for(kHq10sMode) && tx.model_for(kHqMode));
    if (!tx.model_for(kHq10sMode) || !tx.model_for(kHqMode)) return;
    tx.set_callsign("TEN");
    tx.set_sequence(14);
    CHECK(tx.set_hq_groups(7));  // 模式 10 的選擇不得影響模式 9
    std::vector<float> audio;
    std::vector<std::vector<std::uint8_t>> images;
    for (auto name : test_images::kNames) {
        images.push_back(test_images::load(name, 288, 216));
        auto packet = tx.learned_frame(kHq10sMode, images.back());
        CHECK_EQ(packet.size(), 120000u);
        if (packet.size() != 120000u) return;
        CHECK(std::all_of(packet.end() - 960, packet.end(), [](float s) { return s == 0.0f; }));
        audio.insert(audio.end(), packet.begin(), packet.end());
    }
    Receiver rx;
    attach_models(rx);
    rx.set_mode_family(ModeFamily::Shortwave);
    const auto frames = run_receiver(rx, audio, 240);  // 從 S0 第一個取樣冷啟動，中間完全照十秒節拍
    CHECK_EQ(frames.size(), 12u);
    for (std::size_t i = 0; i < std::min<std::size_t>(12, frames.size()); ++i) {
        const auto& f = frames[i];
        CHECK(f.mode_id == 9 && f.decoded && f.header_ok && f.callsign == "TEN");
        CHECK_EQ(f.sequence, static_cast<int>(((14 + i / 4) % 16) * 16 + i % 4));
        CHECK_EQ(f.hq_groups, 4);
        CHECK_EQ(f.hq_received, static_cast<int>(i % 4 + 1));
        if (i % 4 == 3) {
            CHECK_EQ(f.rgb.size(), images[i / 4].size());
            if (f.rgb.size() == images[i / 4].size()) CHECK(test_images::psnr(f.rgb, images[i / 4]) > 20.0);
        }
    }
}
}  // namespace

int main() {
    test_search_families();
    test_family_switch();
    test_short_hq_radio();
    return check::finish("mode_family");
}
