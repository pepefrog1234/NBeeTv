# macOS 外殼：SwiftUI app，只透過 core/include/nbtv/nbtv.h 使用核心。
# 由根目錄的 CMakeLists.txt 在 -DNBTV_BUILD_MACOS_APP=ON 時加入。
enable_language(Swift)

set(NBTV_APP_SOURCES
  Sources/main.swift
  Sources/MuseAccount.swift
  Sources/MusePairing.swift
  Sources/MuseLink.swift
  Sources/MuseNoise.swift
  Sources/MuseNotifier.swift
  Sources/MuseSettingsView.swift
  Sources/MuseSelfTest.swift
  Sources/MCP.swift
  Sources/ClaudeEndpointCheck.swift
  Sources/ClaudeFixedStore.swift
  Sources/MCPClient.swift
  Sources/NBTVApp.swift
  Sources/AppUpdater.swift
  Sources/UpdateInstaller.swift
  Sources/AppModel.swift
  Sources/RadioEngine.swift
  Sources/CoreBridge.swift
  Sources/Voice.swift
  Sources/AudioDevices.swift
  Sources/AudioIO.swift
  Sources/PTT.swift
  Sources/CATControl.swift
  Sources/VideoSources.swift
  Sources/ImageSequence.swift
  Sources/Canvas.swift
  Sources/SequenceVideo.swift
  Sources/SignalRecording.swift
  Sources/ReceivedSpeech.swift
  Sources/RecordingDecoder.swift
  Sources/Settings.swift
  Sources/Hotkeys.swift
  Sources/Localization.swift
  Sources/Waterfall.swift
  Sources/Theme.swift
  Sources/Controls.swift
  Sources/MainWindow.swift
  Sources/SpotWindow.swift
  Sources/WindowChrome.swift
  Sources/ReceivePanels.swift
  Sources/SidePanel.swift
  Sources/SettingsWindow.swift
  Sources/AISetupGuide.swift
  Sources/SetupRadio.swift
  Sources/SetupWizard.swift
  Sources/ModeMenu.swift
  Sources/Schedule.swift
  Sources/ScheduleMenu.swift
  Sources/Demo.swift
  Sources/DebugTap.swift
  Sources/Snapshot.swift
  Sources/SelfTest.swift
)

# 內附的測試圖（96×72 的 PPM）：--snapshot 與 --selftest 用它們當畫面來源。
# 十三個模式（8 到 15、3 到 7）的模型權重檔也放進去（模式 5 和 15 共用一份，所以是十二份）；app 啟動後第一次用到時載入。少了哪一份，那個模式就不能用。
# 檔名是模型的名稱（訓練完成的年月日-當天第幾個）：依序是模式 11、12、13、14、15 用的（第五份起是給 FM 用的 192×144 大畫面；
# 模式 5 和 15 共用第五份，接著的兩份是模式 6、7 用的；接著兩份是模式 3、4 用的，都是加寬的，各 46 MB；接著三份是短波 HQ 模式 10、9、8 的）。
# 最後是接收端「合併最近幾幀」用的權重（每個畫面模型各配一份，小檔案；同樣依序是模式 11、12、13、14 的）；少了的話那個模式照原來的方式解。
set(NBTV_APP_RESOURCES
  ${PROJECT_SOURCE_DIR}/LICENSE
  ${PROJECT_SOURCE_DIR}/core/tests/data/coffee.ppm
  ${PROJECT_SOURCE_DIR}/core/tests/data/rocket.ppm
  ${PROJECT_SOURCE_DIR}/core/tests/data/cat.ppm
  ${PROJECT_SOURCE_DIR}/apps/desktop/ffmpeg/samples/voice-track.mp4
  ${PROJECT_SOURCE_DIR}/models/261123-1.bin
  ${PROJECT_SOURCE_DIR}/models/261122-3.bin
  ${PROJECT_SOURCE_DIR}/models/261122-4.bin
  ${PROJECT_SOURCE_DIR}/models/261123-4.bin
  ${PROJECT_SOURCE_DIR}/models/261125-3.bin
  ${PROJECT_SOURCE_DIR}/models/261126-2.bin
  ${PROJECT_SOURCE_DIR}/models/261126-1.bin
  ${PROJECT_SOURCE_DIR}/models/261126-4.bin
  ${PROJECT_SOURCE_DIR}/models/261126-5.bin
  ${PROJECT_SOURCE_DIR}/models/261201-3.bin
  ${PROJECT_SOURCE_DIR}/models/261201-2.bin
  ${PROJECT_SOURCE_DIR}/models/261201-1.bin
  ${PROJECT_SOURCE_DIR}/models/261202-1.bin
  ${PROJECT_SOURCE_DIR}/models/261202-2.bin
  ${PROJECT_SOURCE_DIR}/models/261202-3.bin
  ${PROJECT_SOURCE_DIR}/models/261124-10.bin
  ${PROJECT_SOURCE_DIR}/models/261124-8.bin
  ${PROJECT_SOURCE_DIR}/models/261124-9.bin
  ${PROJECT_SOURCE_DIR}/models/261124-7.bin
  # 新舊模型過渡期：同時內附全 19 份無版權（Clean-Room）現役定稿權重（含 261226-20..28 無彩色正交修正版），供雙版本自動接收與手動切換發射使用
  ${PROJECT_SOURCE_DIR}/models/261226-3.bin
  ${PROJECT_SOURCE_DIR}/models/261226-4.bin
  ${PROJECT_SOURCE_DIR}/models/261226-7.bin
  ${PROJECT_SOURCE_DIR}/models/261226-8.bin
  ${PROJECT_SOURCE_DIR}/models/261226-9.bin
  ${PROJECT_SOURCE_DIR}/models/261226-14.bin
  ${PROJECT_SOURCE_DIR}/models/261226-15.bin
  ${PROJECT_SOURCE_DIR}/models/261226-16.bin
  ${PROJECT_SOURCE_DIR}/models/261226-17.bin
  ${PROJECT_SOURCE_DIR}/models/261226-18.bin
  ${PROJECT_SOURCE_DIR}/models/261226-20.bin
  ${PROJECT_SOURCE_DIR}/models/261226-21.bin
  ${PROJECT_SOURCE_DIR}/models/261226-22.bin
  ${PROJECT_SOURCE_DIR}/models/261226-23.bin
  ${PROJECT_SOURCE_DIR}/models/261226-24.bin
  ${PROJECT_SOURCE_DIR}/models/261226-25.bin
  ${PROJECT_SOURCE_DIR}/models/261226-26.bin
  ${PROJECT_SOURCE_DIR}/models/261226-27.bin
  ${PROJECT_SOURCE_DIR}/models/261226-28.bin
  # 模式 2（短波分頻快速高畫質 192×144，100% Clean-Room 結構 4 四相位正交子空間漸進融合定稿）
  ${PROJECT_SOURCE_DIR}/models/261228-3.bin
)
list(APPEND NBTV_APP_RESOURCES
  "${CMAKE_CURRENT_SOURCE_DIR}/MuseNotices/Apache-2.0.txt"
  "${CMAKE_CURRENT_SOURCE_DIR}/MuseNotices/Muse-NOTICE.txt")
# 語音編解碼器與 FreeDV Reporter 使用的第三方程式授權
list(APPEND NBTV_APP_RESOURCES ${NBTV_YYJSON_LICENSE})
if(NBTV_VOICE)
  list(APPEND NBTV_APP_RESOURCES
    ${PROJECT_SOURCE_DIR}/voice/LICENSES/rade_c-LICENSE.txt
    ${PROJECT_SOURCE_DIR}/voice/LICENSES/rade_c-source-notice.txt
    ${PROJECT_SOURCE_DIR}/voice/LICENSES/opus-COPYING.txt
    ${PROJECT_SOURCE_DIR}/voice/LICENSES/nora-mondrian-LICENSE.txt)
endif()
# （CMake 的 Swift＋Ninja 不會照 MACOSX_PACKAGE_LOCATION 複製資源，所以在下面建置完成後自己複製。）

# 介面的翻譯：原始碼裡寫的是繁體中文，其他語言在 Localization/<語言>.lproj/Localizable.strings；
# 每個語言另外有一份 InfoPlist.strings（app 的名稱，以及系統詢問相機、麥克風權限時的說明）。
# 啟動時系統照使用者的語言從這幾個裡挑一個，都不合就用英文（Info.plist 的開發語言是 en）。
set(NBTV_APP_LANGUAGES zh-Hant zh-Hans ja es en)
set(NBTV_APP_STRINGS "")
set(NBTV_APP_LPROJ_COMMANDS "")
foreach(language ${NBTV_APP_LANGUAGES})
  list(APPEND NBTV_APP_STRINGS
    "${CMAKE_CURRENT_SOURCE_DIR}/Localization/${language}.lproj/Localizable.strings"
    "${CMAKE_CURRENT_SOURCE_DIR}/Localization/${language}.lproj/InfoPlist.strings")
  list(APPEND NBTV_APP_LPROJ_COMMANDS
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/Localization/${language}.lproj"
            "$<TARGET_BUNDLE_CONTENT_DIR:nbtv_mac>/Resources/${language}.lproj")
endforeach()
# 找得到 python3 的話，每次建置都檢查翻譯齊不齊（原始碼裡的每一句在每個語言都有、要填的值對得上）；有問題就建不過。
find_program(NBTV_PYTHON3 python3)
set(NBTV_APP_STRINGS_CHECK "")
if(NBTV_PYTHON3)
  set(NBTV_APP_STRINGS_CHECK COMMAND ${NBTV_PYTHON3} "${CMAKE_CURRENT_SOURCE_DIR}/Localization/check_strings.py")
endif()

# Swift 匯入的 C 標頭：列進來，標頭改了才會重新編譯。
set(NBTV_APP_HEADERS
  ${PROJECT_SOURCE_DIR}/apps/shared/cat_control.h
  ${PROJECT_SOURCE_DIR}/apps/shared/freedv_reporter.h
  ${PROJECT_SOURCE_DIR}/apps/shared/signal_recorder.h
  CNBTV/nbtv_shim.h
  ${PROJECT_SOURCE_DIR}/apps/shared/receive_mcp.h
  ${PROJECT_SOURCE_DIR}/apps/shared/ai_setup.h
  CNBTV/module.modulemap
  ${PROJECT_SOURCE_DIR}/core/include/nbtv/nbtv.h
  ${PROJECT_SOURCE_DIR}/core/include/nbtv/icom_lan.h
  ${PROJECT_SOURCE_DIR}/voice/include/nbtv/voice.h
  ${PROJECT_SOURCE_DIR}/voice/include/nbtv/pause.h
)
set_source_files_properties(${NBTV_APP_HEADERS} PROPERTIES HEADER_FILE_ONLY ON)

# App 圖示：Apple Icon Composer 的 AppIcon.icon（macOS 26 Liquid Glass＋淺／深色），由 actool 編成 Assets.car 與 AppIcon.icns；
# 沒有完整 Xcode（只有 Command Line Tools）或舊版 actool 時，自動改用預編好的 AppIcon.icns。
set(NBTV_APP_ICON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/AppIcon.icon")
set(NBTV_APP_ICON_FALLBACK "${CMAKE_CURRENT_SOURCE_DIR}/AppIcon.icns")
set(NBTV_APP_ICON_DEPS
  "${NBTV_APP_ICON_DIR}/icon.json"
  "${NBTV_APP_ICON_DIR}/Assets/layer0.png"
  "${NBTV_APP_ICON_DIR}/Assets/layer2.png"
  "${NBTV_APP_ICON_DIR}/Assets/layer3.png"
  "${NBTV_APP_ICON_FALLBACK}"
)
set(NBTV_APP_ICON_TARGET "${CMAKE_OSX_DEPLOYMENT_TARGET}")
if(NOT NBTV_APP_ICON_TARGET)
  set(NBTV_APP_ICON_TARGET "14.0")
endif()

add_executable(nbtv_mac MACOSX_BUNDLE ${NBTV_APP_SOURCES} ${NBTV_APP_HEADERS})
# 翻譯檔與圖示改了也要重新連結一次，下面「建置完成後」的那幾步（檢查、複製、編圖示、簽章）才會再跑
set_property(TARGET nbtv_mac APPEND PROPERTY LINK_DEPENDS ${NBTV_APP_RESOURCES} ${NBTV_APP_STRINGS} ${NBTV_APP_ICON_DEPS} "${CMAKE_CURRENT_SOURCE_DIR}/Localization/check_strings.py")

set_target_properties(nbtv_mac PROPERTIES
  OUTPUT_NAME "NBTV"
  Swift_MODULE_NAME "NBTVApp"
  Swift_LANGUAGE_VERSION 5
  MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.in"
  MACOSX_BUNDLE_BUNDLE_NAME "NBeeTV"
  MACOSX_BUNDLE_GUI_IDENTIFIER "tw.hf-nbtv.mac"
  MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
  MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
)

# 最低支援的系統版本：CMake 的 Swift 支援（Ninja）不會把 CMAKE_OSX_DEPLOYMENT_TARGET 交給 swiftc，
# 所以有指定時在這裡自己轉成 -target（例如 -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0）。
# 沒有指定時 swiftc 與 C++ 編譯器都以建置這台機器的系統版本為準。
if(CMAKE_OSX_DEPLOYMENT_TARGET)
  if(CMAKE_OSX_ARCHITECTURES AND NOT CMAKE_OSX_ARCHITECTURES MATCHES ";")
    set(NBTV_APP_ARCH "${CMAKE_OSX_ARCHITECTURES}")
  else()
    set(NBTV_APP_ARCH "${CMAKE_SYSTEM_PROCESSOR}")
  endif()
  set(NBTV_APP_TRIPLE "${NBTV_APP_ARCH}-apple-macosx${CMAKE_OSX_DEPLOYMENT_TARGET}")
  target_compile_options(nbtv_mac PRIVATE -target ${NBTV_APP_TRIPLE})
  target_link_options(nbtv_mac PRIVATE -target ${NBTV_APP_TRIPLE})
endif()

# Swift 經由 CNBTV/module.modulemap 匯入 nbtv.h。
target_include_directories(nbtv_mac PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/CNBTV")
# 核心是 C++ 靜態函式庫；CMake 看到它的連結語言是 C++，會自動帶上 -lc++。
# 語音的編解碼器（voice/）是選用的：沒有打開 -DNBTV_VOICE=ON 時連結到的是空殼，介面上不會出現「同時送語音」。
target_link_libraries(nbtv_mac PRIVATE nbtv_mcp nbtv_reporter nbtv_cat_control nbtv_signal_recorder nbtvcore nbtvvoice nbtv_icom_lan)

# ad-hoc 簽章：系統的相機／麥克風權限需要 bundle 有簽章才認得。
# swiftc 會把相依檔（NBTV.d）寫在執行檔旁邊，也就是 bundle 的 Contents/MacOS 裡；簽章前要先拿掉。
add_custom_command(TARGET nbtv_mac POST_BUILD
  ${NBTV_APP_STRINGS_CHECK}
  COMMAND ${CMAKE_COMMAND} -E rm -f "$<TARGET_FILE:nbtv_mac>.d"
  # Resources 每次重新建立：換了權重檔的版本時，舊的那一份才不會留在 bundle 裡
  COMMAND ${CMAKE_COMMAND} -E rm -rf "$<TARGET_BUNDLE_CONTENT_DIR:nbtv_mac>/Resources"
  COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_BUNDLE_CONTENT_DIR:nbtv_mac>/Resources"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${NBTV_APP_RESOURCES} "$<TARGET_BUNDLE_CONTENT_DIR:nbtv_mac>/Resources"
  ${NBTV_APP_LPROJ_COMMANDS}
  COMMAND /bin/sh -c "set -e; out=\"$1\"; res=\"$2\"; src=\"$3\"; fallback=\"$4\"; target=\"$5\"; rm -rf \"$out\"; mkdir -p \"$out\"; if xcrun --find actool >/dev/null 2>&1 && xcrun actool \"$src\" --compile \"$out\" --output-format human-readable-text --errors --output-partial-info-plist \"$out/partial.plist\" --app-icon AppIcon --include-all-app-icons --enable-on-demand-resources NO --development-region en --target-device mac --minimum-deployment-target \"$target\" --platform macosx >/dev/null 2>&1 && [ -f \"$out/Assets.car\" ]; then cp -f \"$out/Assets.car\" \"$res/Assets.car\"; if [ -f \"$out/AppIcon.icns\" ]; then cp -f \"$out/AppIcon.icns\" \"$res/AppIcon.icns\"; else cp -f \"$fallback\" \"$res/AppIcon.icns\"; fi; else cp -f \"$fallback\" \"$res/AppIcon.icns\"; fi"
          _ "${CMAKE_CURRENT_BINARY_DIR}/AppIcon" "$<TARGET_BUNDLE_CONTENT_DIR:nbtv_mac>/Resources" "${NBTV_APP_ICON_DIR}" "${NBTV_APP_ICON_FALLBACK}" "${NBTV_APP_ICON_TARGET}"
  COMMAND codesign --force --sign - "$<TARGET_BUNDLE_DIR:nbtv_mac>"
  COMMENT "檢查翻譯、複製資源並做 ad-hoc 簽章：NBTV.app"
  VERBATIM)

# 第二個 app（-DNBTV_MACOS_SECOND_APP=ON）：同一台電腦要同時開兩個、兩部電台互相收發時用。
# 內容是 NBTV.app 的複本，程式完全相同，只改 Info.plist 的名稱與識別碼再重新簽章；
# 識別碼不同，設定（UserDefaults）與系統的麥克風、相機權限就各自獨立。
# NBTVInstance 是自己加的鍵：程式看到它，就在設定視窗的標題標明是哪一個 app。
if(NBTV_MACOS_SECOND_APP)
  set(NBTV_APP2_DIR "${CMAKE_CURRENT_BINARY_DIR}/NBTV 2.app")
  set(NBTV_APP2_PLIST "${NBTV_APP2_DIR}/Contents/Info.plist")
  add_custom_target(nbtv_mac2 ALL
    COMMAND ${CMAKE_COMMAND} -E rm -rf "${NBTV_APP2_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "$<TARGET_BUNDLE_DIR:nbtv_mac>" "${NBTV_APP2_DIR}"
    COMMAND plutil -replace CFBundleIdentifier -string "tw.hf-nbtv.mac2" "${NBTV_APP2_PLIST}"
    COMMAND plutil -replace CFBundleName -string "NBeeTV 2" "${NBTV_APP2_PLIST}"
    COMMAND plutil -replace CFBundleDisplayName -string "NBeeTV 2" "${NBTV_APP2_PLIST}"
    COMMAND plutil -replace NBTVInstance -string "2" "${NBTV_APP2_PLIST}"
    # 各語言的名稱在 InfoPlist.strings 裡：每一份都在後面加上「 2」。plutil 不能把檔案寫回原來「"鍵" = "值";」的格式，
    # 所以先轉成 XML 再改（.strings 是 XML 的格式系統照樣讀得懂）
    COMMAND /bin/sh -c "for f in \"$0\"/Contents/Resources/*.lproj/InfoPlist.strings; do n=$(plutil -extract CFBundleDisplayName raw -o - \"$f\") && plutil -convert xml1 \"$f\" && plutil -replace CFBundleDisplayName -string \"$n 2\" \"$f\" || exit 1; done" "${NBTV_APP2_DIR}"
    COMMAND codesign --force --sign - "${NBTV_APP2_DIR}"
    COMMENT "複製成第二個 app 並重新簽章：NBTV 2.app"
    VERBATIM)
  add_dependencies(nbtv_mac2 nbtv_mac)
endif()
