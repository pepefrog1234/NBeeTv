# NBeeTV

**繁體中文** · [简体中文](README.zh-CN.md) · [日本語](README.ja.md) · [Español](README.es.md) · [English](README.en.md)

NBeeTV 讓業餘無線電台透過音訊收發彩色畫面，也能把語音和畫面一起送出。在短波 SSB 上，可以每 0.67 秒更新一張小圖，或用 10 秒逐步收齊一張 288×216 的照片。在 VHF／UHF FM 上，則可以每約 1 秒傳一張 192×144 的畫面。鏡頭、影片與圖片序列都能當作來源。

[下載桌面版與命令列工具](https://github.com/pepefrog1234/NBeeTv/releases/latest) · [v0.5.3 更新內容](https://github.com/pepefrog1234/NBeeTv/releases/tag/v0.5.3)

![NBeeTV 的 macOS 接收畫面，包含收到的圖片、瀑布圖與接收歷史](docs/images/app-receiving.zh-Hant.png)

畫面由神經網路轉成一組數值，再由 OFDM 載波送出。接收端用相符的模型還原圖片，並顯示訊雜比與同步狀態，方便對照畫面品質和當下的收訊條件。

## 下載與安裝

正式版已附上影像模型與 RADE 語音編解碼器。請在發佈頁依作業系統和處理器選檔，Apple 晶片與 Windows on Arm 選 `arm64`，Intel 或 AMD 電腦選 `x86_64`。

| 平台 | 發佈檔名結尾 | 如何啟動 |
| --- | --- | --- |
| macOS 14 以上 | `-macos-arm64-app.zip` 或 `-macos-x86_64-app.zip` | 解壓，把已通過 Apple 公證的 `NBTV.app` 拖到「應用程式」。 |
| Windows 10／11 x64、Windows 11 Arm64 | `-windows-x86_64.zip` 或 `-windows-arm64.zip` | 解壓後開啟 `nbtv-gui.exe`，保留同層的 `models/`。已附命令列工具與 FFmpeg。 |
| Linux x86_64／arm64 | `-linux-x86_64.tar.gz` 或 `-linux-arm64.tar.gz` | 解壓後執行 `./nbtv-gui`，保留同層的 `models/`。圖形介面需要 glibc 2.35 以上，讀寫影片需另裝 FFmpeg。 |
| macOS 11 以上，僅命令列 | `-macos-arm64.tar.gz` 或 `-macos-x86_64.tar.gz` | 解壓後在終端機執行工具。 |

從 v0.3.1 升級需要手動下載一次。從 v0.4.0 起，桌面 App 會提示新的正式版，經你同意後才下載並核對 SHA-256，等收發空檔再重新啟動。

## 第一次收發

1. **接上電台音訊。** 在設定填入呼號。在「音訊」選擇輸入裝置來接收電台的聲音，輸出裝置用來把聲音送往電台。macOS 首次接收須允許麥克風權限。短波使用上邊帶（USB）或對應的數據模式，濾波器涵蓋 352–2648 Hz，關閉語音壓縮與降噪。發射音量調到電台的 ALC 不動作。
2. **先收圖。** 在主視窗的「收發模式」選一個短波或 FM 模式。App 會在所選類別內自動辨識對方的模式。收到的圖片會出現在主畫面與「最近收到」。
3. **設定發射控制。** 使用電台 VOX 可選「不控制」，也可用序列埠 RTS／DTR、透過 Hamlib 傳 CAT 指令，或連線到既有的 `rigctld`。使用 CAT 時按「測試 CAT PTT」，電台會短暫進入發射後放開，方便核對控制連線。
4. **送出畫面。** 在右側選鏡頭、影片檔或圖片序列，確認預覽後按「開始發射」。圖片序列會預先準備下一張，讓換圖時訊號保持連續。「畫布」可在畫面加上會自動換行的文字，定時發射可安排播出時間。

要把接收結果帶走，可在「最近收到」按「選取」，勾選需要的圖片後儲存為 MP4。影片依接收先後排列。畫面顯示和影片匯出可分別選擇是否在左上角印上每一張的訊雜比（SNR）與接收模型名稱。

## 選擇收發模式

「收發模式」決定發射用的模式，也決定接收器搜尋的範圍。**選短波只搜尋 8–14，選 FM 只搜尋 3–7 和 15。** 在同一類別內換模式會保留接收同步，切換短波與 FM 時才會重新搜尋。以下是只傳畫面時的尺寸與時間。

| 通道 | 模式 | 畫面 | 每張時間 | 適合的用途或差異 |
| --- | --- | --- | --- | --- |
| 短波 | 14 | 96×72 | 0.67 秒 | 快速更新鏡頭或圖片序列。 |
| 短波 | 12 | 96×72 | 1.04 秒 | 約每秒一張，比模式 14 保留更多細節。 |
| 短波 | 11、13 | 96×72 | 2.72 秒 | 兩者傳送時間相同，模式 13 的網路較大，解碼運算量較高。 |
| 短波 | **8** | **192×144** | **5.44 秒** | 固定分兩組傳送（每組 2.72 秒），收到第一組即可預覽。 |
| 短波 | **9** | **288×216** | **10.00 秒** | 固定分四組傳送，收到第一組即可預覽。 |
| 短波 | **10** | **288×216** | **10.88–29.92 秒** | 每張可選 4–11 組，每組 2.72 秒。後續各組會補上同一張圖的細節。 |
| FM | 3 | 96×72 | 0.67 秒 | 快速傳小圖。 |
| FM | 4 | 192×144 | 1.01 秒 | 約每秒一張大圖，對電腦的運算需求較高。 |
| FM | 5、6、7 | 192×144 | 依序 2.29、2.88、4.43 秒 | 三種速度，傳送時間較長的模式可保留更多細節。 |
| FM | 15 | 192×144 | 2.72 秒 | 帶導頻，可用下方 IC-705 的實收紀錄對照。 |

收發雙方須具備相符的影像模型。模式 8、9、10 即使漏掉部分組，也能用已收到的組重建，收齊的組數會影響畫質。

## 把語音或影片對白一起送出

在兩端開啟「同時送語音」，並選相同的語音版面。若要傳影片對白，發射來源選「影片檔」，再將「語音來源」從「麥克風」切到「影片音軌」。

| 通道與版面 | 可用的語音來源 | 對圖片的影響 |
| --- | --- | --- |
| 短波「疊加 V1」 | 麥克風、影片音軌 | 語音標稱功率設為比畫面低 2 dB，維持原本的圖片速度，只收圖的電台也能接收。 |
| 短波「疊加 V2」 | 麥克風、影片音軌 | 模式 11 將語音設為比畫面低 4.5 dB，其他短波模式低 3 dB（v0.4.0 全部低 3 dB）。圖片維持原速，只收圖的電台也能接收。 |
| FM「標準」／「窄」 | 麥克風、影片音軌 | RADE V2 語音和畫面分佔不同頻帶，每張圖片的時間分別為表列值的 1.5 倍與 1.8 倍。 |

影片中的 8 kHz 與 16 kHz 音軌都已通過收發測試。App 會在音量保護後將整條影片音軌再衰減 5 dB。編碼器輸入峰值上限為 −27 dBFS，發射時可在音軌電平表查看。接收端由 FARGAN 重建 16 kHz 語音，適合傳對白。RADE V2 目前使用實驗波形，收發兩端請用相容版本。短波多徑衰落下，混音可能讓圖片少收幾組，語音接收器也可能漏判或重複回報結束標記。[短波疊加測試與功率比較](docs/TECHNICAL.md#hf-voice-overlay)

## 模擬結果

![同一張照片經模擬短波通道後，三個模式在不同訊雜比下的畫質](docs/images/reception.png)

左欄是原圖，右側各欄是 20、10、5、0 dB 的雙徑衰落模擬。由上到下為模式 14、12、11，每格取已收到畫面中畫質居中的一張。弱訊號下常見的是細節逐漸變糊，也可能失去同步而漏圖。

**實際電台錄音**另有兩組可比較的資料。模式 12、13、14 有 7 與 14 MHz 短波的 KiwiSDR 錄音。模式 15 則有 IC-705 在 430.300 MHz FM-D 錄下的 35 分 30 秒樣本，解出 285 張畫面，其中 262 張通過標頭校驗。這段錄音的總發射張數未知。[技術說明與原片比對](docs/TECHNICAL.md)

## 不接電台，先用命令列收一張圖

以下以 macOS／Linux 的終端機示範，在解壓後的命令列工具目錄執行。它會下載專案的 96×72 測試圖，以模式 14 送三次，加入可重現的短波多徑衰落，再將解出的 PPM 圖片存進 `received/`。

```sh
curl -fL https://raw.githubusercontent.com/pepefrog1234/NBeeTv/v0.5.3/core/tests/data/coffee.ppm -o coffee.ppm
./nbtv-tx --mode 14 --call N0CALL --frames 3 --out tx.wav coffee.ppm
./nbtv-chan --channel poor --snr 10 --seed 42 tx.wav rx.wav
mkdir -p received
./nbtv-rx --out-dir received rx.wav
```

以上範例應收到三張圖，呼號皆為 N0CALL。自己的電台錄音也可交給 `nbtv-rx`，支援 12 或 48 kHz WAV。另有 `nbtv-sim` 可批次統計收圖率與畫質，`nbtv-learned` 可單獨測影像模型，`nbtv-voice` 與 `nbtv-duplex` 可用檔案測試語音編解碼與混音。命令列的短波語音功率可用 `nbtv-duplex mux` 的 `--voice-gain` 選項調整。

若電台錄下的是 8 kHz WAV（例如 IC-705），先用 `ffmpeg -i radio-8k.wav -ar 12000 -ac 1 -c:a pcm_s16le radio-12k.wav` 轉成 12 kHz，再將 `radio-12k.wav` 交給 `nbtv-rx`。

## 開發與文件

核心使用 C++20，需 CMake 3.20 以上。在原始碼根目錄執行以下命令可建置命令列工具並跑測試。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

自行建置桌面 App 時，macOS 啟用 `NBTV_BUILD_MACOS_APP`，Windows／Linux 啟用 `NBTV_BUILD_DESKTOP_APP`。要包含語音，再於 CMake 設定時加入 `-DNBTV_VOICE=ON`。

- [macOS 操作與建置](apps/macos/README.md) · [Windows／Linux 操作與建置](apps/desktop/README.md)
- [OFDM、通道模擬與實收數據](docs/TECHNICAL.md) · [模型、訓練與權重](tools/learned/README.md)
- [BX4ACP 收聽卡](https://nbeetv.yakumo.tw)可上傳電台錄音並申請帶數位簽章的收聽卡。[自行架設收聽卡網站](apps/web/README.md)

程式碼採 [GNU GPL 第 3 版](LICENSE)。影像模型以 COCO 照片訓練，照片授權依各作者而異。語音模組使用的 rade_c 與 Opus 另附[第三方授權](voice/LICENSES/README.md)。
