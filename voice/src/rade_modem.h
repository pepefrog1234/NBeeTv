/* 數據機內部操作集中於 rade_modem.c。語音層只依賴 rade_c 公開的型別。 */
#ifndef NBTV_RADE_MODEM_H
#define NBTV_RADE_MODEM_H

#include "rade_api.h"

typedef struct {
    int sync_window_symbols;
    float sync_start_even, sync_start_odd;
    int sync_candidate;  /* 上個視窗支持改用哪組：+1 奇、−1 偶、0 維持原判 */
} nbtv_rade_alignment;

void nbtv_modem_tx_reset(struct rade *modem);
void nbtv_modem_rx_reset(struct rade *modem, nbtv_rade_alignment *alignment);
int nbtv_modem_tracking(const struct rade *modem);
int nbtv_modem_receive(struct rade *modem, nbtv_rade_alignment *alignment,
                       float *features, int *has_end, float *end_data, RADE_COMP *signal);

#endif
