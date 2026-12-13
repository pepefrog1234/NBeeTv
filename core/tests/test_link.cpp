// 端對端：發射 → 通道模擬 → 接收機（同步、通道估測、解碼）。
// 這裡看的是接收機本身：捕獲、頻偏與定時、追蹤、兩次發射之間的銜接。各個模式的畫質在 test_learned.cpp。
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <iterator>

#include "check.hpp"
#include "frame_header.hpp"
#include "learned_frame.hpp"
#include "link_util.hpp"
#include "ofdm_tx.hpp"
#include "rng.hpp"
#include "test_images.hpp"

using namespace nbtv;
using namespace link_util;

namespace {

// 乾淨的通道：每個模式連續三幀都要收到，頻偏與訊雜比的讀數合理
void test_clean() {
    for (const Mode& m : kModes) {
        const auto rgb = test_images::load("coffee", m.image_width, m.image_height);  // 畫面的大小跟著模式
        sim::ChannelParams p;
        p.add_noise = false;
        const int pictures = m.groups > 1 ? 1 : 3;
        const LinkResult r = run_link(m, pictures, rgb, p);
        CHECK_EQ(r.decoded, pictures * m.groups);
        CHECK_EQ(static_cast<int>(r.frames.size()), pictures * m.groups);
        for (std::size_t i = 0; i < r.frames.size(); ++i) {
            const RxFrame& f = r.frames[i];
            CHECK_EQ(f.mode_id, m.id);
            CHECK_EQ(f.sequence, static_cast<int>(i));
            if (m.groups > 1) {
                CHECK_EQ(f.hq_groups, m.groups);
                CHECK_EQ(f.hq_received, static_cast<int>(i) + 1);
            }
            CHECK(!f.model_missing);
            CHECK(f.image_width == m.image_width && f.image_height == m.image_height && f.rgb.size() == rgb.size());
            CHECK_NEAR(f.freq_offset_hz, 0.0, 0.3);
            CHECK(f.snr_db > 18.0);  // 只剩削波失真
        }
        CHECK(!r.final_status.synced);  // 訊號結束後回到搜尋
        std::printf("  模式 %d 乾淨通道：%d/%d，量到的訊雜比 %.1f dB\n", m.id, r.decoded, pictures * m.groups,
                    r.frames.empty() ? 0.0 : r.frames[0].snr_db);
    }
}

// 同一個窄頻單音落在兩個導頻載波之間。以第二組收完後的畫面比較，避免把預覽算進去。
void test_hq_tone() {
    const Mode& mode = kHq5sMode;
    const auto& signal = burst(mode, 1, "N0CALL");
    const auto rgb = test_images::load(test_images::kNames[0], mode.image_width, mode.image_height);
    std::vector<float> audio(3000, 0);
    audio.insert(audio.end(), signal.begin(), signal.end());
    audio.insert(audio.end(), 6000, 0);
    sim::ChannelParams params;
    params.seed = 71;
    params.snr_db = 12;
    params.tone_hz = bin_frequency_hz(11);
    params.tone_db = -8;
    std::vector<float> received;
    sim::Channel(params, mean_power(signal)).process(audio, received);
    auto score = [&](bool enabled) {
        Receiver rx;
        attach_models(rx);
        if (!enabled) rx.tuning().hq_tone_suppression = false;
        const auto frames = run_receiver(rx, received);
        for (const auto& f : frames) {
            if (f.decoded && f.mode_id == mode.id && f.hq_callsign == "N0CALL" && f.hq_received == mode.groups)
                return test_images::psnr(f.rgb, rgb);
        }
        return 0.0;
    };
    const double before = score(false), after = score(true);
    std::printf("  模式 8 加單音：原估計 %.2f dB，載波降權 %.2f dB\n", before, after);
    CHECK(before > 0.0 && after > before + 1.0);
}

// 一段連續的真實 OFDM 波形。故意讓整幀的導頻與 S1 都正常，但兩幀的標頭 CRC 不成立。
// 其中一幀夾在同圖的有效標頭中，另一幀後面換圖；來不及解 RGB 時仍須累計已確認的組。
void test_hq_header_loss() {
    const Mode& mode = *find_mode(10);
    const auto& positions = learned_cell_order(mode);
    Rng rng(701);
    std::vector<float> values(mode.group_values());
    for (auto& value : values) value = static_cast<float>(rng.gauss() * 0.70710678);
    std::vector<float> audio(3000, 0);
    auto send = [&](int seq, bool valid_crc, int tag) {
        FrameHeader h;
        h.format = kHqFrameFormat;
        h.sequence = seq;
        h.callsign = "N0CALL";
        h.model_tag = tag;
        auto cells = learned_pack_group(mode, h, values);
        if (!valid_crc) {
            // 全零迴旋碼對應全零標頭位元組，CRC-16 不符。
            for (int i = 0; i < kHeaderCells; ++i) cells[positions[i]] = cf(0.70710678f, 0.70710678f);
        }
        auto wave = ofdm_modulate(mode, cells, kDefaultPaprDb);
        audio.insert(audio.end(), wave.begin(), wave.end());
    };
    send(0xF0, true, 0x7F);
    send(0xF1, false, 0x7F);
    send(0xF2, true, 0x7F);
    send(0xF3, false, 0x7F);
    send(0x01, true, 0x7F);   // 新圖的組 0 掉了
    send(0x02, true, 0x7E);   // 同模式、不同模型
    send(0x03, true, 0x7F);
    audio.insert(audio.end(), 10000, 0);
    Receiver rx;
    rx.tuning().skip_pictures = true;
    attach_models(rx);
    const auto frames = run_receiver(rx, audio);
    std::vector<int> groups, sequence;
    int bad_header = 0, mismatch = 0;
    for (const auto& f : frames) {
        if (f.skipped) {
            CHECK(f.header_ok && f.mode_id == 10 && f.hq_groups == 4);
            sequence.push_back(f.sequence);
            groups.push_back(f.hq_received);
        }
        bad_header += !f.header_ok;
        if (f.model_missing) CHECK(f.hq_groups == 4 && f.hq_received == 0);
        mismatch += f.model_missing;
    }
    CHECK((sequence == std::vector<int>{0xF0, 0xF2, 0x01, 0x03}));
    CHECK((groups == std::vector<int>{1, 3, 1, 1}));
    CHECK_EQ(bad_header, 2);
    CHECK_EQ(mismatch, 1);
}

// 白雜訊：每一幀都要收到（標頭也要解得出來），量到的訊雜比要接近設定值
void test_awgn() {
    const auto rgb = test_images::load("rocket");
    struct Point {
        int mode;
        double snr_db;
    };
    for (const Point& pt : {Point{11, 2.5}, Point{12, 6.5}, Point{13, 12.5}, Point{14, 2.5}, Point{14, 16.5}}) {
        const Mode& m = *find_mode(pt.mode);
        sim::ChannelParams p;
        p.snr_db = pt.snr_db;
        p.seed = 7 + static_cast<std::uint64_t>(pt.mode);
        const LinkResult r = run_link(m, 3, rgb, p, 5000);
        CHECK_EQ(r.decoded, 3);
        double snr = 0;
        for (const RxFrame& f : r.frames) snr += f.snr_db / static_cast<double>(r.frames.size());
        CHECK_NEAR(snr, pt.snr_db, 1.0);
        std::printf("  模式 %d AWGN %.1f dB：%d/3，量到 %.1f dB\n", pt.mode, pt.snr_db, r.decoded, snr);
    }
}

// 頻率偏移 ±150 Hz 內都要能捕獲，讀數要對
void test_frequency_offset() {
    const auto rgb = test_images::load("cat");
    const Mode& m = *find_mode(12);
    for (double offset : {-150.0, -93.75, -47.0, -20.0, 0.4, 46.0, 100.0, 150.0}) {
        sim::ChannelParams p;
        p.snr_db = 12.0;
        p.freq_offset_hz = offset;
        p.seed = 31;
        const LinkResult r = run_link(m, 2, rgb, p);
        CHECK_EQ(r.decoded, 2);
        if (!r.frames.empty()) CHECK_NEAR(r.frames[0].freq_offset_hz, offset, 0.5);
    }
}

// 取樣時脈誤差 ±100 ppm：最長的幀（2.72 秒）裡定時會漂 3 個取樣
void test_clock_offset() {
    const auto rgb = test_images::load("cat");
    for (double ppm : {-100.0, 100.0}) {
        for (int mode : {11, 14}) {
            const Mode& m = *find_mode(mode);
            sim::ChannelParams p;
            p.snr_db = mode == 11 ? 4.0 : 20.0;
            p.clock_ppm = ppm;
            p.seed = 41;
            const LinkResult r = run_link(m, 3, rgb, p);
            CHECK_EQ(r.decoded, 3);
        }
    }
}

// 只有雜訊：不能交出任何幀，也不能一直停在「已同步」
void test_noise_only() {
    Rng rng(55);
    std::vector<float> noise(12000 * 40);
    for (float& v : noise) v = static_cast<float>(0.1 * rng.gauss());
    Receiver rx;
    attach_models(rx);
    int synced_chunks = 0, chunks = 0;
    for (std::size_t pos = 0; pos < noise.size(); pos += 1200) {
        rx.push(std::span<const float>(noise).subspan(pos, 1200));
        synced_chunks += rx.status().synced ? 1 : 0;
        ++chunks;
    }
    RxFrame f;
    CHECK(!rx.poll(f));
    CHECK(synced_chunks < chunks / 10);
    CHECK_NEAR(rx.status().input_level_db, -20.0, 0.5);
    std::printf("  純雜訊 40 秒：%d/%d 個時段誤判為同步\n", synced_chunks, chunks);
}

// 衰落通道（2 ms／1 Hz），訊雜比充裕時應該幾乎都收得到
void test_fading() {
    const auto rgb = test_images::load("cat");
    const Mode& m = *find_mode(11);
    sim::ChannelParams p;
    sim::channel_preset("poor", p);
    p.snr_db = 14.0;
    p.seed = 77;
    const LinkResult r = run_link(m, 6, rgb, p);
    CHECK(r.decoded >= 5);
    std::printf("  模式 11 差通道 14 dB：%d/6\n", r.decoded);
}

// 參照 FreeDV radae（ch.c、ctests）的複合短波傳播與收發機失真：
//   1. MPD 擾動電離層（4 ms 延遲、2 Hz 都卜勒擴散，貼近 4 ms 循環字首上限）＋ NVIS 3 ms 多路徑（MPPA）；
//   2. MPP 多路徑下同時存在初始頻偏、線性頻率漂移（df/dt）、取樣時脈誤差、功放 Hilbert 削波、脈衝雜訊與 300–2600 Hz SSB 通帶濾波。
void test_radae_hf_conditions() {
    {
        const Mode& m11 = *find_mode(11);
        const auto rgb = test_images::load("cat", m11.image_width, m11.image_height);
        sim::ChannelParams mpd;
        CHECK(sim::channel_preset("mpd", mpd));
        mpd.snr_db = 13.0;
        mpd.freq_offset_hz = -28.0;
        mpd.seed = 81;
        const LinkResult r = run_link(m11, 6, rgb, mpd);
        int pictures = 0;
        for (const RxFrame& f : r.frames) pictures += f.decoded ? 1 : 0;
        CHECK(pictures >= 5);
        CHECK(r.decoded >= 4);
        std::printf("  模式 11 MPD 擾動通道（4 ms／2 Hz、13 dB、−28 Hz）：畫面 %d/6、標頭 %d/6\n", pictures, r.decoded);
    }
    {
        const Mode& m9 = *find_mode(9);
        const auto rgb = test_images::load("rocket", m9.image_width, m9.image_height);
        sim::ChannelParams mppa;
        CHECK(sim::channel_preset("mppa", mppa));
        mppa.snr_db = 11.0;
        mppa.freq_offset_hz = 13.0;
        mppa.freq_drift_hz_s = 0.2;
        mppa.ssb_filter = true;
        mppa.seed = 83;
        const LinkResult r = run_link(m9, 1, rgb, mppa);
        int pictures = 0;
        for (const RxFrame& f : r.frames) pictures += f.decoded ? 1 : 0;
        CHECK_EQ(pictures, 4);
        CHECK(r.decoded >= 3);
        std::printf("  模式 9 MPPA（3 ms／1 Hz、11 dB、漂移 +0.2 Hz/s、SSB 濾波）：組數 %d/4、標頭 %d/4\n", pictures, r.decoded);
    }
    {
        const Mode& m11 = *find_mode(11);
        const auto rgb = test_images::load("coffee", m11.image_width, m11.image_height);
        sim::ChannelParams composite;
        CHECK(sim::channel_preset("mpp", composite));
        composite.snr_db = 12.0;
        composite.freq_offset_hz = 17.0;
        composite.freq_drift_hz_s = -0.15;
        composite.clock_ppm = 75.0;
        composite.clip_db = 4.5;
        composite.ssb_filter = true;
        composite.ssb_low_hz = 320.0;
        composite.ssb_high_hz = 2580.0;
        composite.impulse_rate = 1.5;
        composite.impulse_db = 18.0;
        composite.impulse_ms = 15.0;
        composite.seed = 89;
        const LinkResult r = run_link(m11, 5, rgb, composite);
        int pictures = 0;
        for (const RxFrame& f : r.frames) pictures += f.decoded ? 1 : 0;
        CHECK(pictures >= 4);
        CHECK(r.decoded >= 4);
        std::printf("  模式 11 複合短波失真（MPP＋漂移＋75 ppm＋4.5 dB 削波＋脈衝＋窄 SSB）：畫面 %d/5、標頭 %d/5、PSNR %.1f dB\n",
                    pictures, r.decoded, mean_psnr(r.frames, rgb));
    }
}

// 弱訊號：0 dB、頻偏 130 Hz 下仍要從第一幀就鎖定（S0 的頻偏與定時估計在這裡都很吵，
// 靠 S1 與導頻的驗證把它們修正回來）
void test_weak_signal() {
    const auto rgb = test_images::load("rocket");
    const Mode& m = *find_mode(13);
    sim::ChannelParams p;
    p.snr_db = 0.0;
    p.freq_offset_hz = 130.0;
    int pictures = 0, headers = 0;
    for (std::uint64_t seed : {4u, 38u, 44u}) {
        p.seed = seed;
        const LinkResult r = run_link(m, 2, rgb, p, 3000 + static_cast<int>(seed) * 37);
        headers += r.decoded;
        for (const RxFrame& f : r.frames) {
            pictures += f.decoded ? 1 : 0;
            CHECK_NEAR(f.freq_offset_hz, 130.0, 1.0);
        }
    }
    CHECK_EQ(pictures, 6);
    CHECK(headers >= 5);
    std::printf("  模式 13、AWGN 0 dB、頻偏 130 Hz：%d/6 張有畫面，其中 %d 張標頭正確\n", pictures, headers);
}

// 脈衝雜訊（靜電突波）：每秒 2 次、每次 20 ms、比訊號強 20 dB。被打到的符號要靠逐符號的雜訊估計降低權重，
// 否則那幾個符號上的值會當成和其他的一樣可靠，畫面就被它們帶壞。
void test_impulse_noise() {
    const auto rgb = test_images::load("cat");
    const Mode& m = *find_mode(11);
    sim::ChannelParams p;
    p.snr_db = 14.0;
    p.impulse_rate = 2.0;
    p.impulse_db = 20.0;
    p.impulse_ms = 20.0;
    int with_map = 0, flat = 0;
    double psnr_map = 0.0, psnr_flat = 0.0;
    for (std::uint64_t seed : {3u, 5u}) {
        p.seed = seed;
        const LinkResult a = run_link(m, 2, rgb, p, 4000);
        const LinkResult b = run_link(m, 2, rgb, p, 4000, 6000, false);
        with_map += a.decoded;
        flat += b.decoded;
        psnr_map += mean_psnr(a.frames, rgb) / 2.0;
        psnr_flat += mean_psnr(b.frames, rgb) / 2.0;
    }
    CHECK_EQ(with_map, 4);
    CHECK(psnr_map > psnr_flat + 1.0);
    std::printf("  模式 11、14 dB 加脈衝雜訊：逐符號雜訊估計 %d/4、%.1f dB，單一雜訊值 %d/4、%.1f dB\n", with_map, psnr_map, flat, psnr_flat);
}

// 幾乎沒有細節的畫面：全黑、全白、純色，或是鏡頭被蓋住時那種只有一點雜訊的黑畫面。
// 不論畫面內容是什麼，每一幀都要收到、標頭要對、畫面要還原。
void test_flat_pictures() {
    auto flat = [](int r, int g, int b) {
        std::vector<std::uint8_t> rgb(kImageRgbBytes);
        for (std::size_t i = 0; i < rgb.size(); i += 3) {
            rgb[i] = static_cast<std::uint8_t>(r);
            rgb[i + 1] = static_cast<std::uint8_t>(g);
            rgb[i + 2] = static_cast<std::uint8_t>(b);
        }
        return rgb;
    };
    struct Picture {
        const char* name;
        std::vector<std::uint8_t> rgb;
    };
    std::vector<Picture> pictures = {{"全黑", flat(0, 0, 0)}, {"全白", flat(255, 255, 255)}, {"中灰", flat(128, 128, 128)}, {"純紅", flat(200, 30, 30)}};
    Rng rng(4242);
    std::vector<std::uint8_t> covered(kImageRgbBytes);
    for (auto& v : covered) v = static_cast<std::uint8_t>(rng.below(3));
    pictures.push_back({"蓋住的鏡頭", covered});

    int runs = 0, bad = 0;
    double worst_psnr = 99.0;
    for (int id : {11, 12, 14}) {
        const Mode& m = *find_mode(id);
        for (const Picture& pic : pictures) {
            for (double snr : {99.0, 40.0, 12.0}) {  // 99：不加雜訊
                sim::ChannelParams p;
                p.add_noise = snr < 90.0;
                p.snr_db = snr;
                p.seed = static_cast<std::uint64_t>(500 + id);
                const LinkResult r = run_link(m, 2, pic.rgb, p);
                double psnr = 99.0;
                for (const RxFrame& f : r.frames) psnr = std::min(psnr, f.decoded ? test_images::psnr(f.rgb, pic.rgb) : 0.0);
                const bool ok = r.frames.size() == 2 && r.decoded == 2 && psnr > (snr < 20.0 ? 24.0 : 28.0);
                ++runs;
                CHECK(ok);
                if (ok) {
                    worst_psnr = std::min(worst_psnr, psnr);
                } else {
                    ++bad;
                    std::printf("  模式 %d 送「%s」（%s）：收到 %zu 幀、標頭正確 %d 幀（應為 2），PSNR %.1f dB\n", id, pic.name,
                                snr < 90.0 ? (snr > 20.0 ? "40 dB" : "12 dB") : "無雜訊", r.frames.size(), r.decoded, psnr);
                }
            }
        }
    }
    std::printf("  沒有細節的畫面：%d 種情形，%d 種有問題（通過的裡面最低的 PSNR %.1f dB）\n", runs, bad, worst_psnr);
}

// 一次發射結束後，隔一小段時間又有另一次發射（換人發射、停了再開始）。不論空檔多長，兩次發射的每一幀
// 都要收到，也不能多出不存在的畫面。這裡的空檔長度都是曾經出過問題的：
//   - 接收機以為對方還在送、硬收一幀的那段時間裡，新的發射開始了（0.1–1 秒）
//   - 新的前導符號離原本預期的位置只差幾十到一百多個取樣（S0 每 128 點重複，位置差 128 點時分不出來）
//   - 完全的靜音（取樣全是 0）讓滑動相關的分母變成 0
void test_back_to_back() {
    struct Case {
        int mode_a, frames_a, mode_b, frames_b;
        double snr_db;
        std::uint64_t seed;
        std::vector<int> gaps;
    };
    const Case cases[] = {
        // 短的幀接長的幀
        {12, 1, 11, 2, 14.0, 808, {0, 66, 80, 120, 156, 200, 400, 800, 1160, 1880, 2160, 2840, 6560, 7720, 8760, 9000, 9520, 9600, 9640, 9720,
                                   10520, 12480, 13520}},
        // 同一個模式
        {11, 2, 11, 2, 14.0, 803, {0, 66, 160, 320, 640, 4859, 9600, 20000, 32640}},
        // 幀完全相同、只差在 S1 序列的兩個模式
        {11, 1, 13, 2, 14.0, 809, {10509, 15481}},
        // 沒有雜訊：兩次發射之間是完全的靜音
        {14, 1, 14, 2, 99.0, 805, {66, 69, 153, 156, 162, 2000, 8621}},
        {12, 2, 12, 2, 99.0, 808, {120, 8621, 8695}},
        // 訊雜比 6 dB
        {12, 3, 12, 3, 6.0, 24, {12587}},
    };
    int runs = 0, bad = 0;
    for (const Case& c : cases) {
        const Mode& ma = *find_mode(c.mode_a);
        const Mode& mb = *find_mode(c.mode_b);
        for (int gap : c.gaps) {
            const TwoBursts r = run_two_bursts(ma, c.frames_a, mb, c.frames_b, gap, 0, c.snr_db, c.seed);
            const bool ok = r.first == c.frames_a && r.second == c.frames_b && r.bogus == 0 && r.failed == 0;
            CHECK(ok);
            ++runs;
            if (!ok) {
                ++bad;
                std::printf("  模式 %d×%d → 空檔 %d 個取樣 → 模式 %d×%d：收到 %d + %d 張，多出 %d 張，回報失敗 %d 次\n", c.mode_a, c.frames_a, gap,
                            c.mode_b, c.frames_b, r.first, r.second, r.bogus, r.failed);
            }
        }
    }
    std::printf("  兩次發射緊接著來：%d 種空檔長度，%d 種有問題\n", runs, bad);
}

// 第一次發射送到一半就停（最後一幀只送出前面一部分），接著另一次發射開始。
// 那個不完整的幀可能解得出來（標頭有重複與迴旋碼保護，禁得起少一截），也可能回報成沒解出來；
// 但第二次發射的每一幀都要收到，而且不能把不完整的幀或別的東西當成畫面交出來。
void test_interrupted_transmission() {
    struct Case {
        int mode_a, mode_b, cut;
        double snr_db;
        std::vector<int> gaps;
    };
    const Case cases[] = {
        {12, 11, 5000, 14.0, {300, 5550, 6660, 6808, 6919, 7548}},  // 模式 12 只送了四成
        {11, 13, 20000, 14.0, {300, 5000, 11865, 12091}},  // 模式 11 送了六成，第二次發射在它「該結束」之前就開始
        {13, 11, 9000, 14.0, {300, 4859, 12000}},          // 模式 13 只送了不到三成
        {14, 14, 3000, 8.0, {300, 2310, 4620}},            // 模式 14 送了不到四成
    };
    int runs = 0, bad = 0;
    for (const Case& c : cases) {
        const Mode& ma = *find_mode(c.mode_a);
        const Mode& mb = *find_mode(c.mode_b);
        for (int gap : c.gaps) {
            const TwoBursts r = run_two_bursts(ma, 2, mb, 2, gap, c.cut, c.snr_db, 900 + static_cast<std::uint64_t>(c.mode_a));
            const bool ok = r.first >= 1 && r.first <= 2 && r.second == 2 && r.bogus == 0 && r.failed <= 1 && r.first + r.failed <= 2;
            CHECK(ok);
            ++runs;
            if (!ok) {
                ++bad;
                std::printf("  模式 %d（最後一幀只送 %d 個取樣）→ 空檔 %d → 模式 %d：收到 %d + %d 張，多出 %d 張，回報失敗 %d 次\n", c.mode_a, c.cut,
                            gap, c.mode_b, r.first, r.second, r.bogus, r.failed);
            }
        }
    }
    std::printf("  發射中途停止後接著另一次發射：%d 種情形，%d 種有問題\n", runs, bad);
}

// 兩次發射疊在一起（兩台同時發射，或是兩段錄音被混成一段）：第一次發射連續送三幀，第二次發射在它的第二幀
// 開始之後一個多符號才開始。接收機正在收的那一幀前導符號很明確、收到一半又看到另一個很明確的前導符號時，
// 會先把這一幀收完，再去收另一次發射。曾經出過的問題：回頭去找那個前導符號時，又抓到剛收完的那一幀，
// 於是在兩者之間來回，push() 永遠不會返回。
// 兩邊互相干擾，這裡不要求每一幀都解得出來，只要求：接收機會收完、同一幀不交出來兩次、
// 還沒被蓋到的第一幀一定收得到。
void test_overlapping_transmissions() {
    struct Case {
        int mode_a, mode_b, delay;  // delay：第二次發射在第一次發射的第二幀開始之後幾個取樣開始
        float gain_b;               // 第二次發射的音量是第一次的幾倍
        double snr_db;
    };
    const Case cases[] = {
        {14, 11, 450, 0.7f, 99.0}, {14, 14, 450, 0.7f, 99.0}, {14, 11, 340, 0.7f, 15.0}, {14, 14, 340, 0.7f, 15.0},
        {14, 11, 450, 1.4f, 15.0}, {14, 12, 450, 1.4f, 15.0}, {14, 12, 340, 0.7f, 15.0}, {12, 11, 450, 0.7f, 15.0},
        {11, 14, 397, 1.0f, 15.0}, {13, 14, 520, 0.7f, 99.0},
    };
    int runs = 0, bad = 0;
    for (const Case& c : cases) {
        const Mode& ma = *find_mode(c.mode_a);
        const Mode& mb = *find_mode(c.mode_b);
        const std::vector<float>& a = burst(ma, 3, "AA1AAA");
        const std::vector<float>& b = burst(mb, 1, "BB2BBB");
        const std::size_t start_a = 3000, start_b = start_a + static_cast<std::size_t>(ma.frame_samples() + c.delay);
        std::vector<float> audio(std::max(start_a + a.size(), start_b + b.size()) + 12000, 0.0f);
        for (std::size_t i = 0; i < a.size(); ++i) audio[start_a + i] += a[i];
        for (std::size_t i = 0; i < b.size(); ++i) audio[start_b + i] += c.gain_b * b[i];

        sim::ChannelParams params;
        params.snr_db = c.snr_db;
        params.add_noise = c.snr_db < 90.0;
        params.seed = 77;
        sim::Channel channel(params, mean_power(a));
        std::vector<float> received;
        channel.process(audio, received);

        Receiver rx;
        attach_models(rx);
        // 卡住的話永遠等不到結果，所以放在另一條執行緒跑；超過時限就算失敗，直接結束測試程式
        auto job = std::async(std::launch::async, [&] { return run_receiver(rx, received); });
        if (job.wait_for(std::chrono::seconds(120)) != std::future_status::ready) {
            std::printf("  模式 %d 的第二幀開始後 %d 個取樣出現模式 %d（音量 %.1f 倍、訊雜比 %.0f dB）：接收機 120 秒還沒收完，卡住了\n",
                        c.mode_a, c.delay, c.mode_b, static_cast<double>(c.gain_b), c.snr_db);
            std::fflush(stdout);
            std::_Exit(1);
        }
        const std::vector<RxFrame> frames = job.get();
        bool repeated = false;
        for (std::size_t i = 0; i < frames.size(); ++i) {
            for (std::size_t j = i + 1; j < frames.size(); ++j) {
                if (std::llabs(frames[i].start_sample - frames[j].start_sample) < kSymbolSamples) repeated = true;
            }
        }
        const bool first_frame = !frames.empty() && frames[0].decoded && frames[0].header_ok && frames[0].callsign == "AA1AAA" &&
                                 frames[0].mode_id == ma.id && frames[0].sequence == 0;
        const bool ok = !repeated && first_frame && frames.size() <= 4;  // 總共只送了四幀
        CHECK(ok);
        ++runs;
        if (!ok) {
            ++bad;
            std::printf("  模式 %d 的第二幀開始後 %d 個取樣出現模式 %d（音量 %.1f 倍、訊雜比 %.0f dB）：交出 %zu 幀%s%s\n", c.mode_a, c.delay,
                        c.mode_b, static_cast<double>(c.gain_b), c.snr_db, frames.size(), repeated ? "，同一幀交出來不只一次" : "",
                        first_frame ? "" : "，第一幀沒有收到");
        }
    }
    std::printf("  兩次發射疊在一起：%d 種情形，%d 種有問題\n", runs, bad);
}

// 一次「別的模式」的發射：S1 用的是模式表裡沒有的編號，S0 與導頻和我們的一模一樣。
// 幀長照 payload_symbols，資料格一半的幀放 QPSK（像數位模式）、一半放高斯值（像類比模式）。
std::vector<float> foreign_burst(int id, int payload_symbols, int frames, Rng& rng) {
    const Mode fake{id, payload_symbols, 1, 2, 1, kImageWidth, kImageHeight};  // 只借用幀的算術與 S1 的編號；後面的欄位調變時用不到
    std::vector<float> signal;
    for (int i = 0; i < frames; ++i) {
        std::vector<cf> cells(static_cast<std::size_t>(fake.data_cells()));
        for (cf& c : cells) {
            if (i % 2 == 0) {
                // 實部、虛部的亂數分兩行取。寫在同一個式子的兩個引數裡的話，先取哪一個 C++ 沒有規定：Clang 與 arm64 的 GCC 由左到右，
                // x86-64 的 GCC 與 MSVC 由右到左，做出來的訊號就不一樣，這個測試在不同平台上測的就不是同一件事
                // （接收機對別的模式的幀偶爾會短暫誤判同步，哪幾組訊號會踩到因此跟著編譯器變）。
                const float re = rng.bit() ? -0.70710678f : 0.70710678f;
                const float im = rng.bit() ? -0.70710678f : 0.70710678f;
                c = cf(re, im);
            } else {
                c = cf(rng.cgauss());
            }
        }
        const auto frame = ofdm_modulate(fake, cells, kDefaultPaprDb);
        signal.insert(signal.end(), frame.begin(), frame.end());
    }
    return signal;
}

// 別的模式的幀：S1 用的是模式表裡沒有的編號（0–2）。
// S0 與導頻和我們的一模一樣，只有 S1 不同。接收機要認得出那不是自己的模式：不同步、不回報任何幀，
// 也不能因此漏掉緊接著來的、自己認得的發射。
void test_foreign_modes() {
    const Mode& ours = *find_mode(12);
    const std::vector<float>& own = burst(ours, 2, "N0CALL");
    int runs = 0, bad = 0;
    for (int id : {0, 1, 2}) {
        CHECK(find_mode(id) == nullptr);
        for (int payload_symbols : {100, 37}) {
            for (double snr : {99.0, 12.0, 3.0}) {  // 99：不加雜訊
                for (bool followed : {false, true}) {  // 後面有沒有緊接著我們認得的發射
                    Rng rng(static_cast<std::uint64_t>(1000 + id * 10 + payload_symbols));
                    const std::vector<float> other = foreign_burst(id, payload_symbols, 3, rng);
                    std::vector<float> audio(3000, 0.0f);
                    audio.insert(audio.end(), other.begin(), other.end());
                    if (followed) {
                        audio.insert(audio.end(), 700, 0.0f);
                        audio.insert(audio.end(), own.begin(), own.end());
                    }
                    audio.insert(audio.end(), 12000, 0.0f);
                    sim::ChannelParams params;
                    params.snr_db = snr;
                    params.add_noise = snr < 90.0;
                    params.seed = static_cast<std::uint64_t>(40 + id);
                    sim::Channel channel(params, mean_power(other));
                    std::vector<float> received;
                    channel.process(audio, received);

                    Receiver rx;
                    attach_models(rx);
                    int good = 0, extra = 0, synced_on_foreign = 0;
                    const std::size_t foreign_end = 3000 + other.size();
                    for (std::size_t pos = 0; pos < received.size(); pos += 1024) {
                        rx.push(std::span<const float>(received).subspan(pos, std::min<std::size_t>(1024, received.size() - pos)));
                        if (pos + 1024 <= foreign_end && rx.status().synced) ++synced_on_foreign;
                        RxFrame f;
                        while (rx.poll(f)) {
                            const bool mine = f.decoded && f.header_ok && f.callsign == "N0CALL" && f.mode_id == ours.id;
                            ++(mine ? good : extra);
                        }
                    }
                    const bool ok = extra == 0 && synced_on_foreign == 0 && good == (followed ? 2 : 0);
                    CHECK(ok);
                    ++runs;
                    if (!ok) {
                        ++bad;
                        std::printf("  別的模式（編號 %d、%d 個酬載符號、%s）%s：自己的收到 %d 張、多出 %d 幀、誤判同步 %d 個時段\n", id, payload_symbols,
                                    snr < 90.0 ? (snr > 5.0 ? "12 dB" : "3 dB") : "無雜訊", followed ? "後面接著模式 12 的發射" : "", good, extra,
                                    synced_on_foreign);
                    }
                }
            }
        }
    }
    std::printf("  別的模式的幀：%d 種情形，%d 種有問題\n", runs, bad);
}

// 弱訊號下照幀的節拍接著收（RxTuning::follow）。3 kHz 訊雜比 −4 dB 時標頭幾乎都解不出來，前導符號也常常
// 通不過和捕獲時一樣嚴的檢查，但導頻還很清楚、畫面也解得出來：鎖定之後要一幀一幀接著收下去。
// 同時不能因此交出不存在的畫面：發射結束之後的雜訊、緊接著來的別種模式的幀、對方換成另一個模式、
// 頻帶內的單頻載波，都不能變成亂碼。
//
// 這裡的「畫面是真的」用位置來認：依幀開頭的取樣編號找出那裡原來送的是哪一張，模式要對、PSNR 要夠高
// （解錯模式或把雜訊當成一幀，解出來的和原圖無關，只有十來 dB）。
struct Sent {
    const Mode* mode;
    int frames;  // 畫面輪流用三張測試圖（link_util::burst）
};

struct FollowTally {
    int genuine = 0;  // 位置、模式、畫面都對得上的畫面
    int bogus = 0;    // 對不上的畫面（包括落在別種訊號或雜訊上的）
};

FollowTally run_follow(const std::vector<Sent>& sent, const std::vector<float>& after, int tail, double snr_db, std::uint64_t seed, bool follow,
                       std::vector<int>* per_part = nullptr, double tone_hz = 0.0, double tone_db = 0.0) {
    constexpr int kLead = 3000;
    constexpr double kPsnrFloor = 13.5;
    std::vector<float> audio(kLead, 0.0f);
    double power = 0.0;
    for (const Sent& part : sent) {
        const std::vector<float>& signal = burst(*part.mode, part.frames, "N0CALL");
        if (power <= 0.0) power = mean_power(signal);
        audio.insert(audio.end(), signal.begin(), signal.end());
    }
    audio.insert(audio.end(), after.begin(), after.end());
    audio.insert(audio.end(), static_cast<std::size_t>(tail), 0.0f);

    sim::ChannelParams params;
    params.snr_db = snr_db;
    params.add_noise = snr_db < 90.0;
    params.seed = seed;
    params.tone_hz = tone_hz;  // 單頻載波從頭到尾都在，功率相對於訊號
    params.tone_db = tone_db;
    sim::Channel channel(params, power);
    std::vector<float> received;
    channel.process(audio, received);

    Receiver rx;
    rx.tuning().follow = follow;
    attach_models(rx);
    FollowTally tally;
    if (per_part != nullptr) per_part->assign(sent.size(), 0);
    for (const RxFrame& f : run_receiver(rx, received)) {
        if (!f.decoded) continue;
        bool genuine = false;
        std::int64_t begin = kLead;
        for (std::size_t n = 0; n < sent.size() && !genuine; ++n) {
            const std::int64_t length = sent[n].mode->frame_samples();
            const double at = static_cast<double>(f.start_sample - begin) / static_cast<double>(length);
            const long index = std::lround(at);
            if (index >= 0 && index < sent[n].frames && std::fabs(at - static_cast<double>(index)) < 0.2 && f.mode_id == sent[n].mode->id) {
                genuine = test_images::psnr(f.rgb, test_images::load(test_images::kNames[index % 3])) > kPsnrFloor;
                if (genuine && per_part != nullptr) ++(*per_part)[n];
            }
            begin += length * sent[n].frames;
        }
        ++(genuine ? tally.genuine : tally.bogus);
    }
    return tally;
}

void test_follow() {
    const Mode& m12 = *find_mode(12);
    const Mode& m14 = *find_mode(14);

    // 一、連續 16 幀、白雜訊 −4 dB，後面接 8 秒的雜訊。接著收的話幾乎每一幀都交得出來（每次發射的第一幀除外：
    // 它的前導符號證據還不夠強）；關掉的話每一幀都要重新靠前導符號，只剩兩三成。兩邊都不能多出不存在的畫面。
    int with = 0, without = 0, bogus = 0;
    for (std::uint64_t seed : {11u, 12u, 13u}) {
        const FollowTally on = run_follow({{&m12, 16}}, {}, 12000 * 8, -4.0, seed, true);
        const FollowTally off = run_follow({{&m12, 16}}, {}, 12000 * 8, -4.0, seed, false);
        with += on.genuine;
        without += off.genuine;
        bogus += on.bogus + off.bogus;
    }
    CHECK(with >= 39);            // 48 幀裡至少八成
    CHECK(without <= with - 15);  // 差距就是這個功能的用處
    CHECK_EQ(bogus, 0);
    std::printf("  模式 12、AWGN −4 dB、連續 16 幀 × 3 次：照節拍接著收 %d/48 張，不接著收 %d/48 張，多出的畫面 %d 張\n", with, without, bogus);

    // 最短的幀（模式 14，導頻最少）在 −5 dB 也要接得下去
    {
        const FollowTally on = run_follow({{&m14, 16}}, {}, 12000 * 5, -5.0, 21, true);
        CHECK(on.genuine >= 11);
        CHECK_EQ(on.bogus, 0);
        std::printf("  模式 14、AWGN −5 dB、連續 16 幀：%d/16 張，多出的畫面 %d 張\n", on.genuine, on.bogus);
    }

    // 二、我們的發射後面沒有空檔、緊接著別種模式的發射（S0 與導頻一模一樣，照同樣的節拍來，只有 S1 不同）。
    // 編號 1 的 S1 在奇數載波上和模式 12 的很像（24 個裡 15 個相同），是沒有定義的編號裡最容易混淆的；幀長取和模式 12 相同與不同的各一種。
    // 我們的每一幀都要收到，別人的幀一張都不能變成畫面。
    int runs = 0, bad = 0;
    for (int id : {1, 2}) {
        CHECK(find_mode(id) == nullptr);
        for (int payload_symbols : {37, 100}) {
            for (double snr : {99.0, 6.0, 0.0}) {  // 99：不加雜訊
                Rng rng(static_cast<std::uint64_t>(2000 + id * 10 + payload_symbols));
                const std::vector<float> other = foreign_burst(id, payload_symbols, 3, rng);
                const FollowTally r = run_follow({{&m12, 3}}, other, 12000, snr, static_cast<std::uint64_t>(60 + id), true);
                const bool ok = r.bogus == 0 && r.genuine >= (snr > 3.0 ? 3 : 2);
                CHECK(ok);
                ++runs;
                if (!ok) {
                    ++bad;
                    std::printf("  模式 12 × 3 後面緊接別的模式（編號 %d、%d 個酬載符號、%s）：自己的收到 %d 張、多出 %d 張\n", id, payload_symbols,
                                snr < 90.0 ? (snr > 3.0 ? "6 dB" : "0 dB") : "無雜訊", r.genuine, r.bogus);
                }
            }
        }
    }
    std::printf("  我們的發射後面緊接別的模式：%d 種情形，%d 種有問題\n", runs, bad);

    // 三、對方沒有停、直接換成另一個模式（幀長不同，或幀長相同只差在 S1）。換過去之後的幀也要收到，不能有亂碼。
    struct Switch {
        int from, frames_from, to, frames_to;
        double snr_db;
        int least;  // 換過去之後至少要收到幾張
    };
    for (const Switch& c : {Switch{12, 3, 14, 6, 0.0, 4}, Switch{14, 4, 12, 4, -3.0, 2}, Switch{11, 2, 13, 2, 0.0, 1}}) {
        std::vector<int> parts;
        const FollowTally r = run_follow({{find_mode(c.from), c.frames_from}, {find_mode(c.to), c.frames_to}}, {}, 12000, c.snr_db, 70, true, &parts);
        CHECK_EQ(r.bogus, 0);
        CHECK(parts[1] >= c.least);
        std::printf("  模式 %d × %d 直接換成模式 %d × %d（%.0f dB）：收到 %d + %d 張，多出的畫面 %d 張\n", c.from, c.frames_from, c.to, c.frames_to,
                    c.snr_db, parts[0], parts[1], r.bogus);
    }

    // 四、頻帶內一直有一個單頻載波（別台的載波、調諧的訊號）。載波在相隔幾個符號之間是相干的，漏到鄰近幾格的部分也是，
    // 光看導頻的相干值和導頻分不出來；發射結束後只剩載波與雜訊，那裡不能冒出畫面。接收機另外看導頻的能量是不是
    // 分散在整個頻帶（kPilotTopShare）：集中在少數幾個載波上的，照節拍接著收的不接，靠前導符號的要 S1 對得上才算數。
    // 少了這一關，下面 1736.25 與 1642.5 Hz 的兩組會多交出一張不存在的畫面（其餘的頻率在別的亂數下也出現過）；
    // 接著收開或關都要過。
    struct Carrier {
        int mode, frames;
        double snr_db, tone_hz, tone_db;
    };
    runs = bad = 0;
    for (const Carrier& c : {Carrier{12, 3, 10.0, 780.0, -10.0}, Carrier{12, 3, 25.0, 1736.25, -3.0}, Carrier{12, 3, 25.0, 1642.5, -3.0},
                             Carrier{14, 4, 8.0, 1200.0, -3.0}}) {
        for (bool follow : {true, false}) {
            for (std::uint64_t seed : {81u, 82u, 83u}) {
                const FollowTally r = run_follow({{find_mode(c.mode), c.frames}}, {}, 12000 * 3, c.snr_db, seed, follow, nullptr, c.tone_hz, c.tone_db);
                const bool ok = r.bogus == 0 && r.genuine == c.frames;
                CHECK(ok);
                ++runs;
                if (!ok) {
                    ++bad;
                    std::printf("  模式 %d × %d、%.0f dB，加 %.2f Hz 的載波（%+.0f dB）、%s：收到 %d 張、多出 %d 張\n", c.mode, c.frames, c.snr_db,
                                c.tone_hz, c.tone_db, follow ? "接著收" : "不接著收", r.genuine, r.bogus);
                }
            }
        }
    }
    std::printf("  頻帶內有單頻載波、發射結束後只剩載波與雜訊：%d 種情形，%d 種有問題\n", runs, bad);
}

}  // namespace

// ───── 沒有散佈導頻的幀（模式 3 到 7；給 FM 語音通道用）─────
// FM 解調出來的音訊訊雜比高、沒有頻偏、通道在一幀之內不變；會變的是兩邊音效卡的取樣時脈，以及訊號忽強忽弱時的雜訊。

// 白雜訊 12–30 dB：每一幀都要收到、標頭要對，量到的訊雜比接近設定值。
// 模式 5 和模式 15 用同一個模型：畫質要相當（少了導頻，每張快 16%）。另外兩個模式各試一次。
void test_free_awgn() {
    const Mode& m5 = *find_mode(5);
    const Mode& m15 = *find_mode(15);
    const auto rgb = test_images::load("cat", m5.image_width, m5.image_height);
    for (double snr : {30.0, 20.0, 12.0}) {
        sim::ChannelParams p;
        p.snr_db = snr;
        p.seed = 71;
        const LinkResult free = run_link(m5, 3, rgb, p, 5000);
        const LinkResult pilots = run_link(m15, 3, rgb, p, 5000);
        CHECK_EQ(free.decoded, 3);
        CHECK_EQ(pilots.decoded, 3);
        double measured = 0;
        for (const RxFrame& f : free.frames) measured += f.snr_db / static_cast<double>(free.frames.size());
        CHECK_NEAR(measured, snr, 1.5);
        const double a = mean_psnr(free.frames, rgb), b = mean_psnr(pilots.frames, rgb);
        CHECK(a > b - 0.3);
        std::printf("  模式 5 AWGN %.0f dB：%d/3、量到 %.1f dB、PSNR %.2f dB（模式 15：%d/3、%.2f dB）\n", snr, free.decoded, measured, a, pilots.decoded, b);
    }
    for (int id : {6, 7}) {
        const Mode& m = *find_mode(id);
        sim::ChannelParams p;
        p.snr_db = 20.0;
        p.seed = 72;
        const LinkResult r = run_link(m, 2, rgb, p, 5000);
        const LinkResult pilots = run_link(m15, 2, rgb, p, 5000);
        CHECK_EQ(r.decoded, 2);
        // 送的值比較多（23、36 個通道），畫質要比 18 個通道的模式 15 好
        CHECK(mean_psnr(r.frames, rgb) > mean_psnr(pilots.frames, rgb) + 0.3);
        std::printf("  模式 %d AWGN 20 dB：%d/2、PSNR %.2f dB（模式 15：%.2f dB）\n", id, r.decoded, mean_psnr(r.frames, rgb), mean_psnr(pilots.frames, rgb));
    }
    // 模式 3：同一種幀裡最快的，和模式 14 一樣長（25 個符號）、畫面一樣大（96×72）。省下導頻多放 2 個通道，
    // 模型又只照 FM 的訊雜比訓練：每一幀都要收到，20 dB 以上畫質要比模式 14 好。
    const Mode& m3 = *find_mode(3);
    const Mode& m14 = *find_mode(14);
    const auto small = test_images::load("cat", m3.image_width, m3.image_height);
    for (double snr : {30.0, 20.0, 12.0}) {
        sim::ChannelParams p;
        p.snr_db = snr;
        p.seed = 73;
        const LinkResult fast = run_link(m3, 3, small, p, 5000);
        const LinkResult pilots = run_link(m14, 3, small, p, 5000);
        CHECK_EQ(fast.decoded, 3);
        CHECK_EQ(pilots.decoded, 3);
        double measured = 0;
        for (const RxFrame& f : fast.frames) measured += f.snr_db / static_cast<double>(fast.frames.size());
        CHECK_NEAR(measured, snr, 1.5);
        const double a = mean_psnr(fast.frames, small), b = mean_psnr(pilots.frames, small);
        if (snr >= 20.0) CHECK(a > b + 0.3);
        std::printf("  模式 3 AWGN %.0f dB：%d/3、量到 %.1f dB、PSNR %.2f dB（模式 14：%d/3、%.2f dB）\n", snr, fast.decoded, measured, a, pilots.decoded, b);
    }
    // 模式 4：192×144、每張 1 秒出頭。一張畫面送的值不到模式 5 的四成，畫質比它低，但每一幀都要收到，
    // 而且要比「模式 3 的 96×72 畫面放大成 192×144」好——這就是多花三分之一秒換到的。
    const Mode& m4 = *find_mode(4);
    for (double snr : {30.0, 12.0}) {
        sim::ChannelParams p;
        p.snr_db = snr;
        p.seed = 74;
        const LinkResult large = run_link(m4, 3, rgb, p, 5000);
        const LinkResult fast = run_link(m3, 3, small, p, 5000);
        CHECK_EQ(large.decoded, 3);
        CHECK_EQ(fast.decoded, 3);
        double measured = 0;
        for (const RxFrame& f : large.frames) measured += f.snr_db / static_cast<double>(large.frames.size());
        CHECK_NEAR(measured, snr, 1.5);
        double enlarged = 0.0;   // 模式 3 收到的畫面每個像素重複兩次，和 192×144 的原圖比
        for (const RxFrame& f : fast.frames) {
            std::vector<std::uint8_t> big(rgb.size());
            for (int y = 0; y < m4.image_height; ++y)
                for (int x = 0; x < m4.image_width; ++x)
                    for (int c = 0; c < 3; ++c)
                        big[static_cast<std::size_t>(3 * (y * m4.image_width + x) + c)] =
                            f.rgb[static_cast<std::size_t>(3 * ((y / 2) * m3.image_width + x / 2) + c)];
            enlarged += test_images::psnr(big, rgb) / static_cast<double>(fast.frames.size());
        }
        const double a = mean_psnr(large.frames, rgb);
        CHECK(a > enlarged + 0.3);
        std::printf("  模式 4 AWGN %.0f dB：%d/3、量到 %.1f dB、PSNR %.2f dB（模式 3 的畫面放大：%.2f dB）\n", snr, large.decoded, measured, a, enlarged);
    }
}

// 取樣時脈誤差 ±100、±200 ppm：最長的幀（模式 7，4.43 秒）在 200 ppm 下，定時在一幀之內會漂 10 個取樣；
// 最短的幀（模式 3，0.667 秒）頭尾兩個參考符號只隔 23 個符號，漂移估得最不準。
// 每一幀都要收到，畫質和沒有誤差時相當。
void test_free_clock_offset() {
    for (int id : {3, 5, 7}) {
        const Mode& m = *find_mode(id);
        const auto rgb = test_images::load("coffee", m.image_width, m.image_height);
        sim::ChannelParams p;
        p.snr_db = 25.0;
        p.seed = 43;
        const double exact = mean_psnr(run_link(m, 3, rgb, p).frames, rgb);
        for (double ppm : {-200.0, -100.0, 100.0, 200.0}) {
            p.clock_ppm = ppm;
            const LinkResult r = run_link(m, 3, rgb, p);
            CHECK_EQ(r.decoded, 3);
            const double got = mean_psnr(r.frames, rgb);
            CHECK(got > exact - 0.3);
            std::printf("  模式 %d 時脈誤差 %+.0f ppm：%d/3、PSNR %.2f dB（沒有誤差時 %.2f dB）\n", id, ppm, r.decoded, got, exact);
        }
    }
}

// 脈衝雜訊：每秒 2 次、每次 20 ms、比訊號強 20 dB。被打到的符號要降低權重
// （頻帶上方沒用到的頻率聽得到它；收到的能量也比預期多出一大截），否則畫面會被那幾個符號帶壞。
void test_free_impulse_noise() {
    const Mode& m = *find_mode(5);
    const auto rgb = test_images::load("cat", m.image_width, m.image_height);
    sim::ChannelParams p;
    p.snr_db = 25.0;
    p.impulse_rate = 2.0;
    p.impulse_db = 20.0;
    p.impulse_ms = 20.0;
    int with_map = 0, flat = 0;
    double psnr_map = 0.0, psnr_flat = 0.0;
    for (std::uint64_t seed : {3u, 5u}) {
        p.seed = seed;
        const LinkResult a = run_link(m, 2, rgb, p, 4000);
        const LinkResult b = run_link(m, 2, rgb, p, 4000, 6000, false);
        with_map += a.decoded;
        flat += b.decoded;
        psnr_map += mean_psnr(a.frames, rgb) / 2.0;
        psnr_flat += mean_psnr(b.frames, rgb) / 2.0;
    }
    CHECK_EQ(with_map, 4);
    CHECK(psnr_map > psnr_flat + 1.0);
    std::printf("  模式 5、25 dB 加脈衝雜訊：逐符號雜訊估計 %d/4、%.1f dB，單一雜訊值 %d/4、%.1f dB\n", with_map, psnr_map, flat, psnr_flat);
}

// 訊號忽強忽弱時，某一幀開頭的前導符號可能剛好落在訊號最弱的那一刻。連續發射 5 幀，把第三幀的 S0 與 S1 換成雜訊：
// 前導符號確認不到、開頭的參考符號也不能用，但靠前兩幀留下的通道與時脈漂移，加上這一幀結尾的參考符號，照樣要解出來。
void test_free_faded_preamble() {
    const Mode& m = *find_mode(5);
    std::vector<float> signal = burst(m, 5, "N0CALL");
    CHECK_EQ(static_cast<int>(signal.size()), 5 * m.frame_samples());
    if (signal.empty()) return;
    const double power = mean_power(signal);
    Rng rng(909);
    const std::size_t at = static_cast<std::size_t>(2 * m.frame_samples());
    for (int n = 0; n < kPreambleSymbols * kSymbolSamples; ++n) signal[at + static_cast<std::size_t>(n)] = static_cast<float>(std::sqrt(power) * rng.gauss());
    std::vector<float> audio(3000, 0.0f);
    audio.insert(audio.end(), signal.begin(), signal.end());
    audio.insert(audio.end(), 9000, 0.0f);
    for (double ppm : {0.0, 80.0}) {
        sim::ChannelParams params;
        params.snr_db = 25.0;
        params.clock_ppm = ppm;
        params.seed = 606;
        sim::Channel channel(params, power);
        std::vector<float> received;
        channel.process(audio, received);
        Receiver rx;
        attach_models(rx);
        int good = 0, other = 0;
        bool third = false;
        for (const RxFrame& f : run_receiver(rx, received)) {
            const bool mine = f.decoded && f.header_ok && f.callsign == "N0CALL" && f.mode_id == m.id;
            ++(mine ? good : other);
            third = third || (mine && f.sequence == 2);
        }
        CHECK_EQ(good, 5);
        CHECK_EQ(other, 0);
        CHECK(third);
        std::printf("  模式 5 連續 5 幀、第三幀的前導符號換成雜訊（時脈誤差 %+.0f ppm）：收到 %d 張%s\n", ppm, good, third ? "，第三幀也在" : "，第三幀沒收到");
    }
}

// 兩次發射緊接著來、和有導頻的模式互換、送到一半就停。要求和有導頻的模式一樣（test_back_to_back、test_interrupted_transmission）：
// 完整送出的每一幀都要收到，不能多出不存在的畫面。這種幀結尾的參考符號用的是 S1 的另一條序列，
// 接收機不能把它當成下一幀的開頭。
void test_free_bursts() {
    struct Case {
        int mode_a, frames_a, mode_b, frames_b, cut;
        double snr_db;
        std::vector<int> gaps;
    };
    const Case cases[] = {
        {5, 2, 5, 2, 0, 25.0, {0, 66, 700, 4859, 20000}},  // 同一個模式
        {5, 2, 5, 2, 0, 99.0, {120, 8621}},                // 沒有雜訊：兩次發射之間是完全的靜音
        {15, 2, 5, 2, 0, 25.0, {0, 9000}},                 // 有導頻的換成沒有導頻的（同一個模型）
        {5, 2, 15, 2, 0, 25.0, {0, 9000}},                 // 反過來
        {6, 1, 12, 2, 0, 25.0, {300, 6000}},               // 大畫面之後接一般的模式
        {12, 2, 7, 1, 0, 25.0, {300, 6000}},
        {5, 2, 5, 2, 9000, 25.0, {300, 6000, 12000}},      // 第一次發射的最後一幀只送了三成
        {7, 1, 5, 2, 20000, 25.0, {300, 9000}},            // 模式 7 的那一幀送了不到四成就停
        {3, 3, 3, 2, 0, 25.0, {0, 66, 700, 4859}},         // 最短的幀（模式 3）：結尾的參考符號緊接著下一次發射的前導符號
        {14, 2, 3, 2, 0, 25.0, {0, 9000}},                 // 一樣長的兩種幀互換：有導頻的模式 14 與沒有導頻的模式 3
        {3, 2, 14, 2, 0, 25.0, {0, 9000}},
        {3, 2, 4, 1, 0, 25.0, {300, 6000}},                // 同一種幀、畫面大小不同
        {4, 1, 5, 1, 0, 25.0, {300, 6000}},
        {3, 3, 3, 2, 2500, 25.0, {300, 6000}},             // 模式 3 的最後一幀只送了三成
    };
    int runs = 0, bad = 0;
    for (const Case& c : cases) {
        const Mode& ma = *find_mode(c.mode_a);
        const Mode& mb = *find_mode(c.mode_b);
        for (int gap : c.gaps) {
            const TwoBursts r = run_two_bursts(ma, c.frames_a, mb, c.frames_b, gap, c.cut, c.snr_db, 700 + static_cast<std::uint64_t>(c.mode_a));
            const bool ok = c.cut == 0 ? (r.first == c.frames_a && r.second == c.frames_b && r.bogus == 0 && r.failed == 0)
                                       : (r.first >= c.frames_a - 1 && r.first <= c.frames_a && r.second == c.frames_b && r.bogus == 0 &&
                                          r.failed <= 1 && r.first + r.failed <= c.frames_a);
            CHECK(ok);
            ++runs;
            if (!ok) {
                ++bad;
                std::printf("  模式 %d×%d（最後一幀%s）→ 空檔 %d → 模式 %d×%d：收到 %d + %d 張，多出 %d 張，回報失敗 %d 次\n", c.mode_a, c.frames_a,
                            c.cut > 0 ? "沒送完" : "送完", gap, c.mode_b, c.frames_b, r.first, r.second, r.bogus, r.failed);
            }
        }
    }
    std::printf("  沒有導頻的幀：兩次發射緊接著來、換模式、中途停止，%d 種情形，%d 種有問題\n", runs, bad);
}

// 送到一半就停的幀，標頭解得出來的話會交出畫面；沒送到的那一截只有雜訊，不能當成收到的值。
// 和有導頻的模式 15（同一個模型，導頻不見了它自然知道那裡沒有訊號）比，畫質不能差太多。
void test_free_truncated_picture() {
    double psnr[2] = {0.0, 0.0};
    int pictures[2] = {0, 0};
    int k = 0;
    for (int id : {5, 15}) {
        const Mode& m = *find_mode(id);
        const auto rgb = test_images::load("rocket", m.image_width, m.image_height);
        Transmitter tx;
        tx.set_callsign("N0CALL");
        attach_models(tx);
        std::vector<float> frame = tx.learned_frame(m, rgb);
        const double power = mean_power(frame);
        frame.resize(frame.size() * 7 / 10);  // 只送出前七成
        std::vector<float> audio(3000, 0.0f);
        audio.insert(audio.end(), frame.begin(), frame.end());
        audio.insert(audio.end(), static_cast<std::size_t>(m.frame_samples()) + 9000, 0.0f);
        sim::ChannelParams params;
        params.snr_db = 25.0;
        params.seed = 818;
        sim::Channel channel(params, power);
        std::vector<float> received;
        channel.process(audio, received);
        Receiver rx;
        attach_models(rx);
        for (const RxFrame& f : run_receiver(rx, received)) {
            if (!f.decoded) continue;
            ++pictures[k];
            psnr[k] = test_images::psnr(f.rgb, rgb);
        }
        ++k;
    }
    CHECK(pictures[0] <= 1 && pictures[1] <= 1);
    CHECK_EQ(pictures[0], pictures[1]);
    if (pictures[0] == 1 && pictures[1] == 1) CHECK(psnr[0] > psnr[1] - 1.5);
    std::printf("  只送出前七成的一幀：模式 5 交出 %d 張（PSNR %.1f dB），模式 15 交出 %d 張（%.1f dB）\n", pictures[0], psnr[0], pictures[1], psnr[1]);
}

namespace {

// ───── FM 的訊號弱時：雜訊集中在低頻 ─────

// 低頻比高頻吵的雜訊：白雜訊過一階低通（轉折 300 Hz，往上每八度少 6 dB，像接收機的去加重），再扣掉更低的頻率
// （像語音通道 300 Hz 以下的截止）。500 Hz 比 2500 Hz 大十幾 dB。power 是整段的平均功率。
std::vector<float> low_heavy_noise(std::size_t count, double power, std::uint64_t seed) {
    Rng rng(seed);
    std::vector<double> shaped(count);
    const double a = 1.0 - std::exp(-2.0 * 3.14159265358979323846 * 300.0 / kSampleRate);
    double low = 0.0, lower = 0.0, sum = 0.0;
    for (double& v : shaped) {
        low += a * (rng.gauss() - low);
        lower += a * (low - lower);
        v = low - lower;
        sum += v * v;
    }
    const double scale = std::sqrt(power * static_cast<double>(count) / std::max(sum, 1e-30));
    std::vector<float> out(count);
    for (std::size_t i = 0; i < count; ++i) out[i] = static_cast<float>(shaped[i] * scale);
    return out;
}

std::vector<float> white_noise(std::size_t count, double power, std::uint64_t seed) {
    Rng rng(seed);
    std::vector<float> out(count);
    for (float& v : out) v = static_cast<float>(std::sqrt(power) * rng.gauss());
    return out;
}

struct NoiseRun {
    int decoded = 0;    // 標頭正確、有畫面的幀數
    double psnr = 0.0;  // 它們對各自原圖的平均 PSNR
};

// 一次發射（frames 幀，三張測試圖輪流）加上給定的雜訊之後接收。
NoiseRun receive_in_noise(const Mode& m, int frames, const std::vector<float>& noise, bool carrier_noise, bool flatten_search) {
    const std::vector<float> signal = burst(m, frames, "N0CALL");
    const std::size_t lead = 6000;
    std::vector<float> audio(noise);
    for (std::size_t i = 0; i < signal.size() && lead + i < audio.size(); ++i) audio[lead + i] += signal[i];
    Receiver rx;
    rx.tuning().carrier_noise = carrier_noise;
    rx.tuning().flatten_search = flatten_search;
    attach_models(rx);
    NoiseRun out;
    for (const RxFrame& f : run_receiver(rx, audio)) {
        if (!(f.decoded && f.header_ok && f.callsign == "N0CALL" && f.mode_id == m.id) || f.sequence < 0) continue;
        const auto rgb = test_images::load(test_images::kNames[f.sequence % 3], m.image_width, m.image_height);
        if (f.rgb.size() != rgb.size()) continue;
        ++out.decoded;
        out.psnr += test_images::psnr(f.rgb, rgb);
    }
    if (out.decoded > 0) out.psnr /= out.decoded;
    return out;
}

// 像在車上收 FM：大部分時間雜訊很小，不時來一陣偏低頻的強雜訊（訊號掉到門檻以下的那幾十毫秒）。
// quiet_db、burst_db 是平常與那一陣的雜訊功率相對於訊號的 dB；每秒平均 rate 陣，每陣 10–120 毫秒。
std::vector<float> flutter_noise(std::size_t count, double signal_power, double quiet_db, double burst_db, double rate, std::uint64_t seed) {
    std::vector<float> out = white_noise(count, signal_power * std::pow(10.0, quiet_db / 10.0), seed);
    const std::vector<float> loud = low_heavy_noise(count, signal_power * std::pow(10.0, burst_db / 10.0), seed + 1000);
    Rng rng(seed + 2000);
    std::size_t at = 0;
    while (at < count) {
        at += static_cast<std::size_t>(-std::log(std::max(rng.uniform(), 1e-9)) / rate * kSampleRate);
        const std::size_t length = static_cast<std::size_t>((0.010 + 0.110 * rng.uniform()) * kSampleRate);
        for (std::size_t i = at; i < std::min(at + length, count); ++i) out[i] += loud[i];
        at += length;
    }
    return out;
}

// 雜訊偏低頻時，接收機要自己量出各載波的雜訊（RxTuning::carrier_noise），找訊號之前也先把頻譜拉平
// （RxTuning::flatten_search）。兩者都沒有假設雜訊是什麼形狀，所以白雜訊下不能變差。
void test_free_low_heavy_noise() {
    const Mode& m = *find_mode(5);
    const int frames = 6;
    const std::vector<float> signal = burst(m, frames, "N0CALL");
    const double power = mean_power(signal);
    const std::size_t count = signal.size() + 6000 + 12000;
    const std::uint64_t seeds[] = {11, 12, 13};

    // 訊號比雜訊小 2.5 dB：兩樣都關的話幾乎找不到訊號，都開要收到一半以上
    int with = 0, without = 0;
    for (std::uint64_t seed : seeds) {
        const std::vector<float> noise = low_heavy_noise(count, power * std::pow(10.0, 0.25), seed);
        with += receive_in_noise(m, frames, noise, true, true).decoded;
        without += receive_in_noise(m, frames, noise, false, false).decoded;
    }
    CHECK(with >= 9);
    CHECK(with >= without + 6);
    std::printf("  模式 5、偏低頻的雜訊、訊號比雜訊小 2.5 dB：收到 %d/18（各載波的雜訊與搜尋前拉平都關掉：%d/18）\n", with, without);

    // 訊號和雜訊一樣大：都收得到，量了各載波的雜訊之後畫面比較清楚
    int got_on = 0, got_off = 0;
    double psnr_on = 0.0, psnr_off = 0.0;
    for (std::uint64_t seed : seeds) {
        const std::vector<float> noise = low_heavy_noise(count, power, seed);
        const NoiseRun on = receive_in_noise(m, frames, noise, true, true), off = receive_in_noise(m, frames, noise, false, true);
        got_on += on.decoded;
        got_off += off.decoded;
        psnr_on += on.psnr / 3.0;
        psnr_off += off.psnr / 3.0;
    }
    CHECK(got_on >= 17);
    CHECK(got_on >= got_off);
    CHECK(psnr_on > psnr_off + 0.3);
    std::printf("  模式 5、偏低頻的雜訊、訊號和雜訊一樣大：%d/18、%.2f dB（不量各載波的雜訊：%d/18、%.2f dB）\n", got_on, psnr_on, got_off, psnr_off);

    // 白雜訊：兩樣都開和都關，收到的張數一樣（訊號弱的那一組容許差一張），畫面差不到 0.15 dB
    for (double snr : {-3.0, 3.0}) {
        int a = 0, b = 0;
        double pa = 0.0, pb = 0.0;
        for (std::uint64_t seed : {31u, 32u}) {
            const std::vector<float> noise = white_noise(count, power * std::pow(10.0, -snr / 10.0), seed);
            const NoiseRun on = receive_in_noise(m, frames, noise, true, true), off = receive_in_noise(m, frames, noise, false, false);
            a += on.decoded;
            b += off.decoded;
            pa += on.psnr / 2.0;
            pb += off.psnr / 2.0;
        }
        CHECK(std::abs(a - b) <= (snr < 0.0 ? 1 : 0));
        CHECK(std::fabs(pa - pb) < 0.15);
        std::printf("  模式 5、白雜訊、訊號比雜訊 %+.0f dB：%d/12、%.2f dB（都關掉：%d/12、%.2f dB）\n", snr, a, pa, b, pb);
    }
}

// 一陣一陣的強雜訊（平常的雜訊比訊號小 8 dB，每秒十陣、比訊號大 9 dB、偏低頻）：每一幀都有好幾個符號被打到。
// 逐符號的雜訊估計本來就讓這些幀收得到；被打到的符號裡各載波不一樣吵，量出來之後畫面要更清楚。
void test_free_noise_bursts() {
    const Mode& m = *find_mode(5);
    const int frames = 24;
    const std::vector<float> signal = burst(m, frames, "N0CALL");
    const double power = mean_power(signal);
    const std::vector<float> noise = flutter_noise(signal.size() + 6000 + 12000, power, -8.0, 9.0, 10.0, 21);
    const NoiseRun on = receive_in_noise(m, frames, noise, true, true), off = receive_in_noise(m, frames, noise, false, true);
    CHECK(on.decoded >= frames - 1);
    CHECK(on.decoded >= off.decoded);
    CHECK(on.psnr > off.psnr + 0.25);
    std::printf("  模式 5、一陣一陣偏低頻的強雜訊：%d/%d、%.2f dB（不量各載波的雜訊：%d/%d、%.2f dB）\n", on.decoded, frames, on.psnr, off.decoded, frames, off.psnr);
}

// 雜訊的樣子中途變了（2026-11-28 出門實測遇到的：訊號先弱後強）。同一次發射的頭幾幀雜訊偏低頻（FM 的訊號在門檻附近的樣子），
// 之後變成小而平的白雜訊。偏低頻的雜訊在頻帶上方聽到的比頻帶內少得多；「頻帶上方聽到的」換算成頻帶內雜訊的係數
// 如果整次發射一路累計，就被頭幾幀定住，後面的幀回報的訊雜比低七八 dB，而且要過幾十幀才慢慢回來。
// 只看最近幾幀的話，過了那幾幀回報的就要是對的；畫面也都要收到。
// （頭幾幀的雜訊只比訊號小 10 dB，不放更大：參考符號太吵的話，跨幀平均的通道要十幾幀才乾淨，那是另一件事。）
void test_free_snr_follows() {
    const Mode& m = *find_mode(5);
    const int early_frames = 6, late_frames = 14, frames = early_frames + late_frames, settle = 8;
    const std::vector<float> signal = burst(m, frames, "N0CALL");
    const double power = mean_power(signal);
    const std::size_t lead = 6000;
    const double late_db = 20.0;  // 後面那一段的訊雜比（3 kHz 的雜訊頻寬；白雜訊在 12 kHz 取樣下有一半落在 3 kHz 裡）
    std::vector<float> audio = white_noise(signal.size() + lead + 12000, 2.0 * power * std::pow(10.0, -late_db / 10.0), 41);
    const std::vector<float> low = low_heavy_noise(audio.size(), power * std::pow(10.0, -1.0), 42);
    const std::size_t change = lead + static_cast<std::size_t>(early_frames) * static_cast<std::size_t>(m.frame_samples());
    for (std::size_t i = 0; i < change; ++i) audio[i] += low[i];
    for (std::size_t i = 0; i < signal.size(); ++i) audio[lead + i] += signal[i];
    Receiver rx;
    attach_models(rx);
    int early = 0, late = 0, settled = 0;
    double early_db = 0.0, settled_db = 0.0, worst = 0.0;
    for (const RxFrame& f : run_receiver(rx, audio)) {
        if (!(f.decoded && f.header_ok && f.callsign == "N0CALL" && f.mode_id == m.id) || f.sequence < 0) continue;
        if (f.sequence < early_frames) {
            ++early;
            early_db += f.snr_db;
            continue;
        }
        ++late;
        if (f.sequence < early_frames + settle) continue;
        ++settled;
        settled_db += f.snr_db;
        worst = std::max(worst, std::fabs(static_cast<double>(f.snr_db) - late_db));
    }
    CHECK_EQ(early, early_frames);  // 頭幾幀都要收到：它們量到的東西才會留在接收機裡
    CHECK_EQ(late, late_frames);
    CHECK_EQ(settled, late_frames - settle);
    if (early > 0) early_db /= early;
    if (settled > 0) settled_db /= settled;
    CHECK_NEAR(settled_db, late_db, 1.5);
    CHECK(worst < 2.5);
    std::printf("  模式 5、頭 %d 幀偏低頻的雜訊（回報 %.1f dB）、之後白雜訊 %.0f dB：過了 %d 幀之後回報 %.1f dB（最多差 %.1f dB）\n",
                early_frames, early_db, late_db, settle, settled_db, worst);
}

// 開頭很吵、之後變乾淨（同一次出門實測找到的第二件事）。頭幾幀訊號和偏低頻的雜訊一樣大，參考符號很吵；
// 跨幀平均的通道如果每個參考符號的份量都一樣，要十幾幀才乾淨，雜訊變小之後的頭幾幀明明訊號很好，畫面卻差一兩 dB。
// 照每個參考符號當時有多吵來加權的話，雜訊一變小，新的參考符號就說了算。
// 比的對象是同一段訊號從頭到尾都只有那個小的白雜訊時，同樣那幾幀的畫面。
void test_free_clean_after_noisy_start() {
    const Mode& m = *find_mode(5);
    const int noisy_frames = 6, frames = 12, compared = 4;  // 比的是雜訊變小之後的頭 4 幀
    const std::vector<float> signal = burst(m, frames, "N0CALL");
    const double power = mean_power(signal);
    const std::size_t lead = 6000;
    const std::vector<float> quiet = white_noise(signal.size() + lead + 12000, 2.0 * power * std::pow(10.0, -2.6), 51);  // 26 dB
    const std::vector<float> loud = low_heavy_noise(quiet.size(), power, 52);
    const std::size_t change = lead + static_cast<std::size_t>(noisy_frames) * static_cast<std::size_t>(m.frame_samples());
    auto after_change = [&](bool noisy_start) {  // 雜訊變小之後那幾幀：收到幾張、平均 PSNR
        std::vector<float> audio = quiet;
        if (noisy_start) {
            for (std::size_t i = 0; i < change; ++i) audio[i] += loud[i];
        }
        for (std::size_t i = 0; i < signal.size(); ++i) audio[lead + i] += signal[i];
        Receiver rx;
        attach_models(rx);
        NoiseRun out;
        for (const RxFrame& f : run_receiver(rx, audio)) {
            if (!(f.decoded && f.header_ok && f.callsign == "N0CALL" && f.mode_id == m.id)) continue;
            if (f.sequence < noisy_frames || f.sequence >= noisy_frames + compared) continue;
            const auto rgb = test_images::load(test_images::kNames[f.sequence % 3], m.image_width, m.image_height);
            if (f.rgb.size() != rgb.size()) continue;
            ++out.decoded;
            out.psnr += test_images::psnr(f.rgb, rgb);
        }
        if (out.decoded > 0) out.psnr /= out.decoded;
        return out;
    };
    const NoiseRun steady = after_change(false), recovered = after_change(true);
    CHECK_EQ(steady.decoded, compared);
    CHECK_EQ(recovered.decoded, compared);
    CHECK(recovered.psnr > steady.psnr - 0.15);
    std::printf("  模式 5、頭 %d 幀訊號和偏低頻的雜訊一樣大、之後 26 dB：接下來的 %d 幀 %.2f dB（從頭到尾都是 26 dB 的話 %.2f dB）\n",
                noisy_frames, compared, recovered.psnr, steady.psnr);
}

// 故意帶著接收機走的訊號：每一幀結尾的參考符號都比接收機預測的位置再早 13 個取樣（循環移位，標頭照樣正確），
// 下一幀就放在接收機照它量到的時脈差會去找的地方。量到的時脈差沒有上限的話，估計值一幀比一幀大
// （12 幀之後是每個符號 1.9 個取樣，約 6000 ppm，還在繼續加），幀與幀的間隔跟著一路縮短。
// 兩台音效卡的時脈不會差到「一幀之內頭尾差 14 個取樣」以上：超過的量測不採用，估計值從頭到尾都要在這個範圍裡。
// 兩種送法：照「沒有上限」的接收機算下一幀的位置（修正之前的接收機會一路跟下去），以及每一幀都把結尾放在上限邊上。
void test_free_hostile_drift() {
    const Mode& m = *find_mode(3);
    const auto& all = models();
    std::shared_ptr<const LearnedCodec> model;
    for (std::size_t i = 0; i < kModes.size(); ++i) {
        if (kModes[i].id == m.id) model = all[i];
    }
    CHECK(model != nullptr);
    if (model == nullptr) return;
    const int rows = m.frame_symbols(), span = rows - 2;
    const double limit_ppm = 14.5 / span / kSymbolSamples * 1.0e6;  // receiver.cpp 的 kDriftRange + kDriftSlack
    for (const bool at_the_limit : {false, true}) {
        Rng rng(at_the_limit ? 77 : 76);
        // 一幀：標頭正確、酬載是亂數；結尾的參考符號（最後一個符號）的本體循環往前移 advance 個取樣，循環字首照著補
        const auto make = [&](int sequence, long advance) {
            FrameHeader header;
            header.callsign = "N0CALL";
            header.format = kLearnedFrameFormat;
            header.sequence = sequence & 255;
            header.model_tag = static_cast<int>(model->model_id() & 0xffu);
            std::vector<float> values(static_cast<std::size_t>(m.group_values()));
            for (float& v : values) v = static_cast<float>(rng.gauss() * 0.7);
            std::vector<float> sound = ofdm_modulate(m, learned_pack_group(m, header, values), 7.0f);
            const std::size_t symbol = sound.size() - kSymbolSamples, body = symbol + kCyclicPrefix;
            const long shift = ((advance % kFftSize) + kFftSize) % kFftSize;
            const std::vector<float> original(sound.begin() + static_cast<std::ptrdiff_t>(body), sound.end());
            for (int i = 0; i < kFftSize; ++i) sound[body + static_cast<std::size_t>(i)] = original[static_cast<std::size_t>((i + shift) % kFftSize)];
            for (int i = 0; i < kCyclicPrefix; ++i) {
                sound[symbol + static_cast<std::size_t>(i)] = sound[body + static_cast<std::size_t>(kFftSize - kCyclicPrefix + i)];
            }
            return sound;
        };
        // 照接收機的算法（process_frame_free）排每一幀的位置：drift 是它估計的每個符號晚幾個取樣（最近四幀的平均）
        constexpr int kFrames = 12;
        std::vector<float> audio(6000, 0.0f);
        double drift = 0.0, fraction = 0.0;
        int count = 0;
        std::int64_t start = 6000;
        for (int n = 0; n < kFrames; ++n) {
            // 結尾比開頭早幾個取樣：預測的位置再早 13 個；或是剛好在上限裡面（14 個）
            const long advance = at_the_limit ? 14 : std::lround(13.0 - drift * span);
            const std::vector<float> sound = make(n, advance);
            if (audio.size() < static_cast<std::size_t>(start) + sound.size()) audio.resize(static_cast<std::size_t>(start) + sound.size(), 0.0f);
            for (std::size_t i = 0; i < sound.size(); ++i) audio[static_cast<std::size_t>(start) + i] += sound[i];
            const double slope = -static_cast<double>(advance) / span;
            count = std::min(count + 1, 4);
            drift += (slope - drift) / count;
            fraction += slope * rows;
            const std::int64_t drifted = std::llround(fraction);
            fraction -= static_cast<double>(drifted);
            start += m.frame_samples() + drifted;
        }
        audio.insert(audio.end(), 12000, 0.0f);

        Receiver rx;
        attach_models(rx);
        double worst = 0.0;
        int frames = 0, headers = 0;
        RxFrame f;
        for (std::size_t pos = 0; pos < audio.size(); pos += 1024) {
            rx.push(std::span<const float>(audio).subspan(pos, std::min<std::size_t>(1024, audio.size() - pos)));
            worst = std::max(worst, std::fabs(rx.clock_drift_ppm()));
            while (rx.poll(f)) {
                ++frames;
                headers += f.header_ok ? 1 : 0;
            }
        }
        rx.finish();
        while (rx.poll(f)) {
            ++frames;
            headers += f.header_ok ? 1 : 0;
        }
        CHECK(worst <= limit_ppm * 1.001);
        CHECK(frames >= 1);  // 第一幀是照規矩送的（結尾早 13 或 14 個取樣，在範圍裡），收得到
        std::printf("  模式 3、%d 幀故意把結尾提早的訊號（%s）：接收機估計的時脈差最多 %.0f ppm（上限 %.0f ppm；送的人想帶到 %.0f ppm），交出 %d 幀、標頭正確 %d 幀\n",
                    kFrames, at_the_limit ? "每一幀都在上限邊上" : "照沒有上限的算法一路加", worst, limit_ppm,
                    std::fabs(drift) / kSymbolSamples * 1.0e6, frames, headers);
    }
}

// 連續兩幀的前導符號都被雜訊打壞，而且其中第一幀的尾端附近還有幾個很像 S0 的符號（別人按了一下發射，或雜訊剛好像）。
// 第一幀照節拍收下來之後，它結尾的參考符號對得上，就是完整送到最後的一幀：下一幀也要照節拍接著收，
// 不能因為幀尾那幾個符號還來不及判定就停下來。六幀都要收到。
void test_free_follow_through_damage() {
    const Mode& m = *find_mode(5);
    std::vector<float> signal = burst(m, 6, "N0CALL");
    CHECK_EQ(static_cast<int>(signal.size()), 6 * m.frame_samples());
    if (signal.empty()) return;
    const double power = mean_power(signal);
    const std::vector<float> s0(signal.begin(), signal.begin() + kSymbolSamples);
    Rng rng(4242);
    for (int frame : {2, 3}) {
        const std::size_t at = static_cast<std::size_t>(frame) * static_cast<std::size_t>(m.frame_samples());
        for (int n = 0; n < kPreambleSymbols * kSymbolSamples; ++n) signal[at + static_cast<std::size_t>(n)] = static_cast<float>(std::sqrt(power) * rng.gauss());
    }
    const std::size_t near_end = static_cast<std::size_t>(3 * m.frame_samples()) - 4800;
    for (int copy = 0; copy < 5; ++copy) {
        for (int n = 0; n < kSymbolSamples; ++n) signal[near_end + static_cast<std::size_t>(copy * kSymbolSamples + n)] += s0[static_cast<std::size_t>(n)];
    }
    std::vector<float> audio(3000, 0.0f);
    audio.insert(audio.end(), signal.begin(), signal.end());
    audio.insert(audio.end(), 9000, 0.0f);
    sim::ChannelParams params;
    params.snr_db = 25.0;
    params.seed = 707;
    sim::Channel channel(params, power);
    std::vector<float> received;
    channel.process(audio, received);
    // 音訊一次給多少個取樣，會改變「候選的前導符號來不來得及在這一幀收完之前判定」；不管怎麼給，結果都要一樣
    int worst = 6;
    for (std::size_t chunk : {240u, 480u, 1024u, 1200u, 4800u}) {
        Receiver rx;
        attach_models(rx);
        int good = 0, other = 0;
        bool fourth = false;
        for (const RxFrame& f : run_receiver(rx, received, chunk)) {
            const bool mine = f.decoded && f.header_ok && f.callsign == "N0CALL" && f.mode_id == m.id;
            ++(mine ? good : other);
            fourth = fourth || (mine && f.sequence == 3);
        }
        CHECK_EQ(good, 6);
        CHECK_EQ(other, 0);
        CHECK(fourth);
        worst = std::min(worst, good);
    }
    std::printf("  模式 5 連續 6 幀、第三與第四幀的前導符號換成雜訊、第三幀尾端有幾個像 S0 的符號，音訊分五種大小給：最少收到 %d 張\n", worst);
}

}  // namespace

namespace {

// ───── 音訊中途斷開、幀尾的判斷（有散佈導頻的幀；依據是 2026-11 幾段經過網路 SDR 的短波錄音）─────

// 一次發射（frames 幀）在第 broken 幀的中途斷開：step > 0 是訊號停了 step 個取樣再原樣接續（發射端的音訊輸出卡了一下），
// step < 0 是少了 −step 個取樣（接收這一頭掉了一段）。where 是斷在那一幀的幾成的地方（另外偏 37 個取樣，不要剛好在符號的邊界上）。
std::vector<float> broken_burst(const Mode& m, int frames, int broken, double where, int step) {
    std::vector<float> signal = burst(m, frames, "N0CALL");
    const std::size_t at = static_cast<std::size_t>(broken) * static_cast<std::size_t>(m.frame_samples()) +
                           static_cast<std::size_t>(where * m.frame_samples()) + 37;
    if (step > 0) signal.insert(signal.begin() + static_cast<std::ptrdiff_t>(at), static_cast<std::size_t>(step), 0.0f);
    else signal.erase(signal.begin() + static_cast<std::ptrdiff_t>(at), signal.begin() + static_cast<std::ptrdiff_t>(at) - step);
    return signal;
}

struct BreakRun {
    int good = 0;          // 有畫面、標頭正確、呼號與模式都對的幀數
    int other = 0;         // 其餘交出來的（沒有標頭的畫面、「沒解出來」的通知）
    bool repeated = false; // 同一個幀序號交出來不只一次
    double psnr = 0.0;     // 斷開的那一幀（序號 broken）對原圖的 PSNR；沒收到是 0
};

BreakRun receive_broken(const Mode& m, const std::vector<float>& signal, int frames, int broken, double snr_db, bool mend, std::size_t chunk,
                        std::uint64_t seed) {
    std::vector<float> audio(3000, 0.0f);
    audio.insert(audio.end(), signal.begin(), signal.end());
    audio.insert(audio.end(), 9000, 0.0f);
    sim::ChannelParams params;
    params.snr_db = snr_db;
    params.freq_offset_hz = 0.7;   // 單邊帶的電台兩邊差一點，取樣時脈也差一點，和實際收到的一樣
    params.clock_ppm = -100.0;
    params.seed = seed;
    sim::Channel channel(params, mean_power(burst(m, frames, "N0CALL")));
    std::vector<float> received;
    channel.process(audio, received);
    Receiver rx;
    rx.tuning().mend_steps = mend;
    attach_models(rx);
    BreakRun out;
    std::vector<int> seen(static_cast<std::size_t>(frames), 0);
    for (const RxFrame& f : run_receiver(rx, received, chunk)) {
        const bool mine = f.decoded && f.header_ok && f.callsign == "N0CALL" && f.mode_id == m.id && f.sequence >= 0 && f.sequence < frames;
        ++(mine ? out.good : out.other);
        if (!mine) continue;
        if (++seen[static_cast<std::size_t>(f.sequence)] > 1) out.repeated = true;
        if (f.sequence == broken) {
            out.psnr = test_images::psnr(f.rgb, test_images::load(test_images::kNames[broken % 3], m.image_width, m.image_height));
        }
    }
    return out;
}

// 一幀收到一半，音訊斷開過：下一幀的前導符號出現在不是整數幀的位置時，接收機要回頭把那一幀接回去（RxTuning::mend_steps）。
// 長度與位置照錄音裡看到的取：停 5.33 毫秒的整數倍（64 個取樣的倍數），或少一包（512 個取樣上下）。
void test_audio_break() {
    struct Case {
        int mode;
        double where;  // 斷在那一幀的幾成的地方
        int step;
        double snr_db;
    };
    const Case cases[] = {
        {14, 0.45, 576, 10.0},   // 停了 48 毫秒（錄音裡的那一次）
        {14, 0.70, 64, 10.0},    // 停了 5.33 毫秒，剛好一個循環字首
        {14, 0.30, -132, 10.0},  // 少了 11 毫秒
        {14, 0.55, -512, 10.0},  // 少了一包
        {12, 0.50, 192, 8.0},
        {12, 0.60, -516, 8.0},
        {13, 0.75, 320, 6.0},    // 剛好一個符號的長度：導頻的位置每個符號不同，照樣分得出來
        {11, 0.25, 704, 6.0},
        {14, 0.45, 576, 2.0},    // 訊號弱的時候
        {12, 0.35, -260, 2.0},
    };
    const int frames = 5, broken = 2;
    int runs = 0, bad = 0;
    for (const Case& c : cases) {
        const Mode& m = *find_mode(c.mode);
        const std::vector<float> signal = broken_burst(m, frames, broken, c.where, c.step);
        // 不補救的話，那一張不是沒有，就是有一截是壞的（標頭有重複與迴旋碼保護，訊號強的時候少了後半幀也解得出來）
        const BreakRun off = receive_broken(m, signal, frames, broken, c.snr_db, false, 1024, 515);
        // 斷開之後的畫面不該比其他幀差多少：少掉的只是斷開的那一兩個符號
        const LinkResult whole = [&] {
            sim::ChannelParams p;
            p.snr_db = c.snr_db;
            p.seed = 515;
            return run_link(m, 1, test_images::load(test_images::kNames[broken % 3], m.image_width, m.image_height), p);
        }();
        const double reference = mean_psnr(whole.frames, test_images::load(test_images::kNames[broken % 3], m.image_width, m.image_height));
        // 音訊一次給多少個取樣不該影響結果（緩衝區要留著那一幀的取樣，等下一幀的前導符號出現）
        for (std::size_t chunk : {480u, 1024u, 4800u}) {
            const BreakRun on = receive_broken(m, signal, frames, broken, c.snr_db, true, chunk, 515);
            const bool ok = on.good == frames && !on.repeated && on.other == 0 && on.psnr > reference - 1.5 && on.psnr > off.psnr + 1.0;
            CHECK(ok);
            ++runs;
            if (!ok) ++bad;
            if (!ok || chunk == 1024u) {
                std::printf("  模式 %d、訊雜比 %.0f dB、第三幀的 %.0f%% 處%s %d 個取樣（一次給 %zu 個）：收到 %d/%d 張%s%s，那一幀 %.2f dB（沒有斷開時 %.2f dB）；"
                            "不補救 %d 張、那一幀 %.2f dB\n",
                            c.mode, c.snr_db, 100.0 * c.where, c.step > 0 ? "停了" : "少了", std::abs(c.step), chunk, on.good, frames,
                            on.repeated ? "，有重複的" : "", on.other > 0 ? "，另外多交出了東西" : "", on.psnr, reference, off.good, off.psnr);
            }
        }
    }
    std::printf("  一幀收到一半音訊斷開：%d 種情形，%d 種有問題\n", runs, bad);
}

// 模式 9 每張圖結束才有 960 個取樣的靜音，圖內各組之間沒有。把這段靜音算進斷點會錯開
// 三個符號，導頻仍然相干，甚至可能通過標頭 CRC，所以逐組和同一張圖沒有斷點時的畫質比較。
void test_mode9_picture_guard() {
    const Mode& mode = kHq10sMode;
    const int length = mode.frame_samples();
    CHECK_EQ(mode.picture_guard_samples, 3 * kSymbolSamples);
    std::vector<std::uint8_t> bytes;
    CHECK(tools::read_file(tools::default_model_path(mode.id, 1), bytes));
    const std::shared_ptr<const LearnedCodec> single = LearnedCodec::load(bytes);
    CHECK(single != nullptr);
    if (!single) return;
    const auto next_rgb = test_images::load("rocket", mode.image_width, mode.image_height);
    for (int groups : {1, 4}) {
        Transmitter tx;
        attach_models(tx);
        tx.set_model(single);
        CHECK(tx.set_picture_groups(mode.id, groups));
        tx.set_callsign("N0CALL");
        tx.set_sequence(14);
        const auto rgb = test_images::load(groups == 1 ? "coffee" : "cat", mode.image_width, mode.image_height);
        const auto first = tx.learned_frame(mode, rgb);
        const auto next = tx.learned_frame(mode, next_rgb);
        const int period = mode.picture_samples(groups);
        CHECK_EQ(first.size(), period);
        CHECK_EQ(next.size(), period);
        if (static_cast<int>(first.size()) != period || static_cast<int>(next.size()) != period) return;

        std::vector<double> reference(groups + 1);
        auto run = [&](int broken, int step, std::size_t chunk = 1200) {
            // 分頻錄音還原到 12 kHz 後，在酬載符號 33 附近多了 459 個取樣，另一幀在符號 54 附近少了 129 個。
            std::vector<float> audio = first;
            const int at = broken * length + (kPreambleSymbols + (step < 0 ? 54 : 33)) * kSymbolSamples;
            if (step > 0) audio.insert(audio.begin() + at, step, 0.0f);
            if (step < 0) audio.erase(audio.begin() + at, audio.begin() + at - step);
            audio.insert(audio.end(), next.begin(), next.begin() + length);  // 下一張只需第一組
            audio.insert(audio.begin(), 3000, 0.0f);
            audio.insert(audio.end(), 9000, 0.0f);
            sim::ChannelParams params;
            params.seed = 411;
            params.snr_db = 8.0;
            params.freq_offset_hz = 0.35;
            std::vector<float> received;
            sim::Channel(params, mean_power(first)).process(audio, received);
            Receiver rx;
            rx.set_mode_family(ModeFamily::Shortwave);
            attach_models(rx);
            rx.set_model(single);
            const auto frames = run_receiver(rx, received, chunk);
            CHECK_EQ(frames.size(), groups + 1);
            if (static_cast<int>(frames.size()) != groups + 1) return;
            for (int i = 0; i <= groups; ++i) {
                const auto& f = frames[i];
                const bool new_picture = i == groups;
                CHECK(f.decoded && f.header_ok && f.callsign == "N0CALL" && f.mode_id == mode.id);
                CHECK_EQ(f.decoded_model_id, tx.model_for(mode)->model_id());
                CHECK_EQ(f.sequence, new_picture ? 0xF0 : 0xE0 + i);
                CHECK_EQ(f.hq_groups, groups);
                CHECK_EQ(f.hq_received, new_picture ? 1 : i + 1);
                CHECK((f.hq_reception_id != frames.front().hq_reception_id) == new_picture);
                CHECK_EQ(f.hq_picture_start_sample, new_picture ? f.start_sample : frames.front().start_sample);
                const int offset = (new_picture ? period : i * length) + (i > broken ? step : 0);
                CHECK_NEAR(f.start_sample - frames.front().start_sample, offset, 8);
                const double psnr = test_images::psnr(f.rgb, new_picture ? next_rgb : rgb);
                if (step == 0) reference[i] = psnr;
                if (step && i == broken)
                    std::printf("  模式 9 第 %d/%d 組中途 %+d 個取樣，PSNR %.2f dB（未中斷 %.2f dB）\n",
                                i + 1, groups, step, psnr, reference[i]);
                CHECK(psnr > 20.0 && psnr > reference[i] - 1.0);
            }
        };
        run(groups - 1, 0);
        run(groups - 1, 459);
        run(groups - 1, -129);
        // 停頓加圖間靜音超過原來等候的 2400 個取樣。分小段餵入，確認 trim 沒有過早丟掉前一幀。
        run(groups - 1, 1700, 96);
        if (groups > 1) {
            // 第一組斷開，下一組緊接在後。即使偏移超過一個符號，同圖後續組也要保留圖號與原始起點。
            run(0, -129);
            run(0, 459);
        }
    }
}

// 模式 10 單組的第一張圖：前導符號很清楚，酬載一開始就停頓，開頭的導頻無法驗證。
// 收到下一張的前導後，仍要能補回第一張，且兩張都只交一次、起點維持在各自的 S0。
void test_mode10_early_break() {
    const Mode& mode = kHqMode;
    std::vector<std::uint8_t> bytes;
    CHECK(tools::read_file(tools::default_model_path(mode.id, 1), bytes));
    const std::shared_ptr<const LearnedCodec> single = LearnedCodec::load(bytes);
    CHECK(single != nullptr);
    if (!single) return;
    Transmitter tx;
    attach_models(tx);
    tx.set_model(single);
    CHECK(tx.set_picture_groups(mode.id, 1));
    tx.set_callsign("N0CALL");
    tx.set_sequence(4);
    const auto coffee = test_images::load("coffee", mode.image_width, mode.image_height);
    const auto rocket = test_images::load("rocket", mode.image_width, mode.image_height);
    const auto first = tx.learned_frame(mode, coffee);
    const auto next = tx.learned_frame(mode, rocket);
    CHECK_EQ(first.size(), mode.frame_samples());
    CHECK_EQ(next.size(), mode.frame_samples());
    if (first.size() != next.size() || static_cast<int>(first.size()) != mode.frame_samples()) return;

    auto receive = [&](std::vector<float> audio, std::size_t chunk, bool mend = true, std::uint64_t seed = 114) {
        audio.insert(audio.end(), next.begin(), next.end());
        audio.insert(audio.begin(), 3000, 0.0f);
        audio.insert(audio.end(), 9000, 0.0f);
        sim::ChannelParams params;
        params.seed = seed;
        params.snr_db = 8.0;
        params.freq_offset_hz = 0.55;
        std::vector<float> received;
        sim::Channel(params, mean_power(first)).process(audio, received);
        Receiver rx;
        rx.set_mode_family(ModeFamily::Shortwave);
        rx.tuning().mend_steps = mend;
        attach_models(rx);
        rx.set_model(single);
        return run_receiver(rx, received, chunk);
    };
    const auto clean = receive(first, 1200);
    CHECK_EQ(clean.size(), 2);
    if (clean.size() != 2) return;
    auto verify = [&](const std::vector<RxFrame>& frames, int delay, bool recovered) {
        const std::size_t expected = recovered ? 2 : 1;
        CHECK_EQ(frames.size(), expected);
        if (frames.size() != expected) return;
        for (int i = recovered ? 0 : 1; i < 2; ++i) {
            const auto& f = i == 0 ? frames.front() : frames.back();
            CHECK(f.decoded && f.header_ok && f.callsign == "N0CALL" && f.mode_id == mode.id);
            CHECK_EQ(f.sequence, (4 + i) << 4);
            CHECK_EQ(f.decoded_model_id, single->model_id());
            CHECK_EQ(f.hq_groups, 1);
            CHECK_NEAR(f.start_sample, clean[i].start_sample + i * delay, 8);
            const auto& rgb = i == 0 ? coffee : rocket;
            const double psnr = test_images::psnr(f.rgb, rgb);
            // 只靠第二張對齊後段也可能解出標頭，另核對前段的錯位沒有破壞畫質。
            CHECK(psnr > 20.0 && psnr > test_images::psnr(clean[i].rgb, rgb) - 0.5);
        }
    };

    // 分頻 SDR 錄音還原到 12 kHz 後，S1 後和約十個酬載符號後各多了一段取樣。
    const int payload = kPreambleSymbols * kSymbolSamples;
    auto two_breaks = [&](int a, int b) {
        auto audio = first;
        audio.insert(audio.begin() + payload + 10 * kSymbolSamples, b, 0.0f);
        audio.insert(audio.begin() + payload, a, 0.0f);
        return audio;
    };
    auto rejected = two_breaks(210, 249);
    verify(receive(rejected, 96), 459, true);
    verify(receive(rejected, 4800), 459, true);
    verify(receive(rejected, 1200, false), 459, false);
    // 這組雜訊讓酬載中段也像前導符號；真正的第二幀出現前，不應清掉前一張候選。
    verify(receive(rejected, 1200, true, 411), 459, true);
    // 相差幾個取樣，開頭導頻反而通過驗證，卻把頻偏估錯約 12 Hz。
    verify(receive(two_breaks(214, 248), 1200), 462, true);
    auto once = first;
    once.insert(once.begin() + payload + 2 * kSymbolSamples, 202, 0.0f);
    verify(receive(once, 1200), 202, true);
    // 只有前導，沒有酬載。即使下一張一樣晚到，也不能交出假的第一張。
    std::fill(rejected.begin() + payload, rejected.end(), 0.0f);
    verify(receive(rejected, 1200), 459, false);
}

// 不該補救的情形：下一幀的前導符號同樣出現在不是整數幀的位置，但上一幀並沒有中途斷開。
//   - 兩幀之間多了一段空檔（發射端來不及排下一幀）：前後的幀本來就都收得到，不能多交、不能重複。
//   - 上一幀整個被雜訊蓋掉，下一幀又晚了一點：那一幀救不回來，也不能交出一張假的。
void test_late_next_frame() {
    const int frames = 5;
    int runs = 0, bad = 0;
    for (int mode : {14, 12}) {
        const Mode& m = *find_mode(mode);
        const std::vector<float> clean = burst(m, frames, "N0CALL");
        const std::size_t length = static_cast<std::size_t>(m.frame_samples());
        for (int gap : {64, 300, 576, 1500}) {
            // 空檔在第二幀與第三幀之間
            std::vector<float> between = clean;
            between.insert(between.begin() + static_cast<std::ptrdiff_t>(2 * length), static_cast<std::size_t>(gap), 0.0f);
            // 第三幀（從 S1 起）換成雜訊，後面再多一段空檔
            std::vector<float> wiped = clean;
            Rng rng(900 + static_cast<std::uint64_t>(gap));
            const double sigma = std::sqrt(mean_power(clean));
            for (std::size_t n = 2 * length + kSymbolSamples; n < 3 * length; ++n) wiped[n] = static_cast<float>(sigma * rng.gauss());
            wiped.insert(wiped.begin() + static_cast<std::ptrdiff_t>(3 * length), static_cast<std::size_t>(gap), 0.0f);
            for (double snr_db : {10.0, 2.0}) {
                const BreakRun a = receive_broken(m, between, frames, 2, snr_db, true, 1024, 616);
                const BreakRun a_off = receive_broken(m, between, frames, 2, snr_db, false, 1024, 616);
                const BreakRun b = receive_broken(m, wiped, frames, 2, snr_db, true, 1024, 616);
                const bool ok = a.good == a_off.good && a.other == a_off.other && !a.repeated && a.good >= frames - 1 &&
                                b.psnr == 0.0 && b.good == frames - 1 && b.other == 0 && !b.repeated;
                CHECK(ok);
                ++runs;
                if (!ok) {
                    ++bad;
                    std::printf("  模式 %d、訊雜比 %.0f dB、空檔 %d 個取樣：兩幀之間多了空檔時收到 %d 張（不補救 %d 張）、另外 %d 件；"
                                "第三幀被雜訊蓋掉時收到 %d 張、另外 %d 件、那一幀 %.1f dB\n",
                                mode, snr_db, gap, a.good, a_off.good, a.other, b.good, b.other, b.psnr);
                }
            }
        }
    }
    std::printf("  下一幀晚到、但上一幀沒有斷開：%d 種情形，%d 種有問題\n", runs, bad);
}

// 一幀完不完整，不再看「幀尾有沒有像 S0、還來不及判定的東西」（RxTuning::tail_candidate_veto，預設關）。
// 差別在訊號弱、標頭解不出來的時候：畫面的值小的符號裡，導頻佔的比例高，本身就像 S0（偶數格相隔 128 個取樣會重複），
// 照原來的規則那一幀不算完整，標頭一沒解出來整張就不交出去。這裡的畫面是全黑的（編碼器輸出的值小），幀尾幾乎每次都像 S0；
// 訊雜比取標頭開始解不出來的兩個點。差的張數不多（實際的錄音也是每段多幾張），所以只要求確實比較多、而且沒有多出不該有的。
void test_tail_candidate() {
    const Mode& m = *find_mode(12);
    const std::vector<std::uint8_t> black(static_cast<std::size_t>(m.image_rgb_bytes()), 0);
    const int frames = 24;
    Transmitter tx;
    tx.set_callsign("N0CALL");
    attach_models(tx);
    std::vector<float> signal;
    for (int i = 0; i < frames; ++i) {
        const auto f = tx.learned_frame(m, black);
        signal.insert(signal.end(), f.begin(), f.end());
    }
    std::vector<float> audio(3000, 0.0f);
    audio.insert(audio.end(), signal.begin(), signal.end());
    audio.insert(audio.end(), 9000, 0.0f);
    int pictures[2] = {0, 0}, extra[2] = {0, 0}, sent = 0;
    for (double snr_db : {-4.0, -6.0}) {
        for (std::uint64_t seed : {31u, 32u, 33u}) {
            sim::ChannelParams params;
            params.snr_db = snr_db;
            params.seed = seed;
            sim::Channel channel(params, mean_power(signal));
            std::vector<float> received;
            channel.process(audio, received);
            sent += frames;
            for (int k = 0; k < 2; ++k) {
                Receiver rx;
                rx.tuning().tail_candidate_veto = k == 1;
                attach_models(rx);
                for (const RxFrame& f : run_receiver(rx, received)) {
                    // 送的那幾幀的位置上交出來的畫面才算；其他地方的是多出來的
                    const std::int64_t offset = f.start_sample - 3000;
                    const std::int64_t slot = (offset + m.frame_samples() / 2) / m.frame_samples();
                    const bool placed = offset > -kSymbolSamples && slot < frames && std::llabs(offset - slot * m.frame_samples()) < kSymbolSamples;
                    if (f.decoded && placed) ++pictures[k];
                    else if (f.decoded) ++extra[k];
                }
            }
        }
    }
    CHECK(pictures[0] >= pictures[1] + 4);
    CHECK_EQ(extra[0], 0);
    std::printf("  模式 12、全黑的畫面、訊雜比 −4 與 −6 dB、共 %d 幀：交出 %d 張，照原來的規則（幀尾像 S0 就不算完整）%d 張（不在幀的位置上的：%d、%d）\n", sent,
                pictures[0], pictures[1], extra[0], extra[1]);
}

}  // namespace

// 一項測試：名稱、要做的事、大約要多久（秒：開發用的 Mac、NBTV_THREADS=4 量的，CI 的機器慢好幾倍；只拿來分份，見 main）、要不要權重檔
struct LinkTest {
    const char* name;
    void (*run)();
    double seconds;
    bool needs_models;
};

// 可以只跑其中一份：「test_link 2/4」把下面這些照大約要多久分成四份，跑第二份（分法固定，每次都一樣）。
// ctest 把它分成幾份登記、一起跑（core/tests/CMakeLists.txt）：整個 test_link 一次要十幾分鐘，原本是 CI 上最慢的一項。
// 不給參數就全部照順序跑。每一項跑完印出它花了幾秒，之後調整上面的時間用。
int main(int argc, char** argv) {
    static const LinkTest tests[] = {
        {"noise_only", test_noise_only, 0.9, false},
        {"overlapping_transmissions", test_overlapping_transmissions, 1.7, true},
        {"foreign_modes", test_foreign_modes, 6.6, true},
        {"follow", test_follow, 12.2, true},
        {"back_to_back", test_back_to_back, 10.2, true},
        {"interrupted_transmission", test_interrupted_transmission, 3.9, true},
        {"weak_signal", test_weak_signal, 0.4, true},
        {"impulse_noise", test_impulse_noise, 0.3, true},
        {"flat_pictures", test_flat_pictures, 3.4, true},
        {"clean", test_clean, 3.4, true},
        {"hq_tone", test_hq_tone, 0.3, true},
        {"hq_header_loss", test_hq_header_loss, 0.1, true},
        {"awgn", test_awgn, 0.7, true},
        {"frequency_offset", test_frequency_offset, 0.4, true},
        {"clock_offset", test_clock_offset, 0.7, true},
        {"fading", test_fading, 0.2, true},
        {"radae_hf_conditions", test_radae_hf_conditions, 1.1, true},
        {"free_awgn", test_free_awgn, 4.1, true},
        {"free_clock_offset", test_free_clock_offset, 3.8, true},
        {"free_impulse_noise", test_free_impulse_noise, 0.6, true},
        {"free_faded_preamble", test_free_faded_preamble, 0.8, true},
        {"free_bursts", test_free_bursts, 9.7, true},
        {"free_truncated_picture", test_free_truncated_picture, 0.4, true},
        {"free_low_heavy_noise", test_free_low_heavy_noise, 5.1, true},
        {"free_noise_bursts", test_free_noise_bursts, 2.9, true},
        {"free_snr_follows", test_free_snr_follows, 1.1, true},
        {"free_clean_after_noisy_start", test_free_clean_after_noisy_start, 1.1, true},
        {"free_follow_through_damage", test_free_follow_through_damage, 1.7, true},
        {"free_hostile_drift", test_free_hostile_drift, 1.0, true},
        {"audio_break", test_audio_break, 10.7, true},
        {"mode9_picture_guard", test_mode9_picture_guard, 3.0, true},
        {"mode10_early_break", test_mode10_early_break, 1.2, true},
        {"late_next_frame", test_late_next_frame, 10.3, true},
        {"tail_candidate", test_tail_candidate, 7.1, true},
    };
    constexpr std::size_t count = std::size(tests);
    int part = 1, parts = 1;
    if (argc > 1 && (std::sscanf(argv[1], "%d/%d", &part, &parts) != 2 || parts < 1 || part < 1 || part > parts)) {
        std::fprintf(stderr, "用法：test_link [第幾份/共幾份]（例如 2/4）\n");
        return 2;
    }
    // 分份：由最久的開始，每一項放進目前加起來最少的那一份
    std::size_t order[count];
    for (std::size_t i = 0; i < count; ++i) order[i] = i;
    std::stable_sort(order, order + count, [](std::size_t a, std::size_t b) { return tests[a].seconds > tests[b].seconds; });
    double load[64] = {};
    int owner[count] = {};
    if (parts > 64) parts = 64;
    for (const std::size_t i : order) {
        int lightest = 0;
        for (int p = 1; p < parts; ++p) {
            if (load[p] < load[lightest]) lightest = p;
        }
        owner[i] = lightest;
        load[lightest] += tests[i].seconds;
    }
    const bool models = have_models();
    if (!models) std::printf("  少了權重檔，略過需要模型的測試\n");
    for (std::size_t i = 0; i < count; ++i) {
        if (owner[i] != part - 1 || (tests[i].needs_models && !models)) continue;
        const auto start = std::chrono::steady_clock::now();
        tests[i].run();
        std::printf("  [%s：%.1f 秒]\n", tests[i].name, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        std::fflush(stdout);
    }
    char name[32];
    std::snprintf(name, sizeof name, parts > 1 ? "link %d/%d" : "link", part, parts);
    return check::finish(name);
}
