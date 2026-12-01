#include <algorithm>
#include <array>
#include <span>
#include <vector>

#include "check.hpp"
#include "learned_frame.hpp"

using namespace nbtv;

namespace {

FrameHeader header(int group, int picture = 0) {
    FrameHeader h;
    h.format = kHqFrameFormat;
    h.sequence = picture * 16 + group;
    h.callsign = "TEST";
    h.model_tag = 0x16;
    return h;
}

// 兩份 QPSK 都有一小段相同的誤碼：原有 CRC 解碼確實失敗，整段仍可和已知假設比對。
LearnedUnpacked observe(const Mode& mode, const FrameHeader& h, bool damaged, float value = 1) {
    std::vector<float> payload(mode.group_values(), value);
    auto cells = learned_pack_group(mode, h, payload);
    if (damaged) {
        const auto& order = learned_cell_order(mode);
        for (int i = 25; i < 33; ++i) {
            cells[order[i]] *= -1;
            cells[order[i + kHeaderCells / 2]] *= -1;
        }
    }
    std::vector<float> noise(cells.size(), 1);
    auto f = learned_unpack(mode, cells, noise);
    CHECK_EQ(f.header_ok, !damaged);
    return f;
}

void test_edges(const Mode& mode) {
    const int period = mode.frame_samples();
    const int last = (mode.id == 10 ? 4 : mode.groups) - 1;
    const auto first = observe(mode, header(0), true, 3);
    const auto right = observe(mode, header(1), false);
    HqPicture h;
    CHECK(!h.receive(mode, first, 0, true));
    CHECK_EQ(h.received(), 0);
    CHECK(h.receive(mode, right, period, true));
    CHECK_EQ(h.received(), 2);
    std::vector<float> v, weight;
    h.decoder_input(mode, -6, v, weight);
    CHECK_NEAR(v[0], 3, 1e-4);
    CHECK_NEAR(v[mode.group_values()], 1, 1e-4);
    CHECK(!first.header_ok);

    h = {};
    const auto left = observe(mode, header(last - 1), false);
    const auto tail = observe(mode, header(last), true, 3);
    CHECK(h.receive(mode, left, 0, true));
    CHECK(h.receive(mode, tail, period, true));
    CHECK(!tail.header_ok);
    CHECK_EQ(h.received(), 2);
    CHECK_EQ(h.group_count(mode), last + 1);
    CHECK(!h.receive(mode, tail, period, true));  // 同一個取樣不能算兩次
    CHECK(h.receive(mode, observe(mode, header(last), false, 5), period + 2, true));
    h.decoder_input(mode, -6, v, weight);
    CHECK_NEAR(v[last * mode.group_values()], 5, 1e-4);

    h = {};
    CHECK(h.receive(mode, left, 0));
    CHECK(!h.receive(mode, tail, period));       // 關閉回補，仍採兩端錨定
    CHECK_EQ(h.received(), 1);
    CHECK(!h.receive(mode, tail, period + 2 * kSymbolSamples, true));
    CHECK_EQ(h.received(), 1);
}

void test_single_header(const Mode& mode) {
    const int period = mode.frame_samples();
    auto single = header(0, 1);
    single.version = mode.single_group_version;
    single.model_tag = static_cast<int>(mode.single_group_model_id & 255u);
    CHECK_EQ(hq_group_count(mode, single), 1);
    HqPicture other;
    const int last = mode.id == 10 ? 3 : mode.groups - 1;
    CHECK(other.receive(mode, observe(mode, header(last - 1), false), 0, true));
    CHECK(!other.receive(mode, observe(mode, single, true), period, true));
    CHECK_EQ(other.received(), 1);
    auto single_frame = observe(mode, single, false);
    HqPicture single_rx;
    CHECK(single_rx.receive(mode, single_frame, 0, true));
    const auto first_id = single_rx.reception_id();
    CHECK_EQ(single_rx.received(), 1);
    CHECK(!single_rx.receive(mode, observe(mode, single, true), period, true));
    CHECK(single_rx.receive(mode, single_frame, 2 * period, true));
    CHECK_EQ(single_rx.received(), 1);
    CHECK(first_id != single_rx.reception_id()); // 兩個獨立單組即使圖號碰巧相同也不能合併
    single.sequence |= 1;
    CHECK_EQ(hq_group_count(mode, single), 0);
    single.sequence &= ~1;
    single.version = 0;
    CHECK_EQ(hq_group_count(mode, single), 0);
    single.version = mode.single_group_version;
    single.model_tag = 0x16;
    CHECK_EQ(hq_group_count(mode, single), 0);
}

void test_rejections() {
    const Mode& mode = kHq5sMode;
    const int period = mode.frame_samples();
    const auto left = observe(mode, header(0), false);
    auto rejected = [&](const LearnedUnpacked& x) {
        HqPicture h;
        CHECK(h.receive(mode, left, 0, true));
        CHECK(!h.receive(mode, x, period, true));
        CHECK_EQ(h.received(), 1);
    };
    rejected(observe(mode, header(1, 1), true));   // 呼號相同、圖號已變
    rejected(observe(mode, header(0), true));      // 重送第 0 組
    auto wrong = header(1);
    wrong.model_tag = 0x03;                       // v0.5.0 模式 8
    rejected(observe(mode, wrong, true));
    wrong = header(1);
    wrong.callsign = "TEST1";
    rejected(observe(mode, wrong, true));

    std::vector<cf> silent(mode.data_cells(), 0);
    std::vector<float> variance(silent.size(), 1);
    auto noise_only = learned_unpack(mode, silent, variance);
    CHECK(!noise_only.header_ok && noise_only.header_soft.empty());
    rejected(noise_only);

    // 單一過度自信的格點不足以推定一組；低能量、即使方向相近亦然。
    const auto& order = learned_cell_order(mode);
    std::vector<float> payload(mode.group_values(), 1);
    auto concentrated = learned_pack_group(mode, header(1), payload);
    for (int i = 25; i < 33; ++i) {
        concentrated[order[i]] *= -1;
        concentrated[order[i + kHeaderCells / 2]] *= -1;
    }
    variance[order[0]] = 1e-7f;
    auto one_cell = learned_unpack(mode, concentrated, variance);
    CHECK(!one_cell.header_ok && one_cell.header_soft.empty());
    rejected(one_cell);
    std::fill(variance.begin(), variance.end(), 1);
    for (auto& y : concentrated) y *= 0.05f;
    auto faint = learned_unpack(mode, concentrated, variance);
    CHECK(!faint.header_ok && faint.header_soft.empty());
    rejected(faint);

    // 兩個模型標記都能解釋的證據須拒絕。兩個候選皆使用已知的相同呼號與時槽。
    wrong = header(1);
    wrong.model_tag ^= 1;
    std::array<cf, kHeaderCells> first, second;
    header_encode(header(1), first);
    header_encode(wrong, second);
    auto ambiguous = observe(mode, header(1), true);
    for (std::size_t i = 0; i < ambiguous.header_soft.size(); ++i)
        ambiguous.header_soft[i] = (first[i] + second[i]) / static_cast<float>(kHeaderCells);
    rejected(ambiguous);

    HqPicture length_change;
    const auto penultimate = observe(kHqMode, header(2), false);
    CHECK(length_change.receive(kHqMode, penultimate, 0, true));
    wrong = header(3);
    wrong.version = 1;  // 五組傳送中的第 3 號組，和原四組傳送的尾組長度不同
    CHECK(!length_change.receive(kHqMode, observe(kHqMode, wrong, true), kHqMode.frame_samples(), true));
    CHECK_EQ(length_change.received(), 1);

    // 先留著的碼字不會跨模式、跨整張圖、或跨模式 9 的圖間靜音被認為首組。
    const auto first_lost = observe(kHq10sMode, header(0), true);
    const auto right = observe(kHq10sMode, header(1), false);
    HqPicture h;
    CHECK(!h.receive(kHq10sMode, first_lost, 0, true));
    CHECK(h.receive(kHq10sMode, right, kHq10sMode.frame_samples() + kHq10sMode.picture_guard_samples, true));
    CHECK_EQ(h.received(), 1);
    h = {};
    CHECK(!h.receive(kHq10sMode, first_lost, 0, true));
    h.set_mode(kHqMode);
    CHECK(h.receive(kHq10sMode, right, kHq10sMode.frame_samples(), true));
    CHECK_EQ(h.received(), 1);
    h = {};
    CHECK(!h.receive(mode, observe(mode, header(0, 15), true), 0, true));
    CHECK(h.receive(mode, observe(mode, header(1, 0), false), period, true));
    CHECK_EQ(h.received(), 1);
}

}  // namespace

int main() {
    for (const Mode* mode : {&kHq5sMode, &kHq10sMode, &kHqMode}) {
        test_edges(*mode);
        test_single_header(*mode);
    }
    test_rejections();
    return check::finish("HQ 首尾組軟判回補");
}
