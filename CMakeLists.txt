cmake_minimum_required(VERSION 3.20)
project(hf_nbtv VERSION 0.8.7 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 同一個靜態函式庫在連結的那一行出現兩次時（A 用到 B，執行檔又直接連 B），新的 Apple 連結器會警告：讓 CMake 自己去掉重複的
if(POLICY CMP0156)
  cmake_policy(SET CMP0156 NEW)
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(NBTV_BUILD_TESTS "Build the unit tests" ON)
option(NBTV_BUILD_TOOLS "Build the command line tools" ON)
option(NBTV_BUILD_MACOS_APP "Build the macOS app (SwiftUI shell)" OFF)
option(NBTV_MACOS_SECOND_APP "Also build NBTV 2.app, a second copy with its own settings, to run two at once" OFF)
option(NBTV_BUILD_DESKTOP_APP "Build nbtv-gui, the desktop app for Windows and Linux (SDL3 + Dear ImGui, fetched at configure time)" OFF)
option(NBTV_INSTALL_FLAT "Install the tools, models/ and documents side by side in one directory (portable package) instead of bin/ and share/" OFF)
option(NBTV_STATIC_TOOLS "Link the command line tools fully statically (Linux: no dependency on the distribution or its glibc)" OFF)
option(NBTV_VOICE "Build the real-time voice codec for voice-only (RADE V1/V2) and picture-and-voice transmission; fetches and builds rade_c and Opus (see voice/CMakeLists.txt)" OFF)

# 語音的編解碼器（rade_c 與 Opus）是 C 寫的。命令列工具、測試與兩個 app 都會連結它，所以 C 在這裡（它們共同的最上層）開，
# 不在 voice/ 裡開。
if(NBTV_VOICE OR NBTV_BUILD_DESKTOP_APP OR NBTV_BUILD_MACOS_APP)
  enable_language(C)
endif()

if(MSVC)
  # 原始碼是 UTF-8，裡面的字串（說明與訊息是中文）也照 UTF-8 編進執行檔；
  # fopen、getenv 這些標準函式不必提醒改用微軟自己的版本。
  add_compile_options(/utf-8)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
endif()

# 安裝的位置（cmake --install <建置目錄> --prefix <目錄>）。預設是一般的配置：bin/ 與 share/nbtv/models/。
# -DNBTV_INSTALL_FLAT=ON 改成全部放在同一層（執行檔旁邊就是 models/），整個目錄可以直接打包給別人，
# GitHub 上的下載包就是這樣做的。兩種配置工具都找得到權重檔（tools/model_file.hpp）。
include(GNUInstallDirs)
if(NBTV_INSTALL_FLAT)
  set(NBTV_INSTALL_BINDIR ".")
  set(NBTV_INSTALL_MODELDIR "models")
  set(NBTV_INSTALL_DOCDIR ".")
else()
  set(NBTV_INSTALL_BINDIR "${CMAKE_INSTALL_BINDIR}")
  set(NBTV_INSTALL_MODELDIR "${CMAKE_INSTALL_DATADIR}/nbtv/models")
  set(NBTV_INSTALL_DOCDIR "${CMAKE_INSTALL_DATADIR}/doc/nbtv")
endif()

# 超過 GitHub 單檔 100 MiB 上限的模型權重（模式 2 現役定稿 261228-3.bin，123.9 MiB）在版本庫裡切分儲存，
# 設定時自動還原成單一完整檔並核對 SHA-256，不需 Git LFS 即可於三平台離線建置。
set(NBTV_SPLIT_MODEL "${PROJECT_SOURCE_DIR}/models/261228-3.bin")
set(NBTV_SPLIT_MODEL_PART0 "${NBTV_SPLIT_MODEL}.part0")
set(NBTV_SPLIT_MODEL_PART1 "${NBTV_SPLIT_MODEL}.part1")
set(NBTV_SPLIT_MODEL_SHA256 "024a4be9871d8a8de72e453f5bdc411b3791000d50e5e9878e7976b35d64c6c5")
if(EXISTS "${NBTV_SPLIT_MODEL_PART0}" AND EXISTS "${NBTV_SPLIT_MODEL_PART1}")
  set(NBTV_SPLIT_MODEL_READY OFF)
  if(EXISTS "${NBTV_SPLIT_MODEL}")
    file(SHA256 "${NBTV_SPLIT_MODEL}" NBTV_SPLIT_MODEL_GOT)
    if(NBTV_SPLIT_MODEL_GOT STREQUAL "${NBTV_SPLIT_MODEL_SHA256}")
      set(NBTV_SPLIT_MODEL_READY ON)
    endif()
  endif()
  if(NOT NBTV_SPLIT_MODEL_READY)
    set(NBTV_SPLIT_MODEL_TMP "${PROJECT_SOURCE_DIR}/models/261228-3.bin.tmp")
    if(WIN32)
      execute_process(
        COMMAND cmd /c copy /b 261228-3.bin.part0+261228-3.bin.part1 261228-3.bin.tmp
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/models"
        RESULT_VARIABLE NBTV_CAT_RC
        OUTPUT_QUIET)
    else()
      execute_process(
        COMMAND /bin/sh -c "cat 261228-3.bin.part0 261228-3.bin.part1 > 261228-3.bin.tmp"
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/models"
        RESULT_VARIABLE NBTV_CAT_RC)
    endif()
    if(NOT NBTV_CAT_RC EQUAL 0 OR NOT EXISTS "${NBTV_SPLIT_MODEL_TMP}")
      file(REMOVE "${NBTV_SPLIT_MODEL_TMP}")
      message(FATAL_ERROR "Failed to assemble models/261228-3.bin from split parts (rc=${NBTV_CAT_RC})")
    endif()
    file(SHA256 "${NBTV_SPLIT_MODEL_TMP}" NBTV_SPLIT_MODEL_GOT)
    if(NOT NBTV_SPLIT_MODEL_GOT STREQUAL "${NBTV_SPLIT_MODEL_SHA256}")
      file(REMOVE "${NBTV_SPLIT_MODEL_TMP}")
      message(FATAL_ERROR "SHA-256 mismatch assembling models/261228-3.bin: got ${NBTV_SPLIT_MODEL_GOT}, expected ${NBTV_SPLIT_MODEL_SHA256}")
    endif()
    file(RENAME "${NBTV_SPLIT_MODEL_TMP}" "${NBTV_SPLIT_MODEL}")
    message(STATUS "Assembled models/261228-3.bin from split parts (SHA-256 verified)")
  endif()
endif()

add_subdirectory(core)
add_subdirectory(sim)
add_subdirectory(voice)

if(NBTV_BUILD_TOOLS)
  add_subdirectory(tools)
endif()
# 權重檔與說明：命令列工具與桌面 app 都要用，有建其中一樣就裝
if(NBTV_BUILD_TOOLS OR NBTV_BUILD_DESKTOP_APP)
  # 隨附 19 份舊版、19 份無版權 Clean-Room 現役定稿權重（含 261226-20..28 無彩色正交修正版）與模式 2 現役定稿 261228-3.bin；
  # 261224-20/30/36、261225-1/6、261226-1/2/5/6/10/11/12/13/19 與模式 2 初版歸檔 261228-1/2 不納入發行包。
  install(DIRECTORY models/ DESTINATION "${NBTV_INSTALL_MODELDIR}" FILES_MATCHING
          PATTERN "*.bin"
          PATTERN "261224-20.bin" EXCLUDE
          PATTERN "261224-30.bin" EXCLUDE
          PATTERN "261224-36.bin" EXCLUDE
          PATTERN "261225-1.bin" EXCLUDE
          PATTERN "261225-6.bin" EXCLUDE
          PATTERN "261226-1.bin" EXCLUDE
          PATTERN "261226-2.bin" EXCLUDE
          PATTERN "261226-5.bin" EXCLUDE
          PATTERN "261226-6.bin" EXCLUDE
          PATTERN "261226-10.bin" EXCLUDE
          PATTERN "261226-11.bin" EXCLUDE
          PATTERN "261226-12.bin" EXCLUDE
          PATTERN "261226-13.bin" EXCLUDE
          PATTERN "261226-19.bin" EXCLUDE
          PATTERN "261228-1.bin" EXCLUDE
          PATTERN "261228-2.bin" EXCLUDE)
  set(readmes README.md README.zh-CN.md README.ja.md README.es.md README.en.md)
  install(FILES LICENSE DESTINATION "${NBTV_INSTALL_DOCDIR}")
  if(NBTV_INSTALL_FLAT)
    # 已發佈的桌面更新器只接受頂層檔案和 models/。調整下載包內隨附文件的連結。
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${readmes})
    foreach(readme IN LISTS readmes)
      file(READ "${readme}" contents)
      string(REPLACE "](docs/HF-SSB.md)" "](HF-SSB.md)" contents "${contents}")
      string(REPLACE "](docs/ai-setup.md)" "](ai-setup.md)" contents "${contents}")
      string(REPLACE "](docs/images/audio-settings.es.png)" "](audio-settings.es.png)" contents "${contents}")
      file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/flat-docs/${readme}" "${contents}")
      install(FILES "${CMAKE_CURRENT_BINARY_DIR}/flat-docs/${readme}" DESTINATION "${NBTV_INSTALL_DOCDIR}")
    endforeach()
    install(FILES docs/HF-SSB.md docs/images/audio-settings.es.png docs/ai-setup.md docs/claude-connector.md
            DESTINATION "${NBTV_INSTALL_DOCDIR}")
  else()
    install(FILES ${readmes} DESTINATION "${NBTV_INSTALL_DOCDIR}")
    install(FILES docs/HF-SSB.md docs/ai-setup.md docs/claude-connector.md DESTINATION "${NBTV_INSTALL_DOCDIR}/docs")
    install(FILES docs/images/audio-settings.es.png DESTINATION "${NBTV_INSTALL_DOCDIR}/docs/images")
  endif()
endif()

if(NBTV_BUILD_TESTS)
  enable_testing()
  add_subdirectory(core/tests)
  add_subdirectory(voice/tests)
endif()

if(NBTV_BUILD_MACOS_APP OR NBTV_BUILD_DESKTOP_APP OR (NBTV_BUILD_TESTS AND NOT EMSCRIPTEN))
  add_library(nbtv_signal_recorder STATIC apps/shared/signal_recorder.cpp)
  target_include_directories(nbtv_signal_recorder PUBLIC apps/shared)
  find_package(Threads REQUIRED)
  target_link_libraries(nbtv_signal_recorder PRIVATE Threads::Threads)
  if(NBTV_BUILD_DESKTOP_APP OR NBTV_BUILD_MACOS_APP)
    add_library(nbtv_reporter STATIC apps/shared/freedv_reporter.cpp apps/shared/freedv_spots.cpp)
    target_include_directories(nbtv_reporter PUBLIC apps/shared)
    target_compile_definitions(nbtv_reporter PRIVATE NBTV_REPORTER_VERSION="${PROJECT_VERSION}")
    target_link_libraries(nbtv_reporter PRIVATE Threads::Threads)
    # Local MCP also needs JSON in image-only builds. Share the pinned reporter dependency.
    include(FetchContent)
    if(POLICY CMP0135)
      cmake_policy(SET CMP0135 NEW)
    endif()
    FetchContent_Declare(nbtv_yyjson
      URL https://codeload.github.com/ibireme/yyjson/tar.gz/refs/tags/0.12.0
      URL_HASH SHA256=b16246f617b2a136c78d73e5e2647c6f1de1313e46678062985bdcf1f40bb75d
      SOURCE_SUBDIR src)
    FetchContent_MakeAvailable(nbtv_yyjson)
    add_library(nbtv_yyjson STATIC "${nbtv_yyjson_SOURCE_DIR}/src/yyjson.c")
    target_include_directories(nbtv_yyjson PUBLIC "${nbtv_yyjson_SOURCE_DIR}/src")
    set(NBTV_YYJSON_LICENSE "${CMAKE_CURRENT_BINARY_DIR}/yyjson-LICENSE.txt")
    configure_file("${nbtv_yyjson_SOURCE_DIR}/LICENSE" "${NBTV_YYJSON_LICENSE}" COPYONLY)
    add_library(nbtv_mcp STATIC apps/shared/ai_setup.cpp apps/shared/receive_mcp.cpp apps/shared/mcp_transport.cpp
                              apps/shared/mcp_http.cpp apps/shared/mcp_claude.cpp)
    target_include_directories(nbtv_mcp PUBLIC apps/shared)
    target_compile_definitions(nbtv_mcp PRIVATE NBTV_MCP_VERSION="${PROJECT_VERSION}")
    target_link_libraries(nbtv_mcp PRIVATE nbtv_yyjson Threads::Threads)
    if(WIN32)
      target_link_libraries(nbtv_mcp PRIVATE advapi32 bcrypt ws2_32)
    elseif(APPLE)
      target_link_libraries(nbtv_mcp PRIVATE "-framework CoreGraphics" "-framework ImageIO" "-framework CoreFoundation")
    else()
      # S256 PKCE. Keep the desktop build independent of a specific libcrypto ABI.
      set(OPENSSL_USE_STATIC_LIBS TRUE)
      find_package(OpenSSL REQUIRED COMPONENTS Crypto)
      target_link_libraries(nbtv_mcp PRIVATE OpenSSL::Crypto)
    endif()
    if(NBTV_VOICE)
      target_link_libraries(nbtv_reporter PRIVATE nbtv_yyjson)
    endif()
    if(NOT NBTV_VOICE)
      target_compile_definitions(nbtv_reporter PRIVATE NBTV_REPORTER_DISABLED)
    elseif(APPLE)
      enable_language(OBJCXX)
      target_sources(nbtv_reporter PRIVATE apps/shared/reporter_socket_apple.mm)
      target_compile_options(nbtv_reporter PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
      target_link_libraries(nbtv_reporter PRIVATE "-framework Foundation")
    else()
      include(apps/shared/reporter_curl.cmake)
      target_sources(nbtv_reporter PRIVATE apps/shared/reporter_socket_curl.cpp)
      target_link_libraries(nbtv_reporter PRIVATE CURL::libcurl)
    endif()
  endif()
  # 兩個介面共用同一套 rigctld 通訊、能力判斷與寫入後讀回檢查。
  add_library(nbtv_cat_control STATIC apps/shared/cat_control.cpp apps/desktop/src/net.cpp)
  target_include_directories(nbtv_cat_control PUBLIC apps/shared)
  target_link_libraries(nbtv_cat_control PRIVATE Threads::Threads)
  if(WIN32)
    target_link_libraries(nbtv_cat_control PRIVATE ws2_32)
  endif()
  if(NBTV_BUILD_TESTS AND NOT EMSCRIPTEN)
    # A fake socket replaces the transport at link time; this test can never connect to a public server.
    add_executable(nbtv_test_reporter apps/shared/freedv_reporter_test.cpp apps/shared/freedv_reporter.cpp)
    target_compile_definitions(nbtv_test_reporter PRIVATE NBTV_REPORTER_VERSION="${PROJECT_VERSION}")
    target_link_libraries(nbtv_test_reporter PRIVATE Threads::Threads)
    add_test(NAME freedv_reporter COMMAND nbtv_test_reporter)
    add_test(NAME hamdv_reporter COMMAND nbtv_test_reporter --hamdv)
    if(TARGET nbtv_yyjson)
      find_package(Python3 COMPONENTS Interpreter)
      if(Python3_Interpreter_FOUND AND NOT CMAKE_CROSSCOMPILING)
        add_executable(nbtv_claude_fixture apps/shared/tests/claude_fixture.cpp)
        target_link_libraries(nbtv_claude_fixture PRIVATE nbtv_mcp)
        if(NOT APPLE)
          target_sources(nbtv_claude_fixture PRIVATE apps/desktop/src/png.cpp)
          target_include_directories(nbtv_claude_fixture PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/apps/desktop/stb")
        endif()
        add_test(NAME claude_connector COMMAND "${Python3_EXECUTABLE}"
                 "${CMAKE_CURRENT_SOURCE_DIR}/apps/shared/tests/claude_connector.py" "$<TARGET_FILE:nbtv_claude_fixture>")
        set_tests_properties(claude_connector PROPERTIES TIMEOUT 60)
      endif()
      add_executable(nbtv_test_spots apps/shared/freedv_spots_test.cpp apps/shared/freedv_spots.cpp)
      target_link_libraries(nbtv_test_spots PRIVATE Threads::Threads nbtv_yyjson)
      add_test(NAME freedv_spots COMMAND nbtv_test_spots)
      add_test(NAME hamdv_spots COMMAND nbtv_test_spots --hamdv)
    endif()
    add_executable(nbtv_test_cat_control apps/shared/cat_control_test.cpp)
    target_link_libraries(nbtv_test_cat_control PRIVATE nbtv_cat_control)
    add_test(NAME cat_control COMMAND nbtv_test_cat_control)
    add_executable(nbtv_test_signal_recording apps/shared/signal_recorder_test.cpp)
    target_include_directories(nbtv_test_signal_recording PRIVATE tools)
    target_link_libraries(nbtv_test_signal_recording PRIVATE nbtv_signal_recorder)
    add_test(NAME signal_recording COMMAND nbtv_test_signal_recording)
  endif()
endif()

if(APPLE AND NBTV_BUILD_MACOS_APP)
  add_subdirectory(apps/macos)
endif()

if(NBTV_BUILD_DESKTOP_APP)
  add_subdirectory(apps/desktop)
endif()
