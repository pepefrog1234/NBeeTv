#include "frame_header.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <limits>

#include "bits.hpp"
#include "callsign.hpp"
#include "conv_code.hpp"
#include "learned_frame.hpp"

namespace nbtv {

namespace {

constexpr int kHeaderBytes = 11;
constexpr int kHeaderBits = kHeaderBytes * 8;        // 88
constexpr int kHeaderRepeats = 2;
constexpr int kCopyCells = kHeaderCodedBits / 2;     // 一份佔 88 格：每格兩個位元

static_assert(kHeaderCodedBits == 2 * kHeaderBits);
static_assert(kCopyCells * kHeaderRepeats == kHeaderCells);

// QPSK：每格兩個位元，第一個決定實部、第二個決定虛部；0 是 +1/√2、1 是 −1/√2，平均功率 1
// （DVB-T2 的 Gray 對應，EN 302 755 第 6.2.2 節）。
constexpr float kQpskAmplitude = 0.70710678f;

std::array<std::uint8_t, kHeaderBytes> pack_header(const FrameHeader& h) {
    std::array<std::uint8_t, kHeaderBytes> bytes{};
    bytes[0] = static_cast<std::uint8_t>(((h.version & 0xF) << 4) | (h.format & 0xF));
    bytes[1] = static_cast<std::uint8_t>(h.sequence & 0xFF);
    const auto call = encode_callsign(h.callsign);
    std::copy(call.begin(), call.end(), bytes.begin() + 2);
    bytes[8] = static_cast<std::uint8_t>(std::clamp(h.model_tag, 0, 255));
    const std::uint16_t crc = crc16(std::span<const std::uint8_t>(bytes.data(), 9));
    bytes[9] = static_cast<std::uint8_t>(crc >> 8);
    bytes[10] = static_cast<std::uint8_t>(crc & 0xFF);
    return bytes;
}

bool unpack_header(std::span<const std::uint8_t> bits, FrameHeader& header) {
    std::array<std::uint8_t, kHeaderBytes> bytes{};
    bits_to_bytes(bits, bytes);
    const std::uint16_t crc = static_cast<std::uint16_t>((bytes[9] << 8) | bytes[10]);
    if (crc != crc16(std::span<const std::uint8_t>(bytes.data(), 9))) return false;
    header.version = bytes[0] >> 4;
    header.format = bytes[0] & 0xF;
    header.sequence = bytes[1];
    std::array<std::uint8_t, kCallsignBytes> call{};
    std::copy_n(bytes.begin() + 2, kCallsignBytes, call.begin());
    const auto decoded = decode_callsign(call);
    header.callsign_valid = decoded.has_value();
    header.callsign = decoded.value_or(std::string());
    header.model_tag = bytes[8];
    return true;
}

// 一個維度的軟值（正值表示位元較可能是 0）：兩個可能的值各自的 −距離²／雜訊變異數 相減。
// 每個實數維度的雜訊變異數是複數的一半，所以分母是複數的雜訊變異數，不必再乘 2。
float axis_llr(float r, float inv_var) {
    const float d0 = r - kQpskAmplitude, d1 = r + kQpskAmplitude;
    return (-d0 * d0 * inv_var) - (-d1 * d1 * inv_var);
}

}  // namespace

void header_encode(const FrameHeader& header, std::span<cf> cells) {
    assert(static_cast<int>(cells.size()) == kHeaderCells);
    const auto bytes = pack_header(header);
    std::array<std::uint8_t, kHeaderBits> info{};
    std::array<std::uint8_t, kHeaderCodedBits> coded{};
    bytes_to_bits(bytes, info);
    conv_encode_tailbiting(info, coded);
    for (int r = 0; r < kHeaderRepeats; ++r) {
        for (int i = 0; i < kCopyCells; ++i) {
            const std::size_t bit = static_cast<std::size_t>(2 * i);
            cells[static_cast<std::size_t>(r * kCopyCells + i)] =
                cf(coded[bit] ? -kQpskAmplitude : kQpskAmplitude, coded[bit + 1] ? -kQpskAmplitude : kQpskAmplitude);
        }
    }
}

void header_soft_llr(std::span<const cf> cells, std::span<const float> noise_var, std::array<float, kHeaderCodedBits>& llr) {
    assert(static_cast<int>(cells.size()) == kHeaderCells && noise_var.size() == cells.size());
    llr.fill(0.0f);
    for (int r = 0; r < kHeaderRepeats; ++r) {
        for (int i = 0; i < kCopyCells; ++i) {
            const std::size_t cell = static_cast<std::size_t>(r * kCopyCells + i);
            const float re = cells[cell].real(), im = cells[cell].imag(), nv = noise_var[cell];
            if (!std::isfinite(re) || !std::isfinite(im) || !std::isfinite(nv)) continue;
            const float inv_var = 1.0f / std::max(nv, 1e-9f);
            llr[static_cast<std::size_t>(2 * i)] += axis_llr(re, inv_var);
            llr[static_cast<std::size_t>(2 * i + 1)] += axis_llr(im, inv_var);
        }
    }
}

bool header_decode(std::span<const cf> cells, std::span<const float> noise_var, FrameHeader& header, const Mode* list_mode) {
    assert(static_cast<int>(cells.size()) == kHeaderCells && noise_var.size() == cells.size());
    std::array<float, kHeaderCodedBits> llr{};
    header_soft_llr(cells, noise_var, llr);
    std::array<std::uint8_t, kHeaderBits> info{};
    conv_decode_tailbiting(llr, info);
    if (unpack_header(info, header)) return true;
    if (!list_mode || !std::all_of(llr.begin(), llr.end(), [](float value) { return std::isfinite(value); })) return false;

    std::array<std::uint8_t, kHeaderBits * kConvListSize> candidates{};
    conv_decode_tailbiting_list4(llr, candidates);
    for (int rank = 0; rank < kConvListSize; ++rank) {
        FrameHeader candidate;
        const auto bits = std::span<const std::uint8_t>(candidates).subspan(rank * kHeaderBits, kHeaderBits);
        if (!unpack_header(bits, candidate) || !candidate.callsign_valid) continue;
        const bool valid_format = list_mode->groups == 1 ? candidate.version == 0 && candidate.format == kLearnedFrameFormat
                                                         : hq_group_count(*list_mode, candidate) != 0;
        if (valid_format) {
            header = std::move(candidate);
            return true;
        }
    }
    return false;
}

double header_tag_score(std::span<const float> llr, const Mode& mode, int model_tag, bool single_group) {
    std::array<std::int8_t, kHeaderBits> fixed{};
    fixed.fill(-1);
    auto set_byte = [&](std::size_t byte_index, std::uint8_t value) {
        for (int b = 0; b < 8; ++b) fixed[byte_index * 8 + static_cast<std::size_t>(b)] = static_cast<std::int8_t>((value >> (7 - b)) & 1u);
    };
    auto set_nibble = [&](std::size_t bit_offset, int value) {
        for (int b = 0; b < 4; ++b) fixed[bit_offset + static_cast<std::size_t>(b)] = static_cast<std::int8_t>((value >> (3 - b)) & 1);
    };
    if (mode.groups == 1) {
        set_byte(0, static_cast<std::uint8_t>(kLearnedFrameFormat & 0xF));
    } else if (single_group) {
        set_byte(0, static_cast<std::uint8_t>(((mode.single_group_version & 0xF) << 4) | (kHqFrameFormat & 0xF)));
    } else {
        set_nibble(4, kHqFrameFormat);
        if (mode.id != kHqMode.id) set_nibble(0, 0);
    }
    set_byte(8, static_cast<std::uint8_t>(model_tag & 0xFF));
    return conv_tailbiting_constrained_score(llr, fixed);
}

double header_multi_tag_score(std::span<const float> llr, const Mode& mode, int model_tag) {
    if (mode.groups <= 1) return -std::numeric_limits<double>::infinity();
    if (mode.id != kHqMode.id) return header_tag_score(llr, mode, model_tag, false);
    std::array<std::int8_t, kHeaderBits> fixed{};
    fixed.fill(-1);
    auto set_byte = [&](std::size_t byte_index, std::uint8_t value) {
        for (int b = 0; b < 8; ++b) fixed[byte_index * 8 + static_cast<std::size_t>(b)] = static_cast<std::int8_t>((value >> (7 - b)) & 1u);
    };
    set_byte(8, static_cast<std::uint8_t>(model_tag & 0xFF));
    double best = -std::numeric_limits<double>::infinity();
    for (int version = 0; version <= mode.groups - kMinHqGroups; ++version) {
        set_byte(0, static_cast<std::uint8_t>(((version & 0xF) << 4) | (kHqFrameFormat & 0xF)));
        best = std::max(best, conv_tailbiting_constrained_score(llr, fixed));
    }
    return best;
}

}  // namespace nbtv
