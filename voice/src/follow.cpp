// 影像模式的分頻 RADE／NORA V2、暫停時的標準 RADE V2 與自動接收共用輸入時鐘。
// 只切換播放的語音，不重啟圖片接收機或中斷錄音時間軸。
#include "nbtv/voice.h"
#include "nbtv/nbtv.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numbers>
#include <string>
#include <vector>

namespace {

constexpr int kQuantum = NBTV_VOICE_SPEECH_RATE / 50; // 一個 V2 符號，20 ms
constexpr int kAfterEnd = 60; // 結束標記後 1.2 秒內優先採信新鎖定
constexpr int kIdle = 120;    // 兩段無關的發射不能沿用前一次的切換資格
constexpr int kConfirm = 5;   // 未收到結束標記時，至少 100 ms 且有兩批語音
constexpr int kSilence = NBTV_VOICE_SPEECH_RATE / 10; // 電台輸入連續 100 ms 為數位零
// V1 的輸出佇列若欠一幀會補 120 ms 靜音，容許該幀及兩個輸入分塊的相位差。
constexpr int kV1Window = 8;
constexpr int kSilenceV1 = kV1Window * kQuantum;
constexpr int kResume = 100;  // 2 秒，涵蓋 V2 保留同步的 75 個符號及偵測延遲
constexpr float kMarginDb = 3.0f;
constexpr int kSplit = 0, kStandard = 1, kSplitNora = 2, kV1 = 3, kNoraV1 = 4, kNoraV2 = 5, kMondrian = 6;
constexpr std::array kCandidates{kStandard, kSplit, kSplitNora, kV1, kNoraV1, kNoraV2, kMondrian};

struct Band {
    const bool narrow;
    const int codec;
    const bool long_frame;
    double dot = 0, cross = 0, power = 0;
    std::unique_ptr<nbtv_duplex_rx, decltype(&nbtv_duplex_rx_destroy)> splitter;
    std::unique_ptr<nbtv_voice_rx, decltype(&nbtv_voice_rx_destroy)> decoder;
    nbtv_voice_rx_status status{};
    std::int64_t acquired = -1;
    std::int64_t last_signal = -1;
    std::int64_t first_block = -1;
    std::int64_t last_block = -1;
    bool awaiting_live_frame = false;
    bool interrupted = false;
    bool ended = false;
    bool speech = false;
    std::vector<float> pending;

    explicit Band(int layout)
        : narrow(layout == NBTV_DUPLEX_NARROW || layout == NBTV_DUPLEX_NARROW_NORA_V2), codec(nbtv_duplex_voice_codec(layout)),
          long_frame(codec != NBTV_VOICE_RADE_V2),
          splitter(layout == NBTV_DUPLEX_NARROW_NORA_V2 ? nullptr : nbtv_duplex_rx_create(layout), nbtv_duplex_rx_destroy),
          decoder(nbtv_voice_rx_create(codec), nbtv_voice_rx_destroy) {
        if (splitter) nbtv_duplex_rx_enable(splitter.get(), 0, 1);
    }

    void reset(bool full = false) {
        // 兩個分頻語音解碼器共用濾波器。單獨失鎖時不能打斷另一路。
        if (splitter && (full || !narrow)) nbtv_duplex_rx_reset(splitter.get());
        nbtv_voice_rx_reset(decoder.get());
        status = {};
        dot = cross = power = 0;
        acquired = last_signal = first_block = last_block = -1;
        awaiting_live_frame = interrupted = ended = speech = false;
        pending.clear();
    }

    void process(const float* radio, Band* split_nora) {
        nbtv_duplex_rx_push(splitter.get(), radio, kQuantum);
        float iq[2 * 160];
        // 兩路的頻帶部分重疊。標準語音的下緣可能先觸發低頻路同步，反之亦然。
        // 用約 0.2 秒的相鄰取樣相位差估計能量中心，只在新鎖定時檢查。
        dot *= 0.9;
        cross *= 0.9;
        power *= 0.9;
        while (int n = nbtv_duplex_rx_read_voice(splitter.get(), iq, 160)) {
            for (int i = 2; !long_frame && i < 2 * n; i += 2) {
                dot += iq[i] * iq[i - 2] + iq[i + 1] * iq[i - 1];
                cross += iq[i + 1] * iq[i - 2] - iq[i] * iq[i - 1];
            }
            // NORA V2 也可能鎖到偏低的分頻 RADE V2。實數訊號的一階自相關
            // 除以功率是能量加權的 cos(2πf/fs)，不需另外產生解析訊號。
            if (codec == NBTV_VOICE_NORA_V2) {
                for (int i = 2; i < 2 * n; i += 2) {
                    dot += iq[i] * iq[i - 2];
                    power += 0.5 * (iq[i] * iq[i] + iq[i - 2] * iq[i - 2]);
                }
            }
            nbtv_voice_rx_push(decoder.get(), iq, n);
            // 相同的低頻帶還原至 1500 Hz 後，NORA 只取 I 分量。
            if (split_nora) nbtv_voice_rx_push(split_nora->decoder.get(), iq, n);
        }
        if (split_nora) {
            split_nora->cross = cross;
            split_nora->dot = dot;
        }
    }

    void update(std::int64_t tick, bool silent) {
        const auto before = status;
        nbtv_voice_rx_get_status(decoder.get(), &status);
        if (!before.synced && status.synced) {
            const double center = std::atan2(cross, dot) * NBTV_VOICE_SIGNAL_RATE / (2 * std::numbers::pi);
            // cos(π/4) 對應 1 kHz，低於 NORA V2 的 1100 Hz 下緣。
            const bool too_low = !narrow && codec == NBTV_VOICE_NORA_V2 && dot > std::numbers::sqrt2 * 0.5 * power;
            const bool wrong_band = narrow ? center > 1715 : codec == NBTV_VOICE_RADE_V2 && center < 1160;
            if (too_low || wrong_band) {
                nbtv_voice_rx_reset(decoder.get());
                status = {};
            } else acquired = tick;
        }
        ended = status.overs_ended > before.overs_ended;
        const int available = nbtv_voice_rx_available(decoder.get());
        speech = available > 0;
        if (status.synced && nbtv_voice_rx_tracking(decoder.get())) last_signal = tick;

        // 依解碼器實際送出的新語音累積證據，不能用 UI 查詢次數或喇叭佇列長度。
        // 靜噪後若未失鎖，必須持續解出語音超過數據機的保留時間，才可恢復通報。
        // 真正失鎖後重新捕獲則走正常的快速確認。
        if (!status.synced || ended) interrupted = false;
        else if (silent) interrupted = true;
        if (silent || !status.synced || ended || !std::isfinite(status.snr_db)) {
            first_block = last_block = -1;
            return;
        }
        // V1 每 120 ms 才解出一批，另留兩個符號給時脈調整。
        if (tick - last_block > (long_frame ? kV1Window : kConfirm)) first_block = last_block = -1;
        if (speech) {
            if (first_block < 0) {
                first_block = tick;
                // 長搜尋後補出的多幀可能來自分頻 RADE 起頭或收訊結束時的假鎖。
                // 先暫存開頭，等數據機在新收到的訊號上仍能解出語音。
                constexpr int one_frame = NBTV_VOICE_SPEECH_RATE * 120 / 1000;
                awaiting_live_frame = (codec == NBTV_VOICE_MONDRIAN || codec == NBTV_VOICE_NORA_V1) &&
                                      available > one_frame;
            }
            last_block = tick;
            if (tick - first_block >= kResume) interrupted = false;
        }
    }

    bool confirmed(std::int64_t tick) const {
        return !awaiting_live_frame && !interrupted && first_block >= 0 && first_block != last_block && tick - acquired >= kConfirm;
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
    std::vector<Band> bands;
    Selection select;
    int automatic_band = -1;
    bool image_nora = false;
    std::string end_call;
    float end_snr = 0;
    std::int64_t last_output = -1;
    std::array<float, kQuantum> input{};
    int used = 0;
    int silent_samples = 0;
    std::vector<float> output;
    std::size_t read = 0;

    explicit nbtv_voice_follow_rx(bool automatic) {
        bands.reserve(automatic ? kCandidates.size() : 3);
        bands.emplace_back(NBTV_DUPLEX_NARROW);
        bands.emplace_back(NBTV_DUPLEX_OVERLAY_V2);
        bands.emplace_back(NBTV_DUPLEX_NARROW_NORA_V2);
        if (automatic) {
            bands.emplace_back(NBTV_DUPLEX_OVERLAY);
            bands.emplace_back(NBTV_DUPLEX_NORA_V1);
            bands.emplace_back(NBTV_DUPLEX_NORA_V2);
            bands.emplace_back(NBTV_DUPLEX_MONDRIAN);
        }
    }

    bool automatic() const { return bands.size() == kCandidates.size(); }
    int playing() const {
        if (automatic()) return automatic_band;
        if (image_nora) return kSplitNora;
        return select.muted ? -1 : select.active;
    }

    void drain(Band& band, bool play) {
        float block[kQuantum];
        while (int n = nbtv_voice_rx_read(band.decoder.get(), block, kQuantum)) {
            if (play) {
                output.insert(output.end(), block, block + n);
                last_output = select.tick;
            }
        }
    }

    void route_pending(Band& band, bool play, bool changed) {
        const auto now = select.tick;
        auto& pending = band.pending;
        if (band.first_block < 0 || band.first_block == now) pending.clear();
        float block[kQuantum];
        // 只暫存等待確認的開頭。未選中的持續語音不能在之後補播。
        while (int n = nbtv_voice_rx_read(band.decoder.get(), block, kQuantum)) {
            if (band.first_block >= 0) pending.insert(pending.end(), block, block + n);
        }
        if (play && !pending.empty()) {
            // 若先前的語音晚失鎖，兩個解碼器會對同一段時間輸出 PCM。避免重複播放。
            auto count = pending.size();
            if (changed && last_output >= 0)
                count = std::min(count, static_cast<std::size_t>((now - last_output) * kQuantum));
            output.insert(output.end(), pending.end() - static_cast<std::ptrdiff_t>(count), pending.end());
            last_output = now;
        }
        if (band.confirmed(now) || band.interrupted || pending.size() > (band.codec >= NBTV_VOICE_NORA_V1 ? 150 : 12) * kQuantum)
            pending.clear();
        else if (band.awaiting_live_frame && band.speech && now - band.first_block > kV1Window &&
                 pending.size() >= kQuantum) {
            // 越過首幀搜尋視窗後，檢查最新一幀末段。兩種數據機在失去導頻後
            // 仍會送出全零的靜噪幀，不應靠這些幀確認通話。下次選路再一起播放。
            if (std::any_of(pending.end() - kQuantum, pending.end(), [](float v) { return v != 0; }))
                band.awaiting_live_frame = false;
        }
    }

    void route_auto() {
        const auto now = select.tick;
        int next = automatic_band;
        if (next >= 0 && !bands[next].confirmed(now)) {
            if (bands[next].ended) {
                ++select.ends;
                // NORA V2 在確認結束標記的同一批仍會交出最後 120 ms 的語音。
                // 只取已確認且正在播放的路徑，這時 synced 已經歸零。
                if (next == kNoraV2)
                    end_call = nbtv_voice_rx_ended_callsign(bands[next].decoder.get(), &end_snr);
                if (next == kNoraV2 || next == kSplitNora) drain(bands[next], true);
                // 結束標記到達前就鎖住的背景路徑可能只是同一段發射的假鎖。
                // 下一次發射須重新取得同步，不得續播該路殘留的語音。
                for (int i : kCandidates)
                    if (i != next) bands[i].reset();
            }
            next = -1;
        }
        for (int i : kCandidates) {
            auto& candidate = bands[i];
            if (i == next || !candidate.confirmed(now)) continue;
            // V1 導頻每 120 ms 才更新一次。初次選路時若恰遇發射端補靜音幀，
            // 仍保留最初兩批語音。搶占現有通話時採用較嚴格的訊號確認。
            const int freshness = next < 0 && candidate.long_frame ? kV1Window : kConfirm;
            if (now - candidate.last_signal >= freshness) continue;
            if (next >= 0) {
                const auto& current = bands[next];
                // 兩路 V2 可能同時鎖到同一個訊號。保留目前語音，除非另一路明顯較強。
                // V1 與 V2 的 SNR 不直接比較。標準 V2 在講話前的安靜段可能觸發
                // V1 假鎖。跨版本切換需新鎖定且原路已連續 100 ms 缺少訊號證據。
                if (candidate.codec == current.codec) {
                    if (candidate.status.snr_db < current.status.snr_db + kMarginDb) continue;
                } else if (candidate.acquired <= current.acquired + kConfirm || now - current.last_signal < kConfirm) continue;
            }
            next = i;
        }
        const bool changed = next != automatic_band;
        if (changed && automatic_band >= 0 && bands[automatic_band].status.synced)
            bands[automatic_band].reset(); // 避免舊鎖定又被當成新通話。
        automatic_band = next;
        if (next >= 0) end_call.clear();
        for (int i : kCandidates) route_pending(bands[i], i == next, changed);
    }

    bool route_image_nora() {
        // 手動影像模式只接收分頻 NORA。暫停送圖時它仍留在低頻帶，
        // 不累積跟隨 RADE 暫停切換所需的證據。
        auto& nora = bands[kSplitNora];
        const bool was_playing = image_nora;
        // 分頻 RADE 的尾端可能讓背景 NORA 誤鎖。跟自動模式一樣，
        // 不讓舊訊號的鎖定跨過結束標記，搶走即將切到標準頻帶的語音。
        const auto& rade = bands[select.active];
        if (!was_playing && !select.muted && (rade.ended || (rade.confirmed(select.tick) && nora.status.synced))) {
            nora.reset();
            return false;
        }
        image_nora = nora.confirmed(select.tick);
        if (was_playing && nora.ended) {
            ++select.ends;
            drain(nora, true);
        }
        route_pending(nora, image_nora, !was_playing);
        if (!image_nora && !was_playing) return false;
        if (was_playing && !image_nora) {
            bands[kSplit].reset();
            bands[kStandard].reset();
            select = Selection{.ends = select.ends, .tick = select.tick};
        } else {
            drain(bands[kSplit], false);
            drain(bands[kStandard], false);
        }
        return true;
    }

    void step() {
        ++select.tick;
        // 靜噪或輸入被切斷時，解碼器可能仍在同步狀態並吐出舊語音。
        // 保留跨符號邊界的尾端靜音長度。手動影像只影響通報，自動接收同時停止播放。
        const auto nonzero = [](float x) { return x != 0; };
        const auto first = std::find_if(input.begin(), input.end(), nonzero);
        const int silence = std::min(kSilenceV1, silent_samples + static_cast<int>(first - input.begin()));
        // 靜噪前的異種波形仍可能留在背景路徑的導頻搜尋視窗。
        // 長靜音只清一次，且在恢復輸入的第一個區塊之前清掉。
        if (silent_samples < kSilenceV1 && silence == kSilenceV1) {
            bands[kSplitNora].reset();
            if (automatic()) {
                for (int i : {kNoraV1, kNoraV2, kMondrian}) bands[i].reset();
            }
        }
        silent_samples = silence;
        if (first != input.end())
            silent_samples = static_cast<int>(std::find_if(input.rbegin(), input.rend(), nonzero) - input.rbegin());
        const bool standard_locked = bands[1].status.synced;
        for (auto& band : bands) {
            const bool silent = silence >= (band.long_frame ? kSilenceV1 : kSilence);
            if (band.splitter) band.process(input.data(), band.narrow ? &bands[kSplitNora] : nullptr);
            band.update(select.tick, silent);
            // 自動接收尚未確認的頻帶也可能保留舊同步。長靜音後讓每一路重新捕獲，
            // 不讓新通話因上一段中斷而被靜音兩秒。
            if (automatic() && band.interrupted) band.reset();
        }
        if (automatic()) {
            route_auto();
            return;
        }
        if (route_image_nora()) return;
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
        for (int i : {kSplit, kStandard}) drain(bands[i], i == playing());
    }
};

static nbtv_voice_follow_rx* create_follower(bool automatic) {
    if (!nbtv_voice_available()) return nullptr;
    auto rx = std::make_unique<nbtv_voice_follow_rx>(automatic);
    for (std::size_t i = 0; i < rx->bands.size(); ++i)
        if ((!rx->bands[i].splitter && i != kSplitNora) || !rx->bands[i].decoder) return nullptr;
    return rx.release();
}

nbtv_voice_follow_rx* nbtv_voice_follow_rx_create() { return create_follower(false); }
nbtv_voice_follow_rx* nbtv_voice_follow_rx_create_auto() { return create_follower(true); }

void nbtv_voice_follow_rx_destroy(nbtv_voice_follow_rx* rx) { delete rx; }

void nbtv_voice_follow_rx_reset(nbtv_voice_follow_rx* rx) {
    if (!rx) return;
    for (auto& band : rx->bands) band.reset(true);
    rx->select = {};
    rx->automatic_band = -1;
    rx->image_nora = false;
    rx->end_call.clear();
    rx->last_output = -1;
    rx->used = 0;
    rx->silent_samples = 0;
    rx->output.clear();
    rx->read = 0;
}

void nbtv_voice_follow_rx_push(nbtv_voice_follow_rx* rx, const float* radio, int count) {
    if (rx) rx->end_call.clear();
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

int nbtv_voice_follow_rx_standard(const nbtv_voice_follow_rx* rx) { return rx && rx->playing() == kStandard; }

const char* nbtv_voice_follow_rx_callsign(const nbtv_voice_follow_rx* rx) {
    if (!rx || !rx->automatic() || rx->playing() < 0 || rx->playing() == kSplitNora) return "";
    const auto& band = rx->bands[rx->playing()];
    return band.confirmed(rx->select.tick) ? nbtv_voice_rx_callsign(band.decoder.get()) : "";
}

const char* nbtv_voice_follow_rx_ended_callsign(const nbtv_voice_follow_rx* rx, float* snr_db) {
    if (snr_db) *snr_db = rx && !rx->end_call.empty() ? rx->end_snr : 0;
    return rx ? rx->end_call.c_str() : "";
}

int nbtv_voice_follow_rx_report(const nbtv_voice_follow_rx* rx, float* snr_db) {
    if (snr_db) *snr_db = 0;
    if (!rx) return NBTV_VOICE_REPORT_NONE;
    if (rx->playing() == kSplitNora) {
        if (snr_db) *snr_db = rx->bands[kSplitNora].status.snr_db;
        return NBTV_VOICE_REPORT_SPLIT_NORA_V2;
    }
    if (rx->automatic()) {
        const int index = rx->playing();
        if (index < 0) return NBTV_VOICE_REPORT_NONE;
        if (snr_db) *snr_db = rx->bands[index].status.snr_db;
        if (index == kV1) return NBTV_VOICE_REPORT_V1;
        if (index == kNoraV1) return NBTV_VOICE_REPORT_NORA_V1;
        if (index == kNoraV2) return NBTV_VOICE_REPORT_NORA_V2;
        if (index == kMondrian) return NBTV_VOICE_REPORT_MONDRIAN;
        return index == kStandard ? NBTV_VOICE_REPORT_STANDARD : NBTV_VOICE_REPORT_SPLIT;
    }
    const auto& s = rx->select;
    // 收到分頻通話後沿用既有的選路與防假鎖機制。尚未建立分頻通話時，
    // 允許通報單獨收到的標準 V2，即使該路不會播放。
    const int index = !s.evidence && rx->bands[1].status.synced ? 1 : s.active;
    const auto& band = rx->bands[index];
    if ((s.muted && index == s.active) || !band.confirmed(s.tick))
        return NBTV_VOICE_REPORT_NONE;
    if (snr_db) *snr_db = band.status.snr_db;
    return index ? NBTV_VOICE_REPORT_STANDARD : NBTV_VOICE_REPORT_SPLIT;
}

void nbtv_voice_follow_rx_get_status(const nbtv_voice_follow_rx* rx, nbtv_voice_rx_status* out) {
    if (!out) return;
    *out = rx && rx->playing() >= 0 ? rx->bands[rx->playing()].status : nbtv_voice_rx_status{};
    if (rx) out->overs_ended = rx->select.ends;
}

nbtv_voice_tuning nbtv_voice_follow_rx_get_tuning(const nbtv_voice_follow_rx* rx) {
    if (!rx || rx->playing() < 0) return {};
    return nbtv_voice_rx_get_tuning(rx->bands[rx->playing()].decoder.get());
}
