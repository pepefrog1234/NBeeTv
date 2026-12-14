// V2 的分頻 → 標準 → 分頻。使用各自獨立的發射器，接收端不知道切換時間。
#include "check.hpp"
#include "duplex.hpp"
#include "nbtv/nbtv.h"
#include "nbtv/voice.h"
#include "wav.hpp"

#include <algorithm>
#include <cmath>
#include <random>
#include <span>
#include <vector>

namespace {

constexpr int rate = NBTV_VOICE_SPEECH_RATE;
constexpr int quantum = rate / 50;
constexpr int length = 3 * rate;

std::vector<float> segment(std::span<const float> mic, bool standard) {
    auto* encoder = nbtv_voice_tx_create(NBTV_VOICE_RADE_V2);
    auto* mixer = nbtv_duplex_tx_create(standard ? NBTV_DUPLEX_OVERLAY_V2 : NBTV_DUPLEX_NARROW);
    nbtv_voice_tx_push(encoder, mic.data(), static_cast<int>(mic.size()));
    nbtv_voice_tx_finish(encoder);
    const int n = nbtv_voice_tx_available(encoder);
    std::vector<float> iq(2 * (n + 400));
    CHECK_EQ(nbtv_voice_tx_read(encoder, iq.data(), n), n);
    nbtv_duplex_tx_push_voice(mixer, iq.data(), n + 400);
    std::vector<float> out(nbtv_duplex_tx_pending_voice(mixer));
    nbtv_duplex_tx_read(mixer, out.data(), static_cast<int>(out.size()));
    nbtv_duplex_tx_destroy(mixer);
    nbtv_voice_tx_destroy(encoder);
    return out;
}

struct Result {
    std::vector<float> pcm;
    std::vector<int> switches;
    std::vector<int> reports;
    nbtv_voice_rx_status status{};
};

Result receive(nbtv_voice_follow_rx* rx, std::span<const float> radio, int chunk) {
    nbtv_voice_follow_rx_reset(rx);
    CHECK_EQ(nbtv_voice_follow_rx_available(rx), 0);
    CHECK_EQ(nbtv_voice_follow_rx_standard(rx), 0);
    CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_NONE);
    Result result;
    nbtv_voice_follow_rx_get_status(rx, &result.status);
    CHECK_EQ(result.status.overs_ended, 0);
    CHECK_EQ(result.status.synced, 0);
    for (int pos = 0; pos < static_cast<int>(radio.size()); pos += chunk) {
        const int n = std::min(chunk, static_cast<int>(radio.size()) - pos);
        nbtv_voice_follow_rx_push(rx, radio.data() + pos, n);
        if (nbtv_voice_follow_rx_standard(rx) != static_cast<int>(result.switches.size() % 2)) result.switches.push_back(pos + n);
        float snr = 123;
        const int report = nbtv_voice_follow_rx_report(rx, &snr);
        CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), report);
        if (report == NBTV_VOICE_REPORT_NONE) {
            CHECK(snr == 0);
        } else {
            CHECK(std::isfinite(snr));
            nbtv_voice_follow_rx_get_status(rx, &result.status);
            if (result.status.synced) CHECK(snr == result.status.snr_db);
            if (result.reports.empty() || result.reports.back() != report) result.reports.push_back(report);
        }
        float block[719];
        while (int count = nbtv_voice_follow_rx_read(rx, block, 719)) result.pcm.insert(result.pcm.end(), block, block + count);
    }
    nbtv_voice_follow_rx_get_status(rx, &result.status);
    return result;
}

void test_follow() {
    std::vector<float> file, mic;
    int sr = 0;
    CHECK(nbtv::tools::read_wav(NBTV_VOICE_SAMPLE, file, sr));
    CHECK_EQ(sr, 16000);
    nbtv::duplex_detail::Resampler(3, 1, 16000.0, 7400.0, 8600.0).process(file, mic);
    CHECK(mic.size() >= 3 * length);
    if (mic.size() < 3 * length) return;
    const std::span<const float> speech(mic);
    const auto first = segment(speech.first(length), false);
    const auto middle = segment(speech.subspan(length, length), true);
    const auto last = segment(speech.subspan(2 * length, length), false);
    auto* rx = nbtv_voice_follow_rx_create();
    CHECK(rx);
    if (!rx) return;
    auto radio = first;
    const int pause = static_cast<int>(radio.size());
    radio.insert(radio.end(), middle.begin(), middle.end());
    const int resume = static_cast<int>(radio.size());
    radio.insert(radio.end(), last.begin(), last.end());
    radio.resize(radio.size() + rate / 2);
    const auto got = receive(rx, radio, quantum);
    const std::vector<int> expected{NBTV_VOICE_REPORT_SPLIT, NBTV_VOICE_REPORT_STANDARD, NBTV_VOICE_REPORT_SPLIT};
    CHECK(got.reports == expected);
    CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_NONE);
    CHECK_EQ(got.status.overs_ended, 3);
    CHECK_EQ(got.switches.size(), 2);
    if (got.switches.size() == 2) {
        CHECK(got.switches[0] > pause && got.switches[0] < pause + rate);
        CHECK(got.switches[1] > resume && got.switches[1] < resume + rate);
    }
    CHECK(got.pcm.size() > 7 * rate && got.pcm.size() < 9 * rate);
    CHECK(std::all_of(got.pcm.begin(), got.pcm.end(), [](float x) { return std::isfinite(x) && std::abs(x) <= 1; }));
    // 重設時一併丟棄未讀取的 PCM、半個符號與先前選中的標準頻帶。
    nbtv_voice_follow_rx_reset(rx);
    nbtv_voice_follow_rx_push(rx, radio.data(), pause + 2 * rate + 73);
    CHECK_EQ(nbtv_voice_follow_rx_standard(rx), 1);
    CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_STANDARD);
    CHECK(nbtv_voice_follow_rx_available(rx) > 0);
    const auto uneven = receive(rx, radio, 1379);
    CHECK(uneven.reports == expected);
    CHECK_EQ(uneven.status.overs_ended, 3);
    CHECK_EQ(uneven.switches.size(), 2);
    CHECK_EQ(uneven.pcm.size(), got.pcm.size());
    CHECK(std::equal(got.pcm.begin(), got.pcm.end(), uneven.pcm.begin(), uneven.pcm.end(),
                     [](float a, float b) { return std::abs(a - b) < 1e-5f; }));

    // 模擬兩個結束標記都遺失，只能靠新頻帶同步與訊雜比切換。
    std::fill(radio.begin() + length, radio.begin() + pause, 0);
    std::fill(radio.begin() + pause + length, radio.begin() + resume, 0);
    const auto missing = receive(rx, radio, 512);
    CHECK(missing.reports == expected);
    CHECK_EQ(missing.switches.size(), 2);
    CHECK_EQ(missing.status.overs_ended, 1);
    CHECK(missing.pcm.size() > 7 * rate);

    const auto split_signal = segment(mic, false);
    const auto split = receive(rx, split_signal, 1024);
    CHECK(split.reports == std::vector<int>{NBTV_VOICE_REPORT_SPLIT});
    CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_NONE);
    CHECK(split.switches.empty());
    CHECK_EQ(split.status.overs_ended, 1);
    CHECK(split.pcm.size() > 9 * rate);
    // 一開始就收到純語音，尚無分頻通話。不能誤判成「對方正在暫停影像」。
    const auto pure_signal = segment(mic, true);
    const auto pure = receive(rx, pure_signal, 1024);
    // 標準 V2 不出聲也可通報，低頻的假鎖不能被通報為分頻通話。
    CHECK(pure.reports == std::vector<int>{NBTV_VOICE_REPORT_STANDARD});
    CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_NONE);
    CHECK(pure.switches.empty());
    CHECK_EQ(pure.status.overs_ended, 0);
    CHECK(pure.pcm.empty());

    std::vector<float> noise(length);
    std::mt19937 random(79);
    std::uniform_real_distribution<float> sample(-0.2f, 0.2f);
    for (auto& x : noise) x = sample(random);
    CHECK(receive(rx, noise, quantum).reports.empty());

    // 訊號被直接切斷，未收到結束標記。靜音橫跨符號邊界，之後只有雜訊。
    const std::vector<float> silence(rate / 10);
    nbtv_voice_follow_rx_push(rx, first.data(), 2 * rate + 73);
    CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_SPLIT);
    nbtv_voice_follow_rx_push(rx, silence.data(), static_cast<int>(silence.size()));
    for (int pos = 0; pos < length; pos += quantum) {
        nbtv_voice_follow_rx_push(rx, noise.data() + pos, quantum);
        CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_NONE);
    }
    nbtv_voice_follow_rx_push(rx, first.data(), 2 * rate);
    CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_SPLIT);

    // 短暫靜噪後同一段訊號繼續，數據機可能全程維持鎖定，也必須能恢復通報。
    const auto check_resume = [&](std::span<const float> signal, int mode) {
        nbtv_voice_follow_rx_reset(rx);
        nbtv_voice_follow_rx_push(rx, signal.data(), 2 * rate);
        CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), mode);
        nbtv_voice_follow_rx_push(rx, silence.data(), static_cast<int>(silence.size()));
        CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_NONE);
        nbtv_voice_follow_rx_push(rx, signal.data() + 2 * rate + silence.size(), 3 * rate);
        CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), mode);
    };
    check_resume(split_signal, NBTV_VOICE_REPORT_SPLIT);
    check_resume(pure_signal, NBTV_VOICE_REPORT_STANDARD);
    nbtv_voice_follow_rx_destroy(rx);
}

} // namespace

int main() {
    float sample = 0;
    nbtv_voice_follow_rx_destroy(nullptr);
    nbtv_voice_follow_rx_reset(nullptr);
    nbtv_voice_follow_rx_push(nullptr, &sample, 1);
    nbtv_voice_follow_rx_get_status(nullptr, nullptr);
    nbtv_voice_rx_status status{1, 1, 1, 1};
    nbtv_voice_follow_rx_get_status(nullptr, &status);
    CHECK_EQ(status.synced, 0);
    CHECK_EQ(status.overs_ended, 0);
    CHECK_EQ(nbtv_voice_follow_rx_standard(nullptr), 0);
    float snr = 123;
    CHECK_EQ(nbtv_voice_follow_rx_report(nullptr, &snr), NBTV_VOICE_REPORT_NONE);
    CHECK(snr == 0);
    CHECK_EQ(nbtv_voice_follow_rx_available(nullptr), 0);
    CHECK_EQ(nbtv_voice_follow_rx_read(nullptr, &sample, 1), 0);
    if (!nbtv_voice_available()) CHECK(nbtv_voice_follow_rx_create() == nullptr);
    else test_follow();
    return check::finish("follow");
}
