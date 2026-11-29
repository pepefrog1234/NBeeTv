#ifndef NBTV_SELFTEST_V2_MARKER_H
#define NBTV_SELFTEST_V2_MARKER_H

#include <math.h>
#include <stddef.h>
#include "../core/include/nbtv/nbtv.h"

/* 兩個桌面外殼的離線自測共用。air 與 reference 均為 48 kHz、0 dB 輸出。
 * V2 的 EOO 有六個 20 ms 符號。第一個符號的前 15 ms 仍混有前一語音幀的濾波器尾音。 */
static inline int nbtv_selftest_has_one_v2_marker(const float *air, size_t air_end,
                                                  const float *reference, size_t ref_end) {
    const size_t symbols = 6 * (NBTV_DUPLEX_RATE / 50);
    const size_t settling = NBTV_DUPLEX_RATE * 15 / 1000;
    const float epsilon = 1e-4f;
    while (air_end && fabsf(air[air_end - 1]) <= epsilon) --air_end;
    while (ref_end && fabsf(reference[ref_end - 1]) <= epsilon) --ref_end;
    if (ref_end < symbols || ref_end > symbols + settling || air_end < ref_end) return 0;

    /* 以最後一個有訊號的取樣對齊，到尾音為止逐點比對。 */
    const size_t start = air_end - ref_end;
    for (size_t j = settling; j < ref_end; ++j) {
        if (!(fabsf(air[start + j] - reference[j]) < epsilon)) return 0;
    }
    /* 前一個標記即使緊接下一個、尾音被蓋掉，六個符號的穩定部分仍相同。 */
    const size_t stable = symbols - settling;
    for (size_t pos = 0; pos + stable <= start; ++pos) {
        size_t j = 0;
        while (j < stable && fabsf(air[pos + j] - reference[settling + j]) < epsilon) ++j;
        if (j == stable) return 0;
    }
    return 1;
}

#endif
