#include "contact_tag.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include "bits.hpp"
#include "callsign.hpp"
#include "conv_code.hpp"

namespace nbtv {

namespace {

// One message bit per legacy QPSK cell in the first copy: version 0xD in the high
// nibble, tag ID in the low nibble (4..15 reserved),
// unsigned big-endian Hz, CRC-16. The rate-1/2 tail-biting convolutional code
// uses both quadratures; both copies remain usable by a legacy header decoder.
constexpr std::size_t kBytes = 11;
constexpr std::size_t kPairs = kBytes * 8;
static_assert(kHeaderCells == 2 * kPairs);
constexpr std::uint8_t kPrefix = 0xd0;
constexpr float kDepth = 0.80f;
using Packet = std::array<std::uint8_t, kBytes>;
using Codeword = std::array<std::uint8_t, 2 * kPairs>;

std::uint16_t packet_crc(const Mode& mode, const FrameHeader& h, const Packet& packet) {
    // Bind the tag to the original mode, group/sequence, model and callsign.
    std::array<std::uint8_t, 19> data{};
    data[0] = static_cast<std::uint8_t>(mode.id);
    data[1] = static_cast<std::uint8_t>((h.version << 4) | h.format);
    data[2] = static_cast<std::uint8_t>(h.sequence);
    data[3] = static_cast<std::uint8_t>(h.model_tag);
    const auto call = encode_callsign(h.callsign);
    std::copy(call.begin(), call.end(), data.begin() + 4);
    std::copy_n(packet.begin(), 9, data.begin() + 10);
    return crc16(data);
}

// Deterministic whitening also spreads the zero Hz field of a CQ/73 message
// across both halves without concentrating power in the first or second copy.
const Codeword& whitening() {
    static const Codeword mask = [] {
        Codeword bits{};
        unsigned state = 0x1ff;
        for (auto& bit : bits) {
            bit = state & 1;
            state = (state >> 1) | (((state ^ (state >> 4)) & 1) << 8);
        }
        return bits;
    }();
    return mask;
}
}  // namespace

bool valid_contact_tag(nbtv_contact_tag tag) {
    if (tag.id == NBTV_TAG_QSY) return tag.frequency_hz > 0;
    return (tag.id == NBTV_TAG_NONE || tag.id == NBTV_TAG_CQ || tag.id == NBTV_TAG_73) && tag.frequency_hz == 0;
}

void add_contact_tag(const Mode& mode, const FrameHeader& header, nbtv_contact_tag tag, std::span<cf> cells) {
    Packet packet{};
    packet[0] = static_cast<std::uint8_t>(kPrefix | tag.id);
    for (int i = 0; i < 8; ++i) packet[1 + i] = static_cast<std::uint8_t>(tag.frequency_hz >> (56 - 8 * i));
    const auto check = packet_crc(mode, header, packet);
    packet[9] = static_cast<std::uint8_t>(check >> 8);
    packet[10] = static_cast<std::uint8_t>(check);
    std::array<std::uint8_t, kPairs> info;
    Codeword coded;
    bytes_to_bits(packet, info);
    conv_encode_tailbiting(info, coded);
    const auto& mask = whitening();
    for (std::size_t i = 0; i < kPairs; ++i) {
        const float re = (coded[2 * i] ^ mask[2 * i]) ? -kDepth : kDepth;
        const float im = (coded[2 * i + 1] ^ mask[2 * i + 1]) ? -kDepth : kDepth;
        const cf base = cells[i];
        const cf change(base.real() * re, base.imag() * im);
        cells[i] = base + change;
        cells[i + kPairs] = base - change;
    }
}

nbtv_contact_tag read_contact_tag(const Mode& mode, const FrameHeader& header, std::span<const cf> cells, std::span<const float> noise) {
    // Re-encode the CRC-verified legacy header for its undistorted sign and
    // amplitude. A reliable copy can still contribute if its partner faded.
    std::array<cf, kHeaderCells> base;
    header_encode(header, base);
    std::array<float, 2 * kPairs> llr;
    const auto& mask = whitening();
    double best_projection = 0;
    double weight_sum = 0;
    for (std::size_t i = 0; i < kPairs; ++i) {
        const auto j = i + kPairs;
        const float w0 = 1 / std::max(noise[i], 0.01f), w1 = 1 / std::max(noise[j], 0.01f);
        const cf diff = w0 * (cells[i] - base[i]) - w1 * (cells[j] - base[i]);
        llr[2 * i] = diff.real() * base[i].real() * (mask[2 * i] ? -1 : 1);
        llr[2 * i + 1] = diff.imag() * base[i].imag() * (mask[2 * i + 1] ? -1 : 1);
        best_projection += std::abs(llr[2 * i]) + std::abs(llr[2 * i + 1]);
        weight_sum += w0 + w1;
    }
    // A fitted codeword beats the unmodulated legacy waveform in weighted
    // squared error only when this projection exceeds half its nominal depth.
    const double threshold = 0.5 * kDepth * weight_sum;
    if (!(best_projection > threshold)) return {};
    std::array<std::uint8_t, kPairs> info;
    Packet packet;
    conv_decode_tailbiting(llr, info);
    bits_to_bytes(info, packet);
    if ((packet[0] & 0xf0) != kPrefix || (packet[9] << 8 | packet[10]) != packet_crc(mode, header, packet)) return {};
    Codeword coded;
    conv_encode_tailbiting(info, coded);
    double projection = 0;
    for (std::size_t i = 0; i < coded.size(); ++i) projection += coded[i] ? -llr[i] : llr[i];
    if (!(projection > threshold)) return {};
    nbtv_contact_tag tag{packet[0] & 0x0f, 0};
    for (int i = 1; i <= 8; ++i) tag.frequency_hz = (tag.frequency_hz << 8) | packet[i];
    return valid_contact_tag(tag) ? tag : nbtv_contact_tag{};
}

}  // namespace nbtv
