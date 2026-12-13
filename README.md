# NBeeTV

**繁體中文** · [简体中文](README.zh-CN.md) · [日本語](README.ja.md) · [Español](README.es.md) · [English](README.en.md)

NBeeTV 是給業餘無線電用的窄頻電視（NBTV）軟體：透過電台的音訊收發彩色畫面，也能同時講話。短波 SSB 上最快每 0.67 秒一張畫面，VHF／UHF FM 上約每秒一張 192×144；想要清楚的照片，也能用 10 秒漸進收齊一張 288×216。macOS、Windows、Linux 都有圖形介面。

[下載最新版](https://github.com/pepefrog1234/NBeeTv/releases/latest) · [v0.8.1 更新內容](https://github.com/pepefrog1234/NBeeTv/releases/tag/v0.8.1)

![NBeeTV 的 macOS 接收畫面：收到的圖片、訊號資訊、最近收到與音訊瀑布圖](docs/images/app-receiving.zh-Hant.png)

## 亮點

- **訊號變弱時，畫面是變糊，不是消失。** 類神經網路把畫面直接編成 OFDM 載波上的數值，不經過量化，也沒有「解不出來就整張丟掉」的糾錯碼。訊雜比愈低細節愈少，但多半還看得出內容。畫面不動時，接收端會合併最近幾幀，弱訊號下更清楚。
- **在真的電台上收過。** 短波 7、14 MHz 經公開網路 SDR（KiwiSDR）接收的八段錄音共 13 分鐘，收回 734 張畫面；FM 一對電台、接收端帶著移動的兩小時錄音，收到超過 1,200 張。
- **要快、要清楚都有。** 短波最快每 0.67 秒一張 96×72，適合鏡頭與影片。模式 8、9、10 把一張 192×144 或 288×216 的照片分組送出：收到第一組就有預覽，之後每一組補上細節，漏掉幾組也能用收到的重建。
- **語音和畫面一起送。** 勾選「影像疊加語音」後，FreeDV 的 RADE V2 數位語音和畫面分頻共用一個語音通道。影片檔的對白也能當語音來源。純語音通話可選 RADE V1 或 V2。
- **錄下來的訊號直接解（v0.6.0）。** 電台 SD 卡或網路 SDR 錄的聲音檔拖進視窗就開始解，畫面模式會自動辨識，也不必先轉取樣率。
- **上線要用的都在 App 裡。** 鏡頭、影片檔、圖片序列都能當發射來源；「畫布」在畫面上印呼號，「定時發射」排定播出時間。PTT 支援電台的 VOX、序列埠 RTS／DTR、透過 Hamlib 送的 CAT 指令，或已經在執行的 `rigctld`；用 CAT 指令或 `rigctld` 時，App 意外結束也有看門的程序替你放開 PTT。
- **三個平台、五種語言。** macOS App 經過 Apple 公證；Windows（x64、Arm64）與 Linux（x86_64、arm64）有同樣版面的桌面 App，另附命令列工具。介面有繁體中文、简体中文、日本語、Español、English。App 會提示新版，經你同意才下載並核對 SHA-256。
- **完全開放。** 程式採 GPL-3.0，影像模型的權重和訓練程式都在版本庫裡。

## 下載與安裝

到[發佈頁](https://github.com/pepefrog1234/NBeeTv/releases/latest)依作業系統與處理器選檔：Apple 晶片與 Windows on Arm 選 `arm64`，Intel 或 AMD 的電腦選 `x86_64`。下載包已附上影像模型與 RADE 語音編解碼器。

| 平台 | 檔名結尾 | 怎麼開始用 |
| --- | --- | --- |
| macOS 14 以上 | `-macos-arm64-app.zip` 或 `-macos-x86_64-app.zip` | 解壓縮，把經過 Apple 公證的 `NBTV.app` 拖到「應用程式」。 |
| Windows 10／11 x64、Windows 11 Arm64 | `-windows-x86_64.zip` 或 `-windows-arm64.zip` | 先把 ZIP 整個解壓縮，再開解出來的 `nbtv-gui.exe`（不要在 ZIP 裡直接開），旁邊的 `models/` 要留著。已附命令列工具與 FFmpeg。 |
| Linux x86_64／arm64 | `-linux-x86_64.tar.gz` 或 `-linux-arm64.tar.gz` | 解壓縮後執行 `./nbtv-gui`，旁邊的 `models/` 要留著。圖形介面需要 glibc 2.35 以上；用影片檔發射、存影片、解 WAV 以外的錄音要另外裝 FFmpeg。 |
| macOS 11 以上，只要命令列 | `-macos-arm64.tar.gz` 或 `-macos-x86_64.tar.gz` | 解壓縮後在終端機執行。 |

- v0.4.0 以後的 App 會提示新版，經你同意才下載並核對 SHA-256，等收發空檔再重新啟動。更早的版本請手動下載一次。
- Windows 或 Linux 的 App 如果模式選單打不開、寫著「沒有可以用的模式」，表示旁邊找不到 `models/`：請把壓縮檔整個解開，從解開的資料夾啟動。

## 第一次收發

首次安裝後開啟 App 時會看到「設定精靈」。它會依電台型號引導你接線、選擇收發用的音訊裝置，並設定電台模式。稍後也可以從「設定」開啟精靈。

1. **接上電台的音訊。** 在設定填入呼號；「音訊」的輸入裝置接收電台的聲音，輸出裝置把聲音送往電台。macOS 第一次接收時要允許使用麥克風。短波 SSB [各頻段收發一律使用上邊帶（USB）](docs/HF-SSB.md)，包括 160、80、40 米。數據模式請選 USB-D 或 DATA-U。濾波器要涵蓋 352–2648 Hz，關掉語音壓縮與降噪；發射音量調到電台的 ALC 不動作。在「設定 → 音訊」可分別指定四項裝置：電台的輸入與輸出、你講話用的麥克風，以及播放接收語音的喇叭。每一項選「系統預設」才會使用電腦的預設裝置。
2. **先收收看。** 選好電台音訊輸入，按右側的「影像」。App 會自動辨識短波、FM、純圖及帶 RADE V2 語音的訊號，收到的圖片出現在主畫面與「最近收到」。
3. **設定 PTT。** 用電台的 VOX 就選「不控制（VOX）」；也可以用序列埠的 RTS／DTR、透過 Hamlib 送 CAT 指令，或連到已經在執行的 `rigctld`。按「測試 CAT PTT」，電台會短暫發射再放開，確認連線正常。
4. **送出畫面。** 在右側選鏡頭、影片檔或圖片序列，看過預覽後按「開始發射」。圖片序列會先準備好下一張，換圖時訊號不中斷。「畫布」可以在畫面上印字（太長會自動換行），「定時發射」可以排定播出的時間。

**用 CAT 調整電台。** 在「PTT 控制」選用 VOX 或 RTS／DTR 時，主視窗會隱藏 CAT 按鈕，請在電台上手動調頻。選用序列埠 CAT 或 `rigctld` 時，先關閉定時發射。在接收時開啟「CAT」，面板會自動讀取一次電台狀態。按「讀取電台」可手動更新。讀取不會送出 PTT 指令。在頻率欄輸入 kHz 數值（例如 `7128.005`），按 Enter／Return 或點「設定頻率」即可調頻。點選電台支援的 USB-D（DATA-U）或 FM-D 就會立即切換模式。一般 USB 和 FM 只顯示目前狀態。每次變更都會讀回確認。

**FLEX-6600 搭配 [SmartSDR for Mac](https://documents.roskosch.de/smartsdr-mac/)** 時，啟用 Hamlib（rigctld）服務，在 VFO A 選擇要控制的 Slice。同一台 Mac 上的 NBeeTV 可使用 `127.0.0.1` 和服務顯示的連接埠（例如 `4532`）。「Programs may」選「Read and tune」即可調頻，若要透過同一連線控制 PTT，請選「Read, tune and transmit」。開啟 CAT 後請核對面板顯示的 Slice。若在 SmartSDR 切換了 Slice，請按「讀取電台」更新。

發射前或發射中可選通聯標記。代碼 **1 = CQ、2 = QSY、3 = 73**，0 代表無標記。QSY 輸入目的頻率（kHz，可到 0.001 kHz），例如 `7128.005`。短波 SSB 的公告與 QSY 都以電台在 USB 模式下顯示的頻率為準，無須加減音頻偏移。從下一張開始編碼的圖片起，每張圖及每個 HQ 組都會重送所選標記。再按一次目前的標記即可取消，也可直接改選其他標記。停發時會清除標記。接收端在呼號旁顯示標記，QSY 頻率供對方參考。

收到的畫面可以存成 PNG，或在「最近收到」按「選取」勾幾張，照收到的順序存成 MP4。主畫面與影片的左上角要不要標出每一張的訊雜比與接收模型名稱，可以分開設定。啟用影片標籤時，還會印出每張圖的本地接收日期（年-月-日）。

要清空「最近收到」，按「清除…」再按「清除全部」。已存檔的圖片和等待確認時新收到的圖片都會保留。

## 收發模式

選擇「影像」後，「發射模式」決定下一次發射使用的模式。接收器會持續辨識短波模式 8–14 與 FM 模式 3–7、15。下表是只傳畫面時的大小與時間。

| 通道 | 模式 | 畫面 | 每張 | 用途或差別 |
| --- | --- | --- | --- | --- |
| 短波 | 14 | 96×72 | 0.67 秒 | 最快，適合鏡頭或圖片序列。 |
| 短波 | 12 | 96×72 | 1.04 秒 | 約每秒一張，細節比模式 14 多。 |
| 短波 | 11、13 | 96×72 | 2.72 秒 | 兩者一樣長；模式 13 的網路較大，解碼的運算量較高。 |
| 短波 | **8** | **192×144** | **5.44 秒** | 分兩組送（每組 2.72 秒），收到第一組就有預覽。 |
| 短波 | **9** | **288×216** | **10.00 秒** | 分四組送，收到第一組就有預覽。 |
| 短波 | **10** | **288×216** | **10.88–29.92 秒** | 每張選送 4–11 組（每組 2.72 秒），後面的組補上同一張圖的細節。 |
| FM | 3 | 96×72 | 0.67 秒 | 快速傳小圖。 |
| FM | 4 | 192×144 | 1.01 秒 | 約每秒一張大圖，電腦的運算量較高。 |
| FM | 5、6、7 | 192×144 | 2.29、2.88、4.43 秒 | 三種速度，愈慢細節愈多。 |
| FM | 15 | 192×144 | 2.72 秒 | 帶導頻的版本，有 IC-705 的實收紀錄（見下面）。 |

收發兩端要有相同的影像模型（下載包都附上了）。模式 8、9、10 漏掉幾組時，仍會用收到的組重建，收到愈多組畫面愈清楚。

## 語音和畫面一起送

在發射端按「影像」，勾選「影像疊加語音」並選擇版面。只送畫面時取消勾選即可。發射來源是影片檔時，「語音來源」可以從「麥克風」換成「影片音軌」，把影片的對白一起送出。發射來源換成鏡頭或圖片序列時，會自動換回「麥克風」。

| 通道 | 版面 | 頻率怎麼分 | 每張畫面的時間 |
| --- | --- | --- | --- |
| 短波模式 8–14 | 「短波分頻 V2」 | 語音 360–1220 Hz，畫面 1335–2611 Hz | 模式 11–14 依序 4.896、1.872、4.896、1.200 秒；模式 8、9、10 可選單組（4.896、4.608、4.896 秒）或原本的多組 |
| FM | 「標準」或「窄」 | 語音與畫面各佔一段頻帶 | 上表時間的 1.5 倍（標準）或 1.8 倍（窄） |

- 以上分頻版面的語音用 FreeDV 的 RADE V2，接收端重建 16 kHz 的語音，適合對白。RADE V2 的波形還是實驗版，兩端請用相容的版本。
- macOS、Windows 和 Linux 都能把收到的畫面匯出為 MP4。所選收圖時段內有解出的語音時，影片會附上 AAC 音軌。
- v0.6.0 拿掉了實測效果不好的短波「疊加 V1」「疊加 V2」，原本的設定會自動換成「短波分頻 V2」。對方若還用舊版的疊加發射，收得到圖片，收不到語音。

### 發射中暫停影像，繼續講話

手動發射時，選用「短波分頻 V2」和「麥克風」即可按「暫停影像」。App 會送完目前這張再暫停。HQ 模式 8–10 只等目前這一組送完（最多約 4.9 秒），少送幾組的圖片會少一些細節。按「恢復影像」從下一張繼續，按「停止發射」結束這次發射。FM、影片音軌和定時發射不提供這項功能。

預設在影像送完後，語音會從分頻的 790 Hz 切到標準 RADE V2（標稱中心 1500 Hz）。恢復送圖前會切回分頻。App 全程保持 PTT，使用 VOX 時則取決於電台設定。**切換時語音會短暫中斷**，請等對方重新同步再講話。兩端都用 USB，電台顯示頻率不變。

- **NBeeTV v0.8.1 接收端**請留在「影像」。先收到分頻語音後，即時接收和錄音解碼都會自動跟隨切換。若從純語音段開始收聽，請選「純語音 V2」。
- **其他軟體**選標準 RADE V2（Horizon 選 **RADEV2**），可聽到暫停期間的語音。僅支援 V1 的電台仍需另用「純語音 V1」通聯。
- **與舊版分頻接收端通聯**或希望語音不中斷時，發射前到「設定 → 音訊」關閉「暫停影像時切換標準 RADE V2」。語音就會全程留在原分頻頻帶。

## 純語音通話

發射按鈕上方有「影像」和「純語音」兩個按鈕。切換時不會觸發 PTT，發射期間無法切換。

1. 按「純語音」旁的 ▾ 選擇 V1 或 V2，兩端要用相同版本。預設為 V2，重新開啟 App 會記住上次的選擇。在「影像」下選版本只會設定按鈕，仍可收圖。
2. 按「純語音 V1」或「純語音 V2」切換。影片會暫停，即時接收和解錄音都只解語音，「最近收到」裡的圖片會保留。解錄音時請選錄製時的版本。
3. 按「開始發射」用麥克風講話，說完按「停止發射」。定時發射仍只送影片畫面，不會開啟麥克風。
4. 按「影像」恢復收圖。發射來源、HQ 每張組數、語音疊加設定和語音來源都會保留，影片會停在原來的位置。

## FreeDV Reporter

**公開通報預設關閉。** 啟用後，使用語音時會在 [qso.freedv.org](https://qso.freedv.org/) 公開你的呼號、網格位置、頻率、收發狀態、收訊報告與你選擇發佈的訊息。App 也會傳送作業系統名稱和 NBeeTV 版本。

1. 在「設定 → 電台」填入有效的業餘電台呼號，勾選「啟用 FreeDV Reporter」，輸入 4 或 6 碼的 Maidenhead 網格。
2. App 會自動帶入 CAT 讀回的頻率，不必開啟 CAT 面板，也不會自動調頻。使用 VOX、RTS／DTR 或 CAT 讀不到頻率時，App 會使用手動儲存的 **kHz** 值（例如 `7140`）。
3. 選「純語音 V1／V2」或開啟「影像疊加語音」，App 會將 **TX Mode** 通報為 **NBeeTV**。暫停影像時，語音仍在發射，通報也維持發射狀態。
4. 如要在網站的 **Message** 欄顯示自訂訊息，請在主畫面頻譜上方的「FreeDV 公開訊息」輸入文字，按 Enter 或「更新」才會套用。按「清除」或清空文字後按 Enter 即可移除訊息。

NBeeTV 限制訊息為單行，最多 80 個 Unicode 碼位。離線時也能先套用。開啟語音並連線後，App 會送出最後套用的訊息，斷線重連時也會重送。訊息只保留到結束程式，不會寫入設定。

透過 rigctld 連線時，若已啟用語音或開著設定視窗，App 會在待機時約每 2 秒讀取一次頻率。透過 Hamlib 直連序列埠時，App 會在啟用通報、切換電台或開啟語音時讀取一次。

接收影像和語音時，只有在圖片標頭的呼號通過驗證且語音同步時，才會通報對方呼號與語音訊雜比。純語音同步時會通報訊雜比，對方呼號留空。解碼錄音檔時不通報。

### NBeeTV Spots

按主視窗頂列的 **Spots** 即可查看 **TX Mode** 為 **NBeeTV** 的線上電台，包括呼號、網格、頻率（kHz）、收發狀態（TX／RX）與公開訊息。狀態窗只在開啟時匿名讀取 qso.freedv.org 的即時資料，不必啟用公開通報。

若無線電支援 CAT 調頻，**連按兩下電台所在的那一列**即可切換至對方的頻率。NBeeTV 只會要求電台調頻，不會切換模式或按下 PTT。發射中無法調頻。使用 VOX 或只能手動調頻的設備時，清單僅供查看。

## 與 Horizon FREEDV 通聯

**兩端收發都用上邊帶（USB），並將電台調到相同的顯示頻率。** 所有 SSB 頻段都適用，包括 160、80、40 米。數據模式請選 **USB-D** 或 **DATA-U**。

Horizon 透過 CAT 控制頻率和模式時，可能會在這三個頻段自動切到 DATA-L。可在 **Rig Control → Frequency/Mode Control** 選 **Enable frequency changes only**，讓 Horizon 只控制頻率（見 [Horizon 使用手冊第 8 頁](https://github.com/hb9tih/Horizon-FREEDV/releases/download/v3.0/Horizon-FREEDV-3.0-User-Manual-EN.pdf#page=8)）。手動將電台設為 USB，換頻段後再確認一次邊帶。

先停止 NBeeTV 發射。Horizon 端先停止數據機，依下表在 **MODEM** 選單選擇模式後再啟動。

| 通聯方式 | NBeeTV | Horizon FREEDV |
| --- | --- | --- |
| 純語音 | 收發都按「純語音 V2」 | **RADEV2** |
| 語音和圖片 | 收發都按「影像」。發射時選模式 8–14，勾選「影像疊加語音」並選「短波分頻 V2」。接收時會自動辨識圖片模式和組數 | **Voice + image (NBeeTV)** |

Horizon 3.0 可接收模式 8–14，包括模式 10。發射圖片時，**Fast** 對應模式 12，**High quality** 對應模式 8 單組，**Max detail** 對應模式 9 四組。

NBeeTV 與 [Horizon FREEDV 3.0](https://github.com/hb9tih/Horizon-FREEDV/releases/tag/v3.0) 的編解碼元件已通過上述兩種配置的雙向離線測試，尚未驗證兩套軟體間的實際空中通聯。

## 解碼錄音檔

要錄下電台訊號，在頻譜的「訊號錄音」選擇「錄製接收訊號 WAV…」或「錄製發射訊號 WAV…」，再選擇存檔位置。兩者都會存成 48 kHz、16 位元的單聲道 PCM WAV，可拖回主視窗重新解碼。要錄下整次發射，請先選好存檔位置再開始發射。停發後會自動完成 WAV 檔。

錄下來的訊號可以直接在 App 裡解：把電台 SD 卡或網路 SDR 錄的聲音檔拖進主視窗，或按頻譜那一列的「解碼錄音檔…」。可以一次選好幾個檔案；整個資料夾在 macOS 可以直接選，Windows、Linux 版請拖進視窗。

- 選「影像」會搜尋全部短波與 FM 模式。8 kHz、12 kHz 等取樣率都不必先轉換，解的速度比錄音本身快得多。
- 解出的圖片照錄音的時間放進「最近收到」：檔名記著開始時刻就照檔名（例如 IC-705 的 `20261127_113349.wav`、KiwiSDR 的 `…_2026-11-25T12_48_26Z_…`），沒有的話從檔案修改的時刻往前推。
- 分頻訊號中的 RADE V2 語音會自動解碼。解完後按「儲存語音…」，可將解出的語音另存為 WAV。
- 格式：macOS 讀得了系統支援的聲音檔（WAV、AIFF、M4A、MP3、FLAC…）。Windows、Linux 版自己讀 WAV，其他格式交給 FFmpeg；Windows 下載包附的 FFmpeg 讀不了 FLAC、MP3、AIFF，請先轉成 WAV。

## 收得怎麼樣

![同一張照片經模擬的短波通道後，三個模式在不同訊雜比下的畫質](docs/images/reception.png)

左欄是原圖，右邊四欄是 20、10、5、0 dB 的雙徑衰落模擬，由上到下是模式 14、12、11，每格取收到的畫面裡畫質居中的一張。訊號變弱時細節逐漸變糊；再弱下去才會失去同步而漏圖。

經過空中的實收紀錄（方法與細節見[技術說明](docs/TECHNICAL.md)）：

| 通道 | 錄音 | 結果 |
| --- | --- | --- |
| 短波 7、14 MHz（SSB） | 2026-11-22 至 27，三個公開的 KiwiSDR 接收，八段共 13 分鐘，模式 12、13、14 | 收回 734 張；訊雜比中位數 −3.3 dB 的一段也收到 31 張 |
| FM（一對電台，接收端帶著移動） | 2026-11-27，四趟共兩小時，模式 5、6 | 收到超過 1,200 張 |
| FM 430.300 MHz（IC-705 錄音） | 2026-11-28 至 29，35 分 30 秒，模式 15 | 解出 285 張，262 張標頭通過校驗；訊號強時和原片比，PSNR 中位數 34.3 dB |

## 不接電台，先用命令列試

在解壓縮後的命令列工具資料夾執行（以下是 macOS／Linux 的終端機）。這幾行會下載專案的 96×72 測試圖，用模式 14 送三張，加上可重現的短波多徑衰落，再把解出的 PPM 圖片存進 `received/`。

```sh
curl -fL https://raw.githubusercontent.com/pepefrog1234/NBeeTv/v0.8.1/core/tests/data/coffee.ppm -o coffee.ppm
./nbtv-tx --mode 14 --call N0CALL --frames 3 --out tx.wav coffee.ppm
./nbtv-chan --channel poor --snr 10 --seed 42 tx.wav rx.wav
mkdir -p received
./nbtv-rx --out-dir received rx.wav
```

應該收到三張圖，呼號都是 N0CALL。`nbtv-rx` 也能解自己的電台錄音（12 或 48 kHz 的 WAV；8 kHz 的請先用 `ffmpeg -i radio-8k.wav -ar 12000 -ac 1 -c:a pcm_s16le radio-12k.wav` 轉換）。其他工具：`nbtv-sim` 批次統計收圖率與畫質，`nbtv-learned` 單獨測影像模型，`nbtv-voice` 與 `nbtv-duplex` 用檔案測語音和「語音＋畫面」。

## 開發與文件

核心用 C++20 寫成，需要 CMake 3.20 以上。在原始碼的根目錄執行下面幾行，會建置命令列工具並跑測試：

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

要自己建置圖形介面：macOS 加 `-DNBTV_BUILD_MACOS_APP=ON`（要用 Ninja，見下面 macOS App 的說明），Windows／Linux 加 `-DNBTV_BUILD_DESKTOP_APP=ON`；要包含語音再加 `-DNBTV_VOICE=ON`。

含語音的 Windows／Linux 版會自動下載並靜態連結 libcurl 8.24.0。Linux 建置時需要 OpenSSL 靜態函式庫，連線時需要系統的 CA 憑證（Debian／Ubuntu 安裝 `libssl-dev` 和 `ca-certificates`）。macOS 版使用系統的 Foundation。

- [macOS App 的操作與建置](apps/macos/README.md) · [Windows／Linux App 的操作與建置](apps/desktop/README.md)
- [技術說明：OFDM、通道模擬與實收數據](docs/TECHNICAL.md) · [影像模型、訓練與權重](tools/learned/README.md)
- [BX4ACP 收聽卡](https://nbeetv.yakumo.tw)：上傳電台錄音，申請帶數位簽章的收聽卡（[自己架設收聽卡網站](apps/web/README.md)）。

## 授權

NBeeTV 的程式碼採 [GNU GPL 第 3 版](LICENSE)。影像模型用 COCO 的照片訓練，照片的授權依各作者而定。

下載包裡還有下面這些別人的程式，條文都隨下載包附上：macOS App 在 `NBTV.app/Contents/Resources`，Windows、Linux 與命令列工具在 `THIRD-PARTY-LICENSES.txt`，FFmpeg 在 `FFMPEG-LICENSE.txt`。

| 程式 | 用在哪裡 | 授權 |
| --- | --- | --- |
| [rade_c](https://github.com/freedv/rade_c)：FreeDV 的 RADE 語音編解碼器的 C 實作與權重，© Peter B Marks、David Rowe | 語音（所有下載包） | BSD 兩條款 |
| [Opus](https://github.com/xiph/opus)：語音的特徵（LPCNet）與合成（FARGAN），© Xiph.Org 等 | 語音（所有下載包） | BSD 三條款 |
| [Dear ImGui](https://github.com/ocornut/imgui)（© Omar Cornut）、[SDL 3](https://libsdl.org)（© Sam Lantinga）、[stb](https://github.com/nothings/stb)（© Sean Barrett） | Windows／Linux App | 依序為 MIT、zlib、公有領域或 MIT |
| [FFmpeg](https://ffmpeg.org)，含 x264、dav1d、zlib | Windows 下載包附的 `ffmpeg.exe`：獨立的程式，沒有連進 NBeeTV | GPL 第 2 版或更新版；完整原始碼是每一版[發佈頁](https://github.com/pepefrog1234/NBeeTv/releases)上的 `windows-ffmpeg-source.tar` |

rade_c 與 Opus 用的是哪一個提交、建置時改了哪兩處，見 [voice/LICENSES](voice/LICENSES/README.md)。
