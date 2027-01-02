/*
 * 即時語音的編解碼器：FreeDV RADE V1、V2，NORA V1、V2 與 Mondrian。
 *
 * 給「語音與畫面一起送」用（core/include/nbtv/nbtv.h 的 nbtv_duplex_*）：
 *   發射  麥克風的語音（48 kHz）→ nbtv_voice_tx → 語音的訊號（8 kHz 的複數、中心 1500 Hz）→ nbtv_duplex_tx_push_voice
 *   接收  nbtv_duplex_rx_read_voice → nbtv_voice_rx → 語音（48 kHz）→ 喇叭
 * 短波與 FM 分頻可選 RADE V2 或 NORA V2，疊加版面用 RADE V1 或 V2。由 nbtv_duplex_voice_codec() 查詢。
 *
 * 這一層是選用的：建置時沒有打開（-DNBTV_VOICE=ON，會另外抓 rade_c 與 Opus 的原始碼）的話，
 * nbtv_voice_available() 回傳 0，建立物件的函式都回傳 NULL，其餘的函式什麼都不做。
 * rade_c（BSD 兩條款）、Opus（BSD 三條款）、NORA 與 Mondrian（MIT）的授權條文在 voice/LICENSES/。
 * RADE V1 是 FreeDV 正式發布的波形：這裡送出來的訊號和 rade_c 自己的 V1 工具互相解得開（沒有和 FreeDV 的程式本身對過）。
 * RADE V2 在 2026 年底還是測試版：它的波形與權重之後可能再改，改了之後新舊版本互相聽不到。
 *
 * 每一個物件同一時間只能給一條執行緒用；不同的物件可以各自在不同的執行緒上。
 * 語音都是單聲道的 float，滿刻度 ±1。
 */
#ifndef NBTV_VOICE_H
#define NBTV_VOICE_H

#include "pause.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NBTV_VOICE_SPEECH_RATE 48000 /* 語音進出的取樣率 */
#define NBTV_VOICE_SIGNAL_RATE 8000  /* 語音訊號的取樣率：複數，I、Q 交錯 */

/* 哪一版的編解碼器。數字和核心的 nbtv_duplex_voice_codec() 回傳的相同。 */
#define NBTV_VOICE_RADE_V1 1 /* 正式發布的那一版：30 個載波、約 730–2225 Hz，一段 120 ms */
#define NBTV_VOICE_RADE_V2 2 /* 測試版：約 860 Hz 寬，一段 40 ms */
/* 以下使用 8 kHz 實數數據機訊號。沿用 I、Q 交錯介面，I 存訊號，Q 為零。 */
#define NBTV_VOICE_NORA_V1 10
#define NBTV_VOICE_NORA_V2 11
#define NBTV_VOICE_MONDRIAN 12

/* 這份程式有沒有把編解碼器編進來：有的話回傳 1（兩版一起，沒有只編一版的）。 */
int nbtv_voice_available(void);
/* 編解碼器的名稱與版本（給「關於」之類的地方顯示），例如 "FreeDV RADE V1 + V2 (rade_c 28d4483)"；沒有編進來時是空字串。 */
const char *nbtv_voice_description(void);
/* 其中一版的名稱，例如 "FreeDV RADE V1"；codec 不對、或沒有編進來時是空字串。 */
const char *nbtv_voice_codec_name(int codec);
/*
 * 語音的訊號中途停下來再接回去時，停的長度要是幾個複數的整數倍（在 NBTV_VOICE_SIGNAL_RATE 下）：
 * RADE V2 每幀 320 個取樣（40 ms），其餘每幀 960 個取樣（120 ms）。
 * 短暫缺料時對齊整個數據幀，可保留接收端的幀邊界。V2 若只對齊一個符號，接收端可能把相鄰兩幀的符號湊在一起。
 * 訊號合成到 48 kHz 之後（nbtv_duplex_tx）所需取樣數乘 6。codec 不對或沒有編進來時回傳 0。
 */
int nbtv_voice_gap_samples(int codec);

/* ------------------------------------------------------------------ 發射：語音 → 訊號 */

typedef struct nbtv_voice_tx nbtv_voice_tx;

/* codec 為上方的編解碼器編號。不支援或沒有編進來時回傳 NULL。 */
nbtv_voice_tx *nbtv_voice_tx_create(int codec);
void nbtv_voice_tx_destroy(nbtv_voice_tx *tx);
/* 回到剛建立的狀態（下一次發射開始之前）：還沒取走的訊號也丟掉。 */
void nbtv_voice_tx_reset(nbtv_voice_tx *tx);
/* 推入語音（48 kHz）。每湊滿一段（RADE V2 為 40 ms，其餘 120 ms）就多出一段訊號可以取。 */
void nbtv_voice_tx_push(nbtv_voice_tx *tx, const float *speech, int count);
/* 影片音軌用這個入口推入 48 kHz 單聲道浮點取樣，可保留超出 ±1 的峰值。
 * 預看一個 10 ms 語音幀來抑制過大音量，整段再衰減 5 dB 後交給編碼器。每次發射使用同一種輸入入口，收尾一樣呼叫 finish。 */
void nbtv_voice_tx_push_movie(nbtv_voice_tx *tx, const float *speech, int count);
/* 取走上次讀取後，影片音軌真正交給編碼器的 16 kHz PCM 峰值（線性振幅，1 為滿刻度）。
 * 在發射機所在的執行緒呼叫。沒有新影片幀、剛 reset 或 tx 是 NULL 時均回傳 0。 */
float nbtv_voice_tx_take_movie_peak(nbtv_voice_tx *tx);
/*
 * 這一次發射的語音結束了：把還沒湊滿的那一小段補上靜音送出，後面接上「結束」的標記（對方的接收端看到它就知道這一段講完了，
 * 不必等到訊號消失）。之後要再用，先 nbtv_voice_tx_reset。
 */
void nbtv_voice_tx_finish(nbtv_voice_tx *tx);
/* 可以取的訊號有幾個複數。 */
int nbtv_voice_tx_available(const nbtv_voice_tx *tx);
/* 取出訊號：最多 capacity 個複數（iq 要有 2 × capacity 個 float）；回傳取了幾個複數。均方根 V2 約 0.7、V1 約 0.91。 */
int nbtv_voice_tx_read(nbtv_voice_tx *tx, float *iq, int capacity);

/* ------------------------------------------------------------------ 接收：訊號 → 語音 */

typedef struct nbtv_voice_rx nbtv_voice_rx;

nbtv_voice_rx *nbtv_voice_rx_create(int codec);
void nbtv_voice_rx_destroy(nbtv_voice_rx *rx);
/* 回到剛建立的狀態（重新開始接收時）：還沒取走的語音也丟掉。 */
void nbtv_voice_rx_reset(nbtv_voice_rx *rx);
/*
 * 推入收到的訊號：count 個複數（iq 有 2 × count 個 float），8 kHz、中心 1500 Hz。大小不拘（裡面會自己調整）。
 * V1 的接收端自己找得到大約 ±50 Hz 以內的頻偏（SSB 兩邊的頻率差一點也收得到；再多它就同步不了）。
 */
void nbtv_voice_rx_push(nbtv_voice_rx *rx, const float *iq, int count);
/* 可以取的語音有幾個取樣（48 kHz）。沒有同步到訊號的時候不會有語音出來。 */
int nbtv_voice_rx_available(const nbtv_voice_rx *rx);
/* 取出語音：最多 capacity 個取樣；回傳取了幾個。 */
int nbtv_voice_rx_read(nbtv_voice_rx *rx, float *speech, int capacity);

typedef struct nbtv_voice_rx_status {
    int synced;      /* 目前是不是同步到語音的訊號 */
    float snr_db;    /* 訊雜比的估計（3 kHz 的雜訊頻寬），synced 時有效 */
    float clock_ppm; /* 兩邊取樣時脈的差（ppm），同步之後慢慢收斂；V1 不估這個數字，一律是 0 */
    int overs_ended; /* 從建立（或上一次 nbtv_voice_rx_reset）到現在，收到幾次「結束」的標記 */
} nbtv_voice_rx_status;

void nbtv_voice_rx_get_status(const nbtv_voice_rx *rx, nbtv_voice_rx_status *out);
/* 最近一個符號（V2）或幀（V1）仍偵測到訊號。僅靠保留計時器維持同步時為 0。 */
int nbtv_voice_rx_tracking(const nbtv_voice_rx *rx);
/* NORA 或 Mondrian 這次通話已解出的對方呼號。未同步、尚未解出或其他模式回傳空字串。
 * 指標由接收器持有，請在下次推入資料、重設或銷毀前複製。 */
const char *nbtv_voice_rx_callsign(const nbtv_voice_rx *rx);
/* 僅當 NORA V2 在最後一次 push 的結束標記才首次解出呼號時，回傳該呼號與最後同步的 SNR。
 * 其餘情形回傳空字串，SNR 為 0。snr_db 可為 NULL。有效期限同 nbtv_voice_rx_callsign。 */
const char *nbtv_voice_rx_ended_callsign(const nbtv_voice_rx *rx, float *snr_db);

/* RADE V2 的調諧狀態，NORA 與 Mondrian 僅提供頻偏估計。RADE V1、未編入語音、NULL 均回傳全零。 */
typedef struct nbtv_voice_tuning {
    float offset_hz; /* 同步時的總音頻偏移量，含自動校正，正值表示收到的頻率偏高 */
    int corrected;   /* 已同步且正採用額外移頻的路徑 */
    int mistune;     /* 未同步時嘗試校正的方向，+1 訊號偏高、−1 偏低、0 無 */
} nbtv_voice_tuning;
nbtv_voice_tuning nbtv_voice_rx_get_tuning(const nbtv_voice_rx *rx);

/* 影像模式的接收器。直接推入 48 kHz 單聲道電台音訊。從分頻 RADE V2 或 NORA V2（790 Hz）開始，
 * 收過一段分頻 RADE 後才會跟隨暫停影像時的標準 RADE V2（1500 Hz），恢復送圖時再切回分頻。
 * 每 20 ms 處理一次，各路共用同一個輸入時鐘，同時只輸出其中一路的 48 kHz 語音。
 * 手動指定純語音時仍使用一般的 nbtv_voice_rx，不會自動切換。 */
typedef struct nbtv_voice_follow_rx nbtv_voice_follow_rx;
nbtv_voice_follow_rx *nbtv_voice_follow_rx_create(void);
/* 自動接收：分頻及標準 RADE V2、RADE V1、NORA V1、NORA V2 與 Mondrian 同時搜尋，可從任一路開始通話。
 * 輸入及讀取介面與影像接收器相同。只輸出已確認的單一路徑，圖片接收另行處理。 */
nbtv_voice_follow_rx *nbtv_voice_follow_rx_create_auto(void);
void nbtv_voice_follow_rx_destroy(nbtv_voice_follow_rx *rx);
void nbtv_voice_follow_rx_reset(nbtv_voice_follow_rx *rx);
void nbtv_voice_follow_rx_push(nbtv_voice_follow_rx *rx, const float *radio, int count);
int nbtv_voice_follow_rx_available(const nbtv_voice_follow_rx *rx);
int nbtv_voice_follow_rx_read(nbtv_voice_follow_rx *rx, float *speech, int capacity);
/* 目前選取的頻帶（僅標準 V2 回傳 1）與其同步、訊雜比。overs_ended 累計選取時收到的結束標記。 */
int nbtv_voice_follow_rx_standard(const nbtv_voice_follow_rx *rx);
void nbtv_voice_follow_rx_get_status(const nbtv_voice_follow_rx *rx, nbtv_voice_rx_status *out);
/* 與喇叭選用同一路。只在背景監看的標準 V2 不影響此狀態。 */
nbtv_voice_tuning nbtv_voice_follow_rx_get_tuning(const nbtv_voice_follow_rx *rx);

/* 供通報使用的即時收訊證據。自動模式只通報選中的語音，手動影像模式亦通報未播放的標準 V2。
 * 已同步且持續解出語音時回傳頻帶，將該路的訊雜比寫入 snr_db（可為 NULL）。
 * 無有效收訊時回傳 NONE 並將 snr_db 歸零。 */
enum {
    NBTV_VOICE_REPORT_NONE = 0,
    NBTV_VOICE_REPORT_SPLIT = 1,
    NBTV_VOICE_REPORT_STANDARD = 2,
    NBTV_VOICE_REPORT_V1 = 3,
    NBTV_VOICE_REPORT_NORA_V1 = 4,
    NBTV_VOICE_REPORT_NORA_V2 = 5,
    NBTV_VOICE_REPORT_MONDRIAN = 6,
    NBTV_VOICE_REPORT_SPLIT_NORA_V2 = 7 /* 僅供影像語音顯示，非 RADE 或純語音回報 */
};
int nbtv_voice_follow_rx_report(const nbtv_voice_follow_rx *rx, float *snr_db);
/* 同上，只回傳目前選中且已確認的一路。字串有效期限同 nbtv_voice_rx_callsign。 */
const char *nbtv_voice_follow_rx_callsign(const nbtv_voice_follow_rx *rx);
/* 限結束前已選中的 NORA V2。使用方式同 nbtv_voice_rx_ended_callsign。 */
const char *nbtv_voice_follow_rx_ended_callsign(const nbtv_voice_follow_rx *rx, float *snr_db);

#ifdef __cplusplus
}
#endif

#endif /* NBTV_VOICE_H */
