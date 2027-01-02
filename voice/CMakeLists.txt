# -DNBTV_VOICE=ON 以靜態連結加入 FreeDV RADE V1/V2、NORA V1/V2 和 Mondrian。
# NORA 和 Mondrian 隨附在 third_party。RADE 的兩個來源封存檔與測試音檔
# 由 cmake/sources.cmake 鎖定。Opus 正式版已含權重，使用它的 CMake 建置，無須 autotools。
# 可先執行 cmake -DOUT=<資料夾> -P voice/cmake/fetch_sources.cmake，
# 再以 -DNBTV_VOICE_SOURCES=<資料夾> 離線建置。也可使用 FetchContent 的
# FETCHCONTENT_SOURCE_DIR_RADE_C 和 FETCHCONTENT_SOURCE_DIR_NBTV_OPUS 指定已解開的原始碼。
# 注意下方的 nnet.c 與 Windows 匯出標記調整會直接修改指定的原始碼目錄。

add_library(nbtvvoice STATIC src/voice.cpp src/follow.cpp src/pause.cpp)
add_library(nbtv::voice ALIAS nbtvvoice)
target_include_directories(nbtvvoice PUBLIC include PRIVATE ${PROJECT_SOURCE_DIR}/core/src)
target_compile_features(nbtvvoice PUBLIC cxx_std_20)
target_link_libraries(nbtvvoice PUBLIC nbtvcore)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(nbtvvoice PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(NOT NBTV_VOICE)
  target_compile_definitions(nbtvvoice PRIVATE NBTV_VOICE_RADE=0)
  set(NBTV_VOICE_SAMPLE "" CACHE INTERNAL "")
  return()
endif()

include(cmake/nora.cmake)
include(FetchContent)  # （C 語言在最上層的 CMakeLists.txt 開）

include(cmake/sources.cmake)
set(NBTV_VOICE_SOURCES "" CACHE PATH
    "Folder holding the sources and test recording fetched beforehand by voice/cmake/fetch_sources.cmake; when empty they are downloaded at configure time")
set(NBTV_RADE_FROM "${NBTV_RADE_URL}")
set(NBTV_OPUS_FROM "${NBTV_OPUS_URL}")
if(NBTV_VOICE_SOURCES)
  file(TO_CMAKE_PATH "${NBTV_VOICE_SOURCES}" NBTV_VOICE_SOURCES_DIR)
  foreach(file ${NBTV_RADE_FILE} ${NBTV_OPUS_FILE})
    if(NOT EXISTS "${NBTV_VOICE_SOURCES_DIR}/${file}")
      message(FATAL_ERROR "NBTV_VOICE_SOURCES：${NBTV_VOICE_SOURCES_DIR} 裡沒有 ${file}（先執行 cmake -DOUT=<資料夾> -P voice/cmake/fetch_sources.cmake）")
    endif()
  endforeach()
  set(NBTV_RADE_FROM "${NBTV_VOICE_SOURCES_DIR}/${NBTV_RADE_FILE}")
  set(NBTV_OPUS_FROM "${NBTV_VOICE_SOURCES_DIR}/${NBTV_OPUS_FILE}")
endif()

# CMake 3.24 起下載的壓縮檔預設把解開的檔案時間設成「現在」，並且多了這個參數；較舊的版本不認得它
set(NBTV_VOICE_FETCH_OPTIONS "")
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
  set(NBTV_VOICE_FETCH_OPTIONS DOWNLOAD_EXTRACT_TIMESTAMP ON)
endif()

# ── 兩份原始碼：都只取下來，不在這裡用它們自己的 CMakeLists（rade_c 的假設自己是最上層的專案；Opus 的在下面另外加）
FetchContent_Declare(rade_c
  URL "${NBTV_RADE_FROM}"
  URL_HASH SHA256=${NBTV_RADE_SHA256}
  TLS_VERIFY ON
  ${NBTV_VOICE_FETCH_OPTIONS}
  SOURCE_SUBDIR not-built-with-its-own-cmake)
FetchContent_Declare(nbtv_opus
  URL "${NBTV_OPUS_FROM}"
  URL_HASH SHA256=${NBTV_OPUS_SHA256}
  TLS_VERIFY ON
  ${NBTV_VOICE_FETCH_OPTIONS}
  SOURCE_SUBDIR not-added-here)
FetchContent_MakeAvailable(rade_c nbtv_opus)
set(NBTV_RADE_SRC "${rade_c_SOURCE_DIR}/src")
set(NBTV_OPUS_SRC "${nbtv_opus_SOURCE_DIR}")
if(NOT EXISTS "${NBTV_RADE_SRC}/rade_speech.h" OR NOT EXISTS "${NBTV_RADE_SRC}/rade_internal.h")
  message(FATAL_ERROR "在 ${rade_c_SOURCE_DIR} 找不到新版 rade_c 的語音與數據機標頭，請更新到 ${NBTV_RADE_COMMIT}")
endif()
if(NOT EXISTS "${NBTV_OPUS_SRC}/dnn/fargan_data.c")
  message(FATAL_ERROR "在 ${NBTV_OPUS_SRC} 找不到 FARGAN 權重，請使用含模型的 Opus ${NBTV_OPUS_VERSION} 發行版")
endif()

# 與上游 cmake/PatchOpus.cmake 相同。V2 解碼器需要 1792 個輸入。
file(READ "${NBTV_OPUS_SRC}/dnn/nnet.c" NBTV_OPUS_NNET)
if(NOT NBTV_OPUS_NNET MATCHES "#define MAX_CONV_INPUTS_ALL 2048")
  string(REGEX REPLACE "#define MAX_CONV_INPUTS_ALL [^\n]+" "#define MAX_CONV_INPUTS_ALL 2048" NBTV_OPUS_NNET_PATCHED "${NBTV_OPUS_NNET}")
  if(NBTV_OPUS_NNET_PATCHED STREQUAL NBTV_OPUS_NNET)
    message(FATAL_ERROR "Opus 的 dnn/nnet.c 裡找不到要改的那一行（版本不對？）")
  endif()
  file(WRITE "${NBTV_OPUS_SRC}/dnn/nnet.c" "${NBTV_OPUS_NNET_PATCHED}")
endif()

# Windows 靜態連結不使用 DLL 的匯出標記。兩個公開標頭各自定義 RADE_EXPORT。
if(WIN32)
  foreach(header rade_api.h rade_speech.h)
    set(path "${NBTV_RADE_SRC}/${header}")
    file(READ "${path}" original)
    string(REPLACE "#define RADE_EXPORT __declspec(dllexport) __stdcall" "#define RADE_EXPORT" patched "${original}")
    string(REPLACE "#define RADE_EXPORT __declspec(dllimport) __stdcall" "#define RADE_EXPORT" patched "${patched}")
    if(patched MATCHES "__declspec")
      message(FATAL_ERROR "rade_c 的 ${header} 匯出標記和預期不符")
    endif()
    if(NOT patched STREQUAL original)
      file(WRITE "${path}" "${patched}")
    endif()
  endforeach()
endif()

# ── Opus：用它自己的 CMakeLists 建成靜態函式庫。只開「deep PLC」那一組（裡面就有 LPCNet 的特徵與 FARGAN），
# 不開 DRED 與 OSCE（語音用不到，它們的權重也就不必連進來）。它的安裝規則、測試、命令列工具都不要。
set(OPUS_DEEP_PLC ON)
# 浮點數的快速近似（log、exp 之類）：Opus 的 autotools 建置在 x86 與 ARM 上預設是開的，它的 CMakeLists 預設是關的。
# rade_c 自己用的是 autotools 的那一種；語音的特徵要算得和它一樣，所以開。
set(OPUS_FLOAT_APPROX ON)
set(BUILD_SHARED_LIBS OFF)
set(OPUS_BUILD_SHARED_LIBRARY OFF)
set(OPUS_BUILD_TESTING OFF)
set(OPUS_BUILD_PROGRAMS OFF)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF)

# 做出來的程式要跑在哪一種處理器上。Opus 的 CMakeLists 看的是 CMAKE_SYSTEM_PROCESSOR，那是「建置的這台機器」的；
# 兩者可能不一樣的兩種情況在這裡算好，由 cmake/opus_project.cmake 在 Opus 的 project() 之後換上去。
set(NBTV_OPUS_PROCESSOR "")
if(MSVC)
  if(CMAKE_C_COMPILER_ARCHITECTURE_ID MATCHES "^ARM64")
    set(NBTV_OPUS_PROCESSOR "ARM64")
  elseif(CMAKE_C_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
    set(NBTV_OPUS_PROCESSOR "AMD64")
  elseif(CMAKE_C_COMPILER_ARCHITECTURE_ID STREQUAL "X86")
    set(NBTV_OPUS_PROCESSOR "x86")
  endif()
elseif(APPLE AND CMAKE_OSX_ARCHITECTURES)
  if(CMAKE_OSX_ARCHITECTURES MATCHES ";")
    message(FATAL_ERROR "NBTV_VOICE：一次建兩種處理器的版本（CMAKE_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}）不行，Opus 的建置一次只能一種；請分開建")
  endif()
  set(NBTV_OPUS_PROCESSOR "${CMAKE_OSX_ARCHITECTURES}")
endif()
set(CMAKE_PROJECT_Opus_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/cmake/opus_project.cmake")
set(NBTV_OPUS_TARGET "${CMAKE_SYSTEM_PROCESSOR}")
if(NBTV_OPUS_PROCESSOR)
  set(NBTV_OPUS_TARGET "${NBTV_OPUS_PROCESSOR}")
endif()

# 64 位元的 ARM，Opus 的 CMakeLists 只在 Linux 上處理得對（執行時偵測，並且直接假設有 NEON）。另外兩種在這裡替它設：
#   * macOS（Apple 晶片）：它想在執行時偵測有沒有 NEON，但 macOS 上沒有偵測的寫法。Apple 晶片一定有，直接假設有，
#     不必偵測——和 Opus 的 autotools 建置在 macOS 上的結果一樣。它的 CMakeLists 在「假設有、不偵測」時漏了
#     NEON 那幾個函式的宣告要看的巨集，下面補上。
#   * Windows：它的執行時偵測是給 32 位元 ARM 寫的，64 位元的編不過。整個不用處理器專用的寫法，走一般的 C。
set(NBTV_OPUS_APPLE_ARM FALSE)
if(NBTV_OPUS_TARGET MATCHES "^(arm64|arm64e|aarch64|ARM64)$")
  if(APPLE)
    set(NBTV_OPUS_APPLE_ARM TRUE)
    set(OPUS_MAY_HAVE_NEON OFF)
    set(OPUS_PRESUME_NEON ON)
  elseif(WIN32)
    set(OPUS_DISABLE_INTRINSICS ON)
  endif()
endif()
message(STATUS "語音的編解碼器：rade_c ${NBTV_RADE_COMMIT}、Opus ${NBTV_OPUS_VERSION}，處理器 ${NBTV_OPUS_TARGET}")

add_subdirectory("${NBTV_OPUS_SRC}" "${CMAKE_CURRENT_BINARY_DIR}/opus" EXCLUDE_FROM_ALL)
if(NBTV_OPUS_APPLE_ARM)
  target_compile_definitions(opus PRIVATE OPUS_ARM_MAY_HAVE_NEON OPUS_ARM_MAY_HAVE_NEON_INTR)
endif()
# Opus 的 CMakeLists 自己決定 C 執行階段怎麼連結（預設是動態的那一種）；要和專案其餘的部分一樣，不然連結時會衝突
if(MSVC AND DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
  set_property(TARGET opus PROPERTY MSVC_RUNTIME_LIBRARY "${CMAKE_MSVC_RUNTIME_LIBRARY}")
endif()

# ── RADE 的函式庫（靜態）與接它的那一層。原始碼的清單照 rade_c 的 src/CMakeLists.txt（librade 的那幾組）。
set(NBTV_RADE_SOURCES
  rade_api.c rade_enc.c rade_dec.c rade_enc_data.c rade_dec_data.c
  rade_dsp.c rade_ofdm.c rade_bpf.c rade_acq.c rade_tx.c rade_rx.c
  rade_enc_v2.c rade_dec_v2.c rade_sync.c rade_enc_v2_data.c rade_dec_v2_data.c rade_sync_data.c
  rade_v2_ofdm.c rade_tx_v2.c rade_rx_v2.c)
list(TRANSFORM NBTV_RADE_SOURCES PREPEND "${NBTV_RADE_SRC}/")
# MSVC 解析 FARGAN 的 #include "kiss_fft.h" 時會先搜尋父檔案所在目錄，
# 即使調整 /I 順序也可能拿到 RADE 的同名標頭。將上游語音介面原樣複製到
# 獨立目錄，編譯時只使用 Opus 的標頭與 CPU 設定。
set(NBTV_SPEECH_DIR "${CMAKE_CURRENT_BINARY_DIR}/rade-speech")
foreach(file rade_speech.c rade_speech.h)
  configure_file("${NBTV_RADE_SRC}/${file}" "${NBTV_SPEECH_DIR}/${file}" COPYONLY)
endforeach()
add_library(nbtv_rade_speech OBJECT "${NBTV_SPEECH_DIR}/rade_speech.c")
target_include_directories(nbtv_rade_speech PRIVATE "$<TARGET_PROPERTY:opus,INCLUDE_DIRECTORIES>")
target_compile_definitions(nbtv_rade_speech PRIVATE "$<TARGET_PROPERTY:opus,COMPILE_DEFINITIONS>")

add_library(nbtvrade STATIC ${NBTV_RADE_SOURCES} src/rade_modem.c $<TARGET_OBJECTS:nbtv_rade_speech>)
set_target_properties(nbtvrade nbtv_rade_speech PROPERTIES C_STANDARD 11)
# Opus 的私有標頭、產生的 config.h 與 CPU／SIMD 定義僅供靜態 RADE 函式庫使用。
target_include_directories(nbtvrade PRIVATE
  "${NBTV_RADE_SRC}"
  "${CMAKE_CURRENT_BINARY_DIR}/opus"
  "${NBTV_OPUS_SRC}/dnn" "${NBTV_OPUS_SRC}/celt" "${NBTV_OPUS_SRC}/include" "${NBTV_OPUS_SRC}"
  src)
target_compile_definitions(nbtvrade PRIVATE "$<TARGET_PROPERTY:opus,COMPILE_DEFINITIONS>")
foreach(target nbtvrade nbtv_rade_speech)
  if(MSVC)
    target_compile_definitions(${target} PRIVATE _USE_MATH_DEFINES _CRT_SECURE_NO_WARNINGS)
    target_compile_options(${target} PRIVATE /w)
  elseif(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(${target} PRIVATE -w)
  endif()
endforeach()
target_link_libraries(nbtvrade PRIVATE opus)
if(UNIX AND NOT APPLE)
  target_link_libraries(nbtvrade PRIVATE m)
endif()

string(SUBSTRING "${NBTV_RADE_COMMIT}" 0 7 NBTV_RADE_SHORT)
target_compile_definitions(nbtvvoice PRIVATE NBTV_VOICE_RADE=1 NBTV_VOICE_RADE_VERSION="${NBTV_RADE_SHORT}")
target_sources(nbtvvoice PRIVATE src/rade_glue.c)
target_include_directories(nbtvvoice PRIVATE src "${NBTV_RADE_SRC}")
target_link_libraries(nbtvvoice PRIVATE nbtvrade)

# 只在開啟測試時需要原始語音。離線建置缺檔或雜湊不符時絕不連網。
if(NBTV_BUILD_TESTS)
  if(NBTV_VOICE_SOURCES)
    set(sample "${NBTV_VOICE_SOURCES_DIR}/${NBTV_SAMPLE_FILE}")
  elseif(EXISTS "${rade_c_SOURCE_DIR}/${NBTV_SAMPLE_FILE}")
    set(sample "${rade_c_SOURCE_DIR}/${NBTV_SAMPLE_FILE}")
  else()
    set(sample "${CMAKE_CURRENT_BINARY_DIR}/${NBTV_SAMPLE_FILE}")
    file(DOWNLOAD "${NBTV_SAMPLE_URL}" "${sample}" EXPECTED_HASH SHA256=${NBTV_SAMPLE_SHA256} TLS_VERIFY ON)
  endif()
  if(NOT EXISTS "${sample}")
    message(FATAL_ERROR "缺少測試音檔 ${sample}，請先執行 voice/cmake/fetch_sources.cmake")
  endif()
  file(SHA256 "${sample}" sample_hash)
  if(NOT sample_hash STREQUAL NBTV_SAMPLE_SHA256)
    message(FATAL_ERROR "測試音檔 ${sample} 的 SHA-256 不符")
  endif()
  set(NBTV_VOICE_SAMPLE "${sample}" CACHE INTERNAL "")
endif()

# ── 第三方語音程式連進了執行檔，散佈時要附上它們的授權條文（LICENSES/）。
# macOS 的 app 放在它的 Resources 裡，桌面 app 併進它的 THIRD-PARTY-LICENSES.txt（用下面這一段文字）；
# 沒有建桌面 app、只有命令列工具（nbtv-voice）的安裝，在這裡做一份同名的檔案。
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  LICENSES/rade_c-LICENSE.txt LICENSES/rade_c-source-notice.txt
  LICENSES/opus-COPYING.txt LICENSES/nora-mondrian-LICENSE.txt)
file(READ LICENSES/rade_c-LICENSE.txt NBTV_RADE_LICENSE)
file(READ LICENSES/rade_c-source-notice.txt NBTV_RADE_NOTICE)
file(READ LICENSES/opus-COPYING.txt NBTV_OPUS_LICENSE)
file(READ LICENSES/nora-mondrian-LICENSE.txt NBTV_NORA_LICENSE)
set(NBTV_VOICE_NOTICES "\n================================================================\nrade_c (RADE, the Radio Autoencoder, and its weights) - https://github.com/freedv/rade_c\n================================================================\n\n${NBTV_RADE_LICENSE}\nNotices from the rade_c source files\n\n${NBTV_RADE_NOTICE}")
string(APPEND NBTV_VOICE_NOTICES "\n================================================================\nOpus (LPCNet features and the FARGAN vocoder) - https://github.com/xiph/opus\n================================================================\n\n${NBTV_OPUS_LICENSE}")
string(APPEND NBTV_VOICE_NOTICES "\n================================================================\n${NBTV_NORA_LICENSE}")
set(NBTV_VOICE_NOTICES "${NBTV_VOICE_NOTICES}" PARENT_SCOPE)
if(NBTV_BUILD_TOOLS AND NOT NBTV_BUILD_DESKTOP_APP)
  file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/THIRD-PARTY-LICENSES.txt" @ONLY
    CONTENT "nbtv-voice (the voice codec tool of NBeeTv) is statically linked with the following third-party software.\nNBeeTv itself is licensed under the GNU General Public License v3.0 (see LICENSE).\n${NBTV_VOICE_NOTICES}")
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/THIRD-PARTY-LICENSES.txt" DESTINATION "${NBTV_INSTALL_DOCDIR}")
endif()
