#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    NBTV_CAT_OK = 0,
    NBTV_CAT_UNAVAILABLE = 1,
    NBTV_CAT_UNSUPPORTED = 2,
    NBTV_CAT_MISMATCH = 3,
    NBTV_CAT_UNCONFIRMED = 4,
    NBTV_CAT_TRANSMITTING = 5
};

enum {
    NBTV_CAT_USB = 1,     // 只能讀取
    NBTV_CAT_PKTUSB = 2,
    NBTV_CAT_FM = 4,      // 只能讀取
    NBTV_CAT_PKTFM = 8,
    NBTV_CAT_LSB = 16,     // 只能讀取
    NBTV_CAT_PKTLSB = 32   // 只能讀取
};

typedef struct nbtv_cat_state {
    int status;
    int model;          // Hamlib 型號編號，0 表示無法辨識
    int receiver;       // SmartSDR 的 Slice（ASCII A–H），其他電台為 0
    int64_t hz;         // 電台顯示頻率，0 表示讀不到
    int can_set_freq;
    int mode;           // 目前模式，0 表示未知
    int modes;          // 可切換的數據模式（PKTUSB、PKTFM）
    int width;          // 目前濾波器寬度（Hz），0 表示未知
} nbtv_cat_state;

// kHz，接受整數或至多三位小數（小數點可用 . 或 ,）。無效時回傳 0。
int64_t nbtv_cat_parse_khz(const char* text);

// Reporter 背景讀值：只查詢頻率（+f 或 f），不查能力、不切模式、不操作 PTT。失敗回傳 0。
int64_t nbtv_cat_read_frequency(const char* host, const char* port);

// 背景讀值：同時查詢頻率（+f／f）與目前模式（+m／m，用於偵測 LSB／LSB-D 提醒），不查能力、不寫入、不操作 PTT。
// 至少讀到頻率或模式其中一項時回傳 NBTV_CAT_OK，否則回傳 NBTV_CAT_UNAVAILABLE。
int nbtv_cat_read_status(const char* host, const char* port, int64_t* hz_out, int* mode_out);

// 在背景執行。set_hz 和 set_mode 皆為 0 時只查詢，否則一次只寫一項並讀回確認。
// 第一次查詢的型號與 Slice 可填 0，寫入時必須帶上先前讀到的兩項值。
void nbtv_cat_run(const char* host, const char* port, int expected_model, int expected_receiver, int64_t set_hz,
                  int set_mode, nbtv_cat_state* out);

#ifdef __cplusplus
}
#endif
