#include <nbtv/nbtv.h>
#include <nbtv/pause.h>
#include <nbtv/voice.h>

#include <algorithm>
#include <array>
#include <memory>
#include <vector>

// 只在麥克風的編碼佇列上切換，不重開裝置，不改變已排進播放佇列的取樣。
struct nbtv_pause_tx {
    nbtv_voice_tx* encoder = nbtv_voice_tx_create(NBTV_VOICE_RADE_V2);
    nbtv_duplex_tx* split = nbtv_duplex_tx_create(NBTV_DUPLEX_NARROW);
    nbtv_duplex_tx* standard = nbtv_duplex_tx_create(NBTV_DUPLEX_OVERLAY_V2);
    nbtv_duplex_tx* mixer = split;
    std::vector<float> radio;
    std::size_t read = 0;
    bool started = false;
    bool finished = false;
    // 累計產生的電台取樣數減去收到的麥克風取樣數。平常只差不到一個語音幀。
    int balance = 0;

    ~nbtv_pause_tx() {
        nbtv_voice_tx_destroy(encoder);
        nbtv_duplex_tx_destroy(split);
        nbtv_duplex_tx_destroy(standard);
    }

    void drain(bool ending) {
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
        if (!started) return; // 很快按回去，還沒送出新一段，不額外插入 EOO。
        nbtv_voice_tx_finish(encoder);
        drain(true);
        started = false;
    }
};

nbtv_pause_tx* nbtv_pause_tx_create(void) {
    if (!nbtv_voice_available()) return nullptr;
    auto tx = std::make_unique<nbtv_pause_tx>();
    if (!tx->encoder || !tx->split || !tx->standard) return nullptr;
    return tx.release();
}

void nbtv_pause_tx_destroy(nbtv_pause_tx* tx) { delete tx; }

void nbtv_pause_tx_push(nbtv_pause_tx* tx, const float* mic, int count) {
    if (!tx || !mic || count <= 0 || tx->finished) return;
    // EOO 與尾端已占用這段空中時間。只略過尚未編碼的麥克風輸入，
    // 不可裁掉已調變的語音，否則接收端會失去符號邊界。
    const int skip = std::clamp(tx->balance, 0, count);
    tx->balance -= count;
    if (skip == count) return;
    tx->started = true;
    nbtv_voice_tx_push(tx->encoder, mic + skip, count - skip);
    tx->drain(false);
}

int nbtv_pause_tx_switch(nbtv_pause_tx* tx, int standard) {
    if (!tx || tx->finished) return 0;
    auto* next = standard ? tx->standard : tx->split;
    if (tx->mixer == next) return 1;
    tx->end_segment();
    nbtv_voice_tx_reset(tx->encoder);
    nbtv_duplex_tx_reset(next);
    tx->mixer = next;
    return 1;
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
