/* 短波分頻 V2 麥克風發射。單一工作佇列使用，輸入、輸出都是 48 kHz 單聲道 float。
 * 影像、PTT 與音訊裝置由呼叫端管理，這裡只負責產生語音訊號。 */
#ifndef NBTV_PAUSE_H
#define NBTV_PAUSE_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nbtv_pause_tx nbtv_pause_tx;

/* 開始時使用分頻的語音頻帶。沒有編入語音時傳回 NULL。 */
nbtv_pause_tx *nbtv_pause_tx_create(void);
void nbtv_pause_tx_destroy(nbtv_pause_tx *tx);
void nbtv_pause_tx_push(nbtv_pause_tx *tx, const float *mic, int count);

/* 送完影像才能切往標準 V2（standard = 1）。切回分頻（0）後，須先播完
 * 當下所有待播語音，才能恢復影像。成功傳回 1；同一選擇不會重送結束標記。
 * 切換時的結束標記會占用等長的麥克風時間，避免每次切換都累加延遲。 */
int nbtv_pause_tx_switch(nbtv_pause_tx *tx, int standard);
void nbtv_pause_tx_finish(nbtv_pause_tx *tx);

/* 每次 push、switch、finish 後，把這裡的訊號依序排入同一條語音播放佇列。 */
int nbtv_pause_tx_available(const nbtv_pause_tx *tx);
int nbtv_pause_tx_read(nbtv_pause_tx *tx, float *radio, int capacity);

#ifdef __cplusplus
}
#endif
#endif
