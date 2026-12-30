/*
 * rade_glue.h 的實作。語音分析與合成使用 rade_speech.h：
 *   發射  語音幀 → LPCNet 的特徵（每幀 36 個數）→ 湊滿 rade_n_features_in_out() 個 → rade_tx → 訊號
 *   接收  訊號（每次 rade_nin() 個）→ rade_rx → 特徵 → FARGAN 合成語音
 * rade_speech_dec_open/reset 已用靜音初始化，第一幀即可合成。
 *
 * rade_c 的同一組函式兩版都能用（rade_open 的旗標有沒有 RADE_MODE_V2），差別只在一段有多長：
 *   V2  一段 4 個語音幀（40 ms）、訊號 320 個複數；「結束」的標記不帶資料
 *   V1  一段 12 個語音幀（120 ms）、訊號 960 個複數（一個數據幀）；「結束」的標記裡可以帶資料（呼號），這裡沒有放
 * V1 的發射端不開它的帶通濾波器（rade_open 的預設；模擬裡開了也沒有比較好）。
 */
#include "rade_glue.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "rade_modem.h"
#include "rade_speech.h"

#if RADE_SPEECH_FRAME_SAMPLES != NBTV_RADE_SPEECH_FRAME
#error "語音幀的長度和 rade_speech.h 的不一樣"
#endif

static struct rade *open_context(int version) {
    static char name[] = "";
    if (version != NBTV_RADE_V1 && version != NBTV_RADE_V2) return NULL;
    rade_initialize();
    return rade_open(name, (version == NBTV_RADE_V2 ? RADE_MODE_V2 : 0) | RADE_USE_C_ENCODER | RADE_USE_C_DECODER | RADE_VERBOSE_0);
}

/* ------------------------------------------------------------------ 發射 */

struct nbtv_rade_tx {
    struct rade *rade;
    rade_speech_enc *encoder;
    int frames_per_step; /* 幾個語音幀湊成一段 */
    int step_samples;    /* 一段訊號有幾個複數 */
    int end_samples;     /* 「結束」的標記有幾個複數 */
    int frames;          /* 已經湊了幾個語音幀 */
    float *features;
    RADE_COMP *signal;
};

static int copy_signal(const RADE_COMP *signal, int count, float *iq) {
    for (int i = 0; i < count; i++) {
        iq[2 * i] = signal[i].real;
        iq[2 * i + 1] = signal[i].imag;
    }
    return count;
}

nbtv_rade_tx *nbtv_rade_tx_open(int version) {
    nbtv_rade_tx *tx = (nbtv_rade_tx *)calloc(1, sizeof *tx);
    if (tx == NULL) return NULL;
    tx->rade = open_context(version);
    tx->encoder = rade_speech_enc_open();
    if (tx->rade != NULL) {
        tx->frames_per_step = rade_n_features_in_out(tx->rade) / RADE_SPEECH_NB_FEATURES;
        tx->step_samples = rade_n_tx_out(tx->rade);
        tx->end_samples = rade_n_tx_eoo_out(tx->rade);
        tx->features = (float *)calloc((size_t)rade_n_features_in_out(tx->rade), sizeof(float));
        const int most = tx->step_samples > tx->end_samples ? tx->step_samples : tx->end_samples;
        tx->signal = (RADE_COMP *)calloc((size_t)most, sizeof(RADE_COMP));
    }
    if (tx->rade == NULL || tx->encoder == NULL || tx->features == NULL || tx->signal == NULL || tx->frames_per_step <= 0) {
        nbtv_rade_tx_close(tx);
        return NULL;
    }
    return tx;
}

void nbtv_rade_tx_close(nbtv_rade_tx *tx) {
    if (tx == NULL) return;
    rade_speech_enc_close(tx->encoder);
    if (tx->rade != NULL) rade_close(tx->rade);
    free(tx->features);
    free(tx->signal);
    free(tx);
}

void nbtv_rade_tx_reset(nbtv_rade_tx *tx) {
    if (tx == NULL) return;
    nbtv_modem_tx_reset(tx->rade);
    rade_speech_enc_reset(tx->encoder);
    tx->frames = 0;
}

int nbtv_rade_tx_max_samples(const nbtv_rade_tx *tx) { return tx != NULL ? tx->step_samples + tx->end_samples : 0; }

int nbtv_rade_tx_speech(nbtv_rade_tx *tx, const float *speech, float *iq, int *accumulated_peak) {
    int16_t pcm[RADE_SPEECH_FRAME_SAMPLES];
    for (int i = 0; i < RADE_SPEECH_FRAME_SAMPLES; i++) {
        float v = speech[i] * 32768.0f;
        if (!(v > -32767.0f)) v = -32767.0f; /* 非數值也落到這裡 */
        if (v > 32767.0f) v = 32767.0f;
        pcm[i] = (int16_t)floor(0.5 + (double)v);
    }
    if (accumulated_peak != NULL) {
        int peak = *accumulated_peak;
        for (int i = 0; i < RADE_SPEECH_FRAME_SAMPLES; i++) {
            const int magnitude = abs(pcm[i]);
            if (magnitude > peak) peak = magnitude;
        }
        *accumulated_peak = peak;
    }
    rade_speech_enc_frame(tx->encoder, pcm, &tx->features[tx->frames * RADE_SPEECH_NB_FEATURES]);
    if (++tx->frames < tx->frames_per_step) return 0;
    tx->frames = 0;
    return copy_signal(tx->signal, rade_tx(tx->rade, tx->signal, tx->features), iq);
}

int nbtv_rade_tx_finish(nbtv_rade_tx *tx, float *iq) {
    int count = 0;
    if (tx->frames > 0) {
        memset(&tx->features[tx->frames * RADE_SPEECH_NB_FEATURES], 0, (size_t)(tx->frames_per_step - tx->frames) * RADE_SPEECH_NB_FEATURES * sizeof(float));
        tx->frames = 0;
        count += copy_signal(tx->signal, rade_tx(tx->rade, tx->signal, tx->features), iq);
    }
    count += copy_signal(tx->signal, rade_tx_eoo(tx->rade, tx->signal), iq + 2 * count);
    return count;
}

/* ------------------------------------------------------------------ 接收 */

struct nbtv_rade_rx {
    struct rade *rade;
    rade_speech_dec *decoder;
    nbtv_rade_alignment alignment;
    int max_need;
    int max_frames; /* 一次最多解出幾個語音幀 */
    float *features;
    float *end_data; /* 「結束」的標記帶的資料：V1 的接收端一定會寫（這裡不用它的內容），V2 沒有 */
    RADE_COMP *signal;
};

nbtv_rade_rx *nbtv_rade_rx_open(int version) {
    nbtv_rade_rx *rx = (nbtv_rade_rx *)calloc(1, sizeof *rx);
    if (rx == NULL) return NULL;
    rx->rade = open_context(version);
    rx->decoder = rade_speech_dec_open();
    if (rx->rade != NULL) {
        rx->max_need = rade_nin_max(rx->rade);
        rx->max_frames = rade_n_features_in_out(rx->rade) / RADE_SPEECH_NB_FEATURES;
        rx->features = (float *)calloc((size_t)rade_n_features_in_out(rx->rade), sizeof(float));
        rx->end_data = (float *)calloc((size_t)rade_n_eoo_bits(rx->rade) + 1, sizeof(float));
        rx->signal = (RADE_COMP *)calloc((size_t)rx->max_need, sizeof(RADE_COMP));
    }
    if (rx->rade == NULL || rx->decoder == NULL || rx->features == NULL || rx->end_data == NULL || rx->signal == NULL || rx->max_frames <= 0) {
        nbtv_rade_rx_close(rx);
        return NULL;
    }
    return rx;
}

void nbtv_rade_rx_close(nbtv_rade_rx *rx) {
    if (rx == NULL) return;
    rade_speech_dec_close(rx->decoder);
    if (rx->rade != NULL) rade_close(rx->rade);
    free(rx->features);
    free(rx->end_data);
    free(rx->signal);
    free(rx);
}

void nbtv_rade_rx_reset(nbtv_rade_rx *rx) {
    if (rx == NULL) return;
    nbtv_modem_rx_reset(rx->rade, &rx->alignment);
    rade_speech_dec_reset(rx->decoder);
}

int nbtv_rade_rx_need(nbtv_rade_rx *rx) { return rade_nin(rx->rade); }

int nbtv_rade_rx_max_need(const nbtv_rade_rx *rx) { return rx != NULL ? rx->max_need : 0; }

int nbtv_rade_rx_max_speech(const nbtv_rade_rx *rx) { return rx != NULL ? rx->max_frames * RADE_SPEECH_FRAME_SAMPLES : 0; }

int nbtv_rade_rx_push(nbtv_rade_rx *rx, const float *iq, float *speech, int *ended) {
    const int need = rade_nin(rx->rade);
    for (int i = 0; i < need; i++) {
        rx->signal[i].real = iq[2 * i];
        rx->signal[i].imag = iq[2 * i + 1];
    }
    int has_end = 0;
    const int values = nbtv_modem_receive(rx->rade, &rx->alignment, rx->features, &has_end, rx->end_data, rx->signal);
    if (ended != NULL && has_end) *ended = 1;
    int written = 0;
    for (int frame = 0; frame < values / RADE_SPEECH_NB_FEATURES; frame++) {
        const float *features = &rx->features[frame * RADE_SPEECH_NB_FEATURES];
        rade_speech_dec_frame(rx->decoder, features, speech + written);
        written += RADE_SPEECH_FRAME_SAMPLES;
    }
    return written;
}

int nbtv_rade_rx_synced(nbtv_rade_rx *rx) { return rade_sync(rx->rade) != 0; }
int nbtv_rade_rx_tracking(nbtv_rade_rx *rx) { return nbtv_modem_tracking(rx->rade); }

float nbtv_rade_rx_snr_db(nbtv_rade_rx *rx) { return rade_snrdB_3k_est(rx->rade); }

float nbtv_rade_rx_offset_hz(nbtv_rade_rx *rx) { return rade_freq_offset(rx->rade); }

int nbtv_rade_rx_mistune(nbtv_rade_rx *rx) { return rade_mistune(rx->rade); }

float nbtv_rade_rx_clock_ppm(nbtv_rade_rx *rx) { return rade_clock_offset_ppm(rx->rade); }
