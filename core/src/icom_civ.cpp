#include "icom_civ.hpp"

#include <chrono>
#include <thread>

namespace nbtv::icom {

namespace {
constexpr std::uint8_t controller = 0xe0;

const Radio* findRadio(int model) {
    static constexpr struct { int id; Radio radio; } models[]{
        {3085, {"IC-705", 0xa4}}, {3078, {"IC-7610", 0x98}}, {3081, {"IC-9700", 0xa2}},
    };
    for (const auto& entry : models) {
        if (model == entry.id) return &entry.radio;
    }
    return nullptr;
}

Frame exchange(const Transact& transact, std::uint8_t radio, std::initializer_list<std::uint8_t> command) {
    Frame request{0xfe, 0xfe, radio, controller};
    request.insert(request.end(), command.begin(), command.end());
    request.push_back(0xfd);
    const auto reply = transact(request);
    if (reply.size() < 6 || reply[0] != 0xfe || reply[1] != 0xfe || reply[2] != controller ||
        reply[3] != radio || reply.back() != 0xfd) return {};
    return Frame(reply.begin() + 4, reply.end() - 1);
}

double decode_frequency(const Frame& reply) {
    if (reply.size() != 6 || reply.front() != 0x03) return 0;
    // CI-V sends the least significant pair of decimal digits first.
    double hz = 0;
    for (auto digit = reply.rbegin(); digit != reply.rend() - 1; ++digit) {
        const int high = *digit >> 4;
        const int low = *digit & 0x0f;
        if (high > 9 || low > 9) return 0;
        hz = hz * 100 + 10 * high + low;
    }
    return hz;
}

bool valid_mode(const Frame& reply, int model) {
    return reply.size() == 5 && reply[0] == 0x26 && reply[1] == 0 &&
           reply[3] <= (model == 3078 ? 3 : 1) && reply[4] >= 1 && reply[4] <= 3;
}

bool usb_data(const Frame& reply, int model) {
    return valid_mode(reply, model) && reply[2] == 1 && reply[3] != 0;
}

} // namespace

Radio selectedRadio(int model) {
    if (const auto* radio = findRadio(model)) return *radio;
    throw NBTV_ICOM_INVALID;
}

nbtv_icom_lan_status run_civ(int model, bool set_mode, const Transact& transact, double& hz) {
    hz = 0;
    const auto radio = selectedRadio(model).address;

    const auto identity = exchange(transact, radio, {0x19, 0x00});
    if (identity.empty()) return NBTV_ICOM_TIMEOUT;
    if (identity != Frame{0x19, 0x00, radio}) return NBTV_ICOM_MODEL_MISMATCH;
    const auto frequency = exchange(transact, radio, {0x03});
    if (frequency.empty()) return NBTV_ICOM_TIMEOUT;
    hz = decode_frequency(frequency);
    if (hz <= 0) return NBTV_ICOM_PROTOCOL_ERROR;
    if (!set_mode) return NBTV_ICOM_OK;

    const auto current = exchange(transact, radio, {0x26, 0x00});
    if (!valid_mode(current, model)) return NBTV_ICOM_MODE_UNCONFIRMED;
    if (usb_data(current, model)) return NBTV_ICOM_OK;
    // Change only the selected VFO. Preserve its filter slot and send the write once.
    const auto ack = exchange(transact, radio, {0x26, 0x00, 0x01, 0x01, current[4]});
    if (!ack.empty() && ack != Frame{0xfb}) return NBTV_ICOM_MODE_UNCONFIRMED;
    if (usb_data(exchange(transact, radio, {0x26, 0x00}), model)) return NBTV_ICOM_OK;
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    return usb_data(exchange(transact, radio, {0x26, 0x00}), model) ? NBTV_ICOM_OK : NBTV_ICOM_MODE_UNCONFIRMED;
}

} // namespace nbtv::icom

extern "C" int nbtv_icom_lan_supported(int model) {
    return nbtv::icom::findRadio(model) != nullptr;
}
