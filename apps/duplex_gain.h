#ifndef NBTV_APP_DUPLEX_GAIN_H
#define NBTV_APP_DUPLEX_GAIN_H

#include "../core/include/nbtv/nbtv.h"

/* 桌面 App 的畫面與語音發射機共用這個標稱功率比。 */
static inline float nbtv_duplex_app_voice_gain_db(int layout) {
    return layout == NBTV_DUPLEX_OVERLAY_V2 ? -3.0f : 0.0f;
}

#endif
