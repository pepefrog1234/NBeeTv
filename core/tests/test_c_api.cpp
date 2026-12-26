// 只透過 C API 做完整的收發：外殼會用到的每個函式都走一遍。
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <span>
#include <string>
#include <vector>

#include "bits.hpp"
#include "check.hpp"
#include "learned_frame.hpp"
#include "nbtv/nbtv.h"
#include "ofdm_tx.hpp"
#include "test_images.hpp"

namespace {

const double kPi = 3.14159265358979323846;

void test_helpers() {
    char call[NBTV_CALLSIGN_MAX + 1];
    CHECK_EQ(nbtv_callsign_normalize(" bx4acp ", call), 6);
    CHECK(std::strcmp(call, "BX4ACP") == 0);
    CHECK_EQ(nbtv_callsign_normalize("vk2/bx4acp/portable", call), 9);
    CHECK(std::strcmp(call, "VK2/BX4AC") == 0);
    CHECK_EQ(nbtv_callsign_normalize(nullptr, call), 0);

    CHECK(nbtv_tx_create(44100) == nullptr);
    CHECK(nbtv_rx_create(8000) == nullptr);
    CHECK(nbtv_spectrum_create(0) == nullptr);
    // 空指標不會出事
    nbtv_tx_destroy(nullptr);
    nbtv_rx_destroy(nullptr);
    nbtv_spectrum_destroy(nullptr);
    nbtv_rx_push(nullptr, nullptr, 0);
    CHECK_EQ(nbtv_tx_frame_samples(nullptr), 0);
    CHECK_EQ(nbtv_rx_poll_frame(nullptr, nullptr), 0);
    CHECK_EQ(nbtv_tx_set_tag(nullptr, NBTV_TAG_CQ, 0), -1);
}

// 專案 models/ 底下的檔案；找不到時是空的
std::vector<std::uint8_t> read_weights(const char* name) {
    std::vector<std::uint8_t> file;
    const std::string path = std::string(NBTV_MODEL_DIR) + "/" + name + ".bin";
    if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
        std::uint8_t chunk[65536];
        for (std::size_t n = 0; (n = std::fread(chunk, 1, sizeof chunk, f)) > 0;) file.insert(file.end(), chunk, chunk + n);
        std::fclose(f);
    }
    if (file.empty()) std::printf("  找不到權重檔 %s，略過用到它的測試\n", path.c_str());
    return file;
}

// 專案 models/ 底下的模型；找不到時回傳 NULL
nbtv_model* load_model(const char* name) {
    const std::vector<std::uint8_t> file = read_weights(name);
    if (file.empty()) return nullptr;
    nbtv_model* model = nbtv_model_load(file.data(), file.size());
    CHECK(model != nullptr);
    return model;
}

void test_model_supports_mode() {
    CHECK_EQ(nbtv_model_supports_mode(nullptr, 9), 0);
    nbtv_model* shared = load_model("261125-3");
    CHECK_EQ(nbtv_model_supports_mode(shared, 5), 1);
    CHECK_EQ(nbtv_model_supports_mode(shared, 15), 1);
    CHECK_EQ(nbtv_model_supports_mode(shared, 9), 0);
    CHECK_EQ(nbtv_model_supports_mode(shared, -1), 0);
    nbtv_model_destroy(shared);

    for (int mode : {8, 9, 10}) {
        auto file = read_weights(mode == 8 ? "261201-1" : mode == 9 ? "261201-2" : "261201-3");
        CHECK(file.size() > 6);
        if (file.size() <= 6) continue;
        nbtv_model* released = nbtv_model_load(file.data(), file.size());
        CHECK_EQ(nbtv_model_supports_mode(released, mode), 1);
        CHECK_EQ(nbtv_model_supports_mode(released, mode == 10 ? 9 : 10), 0);

        // 改最後一個 FP16 權重的最低位元並更新檔尾 CRC，產生同尺寸、可載入的另一份模型。
        file[file.size() - 6] ^= 1;
        const auto crc = nbtv::crc32(std::span<const std::uint8_t>(file).first(file.size() - 4));
        for (int i = 0; i < 4; ++i) file[file.size() - 4 + i] = static_cast<std::uint8_t>(crc >> (8 * i));
        nbtv_model* alternate = nbtv_model_load(file.data(), file.size());
        CHECK(alternate != nullptr);
        CHECK(nbtv_model_id(alternate) != nbtv_model_id(released));
        CHECK_EQ(nbtv_model_values(alternate), nbtv_model_values(released));
        CHECK_EQ(nbtv_model_width(alternate), nbtv_model_width(released));
        CHECK_EQ(nbtv_model_image_width(alternate), nbtv_model_image_width(released));
        CHECK_EQ(nbtv_model_image_height(alternate), nbtv_model_image_height(released));
        CHECK_EQ(nbtv_model_supports_mode(alternate, 8), 0);
        CHECK_EQ(nbtv_model_supports_mode(alternate, 9), 0);
        CHECK_EQ(nbtv_model_supports_mode(alternate, 10), 0);

        auto* tx = nbtv_tx_create(12000);
        CHECK_EQ(nbtv_tx_set_mode(tx, mode), 0);
        CHECK_EQ(nbtv_tx_set_hq_groups(tx, 4), 0);
        const int samples = nbtv_tx_frame_samples(tx);
        std::vector<float> original(samples), after_registration(samples);
        const auto rgb = test_images::load("coffee", nbtv_model_image_width(released), nbtv_model_image_height(released));
        nbtv_tx_set_model(tx, alternate);
        CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), original.data(), samples, nullptr, nullptr), -1);
        nbtv_tx_set_model(tx, released);
        CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), original.data(), samples, nullptr, nullptr), samples);
        CHECK_EQ(nbtv_tx_discard_last(tx), 0);
        nbtv_tx_set_model(tx, alternate);
        CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), after_registration.data(), samples, nullptr, nullptr), samples);
        CHECK(after_registration == original);
        nbtv_tx_destroy(tx);
        nbtv_model_destroy(alternate);
        nbtv_model_destroy(released);
    }
}

// 直接指定尾組空中標頭的誤碼位置，整段從正常 12 kHz 收音入口送進 C API。
void test_hq_recovered_picture_id() {
    auto* model = load_model("261201-1");
    CHECK(model != nullptr);
    if (!model) return;
    const auto& mode = nbtv::kHq5sMode;
    std::mt19937 rng(19);
    std::vector<float> payload(mode.group_values());
    for (auto& v : payload) v = static_cast<float>(static_cast<int>(rng() % 2001) - 1000) / 1000;
    std::uint64_t previous_reception = 0;
    for (int damaged_cells : {10, 18}) {
        std::vector<float> audio(4800);
        for (int group = 0; group < 2; ++group) {
            nbtv::FrameHeader h;
            h.format = nbtv::kHqFrameFormat;
            h.sequence = 0x20 + group;
            h.callsign = "TEST";
            h.model_tag = nbtv_model_id(model) & 255;
            auto cells = nbtv::learned_pack_group(mode, h, payload);
            if (group == 1) {
                const auto& order = nbtv::learned_cell_order(mode);
                for (int i = 25; i < 25 + damaged_cells; ++i) {
                    cells[order[i]] *= -1;
                    cells[order[i + nbtv::kHeaderCells / 2]] *= -1;
                }
            }
            const auto samples = nbtv::ofdm_modulate(mode, cells, nbtv::kDefaultPaprDb);
            audio.insert(audio.end(), samples.begin(), samples.end());
        }
        audio.resize(audio.size() + 12000); // 最後一組的接收視窗與濾波器尾端
        auto* rx = nbtv_rx_create(12000);
        nbtv_rx_set_model(rx, model);
        nbtv_rx_set_decode_pictures(rx, 0);
        nbtv_rx_frame frame{};
        nbtv_hq_picture_id id{};
        int count = 0;
        const auto collect = [&] {
            while (nbtv_rx_poll_frame_with_hq_id(rx, &frame, &id)) {
                if (count++ == 0) {
                    CHECK(frame.header_ok && frame.sequence == 32 && frame.skipped && !frame.decoded && frame.hq_received == 1);
                    CHECK(id.picture_number == 2 && std::strcmp(id.callsign, "TEST") == 0);
                    CHECK(id.reception_id && id.reception_id != previous_reception);
                    previous_reception = id.reception_id;
                    nbtv_rx_set_decode_pictures(rx, 1);
                } else {
                    CHECK(!frame.header_ok && frame.sequence == -1 && !frame.callsign[0] && !frame.skipped);
                    if (damaged_cells == 10) {
                        CHECK(frame.decoded && frame.hq_groups == 2 && frame.hq_received == 2);
                        CHECK(id.reception_id == previous_reception && id.picture_number == 2 && std::strcmp(id.callsign, "TEST") == 0);
                    } else {
                        CHECK(!frame.decoded && !frame.hq_received);
                        CHECK(id.reception_id == 0 && id.picture_number == -1 && !id.callsign[0]);
                    }
                }
            }
        };
        for (std::size_t at = 0; at < audio.size(); at += 480) {
            nbtv_rx_push(rx, audio.data() + at, static_cast<int>(std::min<std::size_t>(480, audio.size() - at)));
            collect();
        }
        nbtv_rx_finish(rx);
        collect();
        CHECK_EQ(count, 2);
        nbtv_rx_destroy(rx);
    }
    nbtv_model_destroy(model);
}

void test_hq_picture() {
    nbtv_mode_info mode{};
    CHECK_EQ(nbtv_mode_by_id(10, &mode), 0);
    nbtv_model* model = load_model("261201-3");
    CHECK(model != nullptr);
    if (!model) return;
    CHECK_EQ(nbtv_model_id(model), 0x7e69d57fu);
    nbtv_tx* tx = nbtv_tx_create(48000);
    nbtv_tx_set_model(tx, model);
    CHECK_EQ(nbtv_tx_set_mode(tx, 10), 0);
    CHECK_EQ(nbtv_tx_frame_samples(tx), 11 * mode.frame_samples * 4);
    CHECK_EQ(nbtv_tx_set_hq_groups(nullptr, 4), -1);
    CHECK_EQ(nbtv_tx_set_hq_groups(tx, 3), -1);
    CHECK_EQ(nbtv_tx_set_hq_groups(tx, 12), -1);
    CHECK_EQ(nbtv_tx_set_hq_groups(tx, 4), 0);
    const int samples = nbtv_tx_frame_samples(tx);
    CHECK_EQ(samples, 4 * mode.frame_samples * 4);
    const auto rgb = test_images::load("coffee", mode.image_width, mode.image_height);
    CHECK_EQ(rgb.size(), static_cast<std::size_t>(288 * 216 * 3));
    std::vector<float> audio(samples), retry(samples), values(mode.learned_values);
    std::vector<std::uint8_t> preview(rgb.size()), separate(rgb.size());
    nbtv_tx_frame_info first{}, repeated{}, next{};
    CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), audio.data(), samples - 1, nullptr, nullptr), -1);
    CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), audio.data(), samples, preview.data(), &first), samples);
    CHECK_EQ(first.sequence, 0);
    CHECK_EQ(nbtv_tx_last_values(tx, values.data(), mode.learned_values), 85536);
    CHECK_EQ(nbtv_model_decode_prefix(model, values.data(), mode.learned_values, 4, separate.data()), 0);
    CHECK(preview == separate);
    CHECK_EQ(nbtv_model_decode(model, values.data(), mode.learned_values, separate.data()), 0);
    CHECK(preview != separate);
    CHECK_EQ(nbtv_tx_discard_last(tx), 0);
    CHECK_EQ(nbtv_tx_last_values(tx, values.data(), mode.learned_values), -1);
    CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), retry.data(), samples, nullptr, &repeated), samples);
    CHECK_EQ(repeated.sequence, first.sequence);
    CHECK(retry == audio);
    CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), retry.data(), samples, nullptr, &next), samples);
    CHECK_EQ(next.sequence, 16);
    nbtv_tx_destroy(tx);
    nbtv_model_destroy(model);
}

// 模式 11–14 在短波分頻 V2（窄版面）下沿用原版模型：保留無標頭解碼與跨幀合併。
void test_hf_split_standard_merge(const nbtv::Mode& mode, const char* model_name, const char* merge_name) {
    auto* model = load_model(model_name);
    const auto merge_bytes = read_weights(merge_name);
    auto* merge = merge_bytes.empty() ? nullptr : nbtv_merge_load(merge_bytes.data(), merge_bytes.size());
    CHECK(model && merge);
    if (!model || !merge) {
        nbtv_merge_destroy(merge);
        nbtv_model_destroy(model);
        return;
    }
    const auto model_id = nbtv_model_id(model);
    auto* tx = nbtv_tx_create(12000);
    CHECK_EQ(nbtv_tx_set_mode(tx, mode.id), 0);
    nbtv_tx_set_callsign(tx, "BV0TEST");
    nbtv_tx_set_model(tx, model);
    const auto rgb = test_images::load("coffee", mode.image_width, mode.image_height);
    std::vector<float> picture_12k(6000), buffer(mode.frame_samples()), latent(mode.learned_values);
    for (int seq = 0; seq < 4; ++seq) {
        nbtv_tx_frame_info info{};
        const int n = nbtv_tx_encode_image(tx, rgb.data(), buffer.data(), buffer.size(), nullptr, &info);
        CHECK_EQ(n, mode.frame_samples());
        CHECK_EQ(info.sequence, seq);
        if (seq == 2) {
            CHECK_EQ(nbtv_tx_last_values(tx, latent.data(), latent.size()), mode.learned_values);
            nbtv::FrameHeader h;
            h.format = nbtv::kLearnedFrameFormat;
            h.callsign = "BV0TEST";
            h.sequence = seq;
            h.model_tag = model_id & 255;
            auto cells = nbtv::learned_pack_group(mode, h, latent);
            const auto& order = nbtv::learned_cell_order(mode);
            std::mt19937 rng(256);
            for (int k = 0; k < nbtv::kHeaderCells; ++k)
                cells[order[k]] = nbtv::cf(rng() & 1 ? 0.7f : -0.7f, rng() & 1 ? 0.7f : -0.7f);
            buffer = nbtv::ofdm_modulate(mode, cells, nbtv::kDefaultPaprDb);
        }
        picture_12k.insert(picture_12k.end(), buffer.begin(), buffer.end());
    }
    nbtv_tx_destroy(tx);
    picture_12k.resize(picture_12k.size() + 12000);

    auto* dtx = nbtv_duplex_tx_create(NBTV_DUPLEX_NARROW);
    nbtv_duplex_tx_push_picture(dtx, picture_12k.data(), static_cast<int>(picture_12k.size()));
    const int pending = nbtv_duplex_tx_pending_picture(dtx);
    CHECK(pending > 0);
    std::vector<float> air(static_cast<std::size_t>(pending + 24000), 0.0f);
    nbtv_duplex_tx_read(dtx, air.data(), pending);
    nbtv_duplex_tx_destroy(dtx);

    auto* rx = nbtv_rx_create(NBTV_DUPLEX_RATE);
    CHECK_EQ(nbtv_rx_set_mode_family(rx, NBTV_MODE_FAMILY_SHORTWAVE), 0);
    CHECK_EQ(nbtv_rx_set_duplex(rx, NBTV_DUPLEX_NARROW), 0);
    nbtv_rx_set_model(rx, model);
    nbtv_rx_set_merge(rx, merge);
    nbtv_rx_set_merging(rx, 1);
    int count = 0;
    auto drain = [&] {
        nbtv_rx_frame f{};
        while (nbtv_rx_poll_frame(rx, &f)) {
            const int seq = count++;
            CHECK_EQ(f.mode_id, mode.id);
            CHECK_EQ(f.header_ok, seq != 2);
            if (f.header_ok) CHECK_EQ(f.sequence, seq);
            CHECK(f.decoded && !f.model_missing);
            CHECK_EQ(f.decoded_model_id, model_id);
        }
    };
    for (std::size_t i = 0; i < air.size(); i += 1920) {
        nbtv_rx_push(rx, air.data() + i, static_cast<int>(std::min<std::size_t>(1920, air.size() - i)));
        drain();
    }
    nbtv_rx_finish(rx);
    drain();
    CHECK_EQ(count, 4);
    nbtv_rx_destroy(rx);
    nbtv_merge_destroy(merge);
    nbtv_model_destroy(model);
}

// 同一接收機連續接收多組、連續單組，再切回多組。發射預覽和收圖都要選對權重。
void test_hq_single_and_multi(const nbtv::Mode& mode, const char* original_name, const char* single_name) {
    auto* original = load_model(original_name);
    auto* single = load_model(single_name);
    CHECK(original && single);
    if (!original || !single) {
        nbtv_model_destroy(original);
        nbtv_model_destroy(single);
        return;
    }
    CHECK_EQ(nbtv_model_id(single), mode.single_group_model_id);
    CHECK_EQ(nbtv_model_supports_mode(single, mode.id), 1);
    CHECK_EQ(nbtv_model_supports_mode(single, 7), 0);
    CHECK_EQ(nbtv_tx_set_picture_groups(nullptr, mode.id, 1), -1);
    // 模式 9、10 經過和 App 相同的窄帶分頻音訊收發，模式 8 保留原速回歸。
    const bool split = mode.id != 8;
    const int rate = split ? 48000 : 12000;
    auto* tx = nbtv_tx_create(rate);
    CHECK_EQ(nbtv_tx_set_mode(tx, mode.id), 0);
    CHECK_EQ(nbtv_tx_frame_samples(tx), mode.picture_samples(mode.groups) * (rate / 12000));
    CHECK_EQ(nbtv_tx_set_picture_groups(tx, mode.id, 3), -1);
    CHECK_EQ(nbtv_tx_set_picture_groups(tx, 15, 1), -1);
    if (mode.id == 8) {
        CHECK_EQ(nbtv_tx_set_mode8_groups(nullptr, 1), -1);
        CHECK_EQ(nbtv_tx_set_mode8_groups(tx, 3), -1);
        CHECK_EQ(nbtv_tx_set_mode8_groups(tx, 2), 0);
    }
    nbtv_tx_set_model(tx, single);
    const auto rgb = test_images::load("coffee", mode.image_width, mode.image_height);
    std::vector<float> buf(nbtv_tx_frame_samples(tx)), values(mode.learned_values), air(rate / 2);
    CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), buf.data(), static_cast<int>(buf.size()), nullptr, nullptr), -1);
    nbtv_tx_set_model(tx, nullptr);
    nbtv_tx_set_model(tx, original);
    CHECK_EQ(nbtv_tx_set_picture_groups(tx, mode.id, 1), 0);
    CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), buf.data(), static_cast<int>(buf.size()), nullptr, nullptr), -1);
    nbtv_tx_set_model(tx, single);
    if (split) CHECK_EQ(nbtv_tx_set_duplex(tx, NBTV_DUPLEX_NARROW, 0), 0);
    nbtv_tx_set_callsign(tx, "TEST");
    const int multi = std::min(4, mode.groups);
    const std::array<int, 4> requested{multi, 1, 1, multi};
    const std::array<nbtv_contact_tag, 4> tags{{{NBTV_TAG_CQ, 0}, {NBTV_TAG_QSY, UINT64_C(10'368'100'001)},
                                               {NBTV_TAG_73, 0}, {NBTV_TAG_NONE, 0}}};
    for (int picture = 0; picture < static_cast<int>(requested.size()); ++picture) {
        const int groups = requested[picture];
        CHECK_EQ(nbtv_tx_set_tag(tx, tags[picture].id, tags[picture].frequency_hz), 0);
        CHECK_EQ(nbtv_tx_set_tag(tx, NBTV_TAG_QSY, 0), -1);
        CHECK_EQ(nbtv_tx_set_tag(tx, NBTV_TAG_CQ, 1), -1);
        CHECK_EQ(nbtv_tx_set_tag(tx, 4, 0), -1);
        CHECK_EQ(nbtv_tx_set_picture_groups(tx, mode.id, groups), 0);
        const int samples = mode.picture_samples(groups);
        const int on_air = split ? samples * 36 / 5 : samples;
        buf.resize(nbtv_tx_frame_samples(tx));
        std::vector<std::uint8_t> preview(rgb.size()), reference(rgb.size());
        nbtv_tx_frame_info info{};
        const int n = nbtv_tx_encode_image(tx, rgb.data(), buf.data(), static_cast<int>(buf.size()), preview.data(), &info);
        CHECK(std::abs(n - on_air) <= (split ? 8 : 0));
        if (mode.picture_guard_samples && n > rate / 20)
            CHECK(std::all_of(buf.begin() + n - rate / 20, buf.begin() + n, [](float x) { return x == 0; }));
        CHECK_EQ(info.sequence, picture << 4);
        CHECK_EQ(nbtv_tx_last_values(tx, values.data(), values.size()), mode.learned_values);
        CHECK_EQ(nbtv_model_decode_prefix(groups == 1 ? single : original, values.data(), values.size(), groups, reference.data()), 0);
        CHECK(reference == preview);
        if (n > 0) air.insert(air.end(), buf.begin(), buf.begin() + n);
    }
    std::vector<float> tail(nbtv_tx_tail_samples(tx));
    const int tail_samples = nbtv_tx_finish(tx, tail.data(), static_cast<int>(tail.size()));
    CHECK(tail_samples >= 0 && tail_samples <= static_cast<int>(tail.size()));
    if (tail_samples > 0) air.insert(air.end(), tail.begin(), tail.begin() + tail_samples);
    air.resize(air.size() + rate);

    for (bool with_single : {true, false}) {
        auto* rx = nbtv_rx_create(rate);
        if (split) CHECK_EQ(nbtv_rx_set_duplex(rx, NBTV_DUPLEX_NARROW), 0);
        if (with_single) nbtv_rx_set_model(rx, single);
        nbtv_rx_set_model(rx, original);
        int count = 0;
        std::uint64_t last_id = 0;
        std::int64_t picture_start = 0;
        auto collect = [&] {
            nbtv_rx_frame f{};
            nbtv_hq_picture_id identity{};
            nbtv_contact_tag tag{};
            while (nbtv_rx_poll_frame_with_tag(rx, &f, &identity, &tag)) {
                ++count;
                CHECK(f.mode_id == mode.id && f.header_ok && std::strcmp(f.callsign, "TEST") == 0);
                const int picture = f.sequence >> 4;
                CHECK(picture >= 0 && picture < 4);
                if (picture < 0 || picture >= 4) continue;
                CHECK(tag.id == tags[picture].id && tag.frequency_hz == tags[picture].frequency_hz);
                CHECK_EQ(f.hq_groups, requested[picture]);
                if (!with_single && requested[picture] == 1) {
                    CHECK(f.model_missing && !f.decoded && !identity.reception_id);
                    continue;
                }
                CHECK(f.decoded && !f.model_missing && identity.picture_number == picture);
                CHECK_EQ(f.hq_received, (f.sequence & 15) + 1);
                CHECK(identity.reception_id != 0);
                CHECK((identity.reception_id == last_id) == ((f.sequence & 15) != 0));
                const int group = f.sequence & 15;
                if (group == 0) picture_start = f.start_sample;
                CHECK_EQ(f.picture_start_sample, picture_start);
                CHECK(std::abs(f.start_sample - picture_start - group * mode.frame_samples()) < nbtv::kSymbolSamples);
                CHECK_EQ(f.decoded_model_id, nbtv_model_id(requested[picture] == 1 ? single : original));
                last_id = identity.reception_id;
                CHECK(test_images::psnr(std::vector<std::uint8_t>(f.rgb, f.rgb + rgb.size()), rgb) > 20);
            }
        };
        for (std::size_t i = 0; i < air.size(); i += 960) {
            nbtv_rx_push(rx, air.data() + i, static_cast<int>(std::min<std::size_t>(960, air.size() - i)));
            collect();
        }
        nbtv_rx_finish(rx);
        collect();
        CHECK_EQ(count, 2 * multi + 2);
        nbtv_rx_destroy(rx);
    }
    nbtv_tx_destroy(tx);
    nbtv_model_destroy(original);
    nbtv_model_destroy(single);
}

// 兩種取樣率下的十秒固定時槽，以及從模式 10 切入／切回後的組數、預覽與權重。
void test_short_hq_packet() {
    nbtv_model* model = load_model("261201-2");
    CHECK(model != nullptr);
    if (!model) return;
    const auto rgb = test_images::load("coffee", 288, 216);
    for (int rate : {12000, 48000}) {
        nbtv_tx* tx = nbtv_tx_create(rate);
        nbtv_tx_set_model(tx, model);
        CHECK_EQ(nbtv_tx_set_hq_groups(tx, 7), 0);
        CHECK_EQ(nbtv_tx_set_mode(tx, 9), 0);
        CHECK_EQ(nbtv_tx_frame_samples(tx), 10 * rate);
        std::vector<float> audio(10 * rate), values(27216);
        std::vector<std::uint8_t> preview(rgb.size()), decoded(rgb.size());
        nbtv_tx_frame_info info{};
        CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), audio.data(), 10 * rate - 1, nullptr, nullptr), -1);
        CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), audio.data(), 10 * rate, preview.data(), &info), 10 * rate);
        CHECK(info.mode_id == 9 && info.sequence == 0);
        CHECK_EQ(nbtv_tx_last_values(tx, values.data(), static_cast<int>(values.size())), 27216);
        CHECK_EQ(nbtv_model_decode_prefix(model, values.data(), 27216, 4, decoded.data()), 0);
        CHECK(preview == decoded);
        CHECK(std::all_of(audio.end() - rate / 20, audio.end(), [](float s) { return s == 0.0f; }));
        std::vector<float> tail(nbtv_tx_tail_samples(tx));
        CHECK_EQ(nbtv_tx_finish(tx, tail.data(), static_cast<int>(tail.size())), 0);
        if (rate == 48000) {
            for (int layout : {NBTV_DUPLEX_OVERLAY, NBTV_DUPLEX_OVERLAY_V2}) {
                CHECK_EQ(nbtv_tx_set_duplex(tx, layout, 0), 0);
                CHECK_EQ(nbtv_tx_frame_samples(tx), 480000);
                CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), audio.data(), 480000, nullptr, nullptr), 480000);
                CHECK_EQ(nbtv_tx_finish(tx, tail.data(), static_cast<int>(tail.size())), 0);
            }
            CHECK_EQ(nbtv_tx_set_duplex(tx, NBTV_DUPLEX_OFF, 0), 0);
        }
        CHECK_EQ(nbtv_tx_set_mode(tx, 10), 0);
        CHECK_EQ(nbtv_tx_frame_samples(tx), 7 * 32640 * (rate / 12000));
        // 只裝了模式 9 的權重。
        audio.resize(static_cast<std::size_t>(nbtv_tx_frame_samples(tx)));
        CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), audio.data(), static_cast<int>(audio.size()), nullptr, nullptr), -1);
        nbtv_tx_destroy(tx);
    }
    nbtv_model_destroy(model);
}

// 一個取樣率、一個模式的完整迴路：兩幀，前後各留一段靜音。min_psnr 是那張圖編了再解回來的下限。
void loopback(int rate, int mode_id, const char* weights, const char* image_name, double min_psnr) {
    nbtv_mode_info mode{};
    CHECK_EQ(nbtv_mode_by_id(mode_id, &mode), 0);
    // 畫面的大小跟著模式：測試圖是 96×72，模式 15 用的是每個像素重複兩次放大成 192×144 的
    const std::vector<std::uint8_t> rgb = test_images::load(image_name, mode.image_width, mode.image_height);
    const std::size_t rgb_bytes = static_cast<std::size_t>(mode.image_width) * static_cast<std::size_t>(mode.image_height) * 3;
    CHECK(rgb.size() == rgb_bytes && rgb_bytes <= NBTV_IMAGE_MAX_RGB_BYTES);
    nbtv_model* model = load_model(weights);
    if (model == nullptr) return;
    CHECK_EQ(nbtv_model_image_width(model), mode.image_width);
    CHECK_EQ(nbtv_model_image_height(model), mode.image_height);

    nbtv_tx* tx = nbtv_tx_create(rate);
    CHECK(tx != nullptr);
    CHECK_EQ(nbtv_tx_mode(tx), 11);  // 預設是模式表的第一個
    for (int gone : {0, 1, 2, 16}) CHECK_EQ(nbtv_tx_set_mode(tx, gone), -1);  // 沒有定義，或已經移除的編號
    CHECK_EQ(nbtv_tx_mode(tx), 11);
    CHECK_EQ(nbtv_tx_set_mode(tx, mode_id), 0);
    CHECK_EQ(nbtv_tx_mode(tx), mode_id);
    nbtv_tx_set_callsign(tx, "n0call");
    nbtv_tx_set_model(tx, model);
    const int frame_samples = nbtv_tx_frame_samples(tx);
    CHECK_EQ(frame_samples, mode.frame_samples * (rate / 12000));

    std::vector<float> audio(static_cast<std::size_t>(rate / 4), 0.0f);  // 0.25 秒靜音
    std::vector<std::uint8_t> preview(rgb_bytes);
    std::vector<float> frame(static_cast<std::size_t>(frame_samples));
    nbtv_tx_frame_info info{};
    // 還沒編過：沒有通道值可以取
    std::vector<float> values(static_cast<std::size_t>(mode.learned_values));
    CHECK_EQ(nbtv_tx_last_values(tx, values.data(), mode.learned_values), -1);
    CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), frame_samples - 1, nullptr, nullptr), -1);  // 容量不足
    CHECK_EQ(nbtv_tx_last_values(tx, values.data(), mode.learned_values), -1);                             // 失敗的那一次也沒有
    CHECK_EQ(nbtv_tx_encode_image(tx, nullptr, frame.data(), frame_samples, nullptr, nullptr), -1);
    CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), nullptr, frame_samples, nullptr, nullptr), -1);
    for (int i = 0; i < 2; ++i) {
        CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), frame_samples, preview.data(), &info), frame_samples);
        CHECK_EQ(info.mode_id, mode_id);
        CHECK_EQ(info.sequence, i);
        audio.insert(audio.end(), frame.begin(), frame.end());
    }
    std::vector<float> tail(256);
    const int tail_n = nbtv_tx_finish(tx, tail.data(), 256);
    CHECK(rate == 48000 ? tail_n > 0 : tail_n == 0);
    audio.insert(audio.end(), tail.begin(), tail.begin() + tail_n);
    audio.insert(audio.end(), static_cast<std::size_t>(rate / 2), 0.0f);
    float peak = 0;
    for (float v : audio) peak = std::max(peak, std::fabs(v));
    CHECK(peak <= 1.0f && peak > 0.5f);
    // 預覽是編碼後直接解回來的畫面
    CHECK(test_images::psnr(preview, rgb) > min_psnr);
    // 分開做也一樣：取出通道值，另外交給模型解，逐位元組相同（外殼把解碼放到別的執行緒上時走的是這條路）
    CHECK_EQ(nbtv_tx_last_values(tx, values.data(), mode.learned_values - 1), -1);  // 容量不足
    CHECK_EQ(nbtv_tx_last_values(tx, nullptr, mode.learned_values), -1);
    CHECK_EQ(nbtv_tx_last_values(nullptr, values.data(), mode.learned_values), -1);
    CHECK_EQ(nbtv_tx_last_values(tx, values.data(), mode.learned_values), mode.learned_values);
    double power = 0.0;
    for (float v : values) power += static_cast<double>(v) * v;
    CHECK_NEAR(power / mode.learned_values, 0.5, 1e-4);
    std::vector<std::uint8_t> apart(rgb_bytes, 0);
    CHECK_EQ(nbtv_model_decode(model, values.data(), mode.learned_values, apart.data()), 0);
    CHECK(apart == preview);
    CHECK_EQ(nbtv_model_decode(model, values.data(), mode.learned_values - 1, apart.data()), -1);  // 個數不對
    CHECK_EQ(nbtv_model_decode(nullptr, values.data(), mode.learned_values, apart.data()), -1);
    CHECK_EQ(nbtv_model_decode(model, nullptr, mode.learned_values, apart.data()), -1);
    CHECK_EQ(nbtv_model_decode(model, values.data(), mode.learned_values, nullptr), -1);

    nbtv_rx* rx = nbtv_rx_create(rate);
    nbtv_spectrum* sp = nbtv_spectrum_create(rate);
    CHECK(rx != nullptr && sp != nullptr);
    nbtv_rx_set_model(rx, model);
    nbtv_model_destroy(model);  // 發射機與接收機各自留著，之後照樣能用
    std::vector<nbtv_rx_frame> frames;
    bool saw_sync = false, progress_ok = true;
    int rows = 0;
    std::vector<float> row(NBTV_SPECTRUM_BINS);
    double band = 0, outside = 0;
    const std::size_t chunk = static_cast<std::size_t>(rate / 50);  // 20 ms 一塊，像音訊裝置的回呼
    for (std::size_t pos = 0; pos < audio.size(); pos += chunk) {
        const int n = static_cast<int>(std::min(chunk, audio.size() - pos));
        nbtv_rx_push(rx, audio.data() + pos, n);
        nbtv_spectrum_push(sp, audio.data() + pos, n);
        nbtv_rx_status st{};
        nbtv_rx_get_status(rx, &st);
        if (st.synced) {
            saw_sync = true;
            progress_ok = progress_ok && st.mode_id == mode_id && st.frame_symbols_total == mode.frame_symbols &&
                          st.frame_symbols_done >= 0 && st.frame_symbols_done <= st.frame_symbols_total;
        }
        nbtv_rx_frame f;
        while (nbtv_rx_poll_frame(rx, &f)) frames.push_back(f);
        while (nbtv_spectrum_poll(sp, row.data())) {
            ++rows;
            // 訊號頻帶 352–2648 Hz 是第 30–226 點；兩邊各多算兩點（分析窗的主瓣）
            for (int k = 0; k < NBTV_SPECTRUM_BINS; ++k) (k >= 28 && k <= 228 ? band : outside) += std::pow(10.0, row[static_cast<std::size_t>(k)] / 10.0);
        }
    }
    CHECK(saw_sync);
    CHECK(progress_ok);
    CHECK(rows > 20);
    // 能量集中在訊號頻帶內。符號之間沒有加窗，頻帶外還有 sinc 旁瓣，約佔 1%（SSB 發射機的濾波器會再濾掉）
    CHECK(band > 50.0 * outside);
    std::printf("  頻帶外（0–3 kHz 內、訊號頻帶以外）的功率比 %.1f dB\n", 10 * std::log10(outside / band));
    nbtv_rx_status st{};
    nbtv_rx_get_status(rx, &st);
    CHECK_EQ(st.synced, 0);
    CHECK_EQ(st.frames_decoded, 2);
    CHECK_EQ(st.frames_failed, 0);

    CHECK_EQ(static_cast<int>(frames.size()), 2);
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const nbtv_rx_frame& f = frames[i];
        CHECK_EQ(f.mode_id, mode_id);
        CHECK_EQ(f.decoded, 1);
        CHECK_EQ(f.model_missing, 0);
        CHECK_EQ(f.header_ok, 1);
        CHECK(std::strcmp(f.callsign, "N0CALL") == 0);
        CHECK_EQ(f.sequence, static_cast<int>(i));
        CHECK_NEAR(f.freq_offset_hz, 0.0, 0.5);
        CHECK(f.snr_db > 15.0);
        CHECK(f.image_width == mode.image_width && f.image_height == mode.image_height);
        const std::vector<std::uint8_t> got(f.rgb, f.rgb + rgb_bytes);
        CHECK(std::all_of(f.rgb + rgb_bytes, f.rgb + sizeof f.rgb, [](std::uint8_t v) { return v == 0; }));  // 畫面之後的部分是 0
        CHECK(test_images::psnr(got, preview) > min_psnr + 2.0);  // 和預覽只差發射端的削波失真
        CHECK(test_images::psnr(got, rgb) > min_psnr - 0.6);
    }
    std::printf("  C API 迴路：%d Hz、模式 %d，%zu 幀，收到的畫面對原圖 PSNR %.1f dB\n", rate, mode_id, frames.size(),
                frames.empty() ? 0.0 : test_images::psnr(std::vector<std::uint8_t>(frames[0].rgb, frames[0].rgb + rgb_bytes), rgb));

    // 重設後可以再收一次（模型還在）
    nbtv_rx_reset(rx);
    nbtv_rx_push(rx, audio.data(), static_cast<int>(audio.size()));
    int again = 0;
    nbtv_rx_frame f;
    while (nbtv_rx_poll_frame(rx, &f)) again += f.decoded;
    CHECK_EQ(again, 2);

    nbtv_spectrum_destroy(sp);
    nbtv_rx_destroy(rx);
    nbtv_tx_destroy(tx);
}

void test_spectrum() {
    for (int rate : {12000, 48000}) {
        nbtv_spectrum* sp = nbtv_spectrum_create(rate);
        std::vector<float> tone(static_cast<std::size_t>(rate));  // 1 秒、1500 Hz、振幅 0.5（−6 dBFS）
        for (std::size_t i = 0; i < tone.size(); ++i) tone[i] = static_cast<float>(0.5 * std::sin(2 * kPi * 1500.0 * static_cast<double>(i) / rate));
        nbtv_spectrum_push(sp, tone.data(), static_cast<int>(tone.size()));
        std::vector<float> row(NBTV_SPECTRUM_BINS);
        int rows = 0;
        while (nbtv_spectrum_poll(sp, row.data())) {
            ++rows;
            if (rows < 3) continue;  // 跳過重取樣濾波器還沒填滿的開頭
            int peak = 0;
            for (int k = 1; k < NBTV_SPECTRUM_BINS; ++k) {
                if (row[static_cast<std::size_t>(k)] > row[static_cast<std::size_t>(peak)]) peak = k;
            }
            CHECK_EQ(peak, 128);  // 1500 Hz ÷ 11.72 Hz
            CHECK_NEAR(row[128], -6.0, 0.3);
            CHECK(row[20] < -60.0);
        }
        CHECK(rows >= 20 && rows <= 24);  // 每秒約 23 列
        nbtv_spectrum_reset(sp);
        CHECK_EQ(nbtv_spectrum_poll(sp, row.data()), 0);
        nbtv_spectrum_destroy(sp);
    }
}

// 推論用幾條執行緒、用哪一種寫法：設定與讀回；不管用幾條，編出來的聲音、預覽與解出來的畫面都逐位元相同
void test_inference_settings() {
    const int before = nbtv_inference_threads();
    CHECK(before >= 1 && before <= 64);
    const std::string kernel = nbtv_inference_kernel();
    CHECK(kernel == "generic" || kernel == "avx2" || kernel == "neon4x4");
    nbtv_set_inference_threads(3);
    CHECK_EQ(nbtv_inference_threads(), 3);
    nbtv_set_inference_threads(1000);
    CHECK_EQ(nbtv_inference_threads(), 64);
    nbtv_set_inference_threads(-1);
    CHECK_EQ(nbtv_inference_threads(), before);

    // 模式 15 的畫面是 192×144，一定會分給別的執行緒
    nbtv_mode_info mode{};
    CHECK_EQ(nbtv_mode_by_id(15, &mode), 0);
    nbtv_model* model = load_model("261125-3");
    if (model == nullptr) return;
    const std::vector<std::uint8_t> rgb = test_images::load("rocket", mode.image_width, mode.image_height);
    const std::size_t rgb_bytes = rgb.size();
    std::vector<float> audio[3];
    std::vector<std::uint8_t> preview[3], picture[3];
    const int settings[3] = {1, 2, 8};
    for (int round = 0; round < 3; ++round) {
        nbtv_set_inference_threads(settings[round]);
        nbtv_tx* tx = nbtv_tx_create(12000);
        nbtv_tx_set_mode(tx, 15);
        nbtv_tx_set_callsign(tx, "N0CALL");
        nbtv_tx_set_model(tx, model);
        const int n = nbtv_tx_frame_samples(tx);
        audio[round].assign(3000, 0.0f);
        std::vector<float> frame(static_cast<std::size_t>(n));
        preview[round].resize(rgb_bytes);
        CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), n, preview[round].data(), nullptr), n);
        audio[round].insert(audio[round].end(), frame.begin(), frame.end());
        audio[round].insert(audio[round].end(), 6000, 0.0f);
        nbtv_tx_destroy(tx);

        nbtv_rx* rx = nbtv_rx_create(12000);
        nbtv_rx_set_model(rx, model);
        nbtv_rx_push(rx, audio[round].data(), static_cast<int>(audio[round].size()));
        nbtv_rx_frame f;
        while (nbtv_rx_poll_frame(rx, &f))
            if (f.decoded) picture[round].assign(f.rgb, f.rgb + rgb_bytes);
        nbtv_rx_destroy(rx);
        CHECK(picture[round].size() == rgb_bytes);
    }
    for (int round = 1; round < 3; ++round) {
        CHECK(audio[round] == audio[0]);
        CHECK(preview[round] == preview[0]);
        CHECK(picture[round] == picture[0]);
    }
    nbtv_model_destroy(model);
    nbtv_set_inference_threads(0);
    std::printf("  推論：%s，預設最多 %d 條執行緒；1、2、8 條的結果逐位元相同\n", kernel.c_str(), before);
}

// 來不及的時候先不解畫面（nbtv_rx_set_decode_pictures）：幀照樣回報，只是沒有畫面；再打開之後又有畫面，同步沒有斷。
// merge_weights 不是空指標的話，同時打開合併最近幾幀（略過的那一幀收到的值照樣記著，後面的幀合得進去）。
// 有導頻的幀（模式 12）與沒有導頻的幀（模式 5）在接收機裡是兩條路，各試一次。
void test_skip_pictures(int mode_id, const char* weights, const char* merge_weights, double min_psnr) {
    nbtv_rx_set_decode_pictures(nullptr, 0);  // 空指標不做事
    nbtv_mode_info mode{};
    CHECK_EQ(nbtv_mode_by_id(mode_id, &mode), 0);
    nbtv_model* model = load_model(weights);
    if (model == nullptr) return;
    const std::vector<std::uint8_t> merge_file = merge_weights != nullptr ? read_weights(merge_weights) : std::vector<std::uint8_t>();
    nbtv_merge* merge = merge_file.empty() ? nullptr : nbtv_merge_load(merge_file.data(), merge_file.size());
    const std::vector<std::uint8_t> rgb = test_images::load("coffee", mode.image_width, mode.image_height);
    const std::size_t rgb_bytes = rgb.size();

    const int rate = 12000;
    nbtv_tx* tx = nbtv_tx_create(rate);
    nbtv_tx_set_mode(tx, mode_id);
    nbtv_tx_set_callsign(tx, "N0CALL");
    nbtv_tx_set_model(tx, model);
    const int n = nbtv_tx_frame_samples(tx);
    std::vector<float> audio(3000, 0.0f), frame(static_cast<std::size_t>(n));
    for (int i = 0; i < 5; ++i) {
        CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), n, nullptr, nullptr), n);
        audio.insert(audio.end(), frame.begin(), frame.end());
    }
    audio.insert(audio.end(), 6000, 0.0f);
    nbtv_tx_destroy(tx);

    nbtv_rx* rx = nbtv_rx_create(rate);
    nbtv_rx_set_model(rx, model);
    if (merge != nullptr) {
        nbtv_rx_set_merge(rx, merge);
        nbtv_rx_set_merging(rx, 1);
    }
    std::vector<nbtv_rx_frame> frames;
    for (std::size_t pos = 0; pos < audio.size(); pos += 240) {
        // 第一張收到之後關掉，第三張（略過了兩張）之後再打開
        nbtv_rx_set_decode_pictures(rx, frames.size() >= 1 && frames.size() < 3 ? 0 : 1);
        nbtv_rx_push(rx, audio.data() + pos, static_cast<int>(std::min<std::size_t>(240, audio.size() - pos)));
        nbtv_rx_frame f;
        while (nbtv_rx_poll_frame(rx, &f)) frames.push_back(f);
    }
    CHECK_EQ(static_cast<int>(frames.size()), 5);
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const nbtv_rx_frame& f = frames[i];
        const bool skipped = i == 1 || i == 2;
        CHECK_EQ(f.mode_id, mode_id);
        CHECK_EQ(f.header_ok, 1);
        CHECK(std::strcmp(f.callsign, "N0CALL") == 0);
        CHECK_EQ(f.sequence, static_cast<int>(i));
        CHECK_EQ(f.model_missing, 0);
        CHECK_EQ(f.skipped, skipped ? 1 : 0);
        CHECK_EQ(f.decoded, skipped ? 0 : 1);
        CHECK(f.snr_db > 15.0);
        const std::vector<std::uint8_t> got(f.rgb, f.rgb + rgb_bytes);
        if (skipped) CHECK(std::all_of(got.begin(), got.end(), [](std::uint8_t v) { return v == 0; }));
        else CHECK(test_images::psnr(got, rgb) > min_psnr);
    }
    nbtv_rx_status st{};
    nbtv_rx_get_status(rx, &st);
    CHECK_EQ(st.frames_decoded, 3);
    CHECK_EQ(st.frames_skipped, 2);
    CHECK_EQ(st.frames_failed, 0);

    // 重設不會改變這個設定，只把計數歸零；沒有模型的模式照樣回報「模型不符」，不算略過
    nbtv_rx_set_decode_pictures(rx, 0);
    nbtv_rx_reset(rx);
    nbtv_rx_push(rx, audio.data(), static_cast<int>(audio.size()));
    int skipped = 0, decoded = 0;
    nbtv_rx_frame f;
    while (nbtv_rx_poll_frame(rx, &f)) {
        skipped += f.skipped;
        decoded += f.decoded;
    }
    CHECK_EQ(skipped, 5);
    CHECK_EQ(decoded, 0);
    nbtv_rx_set_model(rx, nullptr);
    nbtv_rx_reset(rx);
    nbtv_rx_push(rx, audio.data(), static_cast<int>(audio.size()));
    int missing = 0;
    skipped = 0;
    while (nbtv_rx_poll_frame(rx, &f)) {
        skipped += f.skipped;
        missing += f.model_missing;
    }
    CHECK_EQ(skipped, 0);
    CHECK_EQ(missing, 5);

    nbtv_rx_destroy(rx);
    if (merge != nullptr) nbtv_merge_destroy(merge);
    nbtv_model_destroy(model);
}

// 取消已經編好、但決定不送的那一幀：之後的尾巴與幀序號要和「從來沒編過那一幀」完全一樣。
void test_discard_last() {
    const std::vector<std::uint8_t> a = test_images::load("coffee"), b = test_images::load("rocket");
    nbtv_model* model = load_model("261122-3");
    if (model == nullptr) return;
    for (int rate : {48000, 12000}) {
        nbtv_tx* tx = nbtv_tx_create(rate);
        nbtv_tx* ref = nbtv_tx_create(rate);
        for (nbtv_tx* t : {tx, ref}) {
            nbtv_tx_set_mode(t, 12);
            nbtv_tx_set_callsign(t, "N0CALL");
            nbtv_tx_set_model(t, model);
        }
        CHECK_EQ(nbtv_tx_discard_last(tx), -1);  // 還沒編過
        CHECK_EQ(nbtv_tx_discard_last(nullptr), -1);
        const int n = nbtv_tx_frame_samples(tx);
        std::vector<float> first(static_cast<std::size_t>(n)), second(first.size()), expect(first.size());
        nbtv_tx_frame_info info{};
        // 對照組：只編第一幀就結束
        CHECK_EQ(nbtv_tx_encode_image(ref, a.data(), expect.data(), n, nullptr, nullptr), n);
        std::vector<float> ref_tail(256), tail(256);
        const int ref_n = nbtv_tx_finish(ref, ref_tail.data(), 256);

        CHECK_EQ(nbtv_tx_encode_image(tx, a.data(), first.data(), n, nullptr, &info), n);
        CHECK_EQ(info.sequence, 0);
        CHECK_EQ(nbtv_tx_encode_image(tx, b.data(), second.data(), n, nullptr, &info), n);
        CHECK_EQ(info.sequence, 1);
        CHECK(first == expect);
        std::vector<float> values(2592);  // 模式 12 的一張畫面
        std::vector<std::uint8_t> seen(a.size());
        CHECK_EQ(nbtv_tx_last_values(tx, values.data(), 2592), 2592);  // 第二幀（火箭）的通道值
        CHECK_EQ(nbtv_model_decode(model, values.data(), 2592, seen.data()), 0);
        CHECK(test_images::psnr(seen, b) > 24.8 && test_images::psnr(seen, a) < 15.0);
        CHECK_EQ(nbtv_tx_discard_last(tx), 0);
        CHECK_EQ(nbtv_tx_discard_last(tx), -1);  // 只能取消一次
        CHECK_EQ(nbtv_tx_last_values(tx, values.data(), 2592), -1);  // 取消的那一幀，通道值也不再給
        const int tail_n = nbtv_tx_finish(tx, tail.data(), 256);
        CHECK_EQ(tail_n, ref_n);
        CHECK(std::equal(tail.begin(), tail.begin() + tail_n, ref_tail.begin()));
        if (rate == 48000) {
            // 沒取消的話，尾巴是第二幀的；確認這個測試真的分得出來
            CHECK(tail_n > 0);
            CHECK(!std::equal(tail.begin(), tail.begin() + tail_n, second.begin()));
        }
        // 被取消的那一幀的序號會再用一次；重新編出來的和原本那一幀一模一樣（濾波器也回到原來的狀態）
        CHECK_EQ(nbtv_tx_encode_image(tx, a.data(), first.data(), n, nullptr, &info), n);
        CHECK_EQ(info.sequence, 1);
        CHECK_EQ(nbtv_tx_last_values(tx, values.data(), 2592), 2592);  // 重新編了一張（咖啡）：給的是這一張的
        CHECK_EQ(nbtv_model_decode(model, values.data(), 2592, seen.data()), 0);
        CHECK(test_images::psnr(seen, a) > 23.5);
        std::vector<float> again(first.size());
        CHECK_EQ(nbtv_tx_encode_image(tx, b.data(), again.data(), n, nullptr, &info), n);
        CHECK_EQ(info.sequence, 2);
        CHECK_EQ(nbtv_tx_discard_last(tx), 0);
        CHECK_EQ(nbtv_tx_encode_image(tx, b.data(), second.data(), n, nullptr, &info), n);
        CHECK_EQ(info.sequence, 2);
        CHECK(second == again);
        // finish 之後沒有可以取消的幀
        nbtv_tx_finish(tx, tail.data(), 256);
        CHECK_EQ(nbtv_tx_discard_last(tx), -1);
        nbtv_tx_destroy(tx);
        nbtv_tx_destroy(ref);
    }
    nbtv_model_destroy(model);
}

// 音訊到此為止（nbtv_rx_finish）：接收機把可疑的一幀留著、等下一幀的位置確定才交；錄音在那之後馬上結束的話，
// 要呼叫它才拿得到。這裡的最後一幀在八成的地方停了 48 毫秒再接續（發射端的音訊輸出卡了一下的樣子）：標頭照樣解得出來，
// 但導頻前後對不上，所以被留著；後面只有 0.1 秒的靜音，等不到下一幀。
void test_contact_session() {
    auto* model = load_model("261122-3");
    if (!model) return;
    const int rate = 48000;
    auto* tx = nbtv_tx_create(rate);
    auto* rx = nbtv_rx_create(rate);
    CHECK_EQ(nbtv_tx_set_mode(tx, 12), 0);
    nbtv_tx_set_model(tx, model);
    nbtv_rx_set_model(rx, model);
    nbtv_tx_set_callsign(tx, "BX4ACP");
    const auto image = test_images::load("coffee");
    std::vector<float> samples(nbtv_tx_frame_samples(tx)), tail(nbtv_tx_tail_samples(tx)), quiet(rate / 2);
    for (bool discard : {false, true}) {
        CHECK_EQ(nbtv_tx_set_tag(tx, NBTV_TAG_QSY, 7'128'001), 0);
        CHECK_EQ(nbtv_tx_encode_image(tx, image.data(), samples.data(), samples.size(), nullptr, nullptr), static_cast<int>(samples.size()));
        if (discard) CHECK_EQ(nbtv_tx_discard_last(tx), 0);
        const int flushed = nbtv_tx_finish(tx, tail.data(), static_cast<int>(tail.size()));
        CHECK(discard ? flushed == 0 : flushed > 0);
        // Start again on the same handle without setting a new tag.
        nbtv_rx_reset(rx);
        nbtv_rx_push(rx, quiet.data(), quiet.size());
        CHECK_EQ(nbtv_tx_encode_image(tx, image.data(), samples.data(), samples.size(), nullptr, nullptr), static_cast<int>(samples.size()));
        nbtv_rx_push(rx, samples.data(), samples.size());
        const int n = nbtv_tx_finish(tx, tail.data(), static_cast<int>(tail.size()));
        nbtv_rx_push(rx, tail.data(), n);
        nbtv_rx_push(rx, quiet.data(), quiet.size());
        nbtv_rx_finish(rx);
        nbtv_rx_frame frame{};
        nbtv_contact_tag tag{NBTV_TAG_73, 42};
        CHECK_EQ(nbtv_rx_poll_frame_with_tag(rx, &frame, nullptr, &tag), 1);
        CHECK(frame.decoded && frame.header_ok && std::strcmp(frame.callsign, "BX4ACP") == 0);
        CHECK(tag.id == NBTV_TAG_NONE && tag.frequency_hz == 0);
    }
    nbtv_rx_destroy(rx);
    nbtv_tx_destroy(tx);
    nbtv_model_destroy(model);
}

void test_finish() {
    nbtv_rx_finish(nullptr);  // 空指標不會出事
    const std::vector<std::uint8_t> rgb = test_images::load("cat");
    nbtv_model* model = load_model("261123-4");
    if (model == nullptr) return;
    for (int rate : {12000, 48000}) {
        nbtv_tx* tx = nbtv_tx_create(rate);
        nbtv_tx_set_mode(tx, 14);
        nbtv_tx_set_callsign(tx, "N0CALL");
        nbtv_tx_set_model(tx, model);
        const int n = nbtv_tx_frame_samples(tx);
        const std::size_t scale = static_cast<std::size_t>(rate / 12000);
        std::vector<float> audio(static_cast<std::size_t>(rate / 4), 0.0f), frame(static_cast<std::size_t>(n));
        for (int i = 0; i < 3; ++i) {
            CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), n, nullptr, nullptr), n);
            audio.insert(audio.end(), frame.begin(), frame.end());
        }
        std::vector<float> tail(256);
        const int tail_n = nbtv_tx_finish(tx, tail.data(), 256);
        audio.insert(audio.end(), tail.begin(), tail.begin() + tail_n);
        // 第三幀的八成處插進 576 個取樣（12 kHz 的刻度）的靜音
        const std::size_t at = static_cast<std::size_t>(rate / 4) + 2 * static_cast<std::size_t>(n) + static_cast<std::size_t>(0.8 * n) + 37 * scale;
        audio.insert(audio.begin() + static_cast<std::ptrdiff_t>(at), 576 * scale, 0.0f);
        audio.insert(audio.end(), static_cast<std::size_t>(rate / 10), 0.0f);

        nbtv_rx* rx = nbtv_rx_create(rate);
        nbtv_rx_set_model(rx, model);
        std::vector<nbtv_rx_frame> frames;
        nbtv_rx_frame f;
        nbtv_rx_finish(rx);  // 什麼都還沒收：沒有東西可以交
        CHECK_EQ(nbtv_rx_poll_frame(rx, &f), 0);
        const std::size_t chunk = static_cast<std::size_t>(rate / 50);
        for (std::size_t pos = 0; pos < audio.size(); pos += chunk) {
            nbtv_rx_push(rx, audio.data() + pos, static_cast<int>(std::min(chunk, audio.size() - pos)));
            while (nbtv_rx_poll_frame(rx, &f)) frames.push_back(f);
        }
        CHECK_EQ(static_cast<int>(frames.size()), 2);  // 前兩幀一收完就交了；第三幀留著
        nbtv_rx_finish(rx);
        while (nbtv_rx_poll_frame(rx, &f)) frames.push_back(f);
        CHECK_EQ(static_cast<int>(frames.size()), 3);
        if (frames.size() == 3) {
            CHECK(frames[2].decoded && frames[2].header_ok && frames[2].sequence == 2);
        }
        nbtv_rx_finish(rx);  // 再呼叫一次：沒有東西了
        CHECK_EQ(nbtv_rx_poll_frame(rx, &f), 0);
        nbtv_rx_destroy(rx);
        nbtv_tx_destroy(tx);
    }
    nbtv_model_destroy(model);
}

// 模型的各種狀況：還沒設定、設定之後、取消一幀、接收端沒有模型、重設、拿掉。min_psnr 是「貓」那張圖編了再解回來的下限。
void test_model_handling(int mode_id, const char* weights, double min_psnr) {
    // 沒有模型、不是模型
    CHECK(nbtv_model_load(nullptr, 0) == nullptr);
    const std::uint8_t junk[64] = {};
    CHECK(nbtv_model_load(junk, sizeof junk) == nullptr);
    nbtv_model_destroy(nullptr);
    CHECK_EQ(nbtv_model_id(nullptr), 0);
    CHECK_EQ(nbtv_model_values(nullptr), 0);
    CHECK_EQ(nbtv_model_width(nullptr), 0);
    CHECK_EQ(nbtv_model_image_width(nullptr), 0);
    CHECK_EQ(nbtv_model_image_height(nullptr), 0);
    nbtv_tx_set_model(nullptr, nullptr);
    nbtv_rx_set_model(nullptr, nullptr);

    nbtv_mode_info mode{};
    CHECK_EQ(nbtv_mode_by_id(mode_id, &mode), 0);
    CHECK(mode.learned_values > 0 && mode.learned_values <= mode.value_capacity);

    nbtv_model* model = load_model(weights);
    if (model == nullptr) return;
    CHECK_EQ(nbtv_model_values(model), mode.learned_values);
    CHECK_EQ(nbtv_model_width(model), mode.learned_width);
    CHECK_EQ(nbtv_model_image_width(model), mode.image_width);
    CHECK_EQ(nbtv_model_image_height(model), mode.image_height);
    CHECK(nbtv_model_id(model) != 0);

    const std::vector<std::uint8_t> rgb = test_images::load("cat", mode.image_width, mode.image_height);
    const std::size_t rgb_bytes = rgb.size();
    const int rate = 48000;
    nbtv_tx* tx = nbtv_tx_create(rate);
    nbtv_tx_set_callsign(tx, "n0call");
    CHECK_EQ(nbtv_tx_set_mode(tx, mode_id), 0);
    const int frame_samples = nbtv_tx_frame_samples(tx);
    CHECK_EQ(frame_samples, mode.frame_samples * 4);
    std::vector<float> frame(static_cast<std::size_t>(frame_samples));
    std::vector<std::uint8_t> preview(rgb_bytes);
    nbtv_tx_frame_info info{};

    // 還沒設定模型：編不出幀，也沒有可以取消的幀
    CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), frame_samples, preview.data(), &info), -1);
    CHECK_EQ(nbtv_tx_discard_last(tx), -1);

    nbtv_rx* rx = nbtv_rx_create(rate);
    nbtv_rx* bare = nbtv_rx_create(rate);  // 這一個不設定模型
    nbtv_tx_set_model(tx, model);
    nbtv_rx_set_model(rx, model);
    nbtv_model_destroy(model);  // 發射機與接收機各自留著，之後照樣能用

    std::vector<float> audio(static_cast<std::size_t>(rate / 4), 0.0f);
    for (int i = 0; i < 2; ++i) {
        CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), frame_samples, preview.data(), &info), frame_samples);
        CHECK_EQ(info.mode_id, mode_id);
        CHECK_EQ(info.sequence, i);
        audio.insert(audio.end(), frame.begin(), frame.end());
    }
    CHECK(test_images::psnr(preview, rgb) > min_psnr);  // 預覽是編碼後直接解回來的畫面
    // 多編一幀再取消：幀序號回到 2
    CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), frame_samples, nullptr, &info), frame_samples);
    CHECK_EQ(nbtv_tx_discard_last(tx), 0);
    CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), frame_samples, nullptr, &info), frame_samples);
    CHECK_EQ(info.sequence, 2);
    CHECK_EQ(nbtv_tx_discard_last(tx), 0);
    std::vector<float> tail(256);
    const int tail_n = nbtv_tx_finish(tx, tail.data(), 256);
    audio.insert(audio.end(), tail.begin(), tail.begin() + tail_n);
    audio.insert(audio.end(), static_cast<std::size_t>(rate / 2), 0.0f);

    for (nbtv_rx* r : {rx, bare}) {
        for (std::size_t pos = 0; pos < audio.size(); pos += 4096) {
            nbtv_rx_push(r, audio.data() + pos, static_cast<int>(std::min<std::size_t>(4096, audio.size() - pos)));
        }
    }
    nbtv_rx_frame f;
    int n = 0;
    double quality = 0.0;
    while (nbtv_rx_poll_frame(rx, &f)) {
        CHECK_EQ(f.mode_id, mode_id);
        CHECK_EQ(f.decoded, 1);
        CHECK_EQ(f.model_missing, 0);
        CHECK_EQ(f.header_ok, 1);
        CHECK(std::strcmp(f.callsign, "N0CALL") == 0);
        CHECK_EQ(f.sequence, n);
        CHECK(f.image_width == mode.image_width && f.image_height == mode.image_height);
        quality = test_images::psnr(std::vector<std::uint8_t>(f.rgb, f.rgb + rgb_bytes), rgb);
        CHECK(quality > min_psnr);
        ++n;
    }
    CHECK_EQ(n, 2);
    std::printf("  C API 迴路：%d Hz、模式 %d，%d 幀，收到的畫面對原圖 PSNR %.1f dB\n", rate, mode_id, n, quality);
    // 沒有模型的接收機：收得到幀與呼號，但沒有畫面
    n = 0;
    while (nbtv_rx_poll_frame(bare, &f)) {
        CHECK_EQ(f.decoded, 0);
        CHECK_EQ(f.model_missing, 1);
        CHECK(std::all_of(f.rgb, f.rgb + sizeof f.rgb, [](std::uint8_t v) { return v == 0; }));  // 沒有畫面時 rgb 是 0
        CHECK(f.image_width == mode.image_width && f.image_height == mode.image_height);          // 畫面多大還是知道的
        CHECK_EQ(f.header_ok, 1);
        CHECK(std::strcmp(f.callsign, "N0CALL") == 0);
        ++n;
    }
    CHECK_EQ(n, 2);
    nbtv_rx_status st{};
    nbtv_rx_get_status(rx, &st);
    CHECK_EQ(st.frames_decoded, 2);
    nbtv_rx_get_status(bare, &st);
    CHECK_EQ(st.frames_decoded, 0);
    CHECK_EQ(st.frames_failed, 2);

    // 重設之後模型還在；拿掉模型之後就又編不出來、解不出畫面
    nbtv_rx_reset(rx);
    nbtv_rx_push(rx, audio.data(), static_cast<int>(audio.size()));
    n = 0;
    while (nbtv_rx_poll_frame(rx, &f)) n += f.decoded;
    CHECK_EQ(n, 2);
    nbtv_tx_set_model(tx, nullptr);
    CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), frame_samples, nullptr, nullptr), -1);
    nbtv_rx_set_model(rx, nullptr);
    nbtv_rx_reset(rx);
    nbtv_rx_push(rx, audio.data(), static_cast<int>(audio.size()));
    n = 0;
    while (nbtv_rx_poll_frame(rx, &f)) n += f.model_missing;
    CHECK_EQ(n, 2);

    nbtv_rx_destroy(bare);
    nbtv_rx_destroy(rx);
    nbtv_tx_destroy(tx);
}

// 兩個模式各有自己的模型：發射機、接收機都設定兩個，一次發射裡換模式，各用各的模型
// 合併最近幾幀：同一張畫面在很弱的訊號下連續送 5 幀，接收機打開合併之後，後面的幀比不合併的接近原圖。
// 這個測試只用 C API，雜訊自己產生（固定的種子，每次的結果相同）。
void test_merging(int mode_id, const char* weights, const char* merge_weights) {
    // 沒有權重、不是這種權重檔、空指標
    CHECK(nbtv_merge_load(nullptr, 0) == nullptr);
    const std::uint8_t junk[64] = {};
    CHECK(nbtv_merge_load(junk, sizeof junk) == nullptr);
    nbtv_merge_destroy(nullptr);
    CHECK_EQ(nbtv_merge_model_id(nullptr), 0);
    CHECK_EQ(nbtv_merge_frames(nullptr), 0);
    nbtv_rx_set_merge(nullptr, nullptr);
    nbtv_rx_set_merging(nullptr, 1);

    const std::vector<std::uint8_t> merge_file = read_weights(merge_weights);
    nbtv_model* model = merge_file.empty() ? nullptr : load_model(weights);
    if (model == nullptr) return;
    // 畫面模型的權重檔不是合併用的
    const std::vector<std::uint8_t> model_file = read_weights(weights);
    CHECK(nbtv_merge_load(model_file.data(), model_file.size()) == nullptr);
    nbtv_merge* merge = nbtv_merge_load(merge_file.data(), merge_file.size());
    CHECK(merge != nullptr);
    if (merge == nullptr) {
        nbtv_model_destroy(model);
        return;
    }
    CHECK_EQ(nbtv_merge_model_id(merge), nbtv_model_id(model));  // 配的就是這個模式的模型
    CHECK_EQ(nbtv_merge_frames(merge), 4);

    const std::vector<std::uint8_t> rgb = test_images::load("cat");
    const int rate = 12000, count = 5;
    nbtv_tx* tx = nbtv_tx_create(rate);
    nbtv_tx_set_callsign(tx, "n0call");
    CHECK_EQ(nbtv_tx_set_mode(tx, mode_id), 0);
    nbtv_tx_set_model(tx, model);
    const int frame_samples = nbtv_tx_frame_samples(tx);
    std::vector<float> frame(static_cast<std::size_t>(frame_samples)), signal;
    for (int i = 0; i < count; ++i) {
        CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), frame_samples, nullptr, nullptr), frame_samples);
        signal.insert(signal.end(), frame.begin(), frame.end());
    }
    nbtv_tx_destroy(tx);
    // 白雜訊，訊雜比 3 dB（訊號的平均功率 ÷ 3 kHz 頻寬內的雜訊功率）
    double power = 0;
    for (float v : signal) power += static_cast<double>(v) * v;
    power /= static_cast<double>(signal.size());
    const double sigma = std::sqrt(power / std::pow(10.0, 0.3) * (rate / 2.0) / 3000.0);
    std::vector<float> audio(static_cast<std::size_t>(rate / 4), 0.0f);
    audio.insert(audio.end(), signal.begin(), signal.end());
    audio.insert(audio.end(), static_cast<std::size_t>(rate / 2), 0.0f);
    std::uint64_t state = 0x9E3779B97F4A7C15ull;
    const auto uniform = [&state] {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return (static_cast<double>(state >> 11) + 0.5) / 9007199254740992.0;
    };
    for (float& v : audio) {
        // 兩個亂數分開取：寫在同一個式子裡的話，先算乘號哪一邊 C++ 沒有規定，不同的編譯器做出來的雜訊就不一樣
        const double u1 = uniform();
        const double u2 = uniform();
        v += static_cast<float>(sigma * std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * kPi * u2));
    }

    // 同一段音訊收一次，回傳各幀的畫面（沒解出來的是空的）
    const auto receive = [&](nbtv_rx* rx) {
        std::vector<std::vector<std::uint8_t>> pictures;
        const std::size_t chunk = static_cast<std::size_t>(rate / 50);
        for (std::size_t pos = 0; pos < audio.size(); pos += chunk) {
            nbtv_rx_push(rx, audio.data() + pos, static_cast<int>(std::min(chunk, audio.size() - pos)));
            nbtv_rx_frame f;
            while (nbtv_rx_poll_frame(rx, &f))
                pictures.push_back(f.decoded ? std::vector<std::uint8_t>(f.rgb, f.rgb + NBTV_IMAGE_RGB_BYTES) : std::vector<std::uint8_t>());
        }
        return pictures;
    };
    // 第 4 幀起（前面 3 幀都在）對原圖的 PSNR 的平均；幀數不對或有沒解出來的回傳 0
    const auto late_psnr = [&](const std::vector<std::vector<std::uint8_t>>& pictures) {
        if (static_cast<int>(pictures.size()) != count) return 0.0;
        double total = 0;
        for (int i = 3; i < count; ++i) {
            if (pictures[static_cast<std::size_t>(i)].empty()) return 0.0;
            total += test_images::psnr(pictures[static_cast<std::size_t>(i)], rgb);
        }
        return total / (count - 3);
    };

    nbtv_rx* rx = nbtv_rx_create(rate);
    nbtv_rx_set_model(rx, model);
    nbtv_model_destroy(model);
    const auto plain = receive(rx);
    CHECK_EQ(static_cast<int>(plain.size()), count);
    CHECK(late_psnr(plain) > 0.0);

    // 設定了權重但沒有打開：和原來一模一樣
    nbtv_rx_set_merge(rx, merge);
    nbtv_merge_destroy(merge);  // 接收機自己留著，之後照樣能用
    nbtv_rx_reset(rx);
    CHECK(receive(rx) == plain);

    // 打開：第一幀前面沒有東西可以合，和原來一樣；後面的幀比較接近原圖
    nbtv_rx_set_merging(rx, 1);
    nbtv_rx_reset(rx);
    const auto merged = receive(rx);
    CHECK_EQ(static_cast<int>(merged.size()), count);
    if (!plain.empty() && !merged.empty()) CHECK(merged[0] == plain[0]);
    CHECK(late_psnr(merged) > late_psnr(plain) + 0.3);
    // 重設不會改變這個設定，只會忘掉前面收到的幀：再收一次，結果相同
    nbtv_rx_reset(rx);
    CHECK(receive(rx) == merged);

    // 關掉、或把權重拿掉：又和原來一樣
    nbtv_rx_set_merging(rx, 0);
    nbtv_rx_reset(rx);
    CHECK(receive(rx) == plain);
    nbtv_rx_set_merging(rx, 1);
    nbtv_rx_set_merge(rx, nullptr);
    nbtv_rx_reset(rx);
    CHECK(receive(rx) == plain);
    std::printf("  C API 合併最近幾幀：模式 %d、白雜訊 3 dB、同一張畫面，第 4–5 幀對原圖 PSNR %.2f dB（不合併 %.2f dB）\n", mode_id,
                late_psnr(merged), late_psnr(plain));
    nbtv_rx_destroy(rx);
}

void test_two_models() {
    nbtv_model* models[2] = {load_model("261123-1"), load_model("261122-3")};
    if (models[0] == nullptr || models[1] == nullptr) {
        for (nbtv_model* m : models) nbtv_model_destroy(m);
        return;
    }
    CHECK(nbtv_model_values(models[0]) != nbtv_model_values(models[1]));
    const int rate = 12000;
    nbtv_tx* tx = nbtv_tx_create(rate);
    nbtv_rx* rx = nbtv_rx_create(rate);
    nbtv_rx* partial = nbtv_rx_create(rate);  // 這一個只有模式 12 的模型
    for (nbtv_model* m : models) {
        nbtv_tx_set_model(tx, m);
        nbtv_rx_set_model(rx, m);
    }
    nbtv_rx_set_model(partial, models[1]);
    nbtv_rx_set_model(partial, models[1]);  // 同一個再設定一次沒有影響
    for (nbtv_model* m : models) nbtv_model_destroy(m);

    const std::vector<std::uint8_t> rgb = test_images::load("cat");
    const int ids[] = {12, 11, 12};
    std::vector<float> audio(static_cast<std::size_t>(rate / 4), 0.0f);
    for (int id : ids) {
        CHECK_EQ(nbtv_tx_set_mode(tx, id), 0);
        std::vector<float> frame(static_cast<std::size_t>(nbtv_tx_frame_samples(tx)));
        nbtv_tx_frame_info info{};
        CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), static_cast<int>(frame.size()), nullptr, &info),
                 static_cast<int>(frame.size()));
        CHECK_EQ(info.mode_id, id);
        audio.insert(audio.end(), frame.begin(), frame.end());
    }
    audio.insert(audio.end(), static_cast<std::size_t>(rate / 2), 0.0f);
    for (nbtv_rx* r : {rx, partial}) nbtv_rx_push(r, audio.data(), static_cast<int>(audio.size()));

    nbtv_rx_frame f;
    int n = 0;
    while (nbtv_rx_poll_frame(rx, &f)) {
        if (n < 3) CHECK_EQ(f.mode_id, ids[n]);
        CHECK_EQ(f.decoded, 1);
        CHECK_EQ(f.model_missing, 0);
        CHECK_EQ(f.sequence, n);
        // 用錯模型的話解出來的是雜訊（10 dB 以下）
        CHECK(test_images::psnr(std::vector<std::uint8_t>(f.rgb, f.rgb + NBTV_IMAGE_RGB_BYTES), rgb) > 20.0);
        ++n;
    }
    CHECK_EQ(n, 3);
    n = 0;
    while (nbtv_rx_poll_frame(partial, &f)) {
        if (n < 3) {
            CHECK_EQ(f.mode_id, ids[n]);
            CHECK_EQ(f.decoded, ids[n] == 12 ? 1 : 0);
            CHECK_EQ(f.model_missing, ids[n] == 12 ? 0 : 1);
            CHECK_EQ(f.header_ok, 1);
        }
        ++n;
    }
    CHECK_EQ(n, 3);
    // 全部拿掉之後，兩個模式都編不出幀
    nbtv_tx_set_model(tx, nullptr);
    std::vector<float> frame(static_cast<std::size_t>(rate * 3));
    for (int id : {11, 12}) {
        CHECK_EQ(nbtv_tx_set_mode(tx, id), 0);
        CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), static_cast<int>(frame.size()), nullptr, nullptr), -1);
    }
    nbtv_rx_destroy(partial);
    nbtv_rx_destroy(rx);
    nbtv_tx_destroy(tx);
}

// 模式 11 與 13 的實數一樣多，模型的寬度不同：各用各的模型，設定其中一個不會讓另一個模式也能用
void test_two_widths() {
    nbtv_model* narrow = load_model("261123-1");
    nbtv_model* wide = load_model("261122-4");
    if (narrow == nullptr || wide == nullptr) {
        nbtv_model_destroy(narrow);
        nbtv_model_destroy(wide);
        return;
    }
    CHECK_EQ(nbtv_model_values(narrow), nbtv_model_values(wide));
    CHECK(nbtv_model_width(narrow) != nbtv_model_width(wide));
    CHECK(nbtv_model_id(narrow) != nbtv_model_id(wide));

    const int rate = 12000;
    const std::vector<std::uint8_t> rgb = test_images::load("cat");
    nbtv_tx* tx = nbtv_tx_create(rate);
    nbtv_rx* rx = nbtv_rx_create(rate);
    nbtv_rx* partial = nbtv_rx_create(rate);  // 這一個只有模式 11 的模型
    nbtv_tx_set_model(tx, narrow);
    CHECK_EQ(nbtv_tx_set_mode(tx, 13), 0);
    std::vector<float> frame(static_cast<std::size_t>(nbtv_tx_frame_samples(tx)));
    // 只有模式 11 的模型：模式 13 編不出幀
    CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), static_cast<int>(frame.size()), nullptr, nullptr), -1);
    nbtv_tx_set_model(tx, wide);  // 不會取代模式 11 的那一個
    nbtv_rx_set_model(rx, narrow);
    nbtv_rx_set_model(rx, wide);
    nbtv_rx_set_model(partial, narrow);
    nbtv_model_destroy(narrow);
    nbtv_model_destroy(wide);

    const int ids[] = {13, 11};
    std::vector<float> audio(static_cast<std::size_t>(rate / 4), 0.0f);
    for (int id : ids) {
        CHECK_EQ(nbtv_tx_set_mode(tx, id), 0);
        nbtv_tx_frame_info info{};
        CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), static_cast<int>(frame.size()), nullptr, &info),
                 static_cast<int>(frame.size()));
        CHECK_EQ(info.mode_id, id);
        audio.insert(audio.end(), frame.begin(), frame.end());
    }
    audio.insert(audio.end(), static_cast<std::size_t>(rate / 2), 0.0f);
    for (nbtv_rx* r : {rx, partial}) nbtv_rx_push(r, audio.data(), static_cast<int>(audio.size()));

    nbtv_rx_frame f;
    int n = 0;
    while (nbtv_rx_poll_frame(rx, &f)) {
        if (n < 2) CHECK_EQ(f.mode_id, ids[n]);
        CHECK_EQ(f.decoded, 1);
        CHECK_EQ(f.model_missing, 0);
        // 用錯模型的話解出來的是雜訊（10 dB 以下）
        CHECK(test_images::psnr(std::vector<std::uint8_t>(f.rgb, f.rgb + NBTV_IMAGE_RGB_BYTES), rgb) > 28.0);
        ++n;
    }
    CHECK_EQ(n, 2);
    n = 0;
    while (nbtv_rx_poll_frame(partial, &f)) {
        if (n < 2) {
            CHECK_EQ(f.mode_id, ids[n]);
            CHECK_EQ(f.decoded, ids[n] == 11 ? 1 : 0);
            CHECK_EQ(f.model_missing, ids[n] == 11 ? 0 : 1);
            CHECK_EQ(f.header_ok, 1);
        }
        ++n;
    }
    CHECK_EQ(n, 2);
    nbtv_rx_destroy(partial);
    nbtv_rx_destroy(rx);
    nbtv_tx_destroy(tx);
}

// 壞掉的取樣（NaN、無限大、極大的值）不可以把接收機弄壞：以前只要一個 NaN，搜尋同步訊號用的滑動平均就永遠是 NaN，
// 之後什麼幀都收不到；音量與頻譜的讀數也變成非數值，外殼把它們轉成整數時會當掉。
void test_bad_samples(int rate) {
    nbtv_model* model = load_model("261122-3");
    if (model == nullptr) return;
    nbtv_tx* tx = nbtv_tx_create(rate);
    nbtv_rx* rx = nbtv_rx_create(rate);
    nbtv_spectrum* sp = nbtv_spectrum_create(rate);
    nbtv_tx_set_model(tx, model);
    nbtv_rx_set_model(rx, model);
    nbtv_model_destroy(model);
    CHECK_EQ(nbtv_tx_set_mode(tx, 12), 0);
    nbtv_tx_set_callsign(tx, "N0CALL");
    const std::vector<std::uint8_t> rgb = test_images::load("rocket");
    std::vector<float> frame(static_cast<std::size_t>(nbtv_tx_frame_samples(tx)));
    CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), static_cast<int>(frame.size()), nullptr, nullptr), static_cast<int>(frame.size()));

    std::uint32_t seed = 12345;
    const auto noise = [&seed](std::size_t n) {
        std::vector<float> x(n);
        for (float& v : x) {
            seed = seed * 1664525u + 1013904223u;
            v = (static_cast<float>(seed >> 8) / 8388608.0f - 1.0f) * 0.01f;
        }
        return x;
    };
    int decoded = 0, rows = 0;
    bool finite = true;
    std::vector<float> row(NBTV_SPECTRUM_BINS);
    const auto feed = [&](const std::vector<float>& x) {
        const std::size_t chunk = static_cast<std::size_t>(rate / 50);
        for (std::size_t pos = 0; pos < x.size(); pos += chunk) {
            const int n = static_cast<int>(std::min(chunk, x.size() - pos));
            nbtv_rx_push(rx, x.data() + pos, n);
            nbtv_spectrum_push(sp, x.data() + pos, n);
            nbtv_rx_status st{};
            nbtv_rx_get_status(rx, &st);
            finite = finite && std::isfinite(st.input_level_db) && std::isfinite(st.freq_offset_hz) && (!st.snr_valid || std::isfinite(st.snr_db));
            nbtv_rx_frame f;
            while (nbtv_rx_poll_frame(rx, &f)) {
                decoded += f.decoded;
                finite = finite && std::isfinite(f.snr_db) && std::isfinite(f.freq_offset_hz);
            }
            while (nbtv_spectrum_poll(sp, row.data())) {
                ++rows;
                for (float v : row) finite = finite && std::isfinite(v);
            }
        }
    };

    feed(noise(static_cast<std::size_t>(rate)));
    feed(frame);
    feed(noise(static_cast<std::size_t>(rate)));
    CHECK_EQ(decoded, 1);

    // 各種壞值：單獨一個、連續一段，夾在雜訊中間
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    const float big = std::numeric_limits<float>::max();
    for (float bad : {nan, inf, -inf, big, -big, 1e30f}) {
        std::vector<float> x = noise(static_cast<std::size_t>(rate) / 2);
        x[x.size() / 3] = bad;
        std::fill(x.begin() + static_cast<std::ptrdiff_t>(x.size() / 2), x.begin() + static_cast<std::ptrdiff_t>(x.size() / 2) + 200, bad);
        feed(x);
    }
    // 幀的中間也有壞值：這一幀解不解得出來都可以，但不可以交出非有限的讀數
    std::vector<float> damaged = frame;
    damaged[damaged.size() / 2] = nan;
    damaged[damaged.size() / 2 + 1] = inf;
    feed(noise(static_cast<std::size_t>(rate) / 2));
    feed(damaged);
    // 連續一長串極大的值（被限制在 ±100）會讓搜尋同步訊號用的平均值偏掉幾秒（量到約 6 秒），之後自己恢復：等 10 秒
    feed(noise(static_cast<std::size_t>(rate) * 10));
    const int before = decoded;

    // 之後照樣收得到幀，讀數也都是有限值
    feed(frame);
    feed(noise(static_cast<std::size_t>(rate)));
    CHECK_EQ(decoded, before + 1);
    CHECK(finite);
    CHECK(rows > 100);
    nbtv_rx_status st{};
    nbtv_rx_get_status(rx, &st);
    CHECK(st.input_level_db < -30.0f);  // 音量的讀數也回到只有雜訊時該有的大小

    // 只有非有限值（沒有極大的有限值）的話不用等：下一幀馬上收得到
    nbtv_rx_reset(rx);
    feed(noise(static_cast<std::size_t>(rate)));
    feed(std::vector<float>(300, nan));
    feed(std::vector<float>(300, inf));
    const int clean_start = decoded;
    feed(frame);
    feed(noise(static_cast<std::size_t>(rate)));
    CHECK_EQ(decoded, clean_start + 1);
    CHECK(finite);
    std::printf("  壞掉的取樣（NaN、無限大、極大值）：%d Hz，之後照樣收到幀，讀數都是有限值（音量 %.1f dB）\n", rate, static_cast<double>(st.input_level_db));

    nbtv_spectrum_destroy(sp);
    nbtv_rx_destroy(rx);
    nbtv_tx_destroy(tx);
}

}  // namespace

// 語音與畫面共用 FM 語音通道，即時用的那一種接法：發射機直接給畫面那一半，語音那一半另外做、播放時相加；
// 接收機直接收合成的訊號。語音用一個單音代替（核心不含語音的編解碼器）。
void test_duplex(int mode_id, const char* weights, double min_psnr) {
    // 不對的參數、空指標
    CHECK(nbtv_duplex_tx_create(4) == nullptr);
    CHECK(nbtv_duplex_rx_create(NBTV_DUPLEX_OFF) == nullptr);
    CHECK_NEAR(nbtv_duplex_slow_factor(7), 0.0, 0.0);
    CHECK_NEAR(nbtv_duplex_slow_factor(NBTV_DUPLEX_STANDARD), 1.5, 1e-12);
    CHECK_NEAR(nbtv_duplex_picture_high_hz(NBTV_DUPLEX_NARROW), 2610.56, 0.01);
    CHECK_NEAR(nbtv_duplex_voice_low_hz(NBTV_DUPLEX_STANDARD), 360.0, 1e-9);
    CHECK_NEAR(nbtv_duplex_voice_high_hz(NBTV_DUPLEX_NARROW), 1220.0, 1e-9);
    CHECK_NEAR(nbtv_duplex_band_shift_hz(NBTV_DUPLEX_STANDARD), 1650.5, 1e-9);
    nbtv_duplex_tx_destroy(nullptr);
    nbtv_duplex_rx_destroy(nullptr);
    nbtv_duplex_tx_reset(nullptr);
    nbtv_duplex_rx_reset(nullptr);
    nbtv_duplex_tx_push_picture(nullptr, nullptr, 0);
    nbtv_duplex_tx_push_voice(nullptr, nullptr, 0);
    nbtv_duplex_rx_push(nullptr, nullptr, 0);
    nbtv_duplex_rx_enable(nullptr, 1, 1);
    float four[4] = {1, 1, 1, 1};
    nbtv_duplex_tx_read(nullptr, four, 4);  // 沒有物件：靜音
    CHECK(four[0] == 0.0f && four[3] == 0.0f);
    CHECK_EQ(nbtv_duplex_tx_pending_picture(nullptr), 0);
    CHECK_EQ(nbtv_duplex_rx_read_picture(nullptr, four, 4), 0);
    CHECK_EQ(nbtv_duplex_rx_read_voice(nullptr, four, 2), 0);
    CHECK_EQ(nbtv_tx_set_duplex(nullptr, NBTV_DUPLEX_STANDARD, 0.0f), -1);
    CHECK_EQ(nbtv_rx_set_duplex(nullptr, NBTV_DUPLEX_STANDARD), -1);
    {
        nbtv_tx* slow = nbtv_tx_create(12000);  // 要 48 kHz 的才行
        nbtv_rx* slow_rx = nbtv_rx_create(12000);
        CHECK_EQ(nbtv_tx_set_duplex(slow, NBTV_DUPLEX_STANDARD, 0.0f), -1);
        CHECK_EQ(nbtv_rx_set_duplex(slow_rx, NBTV_DUPLEX_NARROW), -1);
        CHECK_EQ(nbtv_tx_set_duplex(slow, NBTV_DUPLEX_OFF, 0.0f), 0);
        CHECK_EQ(nbtv_rx_set_duplex(slow_rx, NBTV_DUPLEX_OFF), 0);
        nbtv_tx_destroy(slow);
        nbtv_rx_destroy(slow_rx);
    }

    nbtv_mode_info mode{};
    CHECK_EQ(nbtv_mode_by_id(mode_id, &mode), 0);
    const std::vector<std::uint8_t> rgb = test_images::load("coffee", mode.image_width, mode.image_height);
    nbtv_model* model = load_model(weights);
    if (model == nullptr) return;
    const int rate = NBTV_DUPLEX_RATE;

    for (int layout : {NBTV_DUPLEX_STANDARD, NBTV_DUPLEX_NARROW}) {
        const double slow = nbtv_duplex_slow_factor(layout);
        nbtv_tx* tx = nbtv_tx_create(rate);
        nbtv_tx_set_mode(tx, mode_id);
        nbtv_tx_set_callsign(tx, "N0CALL");
        nbtv_tx_set_model(tx, model);
        const int plain_samples = nbtv_tx_frame_samples(tx);
        CHECK_EQ(nbtv_tx_set_duplex(tx, 5, 0.0f), -1);
        CHECK_EQ(nbtv_tx_frame_samples(tx), plain_samples);
        CHECK_EQ(nbtv_tx_set_duplex(tx, layout, 0.0f), 0);
        const int capacity = nbtv_tx_frame_samples(tx);
        CHECK(capacity >= static_cast<int>(plain_samples * slow) && capacity <= static_cast<int>(plain_samples * slow) + 16);

        // 三幀，接著第四幀編了又取消，最後取尾巴
        std::vector<float> air(static_cast<std::size_t>(rate / 4), 0.0f), frame(static_cast<std::size_t>(capacity));
        std::vector<int> counts;
        for (int i = 0; i < 4; ++i) {
            CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frame.data(), capacity - 1, nullptr, nullptr), -1);  // 容量不足
            const int n = nbtv_tx_encode_image(tx, rgb.data(), frame.data(), capacity, nullptr, nullptr);
            CHECK(n > 0 && n <= capacity && std::abs(n - plain_samples * slow) <= 8.0);
            if (i == 3) {
                CHECK_EQ(nbtv_tx_discard_last(tx), 0);
                CHECK_EQ(nbtv_tx_discard_last(tx), -1);
                break;
            }
            counts.push_back(n);
            air.insert(air.end(), frame.begin(), frame.begin() + n);
        }
        std::vector<float> tail(static_cast<std::size_t>(nbtv_tx_tail_samples(tx)));
        const int tail_n = nbtv_tx_finish(tx, tail.data(), static_cast<int>(tail.size()));
        CHECK(tail_n > 400 && tail_n < static_cast<int>(tail.size()));
        air.insert(air.end(), tail.begin(), tail.begin() + tail_n);
        air.insert(air.end(), static_cast<std::size_t>(rate / 2), 0.0f);
        CHECK_EQ(nbtv_tx_finish(tx, tail.data(), static_cast<int>(tail.size())), 0);  // 已經取過了

        // 取消的那一幀不留痕跡：只編三幀的另一個發射機給的完全相同
        {
            nbtv_tx* other = nbtv_tx_create(rate);
            nbtv_tx_set_mode(other, mode_id);
            nbtv_tx_set_callsign(other, "N0CALL");
            nbtv_tx_set_model(other, model);
            CHECK_EQ(nbtv_tx_set_duplex(other, layout, 0.0f), 0);
            std::vector<float> same(static_cast<std::size_t>(rate / 4), 0.0f);
            for (int i = 0; i < 3; ++i) {
                const int n = nbtv_tx_encode_image(other, rgb.data(), frame.data(), capacity, nullptr, nullptr);
                same.insert(same.end(), frame.begin(), frame.begin() + n);
            }
            const int n = nbtv_tx_finish(other, tail.data(), static_cast<int>(tail.size()));
            same.insert(same.end(), tail.begin(), tail.begin() + n);
            same.insert(same.end(), static_cast<std::size_t>(rate / 2), 0.0f);
            CHECK(same == air);
            // 關掉之後回到平常的樣子
            CHECK_EQ(nbtv_tx_set_duplex(other, NBTV_DUPLEX_OFF, 0.0f), 0);
            CHECK_EQ(nbtv_tx_frame_samples(other), plain_samples);
            CHECK_EQ(nbtv_tx_encode_image(other, rgb.data(), frame.data(), capacity, nullptr, nullptr), plain_samples);
            nbtv_tx_destroy(other);
        }

        // 語音那一半：只推語音的另一個物件。這裡用 1500 Hz 的單音（搬到空中是 790 Hz），大小是語音訊號平常的大小
        nbtv_duplex_tx* voice = nbtv_duplex_tx_create(layout);
        CHECK(voice != nullptr);
        nbtv_duplex_tx_set_voice_gain_db(voice, 0.0f);
        const std::size_t voice_count = air.size() / 6;
        std::vector<float> iq(2 * voice_count);
        for (std::size_t n = 0; n < voice_count; ++n) {
            iq[2 * n] = static_cast<float>(0.7 * std::cos(2.0 * kPi * 1500.0 * static_cast<double>(n) / NBTV_DUPLEX_VOICE_RATE));
            iq[2 * n + 1] = static_cast<float>(0.7 * std::sin(2.0 * kPi * 1500.0 * static_cast<double>(n) / NBTV_DUPLEX_VOICE_RATE));
        }
        nbtv_duplex_tx_push_voice(voice, iq.data(), static_cast<int>(voice_count));
        CHECK_EQ(nbtv_duplex_tx_pending_picture(voice), 0);
        CHECK(std::abs(nbtv_duplex_tx_pending_voice(voice) - static_cast<int>(air.size())) <= 6);
        std::vector<float> voice_air(air.size());
        nbtv_duplex_tx_read(voice, voice_air.data(), static_cast<int>(voice_air.size()));
        nbtv_duplex_tx_destroy(voice);
        float peak = 0.0f;
        for (std::size_t i = 0; i < air.size(); ++i) {
            air[i] += voice_air[i];
            peak = std::max(peak, std::fabs(air[i]));
        }
        CHECK(peak < 1.0f && peak > 0.4f);

        // 接收：打開了的接收機收得到三幀；沒打開的收不到任何東西
        nbtv_rx* rx = nbtv_rx_create(rate);
        nbtv_rx* plain = nbtv_rx_create(rate);
        nbtv_rx_set_model(rx, model);
        nbtv_rx_set_model(plain, model);
        CHECK_EQ(nbtv_rx_set_duplex(rx, layout), 0);
        std::vector<nbtv_rx_frame> frames;
        int plain_frames = 0;
        for (std::size_t pos = 0; pos < air.size(); pos += 960) {
            const int n = static_cast<int>(std::min<std::size_t>(960, air.size() - pos));
            nbtv_rx_push(rx, air.data() + pos, n);
            nbtv_rx_push(plain, air.data() + pos, n);
            nbtv_rx_frame f;
            while (nbtv_rx_poll_frame(rx, &f)) frames.push_back(f);
            while (nbtv_rx_poll_frame(plain, &f)) ++plain_frames;
        }
        CHECK_EQ(static_cast<int>(frames.size()), 3);
        CHECK_EQ(plain_frames, 0);
        double psnr = 0.0;
        for (std::size_t i = 0; i < frames.size(); ++i) {
            const nbtv_rx_frame& f = frames[i];
            CHECK(f.decoded == 1 && f.header_ok == 1 && f.mode_id == mode_id && f.sequence == static_cast<int>(i));
            CHECK(std::strcmp(f.callsign, "N0CALL") == 0);
            const std::vector<std::uint8_t> got(f.rgb, f.rgb + rgb.size());
            psnr += test_images::psnr(got, rgb) / static_cast<double>(frames.size());
        }
        CHECK(psnr > min_psnr);
        // 重設之後再收一次也一樣；關掉之後就收不到這種訊號
        nbtv_rx_reset(rx);
        nbtv_rx_push(rx, air.data(), static_cast<int>(air.size()));
        int again = 0;
        nbtv_rx_frame f;
        while (nbtv_rx_poll_frame(rx, &f)) again += f.decoded;
        CHECK_EQ(again, 3);
        CHECK_EQ(nbtv_rx_set_duplex(rx, NBTV_DUPLEX_OFF), 0);
        nbtv_rx_push(rx, air.data(), static_cast<int>(air.size()));
        CHECK_EQ(nbtv_rx_poll_frame(rx, &f), 0);
        nbtv_rx_destroy(rx);
        nbtv_rx_destroy(plain);

        // 語音那一路：只開語音的分離器，單音回到 1500 Hz、大小和空中的份量相當；畫面那一路沒有東西
        nbtv_duplex_rx* split = nbtv_duplex_rx_create(layout);
        nbtv_duplex_rx_enable(split, 0, 1);
        nbtv_duplex_rx_push(split, air.data(), static_cast<int>(air.size()));
        CHECK_EQ(nbtv_duplex_rx_available_picture(split), 0);
        const int got_voice = nbtv_duplex_rx_available_voice(split);
        CHECK(std::abs(got_voice - static_cast<int>(air.size() / 6)) <= 2);
        std::vector<float> back(2 * static_cast<std::size_t>(got_voice));
        CHECK_EQ(nbtv_duplex_rx_read_voice(split, back.data(), got_voice), got_voice);
        CHECK_EQ(nbtv_duplex_rx_available_voice(split), 0);
        nbtv_duplex_rx_destroy(split);
        double tone_re = 0.0, tone_im = 0.0, total = 0.0;
        const std::size_t from = static_cast<std::size_t>(got_voice) / 4, to = 3 * static_cast<std::size_t>(got_voice) / 4;
        for (std::size_t n = from; n < to; ++n) {
            const double angle = -2.0 * kPi * 1500.0 * static_cast<double>(n) / NBTV_DUPLEX_VOICE_RATE;
            const double re = back[2 * n], im = back[2 * n + 1];
            tone_re += re * std::cos(angle) - im * std::sin(angle);
            tone_im += re * std::sin(angle) + im * std::cos(angle);
            total += re * re + im * im;
        }
        const double span = static_cast<double>(to - from);
        const double tone = (tone_re * tone_re + tone_im * tone_im) / (span * span), all = total / span;
        CHECK(tone > 0.01 && tone > 0.999 * all * 0.98);  // 幾乎全部的功率都在那個單音上（畫面漏過來的很少）
        std::printf("  C API 語音＋畫面（%s、模式 %d）：%zu 幀，PSNR %.1f dB；每幀 %d 個取樣（平常 %d）、尾巴 %d 個、合成後峰值 %.2f；"
                    "語音那一路單音以外的功率 %.1f dB\n",
                    layout == NBTV_DUPLEX_NARROW ? "窄版面" : "標準版面", mode_id, frames.size(), psnr, counts.empty() ? 0 : counts[0], plain_samples, tail_n,
                    static_cast<double>(peak), 10.0 * std::log10(std::max(all - tone, 1e-12) / all));
        nbtv_tx_destroy(tx);
    }
    nbtv_model_destroy(model);
}

// 語音疊在畫面上（NBTV_DUPLEX_OVERLAY），即時用的那一種接法：發射機給的是畫面那一半（沒有放慢、沒有搬，只是照比例調小），
// 語音那一半另外做、播放時相加；平常的接收機直接收。語音用一個幾乎等幅的替身（RADE V1 的訊號就是幾乎等幅的）。
void test_overlay(int layout, int mode_id, const char* weights, double min_psnr) {
    const bool v2 = layout == NBTV_DUPLEX_OVERLAY_V2;
    CHECK_EQ(nbtv_duplex_voice_codec(layout), v2 ? 2 : 1);
    CHECK_EQ(nbtv_duplex_voice_codec(NBTV_DUPLEX_STANDARD), 2);
    CHECK_EQ(nbtv_duplex_voice_codec(NBTV_DUPLEX_NARROW), 2);
    CHECK_EQ(nbtv_duplex_voice_codec(NBTV_DUPLEX_OFF), 0);
    CHECK_EQ(nbtv_duplex_voice_codec(4), 0);
    CHECK_NEAR(nbtv_duplex_slow_factor(layout), 1.0, 0.0);
    CHECK_NEAR(nbtv_duplex_picture_low_hz(layout), 352.0, 1e-9);
    CHECK_NEAR(nbtv_duplex_picture_high_hz(layout), 2648.0, 1e-9);
    CHECK_NEAR(nbtv_duplex_picture_low_hz(NBTV_DUPLEX_STANDARD), 1335.0, 1e-9);
    CHECK_NEAR(nbtv_duplex_voice_low_hz(layout), v2 ? 1031.25 : 727.5, 1e-9);
    CHECK_NEAR(nbtv_duplex_voice_high_hz(layout), v2 ? 1906.25 : 2227.5, 1e-9);
    CHECK_NEAR(nbtv_duplex_band_shift_hz(layout), 0.0, 0.0);
    {
        nbtv_tx* slow = nbtv_tx_create(12000);
        nbtv_rx* slow_rx = nbtv_rx_create(12000);
        CHECK_EQ(nbtv_tx_set_duplex(slow, layout, 0.0f), -1);  // 發射要 48 kHz 的：語音那一半是 48 kHz 的
        CHECK_EQ(nbtv_rx_set_duplex(slow_rx, layout), 0);      // 接收等於關掉（畫面沒有動過），不限取樣率
        nbtv_tx_destroy(slow);
        nbtv_rx_destroy(slow_rx);
    }

    nbtv_mode_info mode{};
    CHECK_EQ(nbtv_mode_by_id(mode_id, &mode), 0);
    const std::vector<std::uint8_t> rgb = test_images::load("coffee", mode.image_width, mode.image_height);
    nbtv_model* model = load_model(weights);
    if (model == nullptr) return;
    const int rate = NBTV_DUPLEX_RATE;

    // 三幀：一次照平常送，一次打開疊加。每幀的取樣數一樣（沒有放慢），只是小了一點
    auto transmit = [&](bool overlay, float voice_gain_db, int* tail_samples) {
        nbtv_tx* tx = nbtv_tx_create(rate);
        nbtv_tx_set_mode(tx, mode_id);
        nbtv_tx_set_callsign(tx, "N0CALL");
        nbtv_tx_set_model(tx, model);
        const int plain_samples = nbtv_tx_frame_samples(tx);
        if (overlay) CHECK_EQ(nbtv_tx_set_duplex(tx, layout, voice_gain_db), 0);
        const int capacity = nbtv_tx_frame_samples(tx);
        CHECK(capacity >= plain_samples && capacity <= plain_samples + 16);
        std::vector<float> air(static_cast<std::size_t>(rate / 4), 0.0f), frame(static_cast<std::size_t>(capacity));
        for (int i = 0; i < 4; ++i) {
            const int n = nbtv_tx_encode_image(tx, rgb.data(), frame.data(), capacity, nullptr, nullptr);
            CHECK_EQ(n, plain_samples);
            if (i == 3) {  // 第四幀編了又取消
                CHECK_EQ(nbtv_tx_discard_last(tx), 0);
                break;
            }
            air.insert(air.end(), frame.begin(), frame.begin() + n);
        }
        std::vector<float> tail(static_cast<std::size_t>(nbtv_tx_tail_samples(tx)));
        const int tail_n = nbtv_tx_finish(tx, tail.data(), static_cast<int>(tail.size()));
        CHECK(tail_n > 0 && tail_n <= static_cast<int>(tail.size()));
        if (tail_samples != nullptr) *tail_samples = tail_n;
        air.insert(air.end(), tail.begin(), tail.begin() + tail_n);
        air.resize(static_cast<std::size_t>(rate / 4) + 3 * static_cast<std::size_t>(plain_samples) + static_cast<std::size_t>(rate / 2), 0.0f);
        nbtv_tx_destroy(tx);
        return air;
    };
    auto power = [&](const std::vector<float>& x) {
        double sum = 0.0;
        const std::size_t from = static_cast<std::size_t>(rate / 2), to = x.size() - static_cast<std::size_t>(rate);
        for (std::size_t i = from; i < to; ++i) sum += static_cast<double>(x[i]) * x[i];
        return sum / static_cast<double>(to - from);
    };
    int tail_n = 0;
    const std::vector<float> plain_air = transmit(false, 0.0f, nullptr);
    std::vector<float> air = transmit(true, 0.0f, &tail_n);
    const double picture_share_db = 10.0 * std::log10(power(air) / power(plain_air));
    CHECK(picture_share_db < -2.0 && picture_share_db > -6.0);  // 留給語音的份：峰值兩個相加也不超過滿刻度
    // 語音調小，畫面就大一點
    CHECK(power(transmit(true, -12.0f, nullptr)) > 1.3 * power(air));

    // 語音那一半：只推語音的另一個物件。用頻帶中間的單音，避開畫面正中央的載波，大小對應到各版 RADE 的均方根
    nbtv_duplex_tx* voice = nbtv_duplex_tx_create(layout);
    CHECK(voice != nullptr);
    const double tone_hz = v2 ? 1437.5 : 1477.5, tone_size = v2 ? 0.696 : 0.911;
    const std::size_t voice_count = air.size() / 6;
    std::vector<float> iq(2 * voice_count);
    for (std::size_t n = 0; n < voice_count; ++n) {
        iq[2 * n] = static_cast<float>(tone_size * std::cos(2.0 * kPi * tone_hz * static_cast<double>(n) / NBTV_DUPLEX_VOICE_RATE));
        iq[2 * n + 1] = static_cast<float>(tone_size * std::sin(2.0 * kPi * tone_hz * static_cast<double>(n) / NBTV_DUPLEX_VOICE_RATE));
    }
    nbtv_duplex_tx_push_voice(voice, iq.data(), static_cast<int>(voice_count));
    CHECK_EQ(nbtv_duplex_tx_pending_picture(voice), 0);
    CHECK(std::abs(nbtv_duplex_tx_pending_voice(voice) - static_cast<int>(air.size())) <= 6);
    std::vector<float> voice_air(air.size());
    nbtv_duplex_tx_read(voice, voice_air.data(), static_cast<int>(voice_air.size()));
    nbtv_duplex_tx_destroy(voice);
    // 兩邊功率相同（預設）
    CHECK_NEAR(10.0 * std::log10(power(voice_air) / power(air)), 0.0, 0.5);
    const std::vector<float> picture_half = air;
    float peak = 0.0f;
    for (std::size_t i = 0; i < air.size(); ++i) {
        air[i] += voice_air[i];
        peak = std::max(peak, std::fabs(air[i]));
    }
    CHECK(peak < 1.0f && peak > 0.4f);

    // 接收：平常的接收機就收得到；「打開疊加」的接收機和它完全一樣（給這個版面等於關掉）
    auto receive = [&](const std::vector<float>& audio, bool set_overlay) {
        nbtv_rx* rx = nbtv_rx_create(rate);
        nbtv_rx_set_model(rx, model);
        if (set_overlay) CHECK_EQ(nbtv_rx_set_duplex(rx, layout), 0);
        std::vector<nbtv_rx_frame> frames;
        for (std::size_t pos = 0; pos < audio.size(); pos += 960) {
            nbtv_rx_push(rx, audio.data() + pos, static_cast<int>(std::min<std::size_t>(960, audio.size() - pos)));
            nbtv_rx_frame f;
            while (nbtv_rx_poll_frame(rx, &f)) frames.push_back(f);
        }
        nbtv_rx_destroy(rx);
        return frames;
    };
    // 只有畫面那一半：和平常送的一樣好
    const std::vector<nbtv_rx_frame> alone = receive(picture_half, false);
    CHECK_EQ(static_cast<int>(alone.size()), 3);
    double psnr = 0.0;
    for (std::size_t i = 0; i < alone.size(); ++i) {
        const nbtv_rx_frame& f = alone[i];
        CHECK(f.decoded == 1 && f.header_ok == 1 && f.mode_id == mode_id && f.sequence == static_cast<int>(i));
        CHECK(std::strcmp(f.callsign, "N0CALL") == 0);
        psnr += test_images::psnr(std::vector<std::uint8_t>(f.rgb, f.rgb + rgb.size()), rgb) / static_cast<double>(alone.size());
    }
    CHECK(psnr > min_psnr);
    // 加上語音的替身（一個和畫面一樣強的單音，壓在頻帶正中間）：三幀都還在
    const std::vector<nbtv_rx_frame> plain_frames = receive(air, false), overlay_frames = receive(air, true);
    CHECK_EQ(static_cast<int>(plain_frames.size()), 3);
    CHECK_EQ(plain_frames.size(), overlay_frames.size());
    int pictures = 0;
    for (std::size_t i = 0; i < std::min(plain_frames.size(), overlay_frames.size()); ++i) {
        pictures += plain_frames[i].decoded;
        CHECK_EQ(plain_frames[i].decoded, overlay_frames[i].decoded);
        CHECK(std::memcmp(plain_frames[i].rgb, overlay_frames[i].rgb, rgb.size()) == 0);
    }
    CHECK_EQ(pictures, 3);

    // 語音那一路：整段音訊的解析訊號，單音原樣回來（大小和它在空中的份量相當），畫面也還在裡面
    nbtv_duplex_rx* split = nbtv_duplex_rx_create(layout);
    nbtv_duplex_rx_enable(split, 0, 1);
    nbtv_duplex_rx_push(split, air.data(), static_cast<int>(air.size()));
    CHECK_EQ(nbtv_duplex_rx_available_picture(split), 0);
    const int got_voice = nbtv_duplex_rx_available_voice(split);
    CHECK(std::abs(got_voice - static_cast<int>(air.size() / 6)) <= 2);
    std::vector<float> back(2 * static_cast<std::size_t>(got_voice));
    CHECK_EQ(nbtv_duplex_rx_read_voice(split, back.data(), got_voice), got_voice);
    nbtv_duplex_rx_destroy(split);
    double tone_re = 0.0, tone_im = 0.0;
    const std::size_t from = static_cast<std::size_t>(got_voice) / 4, to = 3 * static_cast<std::size_t>(got_voice) / 4;
    for (std::size_t n = from; n < to; ++n) {
        const double angle = -2.0 * kPi * tone_hz * static_cast<double>(n) / NBTV_DUPLEX_VOICE_RATE;
        const double re = back[2 * n], im = back[2 * n + 1];
        tone_re += re * std::cos(angle) - im * std::sin(angle);
        tone_im += re * std::sin(angle) + im * std::cos(angle);
    }
    const double span = static_cast<double>(to - from);
    const double tone = (tone_re * tone_re + tone_im * tone_im) / (span * span);
    CHECK_NEAR(10.0 * std::log10(tone / (2.0 * power(voice_air))), 0.0, 0.3);  // 解析訊號的功率是實數訊號的兩倍
    std::printf("  C API 疊加（模式 %d）：畫面那一半 %zu 幀、PSNR %.1f dB，比平常送小 %.1f dB、尾巴 %d 個取樣；加上一樣強的語音替身：%d 張畫面、"
                "合成後峰值 %.2f\n",
                mode_id, alone.size(), psnr, -picture_share_db, tail_n, pictures, static_cast<double>(peak));
    nbtv_model_destroy(model);
}

nbtv_merge* load_merge(const char* name) {
    const std::vector<std::uint8_t> file = read_weights(name);
    if (file.empty()) return nullptr;
    nbtv_merge* merge = nbtv_merge_load(file.data(), file.size());
    CHECK(merge != nullptr);
    return merge;
}

void test_dual_generation_rx() {
    // 新舊模型過渡期：單一接收機同時註冊舊版與 Clean-Room 新版模型（含合併權重與 HQ 單組），
    // 應依標頭的 model_tag 自動切換對應權重解碼，互不干擾。
    const int rate = 48000;
    nbtv_model* m14_old = load_model("261123-4");
    nbtv_model* m14_new = load_model("261226-25");
    nbtv_merge* g14_old = load_merge("261124-7");
    nbtv_merge* g14_new = load_merge("261226-26");
    nbtv_model* m8_old = load_model("261201-1");
    nbtv_model* m8_new = load_model("261226-3");
    nbtv_model* m8s_old = load_model("261202-1");
    nbtv_model* m8s_new = load_model("261226-21");
    if (!m14_old || !m14_new || !g14_old || !g14_new || !m8_old || !m8_new || !m8s_old || !m8s_new) return;

    nbtv_rx* rx = nbtv_rx_create(rate);
    nbtv_rx_set_model(rx, m14_new);
    nbtv_rx_set_model(rx, m14_old);
    nbtv_rx_set_merge(rx, g14_new);
    nbtv_rx_set_merge(rx, g14_old);
    nbtv_rx_set_merging(rx, 1);
    nbtv_rx_set_model(rx, m8_new);
    nbtv_rx_set_model(rx, m8_old);
    nbtv_rx_set_model(rx, m8s_new);
    nbtv_rx_set_model(rx, m8s_old);

    auto run_one = [&](int mode_id, nbtv_model* tx_model, int hq_groups, const char* pic_name, double min_psnr) {
        nbtv_mode_info mi{};
        CHECK_EQ(nbtv_mode_by_id(mode_id, &mi), 0);
        const auto rgb = test_images::load(pic_name, mi.image_width, mi.image_height);
        nbtv_tx* tx = nbtv_tx_create(rate);
        nbtv_tx_set_callsign(tx, "BX4ACP");
        nbtv_tx_set_model(tx, tx_model);
        CHECK_EQ(nbtv_tx_set_mode(tx, mode_id), 0);
        if (hq_groups > 0) CHECK_EQ(nbtv_tx_set_picture_groups(tx, mode_id, hq_groups), 0);
        const int cap = nbtv_tx_frame_samples(tx);
        std::vector<float> buf(static_cast<std::size_t>(cap));
        nbtv_tx_frame_info info{};
        const int written = nbtv_tx_encode_image(tx, rgb.data(), buf.data(), cap, nullptr, &info);
        CHECK(written > 0);
        buf.resize(static_cast<std::size_t>(written));
        std::vector<float> tail(static_cast<std::size_t>(nbtv_tx_tail_samples(tx)));
        const int nt = nbtv_tx_finish(tx, tail.data(), static_cast<int>(tail.size()));
        if (nt > 0) buf.insert(buf.end(), tail.begin(), tail.begin() + nt);
        buf.insert(buf.begin(), 12000, 0.0f);
        buf.resize(buf.size() + 24000, 0.0f);
        nbtv_tx_destroy(tx);

        nbtv_rx_reset(rx);
        std::uint32_t last_id = 0;
        double best_psnr = 0.0;
        auto drain = [&] {
            nbtv_rx_frame f{};
            while (nbtv_rx_poll_frame(rx, &f)) {
                if (!f.decoded) continue;
                CHECK_EQ(f.mode_id, mode_id);
                last_id = f.decoded_model_id;
                best_psnr = std::max(best_psnr, test_images::psnr(std::vector<std::uint8_t>(f.rgb, f.rgb + rgb.size()), rgb));
            }
        };
        for (std::size_t i = 0; i < buf.size(); i += 1920) {
            nbtv_rx_push(rx, buf.data() + i, static_cast<int>(std::min<std::size_t>(1920, buf.size() - i)));
            drain();
        }
        nbtv_rx_finish(rx);
        drain();
        CHECK_EQ(last_id, nbtv_model_id(tx_model));
        CHECK(best_psnr >= min_psnr);
    };

    run_one(14, m14_old, 0, "rocket", 22.0);
    run_one(14, m14_new, 0, "rocket", 22.0);
    run_one(8, m8_old, 2, "coffee", 25.0);
    run_one(8, m8_new, 2, "coffee", 25.0);
    run_one(8, m8s_old, 1, "coffee", 22.0);
    run_one(8, m8s_new, 1, "coffee", 22.0);

    // 極低訊雜比（-3.5 dB 與 -5.0 dB，標頭 CRC 大量失敗）：
    // 即使舊版模型為預設且無有效標頭，接收機仍應透過咬尾迴旋碼 model_tag 最大概似辨識正確模型世代（含最小漢明距=2 的模式 13）。
    nbtv_model* m13_old = load_model("261122-4");
    nbtv_model* m13_new = load_model("261226-14");
    nbtv_merge* g13_old = load_merge("261124-9");
    nbtv_merge* g13_new = load_merge("261226-15");
    if (m13_old && m13_new && g13_old && g13_new) {
        nbtv_rx_set_model(rx, m13_new);
        nbtv_rx_set_model(rx, m13_old);
        nbtv_rx_set_merge(rx, g13_new);
        nbtv_rx_set_merge(rx, g13_old);
    }

    auto run_low_snr = [&](int mode_id, nbtv_model* tx_model, double snr_db, std::uint64_t seed, int min_decoded) {
        nbtv_mode_info mi{};
        CHECK_EQ(nbtv_mode_by_id(mode_id, &mi), 0);
        const auto rgb = test_images::load("rocket", mi.image_width, mi.image_height);
        nbtv_tx* tx = nbtv_tx_create(rate);
        nbtv_tx_set_callsign(tx, "BX4ACP");
        nbtv_tx_set_model(tx, tx_model);
        CHECK_EQ(nbtv_tx_set_mode(tx, mode_id), 0);
        const int cap = nbtv_tx_frame_samples(tx);
        std::vector<float> frame(static_cast<std::size_t>(cap)), signal;
        constexpr int kFrames = 6;
        for (int i = 0; i < kFrames; ++i) {
            const int written = nbtv_tx_encode_image(tx, rgb.data(), frame.data(), cap, nullptr, nullptr);
            CHECK_EQ(written, cap);
            signal.insert(signal.end(), frame.begin(), frame.end());
        }
        std::vector<float> tail(static_cast<std::size_t>(nbtv_tx_tail_samples(tx)));
        const int nt = nbtv_tx_finish(tx, tail.data(), static_cast<int>(tail.size()));
        if (nt > 0) signal.insert(signal.end(), tail.begin(), tail.begin() + nt);
        nbtv_tx_destroy(tx);

        double power = 0.0;
        for (float v : signal) power += static_cast<double>(v) * v;
        power /= static_cast<double>(signal.size());
        const double sigma = std::sqrt(power / std::pow(10.0, snr_db / 10.0) * (rate / 2.0) / 3000.0);
        std::vector<float> audio(static_cast<std::size_t>(rate / 4), 0.0f);
        audio.insert(audio.end(), signal.begin(), signal.end());
        audio.insert(audio.end(), static_cast<std::size_t>(rate / 2), 0.0f);
        std::uint64_t state = seed;
        const auto uniform = [&state] {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            return (static_cast<double>(state >> 11) + 0.5) / 9007199254740992.0;
        };
        for (float& v : audio) {
            const double u1 = uniform();
            const double u2 = uniform();
            v += static_cast<float>(sigma * std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * kPi * u2));
        }

        nbtv_rx_reset(rx);
        int decoded = 0, matched = 0, no_header = 0;
        double best_psnr = 0.0;
        auto drain = [&] {
            nbtv_rx_frame f{};
            while (nbtv_rx_poll_frame(rx, &f)) {
                if (!f.decoded) continue;
                ++decoded;
                if (!f.header_ok) ++no_header;
                if (f.decoded_model_id == nbtv_model_id(tx_model)) ++matched;
                best_psnr = std::max(best_psnr, test_images::psnr(std::vector<std::uint8_t>(f.rgb, f.rgb + rgb.size()), rgb));
            }
        };
        for (std::size_t i = 0; i < audio.size(); i += 960) {
            nbtv_rx_push(rx, audio.data() + i, static_cast<int>(std::min<std::size_t>(960, audio.size() - i)));
            drain();
        }
        nbtv_rx_finish(rx);
        drain();
        std::printf("  雙代低訊雜比辨識（模式 %d，模型 %08X，%.1f dB）：解出 %d 幀（無標頭 %d 幀）、辨識正確 %d/%d、最佳 PSNR %.1f dB\n",
                    mode_id, nbtv_model_id(tx_model), snr_db, decoded, no_header, matched, decoded, best_psnr);
        CHECK(decoded >= min_decoded);
        CHECK(no_header >= 1);
        CHECK_EQ(matched, decoded);
        CHECK(best_psnr >= 17.0);
    };

    run_low_snr(14, m14_new, -3.5, 0xA1B2C3D4E5F60718ull, 4);
    run_low_snr(14, m14_old, -3.5, 0x1827364554637281ull, 4);
    run_low_snr(14, m14_new, -5.0, 0xCAFEBABE12345678ull, 1);
    if (m13_old && m13_new && g13_old && g13_new) {
        run_low_snr(13, m13_new, -3.5, 0x1122334455667788ull, 4);
        run_low_snr(13, m13_old, -3.5, 0x8877665544332211ull, 4);
    }

    // 單組 HQ（例如模式 8s / 10s）先以一張有效標頭鎖定後，後續幀若掉入 -3.5 dB 衰落導致標頭 CRC 失敗，
    // 仍應以已鎖定的單組權重獨立解出畫面（reception_id = 0、hq_groups = 1、hq_received = 1），不覆寫前一張圖。
    {
        nbtv_mode_info mi{};
        CHECK_EQ(nbtv_mode_by_id(8, &mi), 0);
        const auto anchor_rgb = test_images::load("coffee", mi.image_width, mi.image_height);
        const auto faded_rgb = test_images::load("rocket", mi.image_width, mi.image_height);
        nbtv_tx* tx = nbtv_tx_create(rate);
        nbtv_tx_set_callsign(tx, "BX4ACP");
        nbtv_tx_set_model(tx, m8s_new);
        CHECK_EQ(nbtv_tx_set_mode(tx, 8), 0);
        CHECK_EQ(nbtv_tx_set_picture_groups(tx, 8, 1), 0);
        const int cap = nbtv_tx_frame_samples(tx);
        std::vector<float> f0(static_cast<std::size_t>(cap)), faded;
        CHECK_EQ(nbtv_tx_encode_image(tx, anchor_rgb.data(), f0.data(), cap, nullptr, nullptr), cap);
        for (int i = 0; i < 3; ++i) {
            std::vector<float> fi(static_cast<std::size_t>(cap));
            CHECK_EQ(nbtv_tx_encode_image(tx, faded_rgb.data(), fi.data(), cap, nullptr, nullptr), cap);
            faded.insert(faded.end(), fi.begin(), fi.end());
        }
        std::vector<float> tail(static_cast<std::size_t>(nbtv_tx_tail_samples(tx)));
        const int nt = nbtv_tx_finish(tx, tail.data(), static_cast<int>(tail.size()));
        if (nt > 0) faded.insert(faded.end(), tail.begin(), tail.begin() + nt);
        nbtv_tx_destroy(tx);

        double power = 0.0;
        for (float v : f0) power += static_cast<double>(v) * v;
        power /= static_cast<double>(f0.size());
        const double sigma_hi = std::sqrt(power / std::pow(10.0, 10.0 / 10.0) * (rate / 2.0) / 3000.0);
        const double sigma_lo = std::sqrt(power / std::pow(10.0, -3.5 / 10.0) * (rate / 2.0) / 3000.0);
        std::uint64_t state = 0x20261226084440ull;
        const auto gauss = [&state] {
            auto uniform = [&state] {
                state ^= state << 13;
                state ^= state >> 7;
                state ^= state << 17;
                return (static_cast<double>(state >> 11) + 0.5) / 9007199254740992.0;
            };
            return std::sqrt(-2.0 * std::log(uniform())) * std::cos(2.0 * kPi * uniform());
        };
        std::vector<float> audio(static_cast<std::size_t>(rate / 4), 0.0f);
        for (float& v : audio) v += static_cast<float>(sigma_hi * gauss());
        for (float v : f0) audio.push_back(v + static_cast<float>(sigma_hi * gauss()));
        for (float v : faded) audio.push_back(v + static_cast<float>(sigma_lo * gauss()));
        for (int i = 0; i < rate / 2; ++i) audio.push_back(static_cast<float>(sigma_lo * gauss()));

        nbtv_rx_reset(rx);
        int total_dec = 0, headerless_dec = 0;
        auto drain = [&] {
            nbtv_rx_frame f{};
            nbtv_hq_picture_id hq_id{};
            while (nbtv_rx_poll_frame_with_hq_id(rx, &f, &hq_id)) {
                if (!f.decoded) continue;
                ++total_dec;
                CHECK_EQ(f.mode_id, 8);
                CHECK_EQ(f.hq_groups, 1);
                CHECK_EQ(f.hq_received, 1);
                CHECK_EQ(f.decoded_model_id, nbtv_model_id(m8s_new));
                if (!f.header_ok) {
                    ++headerless_dec;
                    CHECK_EQ(hq_id.reception_id, 0u);
                    CHECK_EQ(hq_id.picture_number, -1);
                } else {
                    CHECK(hq_id.reception_id != 0u);
                }
            }
        };
        for (std::size_t i = 0; i < audio.size(); i += 960) {
            nbtv_rx_push(rx, audio.data() + i, static_cast<int>(std::min<std::size_t>(960, audio.size() - i)));
            drain();
        }
        nbtv_rx_finish(rx);
        drain();
        std::printf("  單組 HQ 已鎖定無標頭續解（模式 8s，261226-21，10 dB → -3.5 dB）：共解出 %d/4 張（無標頭續解 %d 張）\n",
                    total_dec, headerless_dec);
        CHECK_EQ(total_dec, 4);
        CHECK(headerless_dec >= 2);
    }

    // 單組 HQ 首幀未鎖定軟標頭解圖與多組第 0 組邊界保護：
    // (1) 全新重設的接收機（同時載入雙代多組與單組權重）直接收到全程 -3.2 dB 的模式 8s 發射，即使第 0 幀標頭 CRC 失敗，
    //     亦應透過 16 位元單組／多組軟標頭概似比直接鎖定並解出首張 261226-21 單組畫面；
    // (2) 反之若收到的是多組模式 8（261226-3），第 0 組因 -3.2 dB 衰落無標頭、第 1 組 +10 dB 有標頭，
    //     第 0 組絕不可誤判為單組出圖，且仍應經 before_anchor_ 與第 1 組正常合併為 2/2 組高畫質圖。
    {
        nbtv_mode_info mi{};
        CHECK_EQ(nbtv_mode_by_id(8, &mi), 0);
        const auto single_rgb = test_images::load("rocket", mi.image_width, mi.image_height);
        nbtv_tx* tx = nbtv_tx_create(rate);
        nbtv_tx_set_callsign(tx, "BX4ACP");
        nbtv_tx_set_model(tx, m8s_new);
        CHECK_EQ(nbtv_tx_set_mode(tx, 8), 0);
        CHECK_EQ(nbtv_tx_set_picture_groups(tx, 8, 1), 0);
        const int single_cap = nbtv_tx_frame_samples(tx);
        std::vector<float> single_stream;
        for (int i = 0; i < 3; ++i) {
            std::vector<float> fi(static_cast<std::size_t>(single_cap));
            CHECK_EQ(nbtv_tx_encode_image(tx, single_rgb.data(), fi.data(), single_cap, nullptr, nullptr), single_cap);
            single_stream.insert(single_stream.end(), fi.begin(), fi.end());
        }
        {
            std::vector<float> tail(static_cast<std::size_t>(nbtv_tx_tail_samples(tx)));
            const int nt = nbtv_tx_finish(tx, tail.data(), static_cast<int>(tail.size()));
            if (nt > 0) single_stream.insert(single_stream.end(), tail.begin(), tail.begin() + nt);
        }
        nbtv_tx_destroy(tx);

        double p_single = 0.0;
        for (float v : single_stream) p_single += static_cast<double>(v) * v;
        p_single /= static_cast<double>(single_stream.size());
        const double sigma_single = std::sqrt(p_single / std::pow(10.0, -3.2 / 10.0) * (rate / 2.0) / 3000.0);
        std::uint64_t rng_s = 0x20261227071110ull;
        const auto gauss_s = [&rng_s] {
            auto uniform = [&rng_s] {
                rng_s ^= rng_s << 13;
                rng_s ^= rng_s >> 7;
                rng_s ^= rng_s << 17;
                return (static_cast<double>(rng_s >> 11) + 0.5) / 9007199254740992.0;
            };
            return std::sqrt(-2.0 * std::log(uniform())) * std::cos(2.0 * kPi * uniform());
        };
        std::vector<float> single_audio(static_cast<std::size_t>(rate / 4), 0.0f);
        single_audio.insert(single_audio.end(), single_stream.begin(), single_stream.end());
        single_audio.insert(single_audio.end(), static_cast<std::size_t>(rate / 2), 0.0f);
        for (float& v : single_audio) v += static_cast<float>(sigma_single * gauss_s());

        nbtv_rx_reset(rx);
        int unanchored_dec = 0;
        bool saw_first = false, first_headerless = false;
        auto drain_single = [&] {
            nbtv_rx_frame f{};
            nbtv_hq_picture_id hq_id{};
            while (nbtv_rx_poll_frame_with_hq_id(rx, &f, &hq_id)) {
                if (!f.decoded) continue;
                if (!saw_first) {
                    saw_first = true;
                    first_headerless = (f.header_ok == 0);
                }
                ++unanchored_dec;
                CHECK_EQ(f.mode_id, 8);
                CHECK_EQ(f.hq_groups, 1);
                CHECK_EQ(f.hq_received, 1);
                CHECK_EQ(f.decoded_model_id, nbtv_model_id(m8s_new));
                if (!f.header_ok) CHECK_EQ(hq_id.reception_id, 0u);
            }
        };
        for (std::size_t i = 0; i < single_audio.size(); i += 960) {
            nbtv_rx_push(rx, single_audio.data() + i, static_cast<int>(std::min<std::size_t>(960, single_audio.size() - i)));
            drain_single();
        }
        nbtv_rx_finish(rx);
        drain_single();
        std::printf("  單組 HQ 首幀未鎖定軟標頭解圖（模式 8s，261226-21，-3.2 dB）：解出 %d/3 張（首幀無標頭=%d）\n",
                    unanchored_dec, first_headerless ? 1 : 0);
        CHECK_EQ(unanchored_dec, 3);
        CHECK(first_headerless);

        // 對照：多組模式 8（261226-3）第 0 組標頭呼號段受損致 CRC 失敗、第 1 組標頭完好，不可誤出單組圖，且應經 before_anchor_ 合併為 2/2 組。
        const auto multi_rgb = test_images::load("coffee", mi.image_width, mi.image_height);
        nbtv_tx* mtx = nbtv_tx_create(rate);
        nbtv_tx_set_callsign(mtx, "BX4ACP");
        nbtv_tx_set_model(mtx, m8_new);
        CHECK_EQ(nbtv_tx_set_mode(mtx, 8), 0);
        CHECK_EQ(nbtv_tx_set_picture_groups(mtx, 8, 2), 0);
        const int multi_cap = nbtv_tx_frame_samples(mtx);
        std::vector<float> multi_dummy(static_cast<std::size_t>(multi_cap));
        std::vector<float> multi_vals(static_cast<std::size_t>(mi.learned_values));
        CHECK_EQ(nbtv_tx_encode_image(mtx, multi_rgb.data(), multi_dummy.data(), multi_cap, nullptr, nullptr), multi_cap);
        CHECK_EQ(nbtv_tx_last_values(mtx, multi_vals.data(), mi.learned_values), mi.learned_values);
        nbtv_tx_destroy(mtx);

        const auto& mode8 = nbtv::kHq5sMode;
        const int gv = mode8.group_values();
        std::vector<float> multi_audio(4800, 0.0f);
        for (int group = 0; group < 2; ++group) {
            nbtv::FrameHeader h;
            h.format = nbtv::kHqFrameFormat;
            h.sequence = 0x10 + group;
            h.callsign = "BX4ACP";
            h.model_tag = static_cast<int>(nbtv_model_id(m8_new) & 0xFFu);
            auto cells = nbtv::learned_pack_group(mode8, h, std::span<const float>(multi_vals.data() + group * gv, static_cast<std::size_t>(gv)));
            if (group == 0) {
                const auto& order = nbtv::learned_cell_order(mode8);
                for (int i = 25; i < 35; ++i) {
                    cells[order[i]] *= -1.0f;
                    cells[order[i + nbtv::kHeaderCells / 2]] *= -1.0f;
                }
            }
            const auto samples = nbtv::ofdm_modulate(mode8, cells, nbtv::kDefaultPaprDb);
            multi_audio.insert(multi_audio.end(), samples.begin(), samples.end());
        }
        multi_audio.resize(multi_audio.size() + 12000, 0.0f);

        nbtv_rx* mrx = nbtv_rx_create(12000);
        nbtv_rx_set_model(mrx, m8_new);
        nbtv_rx_set_model(mrx, m8_old);
        nbtv_rx_set_model(mrx, m8s_new);
        nbtv_rx_set_model(mrx, m8s_old);
        int multi_dec = 0, false_single = 0, final_received = 0, headerless_g0 = 0;
        double merged_psnr = 0.0;
        auto drain_multi = [&] {
            nbtv_rx_frame f{};
            nbtv_hq_picture_id hq_id{};
            while (nbtv_rx_poll_frame_with_hq_id(mrx, &f, &hq_id)) {
                if (!f.decoded) {
                    if (f.mode_id == 8 && !f.header_ok) ++headerless_g0;
                    continue;
                }
                ++multi_dec;
                if (f.hq_groups == 1) ++false_single;
                CHECK_EQ(f.mode_id, 8);
                CHECK_EQ(f.hq_groups, 2);
                CHECK_EQ(f.decoded_model_id, nbtv_model_id(m8_new));
                CHECK(hq_id.reception_id != 0u);
                final_received = f.hq_received;
                merged_psnr = test_images::psnr(std::vector<std::uint8_t>(f.rgb, f.rgb + multi_rgb.size()), multi_rgb);
            }
        };
        for (std::size_t i = 0; i < multi_audio.size(); i += 480) {
            nbtv_rx_push(mrx, multi_audio.data() + i, static_cast<int>(std::min<std::size_t>(480, multi_audio.size() - i)));
            drain_multi();
        }
        nbtv_rx_finish(mrx);
        drain_multi();
        nbtv_rx_destroy(mrx);
        std::printf("  多組 HQ 第 0 組無標頭邊界對照（模式 8，261226-3）：無標頭首組 %d、解出 %d 次、誤判單組 %d 次、合併組數 %d/2、PSNR %.1f dB\n",
                    headerless_g0, multi_dec, false_single, final_received, merged_psnr);
        CHECK_EQ(headerless_g0, 1);
        CHECK_EQ(false_single, 0);
        CHECK_EQ(multi_dec, 1);
        CHECK_EQ(final_received, 2);
        CHECK(merged_psnr >= 24.0);
    }

    // 深衰落重捕獲首幀回溯補解：兩段各 2 幀的模式 14（-4.0 dB）中間隔 3 秒純雜訊深衰落，後接 5 秒純雜訊。
    // 每段重捕獲的首幀雖無有效標頭且前導分數處於 tentative 區間，經下一幀準時確認節拍與導頻連續後應回溯補解，且純雜訊段不可誤出圖。
    {
        const auto rgb = test_images::load("cat");
        nbtv_tx* tx = nbtv_tx_create(rate);
        nbtv_tx_set_callsign(tx, "BX4ACP");
        nbtv_tx_set_model(tx, m14_new);
        CHECK_EQ(nbtv_tx_set_mode(tx, 14), 0);
        const int cap = nbtv_tx_frame_samples(tx);
        auto make_burst = [&](int count) {
            std::vector<float> out, frm(static_cast<std::size_t>(cap));
            for (int i = 0; i < count; ++i) {
                CHECK_EQ(nbtv_tx_encode_image(tx, rgb.data(), frm.data(), cap, nullptr, nullptr), cap);
                out.insert(out.end(), frm.begin(), frm.end());
            }
            return out;
        };
        const auto b1 = make_burst(2);
        const auto b2 = make_burst(2);
        nbtv_tx_destroy(tx);

        double power = 0.0;
        for (float v : b1) power += static_cast<double>(v) * v;
        power /= static_cast<double>(b1.size());
        const double sigma = std::sqrt(power / std::pow(10.0, -4.0 / 10.0) * (rate / 2.0) / 3000.0);
        std::uint64_t state = 0x2026122614240ull;
        const auto gauss = [&state] {
            auto uniform = [&state] {
                state ^= state << 13;
                state ^= state >> 7;
                state ^= state << 17;
                return (static_cast<double>(state >> 11) + 0.5) / 9007199254740992.0;
            };
            return std::sqrt(-2.0 * std::log(uniform())) * std::cos(2.0 * kPi * uniform());
        };
        const int lead = rate;
        const int gap = 3 * rate;
        const int tail_noise = 5 * rate;
        std::vector<float> audio(static_cast<std::size_t>(lead), 0.0f);
        audio.insert(audio.end(), b1.begin(), b1.end());
        audio.insert(audio.end(), static_cast<std::size_t>(gap), 0.0f);
        audio.insert(audio.end(), b2.begin(), b2.end());
        audio.insert(audio.end(), static_cast<std::size_t>(tail_noise), 0.0f);
        for (float& v : audio) v += static_cast<float>(sigma * gauss());

        nbtv_rx_reset(rx);
        int decoded = 0, bogus = 0, matched = 0;
        auto drain = [&] {
            nbtv_rx_frame f{};
            while (nbtv_rx_poll_frame(rx, &f)) {
                if (!f.decoded) continue;
                const double p = test_images::psnr(std::vector<std::uint8_t>(f.rgb, f.rgb + rgb.size()), rgb);
                if (f.mode_id == 14 && p > 14.0) {
                    ++decoded;
                    if (f.decoded_model_id == nbtv_model_id(m14_new)) ++matched;
                } else {
                    ++bogus;
                }
            }
        };
        for (std::size_t i = 0; i < audio.size(); i += 960) {
            nbtv_rx_push(rx, audio.data() + i, static_cast<int>(std::min<std::size_t>(960, audio.size() - i)));
            drain();
        }
        nbtv_rx_finish(rx);
        drain();
        std::printf("  深衰落重捕獲首幀回溯補解（模式 14，261226-25，2×2 幀 @ -4.0 dB）：解出 %d/4 張、模型正確 %d/%d、誤出圖 %d 張\n",
                    decoded, matched, decoded, bogus);
        CHECK_EQ(bogus, 0);
        CHECK_EQ(decoded, 4);
        CHECK_EQ(matched, decoded);
    }

    nbtv_rx_destroy(rx);
    nbtv_model_destroy(m14_old);
    nbtv_model_destroy(m14_new);
    nbtv_merge_destroy(g14_old);
    nbtv_merge_destroy(g14_new);
    nbtv_model_destroy(m8_old);
    nbtv_model_destroy(m8_new);
    nbtv_model_destroy(m8s_old);
    nbtv_model_destroy(m8s_new);
    nbtv_model_destroy(m13_old);
    nbtv_model_destroy(m13_new);
    nbtv_merge_destroy(g13_old);
    nbtv_merge_destroy(g13_new);
}

int main() {
    test_helpers();
    test_hf_split_standard_merge(*nbtv::find_mode(11), "261123-1", "261124-10");
    test_hf_split_standard_merge(*nbtv::find_mode(12), "261122-3", "261124-8");
    test_hf_split_standard_merge(*nbtv::find_mode(13), "261122-4", "261124-9");
    test_hf_split_standard_merge(*nbtv::find_mode(14), "261123-4", "261124-7");
    test_model_supports_mode();
    test_hq_picture();
    test_hq_single_and_multi(nbtv::kHq5sMode, "261201-1", "261202-1");
    test_hq_single_and_multi(nbtv::kHq10sMode, "261201-2", "261202-2");
    test_hq_single_and_multi(nbtv::kHqMode, "261201-3", "261202-3");
    test_hq_recovered_picture_id();
    test_short_hq_packet();
    test_inference_settings();
    test_skip_pictures(12, "261122-3", nullptr, 23.5);
    test_skip_pictures(12, "261122-3", "261124-8", 23.5);
    test_skip_pictures(5, "261125-3", nullptr, 26.0);  // 幀裡沒有導頻的模式
    test_discard_last();
    test_contact_session();
    test_finish();
    // 下限：各個模型對那張圖不加雜訊時的 PSNR（test_learned.cpp 的對照表）減 0.3 dB
    loopback(12000, 11, "261123-1", "coffee", 28.3);
    loopback(48000, 12, "261122-3", "rocket", 24.8);
    loopback(48000, 13, "261122-4", "coffee", 29.2);
    loopback(12000, 14, "261123-4", "rocket", 23.7);
    loopback(48000, 15, "261125-3", "rocket", 29.0);  // FM 用的大畫面：192×144
    loopback(48000, 5, "261125-3", "cat", 28.4);      // 沒有導頻的幀（和模式 15 同一個模型）
    loopback(12000, 3, "261126-4", "rocket", 25.9);   // 同一種幀裡最快的：96×72，加寬的模型
    loopback(48000, 4, "261126-5", "coffee", 24.8);   // 同一種幀的 1 秒大畫面，加寬的模型
    test_model_handling(11, "261123-1", 28.3);
    test_model_handling(12, "261122-3", 23.5);
    test_model_handling(13, "261122-4", 29.4);
    test_model_handling(14, "261123-4", 22.0);
    test_model_handling(15, "261125-3", 27.0);
    test_merging(14, "261123-4", "261124-7");
    test_merging(12, "261122-3", "261124-8");
    test_two_models();
    test_two_widths();
    test_dual_generation_rx();
    test_duplex(3, "261126-4", 24.2);  // 語音與畫面共用 FM 語音通道（下限：那張圖直接收是 24.7 dB）
    test_overlay(NBTV_DUPLEX_OVERLAY_V2, 13, "261122-4", 29.2);
    test_overlay(NBTV_DUPLEX_OVERLAY, 13, "261122-4", 29.2);  // 語音疊在畫面上（短波的模式；下限同上面 loopback 的）
    test_spectrum();
    test_bad_samples(12000);
    test_bad_samples(48000);
    return check::finish("c_api");
}
