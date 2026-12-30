/*
 * 目前的公開 RADE API 沒有免配置的數據機重置、同步保留計數和 V2 幀同步分數。
 * 只有本檔需要隨釘選版本檢查內部實作。不要在語音介面使用私有標頭。
 */
#include "rade_modem.h"
#include "rade_glue.h"
#include "rade_internal.h"
#include "rade_v2_ofdm.h"

#include <math.h>
#include <string.h>

int nbtv_rade_gap_samples(int version) {
    if (version == NBTV_RADE_V2) return RADE_V2_NMF;
    if (version == NBTV_RADE_V1) return RADE_NMF;
    return 0;
}

static int is_v2(const struct rade *rade) { return (rade->flags & RADE_MODE_V2) != 0; }

/* 同步旗標在訊號消失後仍會保留。V2 每個有效符號把 count 歸零，
 * V1 則在導頻通過時把 valid_count 補到 Nmf_unsync。 */
int nbtv_modem_tracking(const struct rade *modem) {
    if (is_v2(modem)) return modem->rx_v2.state == RADE_RX_V2_SYNC && modem->rx_v2.count == 0;
    return modem->rx.state == RADE_STATE_SYNC && modem->rx.valid_count == modem->rx.Nmf_unsync;
}

void nbtv_modem_tx_reset(struct rade *modem) {
    /* rade_c 對外沒有「重來」的函式：把發射那一半重新初始化（rade_open 做的就是這件事；裡面不配置記憶體） */
    if (is_v2(modem)) {
        rade_tx_v2_init(&modem->tx_v2, (modem->flags & RADE_NO_TX_BPF) ? 0 : 1);
    } else {
        rade_tx_init(&modem->tx, NULL, modem->bottleneck, modem->auxdata, 0);
    }
}

void nbtv_modem_rx_reset(struct rade *modem, nbtv_rade_alignment *alignment) {
    if (is_v2(modem)) {
        rade_rx_v2_init(&modem->rx_v2, 1);
        modem->rx_v2.verbose = 0;
    } else {
        rade_rx_init(&modem->rx, NULL, modem->bottleneck, modem->auxdata, 1);
        modem->rx.verbose = 0;
    }
    memset(alignment, 0, sizeof *alignment);
}

/*
 * 一個 V2 資料幀佔兩個 OFDM 符號。若通道少了或多了奇數個符號，時脈仍可鎖定，
 * 舊的奇偶分數卻會讓解碼器持續錯組。沿用 rade_c 的 FrameSyncNet，不必依賴輔助位的內容。
 */
static void check_v2_frame_alignment(nbtv_rade_alignment *rx, rade_rx_v2_state *state, int was_synced) {
    enum { window_frames = 16 };
    int candidate = 0;
    if (was_synced && state->state == RADE_RX_V2_SYNC) {
        if (++rx->sync_window_symbols < 2 * window_frames) return;

        /* 釘選版本的 update_frame_sync_decode 每 40 ms 對兩個分數各做一次
         * score = 0.999 * score + 0.001 * metric。扣掉視窗開始時分數的剩餘權重，
         * 即可直接比較最近 640 ms 的兩組證據，不需第二個解碼器。 */
        const float retained = powf(0.999f, window_frames);
        const float even = state->frame_sync_even - retained * rx->sync_start_even;
        const float odd = state->frame_sync_odd - retained * rx->sync_start_odd;
        const float margin = odd - even;
        const float tracked_margin = state->frame_sync_odd - state->frame_sync_even;
        /* 雜訊可能讓一個視窗誤判。連續兩個互不重疊的視窗都以超過 0.5 的平均分差
         * 支持同一個新邊界，才丟棄舊分數；保留數據機的時脈、頻偏及語音解碼狀態。 */
        if (fabsf(margin) > 0.5f * (1.0f - retained) && margin * tracked_margin < 0.0f)
            candidate = margin > 0.0f ? 1 : -1;
        if (candidate != 0 && candidate == rx->sync_candidate) {
            state->frame_sync_even = even;
            state->frame_sync_odd = odd;
            candidate = 0;
        }
    }

    /* 未同步、剛重鎖、收到結束標記，或剛走完一個視窗：下一個視窗從這裡開始。 */
    rx->sync_window_symbols = 0;
    rx->sync_candidate = candidate;
    rx->sync_start_even = state->frame_sync_even;
    rx->sync_start_odd = state->frame_sync_odd;
}

int nbtv_modem_receive(struct rade *modem, nbtv_rade_alignment *alignment,
                       float *features, int *has_end, float *end_data, RADE_COMP *signal) {
    const int v2 = is_v2(modem);
    const int was_synced = v2 && modem->rx_v2.state == RADE_RX_V2_SYNC;
    const int values = rade_rx(modem, features, has_end, end_data, signal);
    if (v2) check_v2_frame_alignment(alignment, &modem->rx_v2, was_synced);
    return values;
}
