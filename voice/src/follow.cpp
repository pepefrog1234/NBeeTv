// 影像模式的 RADE V2 接收端。兩個數據機持續跟著同一個電台輸入時鐘，
// 切換時只改語音的選路，保留另一個數據機的同步、圖片接收機和錄音時間軸。
#include "nbtv/voice.h"
#include "nbtv/nbtv.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numbers>
#include <vector>

namespace {

constexpr int kQuantum = NBTV_VOICE_SPEECH_RATE / 50; // 一個 V2 符號，20 ms
constexpr int kAfterEnd = 60; // 結束標記後 1.2 秒內優先採信新鎖定
constexpr int kIdle = 120;    // 兩段無關的發射不能沿用前一次的切換資格
constexpr int kConfirm = 5;   // 未收到結束標記時，至少 100 ms 且有兩批語音
constexpr int kSilence = NBTV_VOICE_SPEECH_RATE / 10; // 電台輸入連續 100 ms 為數位零
constexpr int kResume = 100;  // 2 秒，涵蓋 V2 保留同步的 75 個符號及偵測延遲
constexpr float kMarginDb = 3.0f;

struct Band {
    const bool narrow;
    double dot = 0, cross = 0;
    std::unique_ptr<nbtv_duplex_rx, decltype(&nbtv_duplex_rx_destroy)> splitter;
    std::unique_ptr<nbtv_voice_rx, decltype(&nbtv_voice_rx_destroy)> decoder;
    nbtv_voice_rx_status status{};
    std::int64_t acquired = -1;
    std::int64_t first_block = -1;
    std::int64_t last_block = -1;
    bool interrupted = false;
    bool ended = false;
    bool speech = false;

    explicit Band(int layout)
        : narrow(layout == NBTV_DUPLEX_NARROW),
          splitter(nbtv_duplex_rx_create(layout), nbtv_duplex_rx_destroy),
          decoder(nbtv_voice_rx_create(NBTV_VOICE_RADE_V2), nbtv_voice_rx_destroy) {
        if (splitter) nbtv_duplex_rx_enable(splitter.get(), 0, 1);
    }

    void reset() {
        nbtv_duplex_rx_reset(splitter.get());
        nbtv_voice_rx_reset(decoder.get());
        status = {};
        dot = cross = 0;
        acquired = first_block = last_block = -1;
        interrupted = ended = speech = false;
    }

    void process(const float* radio, std::int64_t tick, bool silent) {
        const auto before = status;
        nbtv_duplex_rx_push(splitter.get(), radio, kQuantum);
        float iq[2 * 160];
        // 兩路的頻帶部分重疊。標準語音的下緣可能先觸發低頻路同步，反之亦然。
        // 用約 0.2 秒的相鄰取樣相位差估計能量中心，只在新鎖定時檢查。
        dot *= 0.9;
        cross *= 0.9;
        while (int n = nbtv_duplex_rx_read_voice(splitter.get(), iq, 160)) {
            for (int i = 2; i < 2 * n; i += 2) {
                dot += iq[i] * iq[i - 2] + iq[i + 1] * iq[i - 1];
                cross += iq[i + 1] * iq[i - 2] - iq[i] * iq[i - 1];
            }
            nbtv_voice_rx_push(decoder.get(), iq, n);
        }
        nbtv_voice_rx_get_status(decoder.get(), &status);
        if (!before.synced && status.synced) {
            const double center = std::atan2(cross, dot) * NBTV_VOICE_SIGNAL_RATE / (2 * std::numbers::pi);
            if (narrow ? center > 1715 : center < 1160) {
                nbtv_voice_rx_reset(decoder.get());
                status = {};
            } else acquired = tick;
        }
        ended = status.overs_ended > before.overs_ended;
        speech = nbtv_voice_rx_available(decoder.get()) > 0;

        // 依解碼器實際送出的新語音累積證據，不能用 UI 查詢次數或喇叭佇列長度。
        // 靜噪後若未失鎖，必須持續解出語音超過數據機的保留時間，才可恢復通報。
        // 真正失鎖後重新捕獲則走正常的快速確認。
        if (!status.synced || ended) interrupted = false;
        else if (silent) interrupted = true;
        if (silent || !status.synced || ended || !std::isfinite(status.snr_db)) {
            first_block = last_block = -1;
            return;
        }
        if (tick - last_block > kConfirm) first_block = last_block = -1;
        if (speech) {
            if (first_block < 0) first_block = tick;
            last_block = tick;
            if (tick - first_block >= kResume) interrupted = false;
        }
    }
};

struct Selection {
    int active = 0;
    int ends = 0;
    std::int64_t tick = 0;
    std::int64_t last_end = -1;
    std::int64_t last_audio = -1;
    bool muted = false;
    int evidence = 0;
    int streak = 0;
    int blocks = 0;

    void update(const Band& current, const Band& other) {
        // 一開始就收到純語音 V2 時，低頻那一路有時會稍後假鎖。不能把這批
        // PCM 當成曾經收到分頻通話的證據，也不讓它出聲。等低頻重新鎖定。
        if (current.acquired == tick) muted = !evidence && other.status.synced;
        if (muted) return;
        // 先確定有分頻通話，避免只聽到標準 V2 就跨模式播放。一路暫時失鎖時
        // 仍保留最近的同步證據，給另一個數據機時間完成捕獲。
        if (current.status.synced && current.speech) {
            last_audio = tick;
            if (evidence < 2) ++evidence;
        }
        if (current.ended) {
            ++ends;
            last_end = tick;
        }
        if (last_audio >= 0 && tick - last_audio > kIdle) {
            active = 0;
            evidence = streak = blocks = 0;
            last_audio = -1;
            last_end = tick;
            return;
        }
        // 沒有 EOO 的弱訊號可能在舊頻帶持續假鎖並送出 PCM。此時需要另一路
        // 持續有優勢。EOO 到達前就已鎖住的雜訊，不是發射端剛切換的新語音。
        // 本路已在 EOO 後重新同步時，另一邊較晚出現的弱鎖定仍須通過訊雜比比較。
        const bool after_end = last_end >= 0 && tick - last_end < kAfterEnd &&
                               (!current.status.synced || current.acquired <= last_end);
        const bool stronger = !current.status.synced || other.status.snr_db >= current.status.snr_db + kMarginDb;
        if (evidence < 2 || !other.status.synced || other.acquired <= last_end || (!after_end && !stronger)) {
            streak = blocks = 0;
            return;
        }
        ++streak;
        if (other.speech) ++blocks;
        if ((after_end && blocks > 0) || (streak >= kConfirm && blocks >= 2)) {
            active = 1 - active;
            last_end = -1;
            last_audio = tick;
            streak = blocks = 0;
        }
    }
};

} // namespace

struct nbtv_voice_follow_rx {
    Band bands[2]{Band(NBTV_DUPLEX_NARROW), Band(NBTV_DUPLEX_OVERLAY_V2)};
    Selection select;
    std::array<float, kQuantum> input{};
    int used = 0;
    int silent_samples = 0;
    std::vector<float> output;
    std::size_t read = 0;

    void step() {
        ++select.tick;
        // 靜噪或輸入被切斷時，解碼器可能仍在同步狀態並吐出舊語音。
        // 保留跨符號邊界的尾端靜音長度，判斷只影響通報。
        const auto nonzero = [](float x) { return x != 0; };
        const auto first = std::find_if(input.begin(), input.end(), nonzero);
        silent_samples = std::min(kSilence, silent_samples + static_cast<int>(first - input.begin()));
        const bool silent = silent_samples == kSilence;
        if (first != input.end())
            silent_samples = static_cast<int>(std::find_if(input.rbegin(), input.rend(), nonzero) - input.rbegin());
        const bool standard_locked = bands[1].status.synced;
        for (auto& band : bands) band.process(input.data(), select.tick, silent);
        // 標準 V2 若漏收結束標記，保留同步期間鎖住的低頻可能已是下一台的分頻語音。
        // 標準路失鎖時請低頻重新捕獲，避免一直靜音，也不直接播放可能假鎖的舊資料。
        if (standard_locked && !bands[1].status.synced && select.active == 0 && !select.evidence) {
            bands[0].reset();
            select.muted = false;
        }
        // 影像暫停或恢復前，另一頻帶可能正在依舊訊號的邊緣試調。
        // 收到結束標記時清掉未鎖定的試調，讓下一段自行判斷頻偏方向。
        auto& other = bands[1 - select.active];
        if (select.evidence && bands[select.active].ended && !other.status.synced) other.reset();
        select.update(bands[select.active], bands[1 - select.active]);
        // 兩路的輸出每次都取完。不把先前未選中的語音混入喇叭或錄音。
        float block[kQuantum];
        for (int i = 0; i < 2; ++i) {
            while (int n = nbtv_voice_rx_read(bands[i].decoder.get(), block, kQuantum)) {
                if (i == select.active && !select.muted) output.insert(output.end(), block, block + n);
            }
        }
    }
};

nbtv_voice_follow_rx* nbtv_voice_follow_rx_create() {
    if (!nbtv_voice_available()) return nullptr;
    auto rx = std::make_unique<nbtv_voice_follow_rx>();
    for (const auto& band : rx->bands) if (!band.splitter || !band.decoder) return nullptr;
    return rx.release();
}

void nbtv_voice_follow_rx_destroy(nbtv_voice_follow_rx* rx) { delete rx; }

void nbtv_voice_follow_rx_reset(nbtv_voice_follow_rx* rx) {
    if (!rx) return;
    for (auto& band : rx->bands) band.reset();
    rx->select = {};
    rx->used = 0;
    rx->silent_samples = 0;
    rx->output.clear();
    rx->read = 0;
}

void nbtv_voice_follow_rx_push(nbtv_voice_follow_rx* rx, const float* radio, int count) {
    if (!rx || !radio || count <= 0) return;
    if (rx->read && (rx->read == rx->output.size() || rx->read >= 16384)) {
        rx->output.erase(rx->output.begin(), rx->output.begin() + static_cast<std::ptrdiff_t>(rx->read));
        rx->read = 0;
    }
    while (count > 0) {
        const int n = std::min(kQuantum - rx->used, count);
        std::copy_n(radio, n, rx->input.data() + rx->used);
        rx->used += n;
        count -= n;
        radio += n;
        if (rx->used == kQuantum) {
            rx->step();
            rx->used = 0;
        }
    }
}

int nbtv_voice_follow_rx_available(const nbtv_voice_follow_rx* rx) {
    return rx ? static_cast<int>(rx->output.size() - rx->read) : 0;
}

int nbtv_voice_follow_rx_read(nbtv_voice_follow_rx* rx, float* speech, int capacity) {
    if (!rx || !speech || capacity <= 0) return 0;
    const int n = std::min(capacity, nbtv_voice_follow_rx_available(rx));
    if (n > 0) {
        std::copy_n(rx->output.data() + rx->read, n, speech);
        rx->read += static_cast<std::size_t>(n);
    }
    return n;
}

int nbtv_voice_follow_rx_standard(const nbtv_voice_follow_rx* rx) { return rx ? rx->select.active : 0; }

int nbtv_voice_follow_rx_report(const nbtv_voice_follow_rx* rx, float* snr_db) {
    if (snr_db) *snr_db = 0;
    if (!rx) return NBTV_VOICE_REPORT_NONE;
    const auto& s = rx->select;
    // 收到分頻通話後沿用既有的選路與防假鎖機制。尚未建立分頻通話時，
    // 允許通報單獨收到的標準 V2，即使該路不會播放。
    const int index = !s.evidence && rx->bands[1].status.synced ? 1 : s.active;
    const auto& band = rx->bands[index];
    if ((s.muted && index == s.active) || band.interrupted ||
        band.first_block == band.last_block || s.tick - band.acquired < kConfirm)
        return NBTV_VOICE_REPORT_NONE;
    if (snr_db) *snr_db = band.status.snr_db;
    return index ? NBTV_VOICE_REPORT_STANDARD : NBTV_VOICE_REPORT_SPLIT;
}

void nbtv_voice_follow_rx_get_status(const nbtv_voice_follow_rx* rx, nbtv_voice_rx_status* out) {
    if (!out) return;
    *out = rx && !rx->select.muted ? rx->bands[rx->select.active].status : nbtv_voice_rx_status{};
    if (rx) out->overs_ended = rx->select.ends;
}

nbtv_voice_tuning nbtv_voice_follow_rx_get_tuning(const nbtv_voice_follow_rx* rx) {
    if (!rx || rx->select.muted) return {};
    return nbtv_voice_rx_get_tuning(rx->bands[rx->select.active].decoder.get());
}
