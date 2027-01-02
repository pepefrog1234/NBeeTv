/* 熱切換麥克風語音發射，支援分頻 RADE V2、分頻 NORA V2、純語音與靜音。
 * 單一工作佇列使用，輸入、輸出都是 48 kHz 單聲道 float。
 * 影像、PTT 與音訊裝置由呼叫端管理，這裡只負責產生語音訊號。 */
#ifndef NBTV_PAUSE_H
#define NBTV_PAUSE_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nbtv_pause_tx nbtv_pause_tx;

enum {
    NBTV_PAUSE_MODE_OFF = -1,
    NBTV_PAUSE_MODE_SPLIT_V2 = 0,
    NBTV_PAUSE_MODE_STANDARD_V2 = 1,
    NBTV_PAUSE_MODE_FM_STANDARD_V2 = 2,
    NBTV_PAUSE_MODE_PURE_V1 = 3,
    NBTV_PAUSE_MODE_NORA_V1 = 4,
    NBTV_PAUSE_MODE_NORA_V2 = 5,
    NBTV_PAUSE_MODE_MONDRIAN = 6,
    NBTV_PAUSE_MODE_SPLIT_NORA_V2 = 7,
    NBTV_PAUSE_MODE_FM_STANDARD_NORA_V2 = 8,
};

/* 開始時使用分頻的語音頻帶（NBTV_PAUSE_MODE_SPLIT_V2）。沒有編入語音時傳回 NULL。 */
nbtv_pause_tx *nbtv_pause_tx_create(void);
void nbtv_pause_tx_destroy(nbtv_pause_tx *tx);
void nbtv_pause_tx_push(nbtv_pause_tx *tx, const float *mic, int count);

/* 送完影像才能切往標準 V2（standard = 1）。切回分頻（0）後，須先播完
 * 當下所有待播語音，才能恢復影像。成功傳回 1；同一選擇不會重送結束標記。
 * 切換時的結束標記會占用等長的麥克風時間，避免每次切換都累加延遲。 */
int nbtv_pause_tx_switch(nbtv_pause_tx *tx, int standard);
/* 切換至任意語音模式（NBTV_PAUSE_MODE_*）。從有語音切換時會先送出舊模式的結束標記與尾端，
 * 再切換編碼器與混頻器（或在 OFF 時靜音）。成功傳回 1；同一模式不重送結束標記。 */
int nbtv_pause_tx_set_mode(nbtv_pause_tx *tx, int mode);
int nbtv_pause_tx_mode(const nbtv_pause_tx *tx);
void nbtv_pause_tx_finish(nbtv_pause_tx *tx);

/* 每次 push、switch、set_mode、finish 後，把這裡的訊號依序排入同一條語音播放佇列。 */
int nbtv_pause_tx_available(const nbtv_pause_tx *tx);
int nbtv_pause_tx_read(nbtv_pause_tx *tx, float *radio, int capacity);

#ifdef __cplusplus
}
#endif
#endif
