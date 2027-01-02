// Each upstream handle owns independent modem and neural state. Keep the C
// types separate, including each receiver's acquisition burst size.
#pragma once

#include <mondrian.h>
#include <nora.h>
#include <nora2.h>
#include <nbtv/voice.h>

#include <cmath>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>

namespace nbtv {

class NoraModem {
public:
    static constexpr int kRadioFrame = 960; // 120 ms at 8 kHz
    static constexpr int kChunk = 160;
    static bool supports(int codec) {
        return codec == NBTV_VOICE_NORA_V1 || codec == NBTV_VOICE_NORA_V2 || codec == NBTV_VOICE_MONDRIAN;
    }
    static std::unique_ptr<NoraModem> open(int codec, bool transmit);
    std::string end_call;
    float end_snr = 0;
    virtual ~NoraModem() = default;
    virtual void reset_tx() = 0;
    virtual void reset_rx() = 0;
    virtual int encode(const float* speech, int n, float* radio) = 0;
    virtual int finish(float* radio) = 0;
    virtual int decode(const float* radio, int n, float* speech) = 0;
    virtual nbtv_voice_rx_status status(float* offset = nullptr) const = 0;
    virtual const char* callsign() const = 0;
    virtual int max_speech() const = 0;
};

template<class Status, auto Open, auto Close, auto TxReset, auto RxReset, auto Tx, auto End,
         auto Rx, auto ReadStatus, int MaxSpeech>
class NativeModem final : public NoraModem {
    using Handle = std::remove_pointer_t<decltype(Open(nullptr))>;
    std::unique_ptr<Handle, decltype(Close)> modem{nullptr, Close};
    Status current{};
public:
    static std::unique_ptr<NoraModem> create(decltype(Open) open = Open) {
        auto result = std::make_unique<NativeModem>();
        result->modem.reset(open(nullptr));
        if (!result->modem) return {};
        return result;
    }
    void reset_tx() override { TxReset(modem.get()); }
    void reset_rx() override {
        RxReset(modem.get());
        current = {};
    }
    int encode(const float* in, int n, float* out) override { return Tx(modem.get(), in, n, out); }
    int finish(float* out) override { return End(modem.get(), out); }
    int decode(const float* in, int n, float* out) override {
        const int count = Rx(modem.get(), in, n, out);
        Status next{};
        ReadStatus(modem.get(), &next);
        if constexpr (std::is_same_v<Status, nora2_status_t>) {
            // With uninterrupted speech the first valid ID may arrive on the
            // same frame that drops sync. Do not repeat an earlier live ID.
            if (next.sync) end_call.clear();
            if (current.sync && !current.callsign[0] && !next.sync &&
                next.overs_ended > current.overs_ended && std::isfinite(current.snr_db)) {
                end_call = checked_call(next.callsign);
                end_snr = current.snr_db;
            }
        }
        current = next;
        return count;
    }
    int max_speech() const override { return MaxSpeech; }
    const char* callsign() const override { return current.sync ? checked_call(current.callsign) : ""; }
    static const char* checked_call(const char* call) {
        // All three ID formats carry a one/two character prefix, one digit
        // and up to three letters. Reject malformed decodes and idle words.
        std::string_view value(call);
        if (value.size() < 3 || value.size() > 6) return "";
        const auto digit = [](char c) { return c >= '0' && c <= '9'; };
        const auto letter = [](char c) { return c >= 'A' && c <= 'Z'; };
        const auto pos = digit(value[2]) ? 2u : 1u;
        if (!digit(value[pos]) || value.size() <= pos + 1 || value.size() > pos + 4) return "";
        for (auto c : value.substr(0, pos)) if (!digit(c) && !letter(c)) return "";
        for (auto c : value.substr(pos + 1)) if (!letter(c)) return "";
        return call;
    }
    nbtv_voice_rx_status status(float* offset) const override {
        const auto& s = current;
        if (offset) *offset = s.sync && std::isfinite(s.freq_offset) ? s.freq_offset : 0;
        return {s.sync, s.sync && std::isfinite(s.snr_db) ? s.snr_db : 0, 0, s.overs_ended};
    }
};

inline std::unique_ptr<NoraModem> NoraModem::open(int codec, bool transmit) {
    switch (codec) {
    case NBTV_VOICE_NORA_V1:
        return NativeModem<nora_status_t, nora_open, nora_close, nora_tx_reset, nora_rx_reset, nora_tx, nora_tx_end,
                           nora_rx, nora_rx_status, NORA_RX_MAX_OUT(kChunk)>::create();
    case NBTV_VOICE_NORA_V2:
        return NativeModem<nora2_status_t, nora2_open, nora2_close, nora2_tx_reset, nora2_rx_reset, nora2_tx, nora2_tx_end,
                           nora2_rx, nora2_rx_status, NORA2_RX_MAX_OUT(kChunk)>::create(transmit ? nora2_open_tx : nora2_open);
    case NBTV_VOICE_MONDRIAN:
        return NativeModem<mondrian_status_t, mondrian_open, mondrian_close, mondrian_tx_reset, mondrian_rx_reset,
                           mondrian_tx, mondrian_tx_end, mondrian_rx, mondrian_rx_status, MONDRIAN_RX_MAX_OUT(kChunk)>::create();
    default: return {};
    }
}

} // namespace nbtv
