// 影像模式跟隨暫停、分頻 NORA V2 及全自動接收。各段使用獨立的發射器，接收端不知道切換時間。
#include "check.hpp"
#include "duplex.hpp"
#include "nbtv/nbtv.h"
#include "nbtv/voice.h"
#include "wav.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <random>
#include <span>
#include <vector>

namespace {

constexpr int rate = NBTV_VOICE_SPEECH_RATE;
constexpr int quantum = rate / 50;
constexpr int length = 3 * rate;

std::vector<float> segment(std::span<const float> mic, int layout) {
    auto* encoder = nbtv_voice_tx_create(nbtv_duplex_voice_codec(layout));
    auto* mixer = nbtv_duplex_tx_create(layout);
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

// 在合成後的電台輸入上平移頻率，讓分頻接收濾波器也遇到偏移過的訊號。
std::vector<float> shifted(std::span<const float> radio, double hz) {
    nbtv::duplex_detail::BandMover mover(1200.0 / rate, (1200.0 + hz) / rate, 900.0 / rate, 1500.0 / rate, 60.0);
    std::vector<nbtv::cf> analytic;
    mover.process(radio, analytic);
    std::vector<float> out(analytic.size());
    std::transform(analytic.begin(), analytic.end(), out.begin(), [](nbtv::cf x) { return 2 * x.real(); });
    return out;
}

struct Result {
    std::vector<float> pcm;
    std::vector<int> switches;
    std::vector<int> reports;
    std::vector<int> played;
    nbtv_voice_rx_status status{};
    nbtv_voice_tuning tuning{};
};

Result receive(nbtv_voice_follow_rx* rx, std::span<const float> radio, int chunk, bool automatic = false) {
    nbtv_voice_follow_rx_reset(rx);
    CHECK_EQ(nbtv_voice_follow_rx_available(rx), 0);
    CHECK_EQ(nbtv_voice_follow_rx_standard(rx), 0);
    CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_NONE);
    const auto reset = nbtv_voice_follow_rx_get_tuning(rx);
    CHECK(reset.offset_hz == 0 && !reset.corrected && !reset.mistune);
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
            if (automatic) {
                CHECK(result.status.synced);
                CHECK_EQ(nbtv_voice_follow_rx_standard(rx), report == NBTV_VOICE_REPORT_STANDARD);
                if (nbtv_voice_follow_rx_available(rx) && (result.played.empty() || result.played.back() != report))
                    result.played.push_back(report);
            }
            if (result.status.synced) {
                CHECK(snr == result.status.snr_db);
                result.tuning = nbtv_voice_follow_rx_get_tuning(rx);
            }
            if (result.reports.empty() || result.reports.back() != report) result.reports.push_back(report);
        }
        float block[719];
        while (int count = nbtv_voice_follow_rx_read(rx, block, 719)) result.pcm.insert(result.pcm.end(), block, block + count);
    }
    nbtv_voice_follow_rx_get_status(rx, &result.status);
    return result;
}

void test_auto(std::span<const float> v1, std::span<const float> v2, std::span<const float> split,
               std::span<const float> noise, std::span<const float> tone) {
    auto* rx = nbtv_voice_follow_rx_create_auto();
    CHECK(rx);
    if (!rx) return;
    constexpr int v1_mode = NBTV_VOICE_REPORT_V1;
    constexpr int standard_mode = NBTV_VOICE_REPORT_STANDARD;
    constexpr int split_mode = NBTV_VOICE_REPORT_SPLIT;
    // 任何一路都可以直接開始。確認通報有對應的語音輸出，且沒有同時播放兩路。
    const auto direct = [&](std::span<const float> signal, int mode) {
        std::vector<float> radio(signal.begin(), signal.end());
        radio.resize(radio.size() + rate / 2);
        const auto got = receive(rx, radio, quantum, true);
        CHECK(got.reports == std::vector<int>{mode});
        CHECK(got.played == got.reports);
        CHECK(got.pcm.size() > 2 * rate && got.pcm.size() <= length);
        CHECK(std::any_of(got.pcm.begin(), got.pcm.end(), [](float x) { return std::abs(x) > 0.001f; }));
        CHECK_EQ(got.status.overs_ended, 1);
        CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_NONE);
        if (mode == v1_mode) CHECK(!got.tuning.corrected && !got.tuning.mistune && got.tuning.offset_hz == 0);
    };
    direct(v1, v1_mode);
    direct(v2, standard_mode);
    direct(split, split_mode);
    // 麥克風分塊交給發射器時，第一批語音前可能補上一個 120 ms 的 V1 靜音幀。
    // 同步後不能因此把接下來兩秒誤判為已中斷的舊通話。
    std::vector<float> gapped(v1.begin(), v1.end());
    gapped.insert(gapped.begin() + 30 * quantum, 6 * quantum, 0.0f);
    gapped.resize(gapped.size() + rate / 2);
    const auto resumed = receive(rx, gapped, quantum, true);
    CHECK(resumed.reports == std::vector<int>{v1_mode});
    CHECK(resumed.pcm.size() > 2 * rate);
    // 以模擬 PTT 的前導靜音改變幀邊界。自動模式等待確認時也要保留第一批語音。
    gapped.insert(gapped.begin(), rate * 109 / 1000, 0.0f);
    const auto buffered = receive(rx, gapped, quantum, true);
    auto* splitter = nbtv_duplex_rx_create(NBTV_DUPLEX_OVERLAY);
    auto* manual = nbtv_voice_rx_create(NBTV_VOICE_RADE_V1);
    nbtv_duplex_rx_enable(splitter, 0, 1);
    nbtv_duplex_rx_push(splitter, gapped.data(), static_cast<int>(gapped.size()));
    float iq[2 * 160];
    while (int n = nbtv_duplex_rx_read_voice(splitter, iq, 160)) nbtv_voice_rx_push(manual, iq, n);
    CHECK_EQ(static_cast<int>(buffered.pcm.size()), nbtv_voice_rx_available(manual));
    nbtv_voice_rx_destroy(manual);
    nbtv_duplex_rx_destroy(splitter);
    const auto check_detuned = [&](std::span<const float> signal, int mode) {
        for (double hz : {-60.0, 60.0}) {
            auto detuned = shifted(signal, hz);
            detuned.resize(detuned.size() + rate / 2);
            const auto result = receive(rx, detuned, quantum, true);
            CHECK(result.reports == std::vector<int>{mode});
            CHECK(result.played == result.reports);
            CHECK(result.tuning.corrected);
            CHECK_NEAR(result.tuning.offset_hz, hz, 2.0);
        }
    };
    check_detuned(v2, standard_mode);
    check_detuned(split, split_mode);

    // 純 V2 在按下 PTT 後未開口時仍在調變。這段規律波形有時也會觸發 V1
    // 的導頻同步；只要 V2 仍在接收，就不能改播背景的 V1。
    std::vector<float> quiet(length);
    auto waiting = segment(quiet, NBTV_DUPLEX_OVERLAY_V2);
    waiting.resize(waiting.size() + rate / 2);
    const auto before_speaking = receive(rx, waiting, quantum, true);
    CHECK(before_speaking.reports == std::vector<int>{standard_mode});
    CHECK(before_speaking.played == before_speaking.reports);

    std::vector<float> radio;
    for (const auto signal : {v2, v1, split, v2}) {
        radio.insert(radio.end(), signal.begin(), signal.end());
        radio.resize(radio.size() + rate / 5);
    }
    const auto mixed = receive(rx, radio, quantum, true);
    CHECK(mixed.reports == (std::vector<int>{standard_mode, v1_mode, split_mode, standard_mode}));
    CHECK(mixed.played == mixed.reports);
    CHECK_EQ(mixed.status.overs_ended, 4);
    CHECK(mixed.pcm.size() > 8 * rate && mixed.pcm.size() <= 4 * length);
    const auto uneven = receive(rx, radio, 1379, true);
    CHECK(uneven.reports == mixed.reports);
    CHECK(std::equal(mixed.pcm.begin(), mixed.pcm.end(), uneven.pcm.begin(), uneven.pcm.end(),
                     [](float x, float y) { return std::abs(x - y) < 1e-5f; }));

    // 拿掉前兩段的結束標記與間隔。舊解碼器暫時仍同步時，也只能送出一路語音。
    radio.assign(v2.begin(), v2.begin() + length);
    radio.insert(radio.end(), v1.begin(), v1.begin() + length);
    radio.insert(radio.end(), v2.begin(), v2.end());
    radio.resize(radio.size() + rate / 2);
    const auto cut = receive(rx, radio, quantum, true);
    CHECK(cut.reports == (std::vector<int>{standard_mode, v1_mode, standard_mode}));
    CHECK(cut.played == cut.reports);
    CHECK(cut.pcm.size() > 5 * rate && cut.pcm.size() <= 3 * length);
    CHECK_EQ(cut.status.overs_ended, 1);

    // 重設時丟棄 V1 的未讀語音和不完整符號，之後靜音與干擾都不應觸發選路。
    nbtv_voice_follow_rx_reset(rx);
    nbtv_voice_follow_rx_push(rx, v1.data(), 2 * rate + 73);
    CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), v1_mode);
    CHECK(nbtv_voice_follow_rx_available(rx) > 0);
    const std::vector<float> silence(rate);
    for (const auto signal : {std::span<const float>(silence), noise, tone}) {
        const auto idle = receive(rx, signal, 512, true);
        CHECK(idle.pcm.empty() && idle.reports.empty());
    }
    // V1 的數據幀長達 120 ms，靜噪後不可沿用先前的同步通報。
    nbtv_voice_follow_rx_reset(rx);
    nbtv_voice_follow_rx_push(rx, v1.data(), 2 * rate);
    CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), v1_mode);
    nbtv_voice_follow_rx_push(rx, silence.data(), rate / 5);
    CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_NONE);
    for (int pos = 0; pos < length; pos += quantum) {
        nbtv_voice_follow_rx_push(rx, noise.data() + pos, quantum);
        CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_NONE);
    }
    nbtv_voice_follow_rx_destroy(rx);
}

void test_split_nora(std::span<const float> speech, std::span<const float> rade) {
    // 暫停送圖時只剩分頻語音，接收端仍要能直接辨認。
    auto nora = segment(speech, NBTV_DUPLEX_NARROW_NORA_V2);
    nora.resize(nora.size() + rate / 4);
    auto* splitter = nbtv_duplex_rx_create(NBTV_DUPLEX_NARROW_NORA_V2);
    auto* fixed = nbtv_voice_rx_create(NBTV_VOICE_NORA_V2);
    CHECK(splitter && fixed);
    nbtv_duplex_rx_enable(splitter, 0, 1);
    nbtv_duplex_rx_push(splitter, nora.data(), static_cast<int>(nora.size()));
    float iq[2 * 160];
    while (int n = nbtv_duplex_rx_read_voice(splitter, iq, 160)) nbtv_voice_rx_push(fixed, iq, n);
    const int samples = nbtv_voice_rx_available(fixed);
    CHECK(samples > 2 * rate);
    nbtv_voice_rx_destroy(fixed);
    nbtv_duplex_rx_destroy(splitter);

    constexpr int split_nora = NBTV_VOICE_REPORT_SPLIT_NORA_V2;
    constexpr int split_rade = NBTV_VOICE_REPORT_SPLIT;
    // 固定音高經分頻 RADE V2 編碼後，背景 NORA 容易在結束標記旁誤鎖。
    std::vector<float> sustained(rate * 18 / 10);
    for (std::size_t i = 0; i < sustained.size(); ++i)
        sustained[i] = static_cast<float>(0.25 * std::sin(2 * std::numbers::pi * 130 * i / rate));
    auto held = segment(sustained, NBTV_DUPLEX_NARROW);
    held.resize(held.size() + rate / 2);
    for (bool automatic : {false, true}) {
        auto* rx = automatic ? nbtv_voice_follow_rx_create_auto() : nbtv_voice_follow_rx_create();
        CHECK(rx);
        if (!rx) continue;
        const auto single = receive(rx, held, quantum, automatic);
        CHECK(single.reports == std::vector<int>{split_rade});
        CHECK_EQ(single.status.overs_ended, 1);
        const auto result = receive(rx, nora, 1379, automatic);
        CHECK(result.reports == std::vector<int>{split_nora});
        CHECK(result.switches.empty());
        CHECK_EQ(result.status.overs_ended, 1);
        // 與固定解碼相比，不能漏掉等待確認的第一批，也不能漏掉結束標記附近的尾音。
        CHECK_EQ(static_cast<int>(result.pcm.size()), samples);
        CHECK(std::any_of(result.pcm.begin(), result.pcm.end(), [](float x) { return std::abs(x) > 0.01f; }));
        if (!automatic) {
            // 手動「影像」不能跟到標準頻帶的純語音 NORA V2。
            auto pure = segment(speech, NBTV_DUPLEX_NORA_V2);
            pure.resize(pure.size() + rate / 4);
            const auto ignored = receive(rx, pure, quantum);
            CHECK(ignored.pcm.empty() && ignored.reports.empty());
            CHECK_EQ(ignored.status.overs_ended, 0);
        }

        // 兩個數據機共用低頻帶。切換不重設接收器，不能沿用另一種語音的暫停狀態。
        std::vector<float> radio(rade.begin(), rade.end());
        radio.insert(radio.end(), nora.begin(), nora.end());
        radio.insert(radio.end(), rade.begin(), rade.end());
        radio.resize(radio.size() + rate / 4);
        const auto mixed = receive(rx, radio, quantum, automatic);
        CHECK(mixed.reports == (std::vector<int>{split_rade, split_nora, split_rade}));
        CHECK(mixed.switches.empty());
        CHECK_EQ(mixed.status.overs_ended, 3);
        CHECK(mixed.pcm.size() > 6 * rate && mixed.pcm.size() <= 3 * length);
        nbtv_voice_follow_rx_destroy(rx);
    }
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
    const auto first = segment(speech.first(length), NBTV_DUPLEX_NARROW);
    const auto middle = segment(speech.subspan(length, length), NBTV_DUPLEX_OVERLAY_V2);
    const auto last = segment(speech.subspan(2 * length, length), NBTV_DUPLEX_NARROW);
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

    // 暫停影像期間的標準語音也要能播出。恢復時不能沿用另一頻帶試調的方向。
    for (int hz : {-60, 60}) {
        const auto tuned = receive(rx, shifted(radio, hz), 1379);
        CHECK(tuned.reports == expected);
        CHECK_EQ(tuned.status.overs_ended, 3);
        CHECK_EQ(tuned.switches.size(), 2);
        CHECK(tuned.pcm.size() > 3 * rate);
        CHECK(tuned.tuning.corrected);
        CHECK_NEAR(tuned.tuning.offset_hz, hz, 2.0);
    }

    // 模擬兩個結束標記都遺失，只能靠新頻帶同步與訊雜比切換。
    std::fill(radio.begin() + length, radio.begin() + pause, 0);
    std::fill(radio.begin() + pause + length, radio.begin() + resume, 0);
    const auto missing = receive(rx, radio, 512);
    CHECK(missing.reports == expected);
    CHECK_EQ(missing.switches.size(), 2);
    CHECK_EQ(missing.status.overs_ended, 1);
    CHECK(missing.pcm.size() > 7 * rate);

    const auto split_signal = segment(mic, NBTV_DUPLEX_NARROW);
    const auto split = receive(rx, split_signal, 1024);
    CHECK(split.reports == std::vector<int>{NBTV_VOICE_REPORT_SPLIT});
    CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_NONE);
    CHECK(split.switches.empty());
    CHECK_EQ(split.status.overs_ended, 1);
    CHECK(split.pcm.size() > 9 * rate);
    // 一開始就收到純語音，尚無分頻通話。不能誤判成「對方正在暫停影像」。
    const auto pure_signal = segment(mic, NBTV_DUPLEX_OVERLAY_V2);
    const auto pure = receive(rx, pure_signal, 1024);
    // 標準 V2 不出聲也可通報，低頻的假鎖不能被通報為分頻通話。
    CHECK(pure.reports == std::vector<int>{NBTV_VOICE_REPORT_STANDARD});
    CHECK_EQ(nbtv_voice_follow_rx_report(rx, nullptr), NBTV_VOICE_REPORT_NONE);
    CHECK(pure.switches.empty());
    CHECK_EQ(pure.status.overs_ended, 0);
    CHECK(pure.pcm.empty());

    // 標準 V2 被截斷，100 ms 後換成分頻。第一次低頻鎖定時標準路仍保留同步，
    // 等它失鎖後要能重新接收這段分頻，不能靜音到整段結束。
    std::vector<float> truncated(pure_signal.begin(), pure_signal.begin() + length);
    truncated.resize(truncated.size() + rate / 10);
    truncated.insert(truncated.end(), split_signal.begin(), split_signal.end());
    const auto recovered = receive(rx, truncated, quantum);
    CHECK(recovered.reports == (std::vector<int>{NBTV_VOICE_REPORT_STANDARD, NBTV_VOICE_REPORT_SPLIT}));
    CHECK(recovered.switches.empty());
    CHECK_EQ(recovered.status.overs_ended, 1);
    CHECK(recovered.pcm.size() > 7 * rate && recovered.pcm.size() < split_signal.size());

    // 頻偏校正後保持相同的通報和喇叭選路，背景收到的標準 V2 也不能誤播。
    for (double hz : {-60.0, 60.0}) {
        const auto signal = shifted(split_signal, hz);
        // 校正中手動重設也要清掉偏移、同步與尚未播放的語音（receive 會先檢查重設結果）。
        nbtv_voice_follow_rx_reset(rx);
        nbtv_voice_follow_rx_push(rx, signal.data(), std::min(length, static_cast<int>(signal.size())));
        CHECK(nbtv_voice_follow_rx_get_tuning(rx).corrected);
        CHECK(nbtv_voice_follow_rx_available(rx) > 0);
        const auto tuned = receive(rx, signal, 1379);
        CHECK(tuned.reports == std::vector<int>{NBTV_VOICE_REPORT_SPLIT});
        CHECK(tuned.switches.empty());
        CHECK_EQ(tuned.status.overs_ended, 1);
        CHECK(tuned.pcm.size() > 7 * rate);
        CHECK(tuned.tuning.corrected && !tuned.tuning.mistune);
        CHECK_NEAR(tuned.tuning.offset_hz, hz, 2.0);
        const auto background = receive(rx, shifted(pure_signal, hz), 1379);
        CHECK(background.reports == std::vector<int>{NBTV_VOICE_REPORT_STANDARD});
        CHECK(background.pcm.empty() && background.switches.empty());
    }

    std::vector<float> noise(length);
    std::mt19937 random(79);
    std::uniform_real_distribution<float> sample(-0.2f, 0.2f);
    for (auto& x : noise) x = sample(random);
    // 強單音落在低頻語音的通帶，不能當成有頻偏的語音播出或回報。
    auto tone = noise;
    for (std::size_t i = 0; i < tone.size(); ++i)
        tone[i] += static_cast<float>(0.5 * std::sin(2 * std::numbers::pi * 700 * i / rate));
    const auto interference = receive(rx, tone, quantum);
    CHECK(interference.pcm.empty() && interference.reports.empty());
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

    const auto v1 = segment(speech.subspan(2 * length, length), NBTV_DUPLEX_OVERLAY);
    test_split_nora(speech.first(length), first);
    test_auto(v1, middle, first, noise, tone);
}

} // namespace

int main() {
    float sample = 0;
    CHECK_EQ(nbtv_voice_rx_tracking(nullptr), 0);
    nbtv_voice_follow_rx_destroy(nullptr);
    nbtv_voice_follow_rx_reset(nullptr);
    nbtv_voice_follow_rx_push(nullptr, &sample, 1);
    nbtv_voice_follow_rx_get_status(nullptr, nullptr);
    nbtv_voice_rx_status status{1, 1, 1, 1};
    nbtv_voice_follow_rx_get_status(nullptr, &status);
    const auto tuning = nbtv_voice_follow_rx_get_tuning(nullptr);
    CHECK(tuning.offset_hz == 0 && !tuning.corrected && !tuning.mistune);
    CHECK_EQ(status.synced, 0);
    CHECK_EQ(status.overs_ended, 0);
    CHECK_EQ(nbtv_voice_follow_rx_standard(nullptr), 0);
    float snr = 123;
    CHECK_EQ(nbtv_voice_follow_rx_report(nullptr, &snr), NBTV_VOICE_REPORT_NONE);
    CHECK(snr == 0);
    CHECK(!*nbtv_voice_rx_callsign(nullptr));
    CHECK(!*nbtv_voice_follow_rx_callsign(nullptr));
    snr = 123;
    CHECK(!*nbtv_voice_rx_ended_callsign(nullptr, &snr) && snr == 0);
    snr = 123;
    CHECK(!*nbtv_voice_follow_rx_ended_callsign(nullptr, &snr) && snr == 0);
    CHECK_EQ(nbtv_voice_follow_rx_available(nullptr), 0);
    CHECK_EQ(nbtv_voice_follow_rx_read(nullptr, &sample, 1), 0);
    if (!nbtv_voice_available()) {
        CHECK(nbtv_voice_follow_rx_create() == nullptr);
        CHECK(nbtv_voice_follow_rx_create_auto() == nullptr);
    } else test_follow();
    return check::finish("follow");
}
