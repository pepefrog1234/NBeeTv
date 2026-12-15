# voice/CMakeLists.txt 和 fetch_sources.cmake 共用的來源與 SHA-256。
# 更新 rade_c 時對照它的 cmake/BuildOpus.cmake，並重跑 voice/tests。
set(NBTV_RADE_COMMIT 28d4483acf7e4926a198b55d4efe1727d1b8dec5)  # speech API 2.5
set(NBTV_RADE_SHA256 b6149599799c6cafd3f10a3600a86179554ffc5fc86145b315f0ec2b1a98c8c6)
set(NBTV_RADE_URL "https://github.com/freedv/rade_c/archive/${NBTV_RADE_COMMIT}.zip")
set(NBTV_RADE_FILE "rade_c-${NBTV_RADE_COMMIT}.zip")

# 使用含 LPCNet／FARGAN 權重的正式版，無須另外下載模型。
set(NBTV_OPUS_VERSION 1.6.1)
set(NBTV_OPUS_SHA256 6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1)
set(NBTV_OPUS_FILE "opus-${NBTV_OPUS_VERSION}.tar.gz")
set(NBTV_OPUS_URL "https://downloads.xiph.org/releases/opus/${NBTV_OPUS_FILE}")

# 上游 .gitattributes 從 ZIP 排除 WAV。測試仍使用同一提交的原始錄音。
set(NBTV_SAMPLE_FILE "input_sample.wav")
set(NBTV_SAMPLE_URL "https://raw.githubusercontent.com/freedv/rade_c/${NBTV_RADE_COMMIT}/${NBTV_SAMPLE_FILE}")
set(NBTV_SAMPLE_SHA256 a53d3cc835a5668c4687dba80314b82d8a96d9e0431e5de5072fa397fc8c4a79)
