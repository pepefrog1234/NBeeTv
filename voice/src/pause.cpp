#include <nbtv/nbtv.h>
#include <nbtv/pause.h>
#include <nbtv/voice.h>

#include <algorithm>
#include <array>
#include <memory>
#include <vector>

// 只在麥克風的編碼佇列上切換，不重開裝置，不改變已排進播放佇列的取樣。
struct nbtv_pause_tx {
    nbtv_voice_tx* encoder_v2 = nbtv_voice_tx_create(NBTV_VOICE_RADE_V2);
    nbtv_voice_tx* encoder_v1 = nullptr;
    nbtv_duplex_tx* split = nbtv_duplex_tx_create(NBTV_DUPLEX_NARROW);
    nbtv_duplex_tx* standard = nbtv_duplex_tx_create(NBTV_DUPLEX_OVERLAY_V2);
    nbtv_duplex_tx* fm_standard = nullptr;
    nbtv_duplex_tx* pure_v1 = nullptr;
    // 首次切換時才建立各模式，之後重設即可，避免每次換台都要重新載入權重。
    static constexpr std::array native_layouts{NBTV_DUPLEX_NORA_V1, NBTV_DUPLEX_NORA_V2, NBTV_DUPLEX_MONDRIAN,
                                                NBTV_DUPLEX_NARROW_NORA_V2, NBTV_DUPLEX_STANDARD_NORA_V2};
    std::array<nbtv_voice_tx*, native_layouts.size()> native_encoders{};
    std::array<nbtv_duplex_tx*, native_layouts.size()> native_mixers{};
    nbtv_voice_tx* encoder = encoder_v2;
    nbtv_duplex_tx* mixer = split;
    int mode = NBTV_PAUSE_MODE_SPLIT_V2;
    std::vector<float> radio;
    std::size_t read = 0;
    bool started = false;
    bool finished = false;
    // 累計產生的電台取樣數減去收到的麥克風取樣數。平常只差不到一個語音幀。
    int balance = 0;

    ~nbtv_pause_tx() {
        nbtv_voice_tx_destroy(encoder_v2);
        nbtv_voice_tx_destroy(encoder_v1);
        nbtv_duplex_tx_destroy(split);
        nbtv_duplex_tx_destroy(standard);
        nbtv_duplex_tx_destroy(fm_standard);
        nbtv_duplex_tx_destroy(pure_v1);
        for (auto* item : native_encoders) nbtv_voice_tx_destroy(item);
        for (auto* item : native_mixers) nbtv_duplex_tx_destroy(item);
    }

    bool resolve(int next_mode, nbtv_voice_tx*& out_encoder, nbtv_duplex_tx*& out_mixer) {
        switch (next_mode) {
        case NBTV_PAUSE_MODE_OFF:
            out_encoder = nullptr;
            out_mixer = nullptr;
            return true;
        case NBTV_PAUSE_MODE_SPLIT_V2:
            out_encoder = encoder_v2;
            out_mixer = split;
            return out_encoder && out_mixer;
        case NBTV_PAUSE_MODE_STANDARD_V2:
            out_encoder = encoder_v2;
            out_mixer = standard;
            return out_encoder && out_mixer;
        case NBTV_PAUSE_MODE_FM_STANDARD_V2:
            if (!fm_standard) fm_standard = nbtv_duplex_tx_create(NBTV_DUPLEX_STANDARD);
            out_encoder = encoder_v2;
            out_mixer = fm_standard;
            return out_encoder && out_mixer;
        case NBTV_PAUSE_MODE_PURE_V1:
            if (!encoder_v1) encoder_v1 = nbtv_voice_tx_create(NBTV_VOICE_RADE_V1);
            if (!pure_v1) pure_v1 = nbtv_duplex_tx_create(NBTV_DUPLEX_OVERLAY);
            out_encoder = encoder_v1;
            out_mixer = pure_v1;
            return out_encoder && out_mixer;
        case NBTV_PAUSE_MODE_NORA_V1:
        case NBTV_PAUSE_MODE_NORA_V2:
        case NBTV_PAUSE_MODE_MONDRIAN:
        case NBTV_PAUSE_MODE_SPLIT_NORA_V2:
        case NBTV_PAUSE_MODE_FM_STANDARD_NORA_V2: {
            const auto i = next_mode - NBTV_PAUSE_MODE_NORA_V1;
            if (!native_encoders[i]) native_encoders[i] = nbtv_voice_tx_create(nbtv_duplex_voice_codec(native_layouts[i]));
            if (!native_mixers[i]) native_mixers[i] = nbtv_duplex_tx_create(native_layouts[i]);
            out_encoder = native_encoders[i];
            out_mixer = native_mixers[i];
            return out_encoder && out_mixer;
        }
        default:
            return false;
        }
    }

    void drain(bool ending) {
        if (!encoder || !mixer) return;
        std::array<float, 2 * 2048> iq;
        while (int n = nbtv_voice_tx_read(encoder, iq.data(), 2048)) {
            nbtv_duplex_tx_push_voice(mixer, iq.data(), n);
        }
        if (ending) {
            // 比照純語音模式，EOO 後補 50 ms，讓濾波器尾端也落在原本的頻帶。
            constexpr int flush = NBTV_VOICE_SIGNAL_RATE / 20;
            constexpr std::array<float, 2 * flush> quiet{};
            nbtv_duplex_tx_push_voice(mixer, quiet.data(), flush);
        }
        const int n = nbtv_duplex_tx_pending_voice(mixer);
        if (n <= 0) return;
        if (read > 0) {
            radio.erase(radio.begin(), radio.begin() + static_cast<std::ptrdiff_t>(read));
            read = 0;
        }
        const auto first = radio.size();
        radio.resize(first + n);
        nbtv_duplex_tx_read(mixer, radio.data() + first, n);
        balance += n;
    }

    void end_segment() {
        if (!started || !encoder || !mixer) return; // 很快按回去或靜音中，不額外插入 EOO。
        nbtv_voice_tx_finish(encoder);
        drain(true);
        started = false;
    }
};

nbtv_pause_tx* nbtv_pause_tx_create(void) {
    if (!nbtv_voice_available()) return nullptr;
    auto tx = std::make_unique<nbtv_pause_tx>();
    if (!tx->encoder_v2 || !tx->split || !tx->standard) return nullptr;
    return tx.release();
}

void nbtv_pause_tx_destroy(nbtv_pause_tx* tx) { delete tx; }

void nbtv_pause_tx_push(nbtv_pause_tx* tx, const float* mic, int count) {
    if (!tx || !mic || count <= 0 || tx->finished) return;
    if (!tx->encoder || !tx->mixer) {
        tx->balance = 0;
        return;
    }
    // EOO 與尾端已占用這段空中時間。只略過尚未編碼的麥克風輸入，
    // 不可裁掉已調變的語音，否則接收端會失去符號邊界。
    const int skip = std::clamp(tx->balance, 0, count);
    tx->balance -= count;
    if (skip == count) return;
    tx->started = true;
    nbtv_voice_tx_push(tx->encoder, mic + skip, count - skip);
    tx->drain(false);
}

int nbtv_pause_tx_set_mode(nbtv_pause_tx* tx, int mode) {
    if (!tx || tx->finished) return 0;
    if (tx->mode == mode) return 1;
    nbtv_voice_tx* next_encoder = nullptr;
    nbtv_duplex_tx* next_mixer = nullptr;
    if (!tx->resolve(mode, next_encoder, next_mixer)) return 0;
    tx->end_segment();
    if (next_encoder && next_mixer) {
        nbtv_voice_tx_reset(next_encoder);
        nbtv_duplex_tx_reset(next_mixer);
    } else {
        tx->balance = 0;
    }
    tx->encoder = next_encoder;
    tx->mixer = next_mixer;
    tx->mode = mode;
    return 1;
}

int nbtv_pause_tx_mode(const nbtv_pause_tx* tx) {
    return tx ? tx->mode : NBTV_PAUSE_MODE_OFF;
}

int nbtv_pause_tx_switch(nbtv_pause_tx* tx, int standard) {
    return nbtv_pause_tx_set_mode(tx, standard ? NBTV_PAUSE_MODE_STANDARD_V2 : NBTV_PAUSE_MODE_SPLIT_V2);
}

void nbtv_pause_tx_finish(nbtv_pause_tx* tx) {
    if (!tx || tx->finished) return;
    tx->end_segment();
    tx->finished = true;
}

int nbtv_pause_tx_available(const nbtv_pause_tx* tx) {
    return tx ? static_cast<int>(tx->radio.size() - tx->read) : 0;
}

int nbtv_pause_tx_read(nbtv_pause_tx* tx, float* radio, int capacity) {
    if (!radio || capacity <= 0) return 0;
    const int n = std::min(capacity, nbtv_pause_tx_available(tx));
    if (!n) return 0;
    std::copy_n(tx->radio.data() + tx->read, n, radio);
    tx->read += n;
    if (tx->read == tx->radio.size()) {
        tx->read = 0;
        tx->radio.clear();
    }
    return n;
}
