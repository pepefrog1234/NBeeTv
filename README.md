# NBeeTV

**只需 3 kHz 的短波頻寬，讓世界聽見你，也看見你。**

**繁體中文** · [简体中文](README.zh-CN.md) · [日本語](README.ja.md) · [Español](README.es.md) · [English](README.en.md)

NBeeTV 是給業餘無線電用的窄頻電視（NBTV）軟體：透過電台音訊收發彩色畫面，也能同時講話。短波 SSB 最快每 0.67 秒一張 96×72，VHF／UHF FM 約每秒一張 192×144；需要高解析照片時，也能用 10 秒漸進收齊一張 288×216。macOS、Windows、Linux 皆提供相同版面的圖形介面與命令列工具。

[下載最新版](https://github.com/pepefrog1234/NBeeTv/releases/latest) · [v0.8.7 更新內容](https://github.com/pepefrog1234/NBeeTv/releases/tag/v0.8.7)

![NBeeTV 接收畫面：收到的圖片、通聯標記、訊號資訊、最近收到與音訊瀑布圖](docs/images/app-receiving.zh-Hant.png)

## 亮點

- **訊號變弱時，畫面是變糊，不是消失。** 類神經網路把畫面直接編成 OFDM 載波上的數值，不經過量化，也沒有「解不出來就整張丟掉」的糾錯碼。訊雜比愈低細節愈少，但多半仍看得出內容；畫面靜止時，接收端會合併最近幾幀，讓弱訊號更清晰。
- **經過真實電台實測。** 短波 7、14 MHz 經公開網路 SDR（KiwiSDR）接收的八段錄音共 13 分鐘，收回 734 張畫面；FM 雙機移動收訊兩小時收到超過 1,200 張。
- **要快、要清楚都有。** 短波最快 0.67 秒一張 96×72，適合鏡頭與影片。模式 8、9、10 把 192×144 或 288×216 照片分組傳送：收到第一組就有預覽，後續各組持續補上細節，漏組仍可重建。
- **新版 GPL-3.0 影像模型與平滑過渡。** 下載包同時隨附新版無版權影像模型與舊版相容模型；接收端會自動辨識並解碼新舊兩代訊號，發射端可在「設定 → 影像模型」隨時切換。
- **語音和畫面一起送，也可純語音通話。** 勾選「影像疊加語音」後，FreeDV RADE V2 或 NORA V2 數位語音與畫面分頻共用單一語音通道，可暫停送圖繼續講話。純語音支援 RADE V1、RADE V2，開發中版本另有 NORA V1、NORA V2 與 Mondrian。
- **錄音直接解，訊號直接錄。** 可將接收或發射訊號錄成 48 kHz WAV，也能把電台 SD 卡或網路 SDR 的錄音拖進視窗直接解碼，自動辨識畫面模式、語音與取樣率。
- **完整的上線操作體驗。** 內建設定精靈、CAT 調頻與 LSB／LSB-D 防呆提醒、自訂發射快捷鍵、畫布印字、通聯標記（CQ／QSY／73）、定時發射、FreeDV Reporter 通報與 NBeeTV Spots（雙擊調頻、右鍵開 QRZ.com），並附 CAT／`rigctld` PTT 看門保護。
- **三個平台、五種語言、完全開放。** macOS App 經 Apple 公證，Windows（x64、Arm64）與 Linux（x86_64、arm64）提供同版面桌面 App 與命令列工具；支援五語介面與 SHA-256 校驗更新，程式碼與新版影像模型皆採 GPL-3.0。

## 下載與安裝

到[發佈頁](https://github.com/pepefrog1234/NBeeTv/releases/latest)依作業系統與處理器選檔：Apple 晶片與 Windows on Arm 選 `arm64`，Intel 或 AMD 電腦選 `x86_64`。所有下載包皆已內附完整影像模型與 RADE 語音編解碼器。

| 平台 | 檔名結尾 | 怎麼開始用 |
| --- | --- | --- |
| macOS 14 以上 | `-macos-arm64-app.zip` 或 `-macos-x86_64-app.zip` | 解壓縮，將經過 Apple 公證的 `NBTV.app` 拖到「應用程式」。 |
| Windows 10／11 x64、Windows 11 Arm64 | `-windows-x86_64.zip` 或 `-windows-arm64.zip` | 先將 ZIP 整個解壓縮，再開解出來的 `nbtv-gui.exe`（不要在 ZIP 裡直接開），旁邊的 `models/` 必須留著。已附命令列工具與 FFmpeg。 |
| Linux x86_64／arm64 | `-linux-x86_64.tar.gz` 或 `-linux-arm64.tar.gz` | 解壓縮後執行 `./nbtv-gui`，旁邊的 `models/` 必須留著。圖形介面需要 glibc 2.35 以上；用影片檔發射、存影片、解 WAV 以外的錄音請另裝 FFmpeg。 |
| macOS 11 以上（僅命令列） | `-macos-arm64.tar.gz` 或 `-macos-x86_64.tar.gz` | 解壓縮後在終端機執行。 |

- App 會檢查新版本，經你同意才下載並核對 SHA-256，等收發空檔再重新啟動。
- 若 Windows 或 Linux 版模式選單無法開啟並顯示「沒有可以用的模式」，表示執行檔旁邊找不到 `models/`：請將壓縮檔完整解開後再啟動。

## 快速上手

首次安裝開啟 App 時會顯示「設定精靈」，依電台型號引導你接線（支援 USB／序列埠與 Icom 原生 LAN、`rigctld` 等網路電台）、選擇音訊裝置並確認電台模式；日後也可隨時從「設定」重新開啟。

1. **接上電台音訊。** 在「設定 → 電台」填入呼號，於「設定 → 音訊」分別指定四項裝置：電台輸入、電台輸出、講話用的麥克風與播放接收語音的喇叭（選「系統預設」才會跟隨電腦預設）。macOS 首次接收時須允許麥克風權限。短波 SSB [各頻段收發一律使用上邊帶（USB）](docs/HF-SSB.md)，包括 160、80、40 米；數據模式請選 **USB-D** 或 **DATA-U**。濾波器需涵蓋 352–2648 Hz，關閉語音壓縮與降噪，並將發射音量調至電台 ALC 不動作。
2. **先試著接收。** 選好電台音訊輸入，右側「接收模式」保留預設的「自動」。對方傳送純圖、影像加語音或支援的純語音訊號 時，App 會自動辨識，收到的圖片會出現在主畫面與「最近收到」。
3. **設定 PTT。** 使用電台 VOX 請選「不控制（VOX）」；也支援序列埠 RTS／DTR、經 Hamlib 送 CAT 指令，或連線至已啟動的 `rigctld`。按「測試 CAT PTT」會短暫發射半秒後放開以確認連線；使用 CAT 或 `rigctld` 時，即使 App 意外結束也有看門程序替你放開 PTT。
4. **送出畫面。** 在右側 TX 選「影像」，再選鏡頭、影片檔或圖片序列，確認預覽後按「開始發射」（或按發射快捷鍵）。圖片序列會預先準備下一張，換圖時訊號不中斷。「畫布」可在畫面上印字（過長會自動換行），「定時發射」可排定播出時刻。

### 快捷鍵、通聯標記與匯出

- **自訂發射快捷鍵。** 預設以 **`⌘⇧T`**（macOS）或 **`Ctrl+Shift+T`**（Windows／Linux）開始或停止發射。在「設定 → 快捷鍵」點擊錄製按鈕即可改為其他組合鍵或功能鍵（`F1–F12`），也提供「清除」與「恢復預設」；系統會自動攔截裸按打字鍵與關鍵系統快捷鍵，在輸入文字或對話框開啟時不會誤觸。
- **通聯標記（CQ／QSY／73）。** 發射前或發射中皆可選擇標記（代碼 **1 = CQ、2 = QSY、3 = 73**，0 為無標記）。QSY 填入目的頻率（kHz，精確到 0.001 kHz，如 `7128.005`）；短波 SSB 一律填寫電台在 USB 模式下顯示的頻率，無須加減音頻偏移。從下一張開始編碼的圖片起，每張圖與每個 HQ 組都會附上所選標記，再按一次即可取消，停發時自動清除。
- **儲存圖片、匯出影片與清理。** 主畫面可另存 PNG；在「最近收到」按「選取」勾選多張，即可依接收順序匯出為 MP4（含同步期間的 AAC 語音）。主畫面與匯出影片左上角是否印出每張圖的訊雜比與接收模型名稱可分開設定，啟用影片標籤時還會一併印出本地接收日期（年-月-日）與語音 SNR。要清空清單請按「清除… → 清除全部」（已存檔檔案與確認期間新收到的圖片都會保留）。

### CAT 電台控制與 LSB 提醒

- **CAT 調頻與模式切換。** 選用序列埠 CAT 或 `rigctld`（並關閉定時發射）後，主視窗頂列會顯示 **CAT** 按鈕；使用 VOX 或 RTS／DTR 時按鈕會隱藏。接收中開啟「CAT」會自動讀取一次電台狀態（不送出 PTT 指令），按「讀取電台」可手動刷新。輸入 kHz 頻率（如 `7128.005`）按 Enter／Return 或「設定頻率」即可調頻；支援的電台點選 **USB-D（DATA-U）** 或 **FM-D** 會立即切換並讀回確認（一般 USB 與 FM 僅供顯示）。
- **LSB／LSB-D 防呆提醒。** 啟用 CAT 期間，App 會在背景監測電台模式；若偵測到電台處於 **LSB** 或 **LSB-D**，主視窗下方會顯示提醒列，提示短波 NBeeTV 請切回 USB／USB-D。
- **FLEX-6600 搭配 [SmartSDR for Mac](https://documents.roskosch.de/smartsdr-mac/)。** 啟用 Hamlib（rigctld）服務並在 VFO A 選擇目標 Slice，於同一台 Mac 使用 `127.0.0.1` 與服務顯示的連接埠（如 `4532`）。「Programs may」只調頻選「Read and tune」，同時控 PTT 選「Read, tune and transmit」。若在 SmartSDR 切換了 Slice，請按「讀取電台」更新。
- **外部 `rigctld` PTT 連線保護。** 從按下到放開 PTT 會維持同一條連線；若舊版服務在回覆後斷線，停發時會另開連線放開 PTT，且斷線時絕不自動重新按下 PTT。

**想請自己的 AI 帶你設定？** 在「設定 → [AI 串接小幫手](docs/ai-setup.md)」選擇 Muse 收圖通知、Claude 查圖或其他唯讀 MCP 連線。不確定時選「我還不知道怎麼選」。預覽後按「複製提示詞」，貼到自己的 AI 對話。複製不會啟用服務或傳送資料。

在「設定 → AI 代理（MCP）→ Claude 收圖範圍」可將 Claude 的查詢範圍從預設的 10 分鐘延長至最多 24 小時。請保持 NBeeTV 與連接器開啟，最多可查最近 1,024 張。

## 影像模式與新舊模型過渡期

TX 選「影像」時，「發射模式」決定送出的圖片格式。接收模式選「自動」或「影像」都會搜尋短波與 FM 的各種圖片模式。下表列出只傳圖片時的解析度與單張時間。

| 通道 | 模式 | 畫面 | 每張 | 用途或差別 |
| --- | --- | --- | --- | --- |
| 短波 | 14 | 96×72 | 0.67 秒 | 最快，適合鏡頭或圖片序列。 |
| 短波 | 12 | 96×72 | 1.04 秒 | 約每秒一張，細節比模式 14 多。 |
| 短波 | 11、13 | 96×72 | 2.72 秒 | 兩者時間相同；模式 13 網路較大，解碼運算量較高。 |
| 短波 | **8** | **192×144** | **5.44 秒** | 分兩組傳送（每組 2.72 秒），收到第一組即顯示預覽。 |
| 短波 | **9** | **288×216** | **10.00 秒** | 分四組傳送，收到第一組即顯示預覽。 |
| 短波 | **10** | **288×216** | **10.88–29.92 秒** | 每張可選 4–11 組（每組 2.72 秒），後續各組補上細節。 |
| FM | 3 | 96×72 | 0.67 秒 | 快速傳送小圖。 |
| FM | 4 | 192×144 | 1.01 秒 | 約每秒一張大圖，運算量較高。 |
| FM | 5、6、7 | 192×144 | 2.29、2.88、4.43 秒 | 三種速度，愈慢細節愈多。 |
| FM | 15 | 192×144 | 2.72 秒 | 帶導頻版本，有 IC-705 實收紀錄（見下文）。 |

模式 8、9、10 即使漏掉幾組，接收端仍會用已收到的組重建畫面；收到的組愈多，影像愈清晰。

### 新舊模型過渡期

NBeeTV 目前處於舊版模型過渡至新版無版權（GPL-3.0）模型的階段：

- **接收端全自動相容。** 下載包同時隨附全部兩代權重（19 份舊版與 19 份新版 `261226-*`）。接收端會自動辨識並解碼新舊兩代訊號（包含極弱訊號與單組 HQ 首幀回溯），並於畫面標示實際解碼的模型名稱。
- **發射端可自由切換。** 過渡期間預設沿用舊版模型發射以維持與舊版軟體的相容性，首次使用時主視窗上方會顯示一次提醒橫幅（不阻斷操作）。你隨時可點擊橫幅上的「改用新版模型」，或到「設定 → 影像模型」切換為 **新版模型**（對手端須使用 **v0.8.5** 以上版本才能解碼新版發射）。舊版模型未來將會移除。

## 語音與純語音通話

### 語音和畫面一起送

在右側 TX 選「影像」，勾選「影像疊加語音」，再從下拉選單選 **RADE V2**（預設）或 **NORA V2**。FM 可同時選「標準」或「窄」。只送圖片時取消勾選即可。

| 通道 | 版面 | 頻率配置 | 每張畫面的時間 |
| --- | --- | --- | --- |
| 短波模式 8–14 | 短波分頻 | RADE V2 約 360–1220 Hz 或 NORA V2 約 390–1190 Hz，畫面 1335–2611 Hz | 模式 11–14 依序為 4.896、1.872、4.896、1.200 秒；模式 8、9、10 可選單組（4.896、4.608、4.896 秒）或原版多組 |
| FM | 「標準」或「窄」 | 語音與畫面各佔獨立頻帶 | 上表時間的 1.5 倍（標準）或 1.8 倍（窄） |

**影像搭配 NORA V2**　語音占用約 800 Hz，影像頻帶和傳送時間維持不變。接收端選「自動」或「影像」。手動發射使用麥克風時，按 TX 的「NORA V2」可暫停送圖，語音保持在原分頻，按「影像」繼續。這種組合不回報到 FreeDV Reporter 或 HamDV。

- **語音來源規則。** 使用「影片檔」來源時，「語音來源」可在「麥克風」與「影片音軌」之間切換，將影片對白一併送出。在「鏡頭」模式下，語音來源會鎖定為「麥克風」；切到「圖片序列」時也會自動切回「麥克風」。
- **RADE V2 波形與有聲匯出。** 分頻版面預設採用 FreeDV RADE V2（16 kHz 重建語音），[上游 rade_c v2.0.0 文件](https://github.com/freedv/rade_c/blob/9d7a950dd6139d3a054a57a98aa19fae52471f6c/README.md#rade-v2-status)已將其列為穩定波形。三平台匯出 MP4 時，若收圖時段內有同步語音，會自動附上 AAC 音軌。

### 發射中暫停影像，繼續講話

手動發射搭配「短波分頻 V2」與「麥克風」時，在 TX 按「RADE V2」即可暫停送圖。App 會先送完這一張（HQ 模式 8–10 只送完目前這一組，最多約 4.9 秒）。按「影像」從下一張接續，按「停止發射」結束通話。

預設在影像暫停後，語音會由分頻的 790 Hz 切換至標準 RADE V2（中心 1500 Hz），恢復送圖前再切回分頻，全程保持 PTT 且電台頻率不變。**每次切換語音會短暫中斷**，請待對方重新同步再講話。

- **接收端**選「自動」，即時接收和解碼錄音都能跟隨切換，即使從暫停期間開始也能解出標準 V2。手動選「影像」時，須先收到分頻語音才會跟隨切換。
- **其他軟體**可用標準 RADE V2（如 Horizon 的 **RADEV2**）收聽暫停期間的語音。對方只支援 RADE V1 時，在 TX 選「RADE V1」。
- **希望全程不中斷或相容更早的分頻接收端** 時，發射前到「設定 → 音訊」關閉「暫停影像時切換標準 RADE V2」，語音便會全程留在原分頻頻帶。

### 純語音通話

右側「接收模式」和 TX 分開設定。App 會記住接收選擇，對方換模式不會改變你下次的發射方式。

**開發中**　NORA V1、NORA V2 和 Mondrian 都可用於純語音，只有 NORA V2 也可搭配影像。三者都不向 FreeDV Reporter 通報。三種模式各自使用不同波形，也都無法與 RADE 互通。接收可選「自動」或手動指定模式。例如，收到 NORA V2 後，回話時在 TX 也選「NORA V2」，並用語音報呼號。

- **自動**（預設）可從任一模式開始接收，同時搜尋圖片，一次只播放一路語音。
- **影像**接收純圖和帶分頻語音的圖片。直接轉入純語音通話時不播放語音。
- **手動指定純語音模式**只解所選語音，停止搜尋圖片，可降低電腦負擔。「最近收到」的圖片會保留。

要回話，在 TX 選對方可接收的語音模式，按「開始發射」講話，說完按「停止發射」。待機時選擇發射方式不會觸發 PTT。切回「影像」會保留原有來源、HQ 組數與語音設定。定時發射只送圖片。

### 收不到 RADE V2 語音時

- 先確認「接收模式」選了「自動」。若要手動指定，標準 RADE V2 選「RADE V2」，分頻語音加圖片選「影像」。短波兩端都使用 USB。
- 接收端會顯示語音頻偏；若偵測到偏高或偏低，會於約兩秒內自動嘗試校正接收語音（不動電台頻率、CAT 或畫面解碼）。
- 顯示語音已同步卻沒聲音時，點擊喇叭警告或至「設定 → 音訊」，確認喇叭與電台輸出指向**不同**實體裝置（兩者相同時 App 會自動靜音，防止把收到的語音送回發射機）。

## FreeDV Reporter 與 NBeeTV Spots

### HamDV 地圖通報

按主視窗 **Spots** 旁的 **HamDV**，可查看各模式的線上電台、頻率、收發狀態及訊息。清單只在視窗開啟時連線，不須啟用本台通報。視窗內也可開啟 HamDV 地圖。

- **雙擊調頻**　設定好 CAT 後，在接收時雙擊電台呼號或該列其他位置，即可切換到該列顯示的頻率。只調整頻率，不切換模式或啟動發射。右鍵點擊呼號可查詢 QRZ.com。
- **收訊狀態**　發射中的台站排在最前面。RX 表示最近 5 秒有收訊。本台發射期間，其他同頻台站若有新的收訊回報會亮綠點，僅表示時間與頻率吻合。「收到的呼號」與 SNR 顯示最近 5 分鐘內的最後一次收訊。

**公開本台資訊**

在「設定 → 電台」填入有效呼號，勾選「啟用 HamDV 地圖通報」，再填入 4 或 6 碼 Maidenhead 網格。頻率優先使用 CAT 讀值，讀不到時採用手動儲存的 kHz 值。**預設關閉**，與 FreeDV Reporter 分開控制，可同時開啟。

- 支援 RADE V1、RADE V2、NORA V1、NORA V2 和 Mondrian 純語音。自動接收以實際辨識的模式為準，待機時沿用純語音發射預選。發射時回報實際發射模式。影像、分頻影像加語音及錄音檔解碼不通報。
- [HamDV 地圖](https://hamdv.rfcake.com/)會公開呼號、網格、頻率、模式、收發狀態、訊雜比及解出的對方呼號，約可回放 24 小時。連線時也會傳送作業系統與 NBeeTV 版本。語音、圖片及 FreeDV 自訂訊息不會傳給 HamDV。

### FreeDV Reporter 公開通報

**公開通報預設關閉。** 啟用後，使用 RADE 語音時會在 [qso.freedv.org](https://qso.freedv.org/) 公開你的呼號、網格、頻率、收發狀態、收訊報告、自訂訊息、作業系統與 NBeeTV 版本。

1. 在「設定 → 電台」填妥有效呼號，勾選「啟用 FreeDV Reporter」並輸入 4 或 6 碼 Maidenhead 網格。
2. App 會自動帶入 CAT 讀回的頻率（不須開啟 CAT 面板，亦不自動調頻）；使用 VOX、RTS／DTR 或讀不到 CAT 時，改用手動儲存的 **kHz** 值（如 `7140`）。`rigctld` 連線於啟用語音或開著設定視窗時，待機每 2 秒自動讀一次頻率；Hamlib 直連序列埠則於啟用通報、切換電台或開啟語音時讀取。
3. 「影像疊加語音」選 RADE V2 時通報為 `RADEV2` 搭配 `containing_mode: "NBeeTV"`（顯示為 **RADEV2 (NBeeTV)**）；切換至 RADE 純語音則通報標準 **RADEV2** 或 **RADEV1**（不含 `containing_mode`）。暫停影像講話期間維持發射狀態。
4. 啟動時預設公開訊息為 `NBeeTV <目前版本>`（如 `NBeeTV 0.8.7`）。可於主畫面頻譜上方的「FreeDV 公開訊息」輸入單行文字（最多 80 個 Unicode 碼位），按 Enter 或「更新」套用，按「清除」移除。訊息僅保留至關閉 App，不寫入設定檔。
5. 即時收到分頻 RADE V2 時，以 `RADEV2 (NBeeTV)` 回報語音 SNR（須圖片標頭呼號驗證通過且當張語音同步才附上對方呼號）；收到標準 RADE V2 或 RADE V1 則分別以 `RADEV2`／`RADEV1` 回報 SNR 且對方呼號留空。本台發射或解碼錄音檔時不送出收訊報告。

### NBeeTV Spots

按主視窗頂列的 **Spots** 可查看線上承載模式為 **NBeeTV**（如 **RADEV2 (NBeeTV)**）的電台，包含呼號、網格、頻率（kHz）、狀態、語音 SNR 與公開訊息。此視窗僅在開啟時匿名讀取即時資料，不須啟用公開通報。

- **狀態與 SNR。** **TX** 表示正在發射；最近 5 秒內有收訊回報顯示 **RX**，否則為**灰點**。本台發射期間，同頻電台若有 5 秒內的收訊回報會顯示**綠點**（僅代表時間與頻率吻合）。**語音 SNR（dB）** 顯示接收方量到的數值（含 0 與負值），發射中、缺值或逾 5 秒顯示「—」。
- **雙擊調頻。** 電台支援 CAT 調頻時，**雙擊該電台那一列**即可切換至對方頻率（不改模式、不按 PTT；發射中停用）。
- **右鍵開 QRZ.com。** 在呼號欄**按滑鼠右鍵**，即可於瀏覽器直接開啟該電台的 `qrz.com` 呼號頁面（不干擾左鍵雙擊調頻）。

## 與 Horizon FREEDV 通聯

**兩端收發一律使用上邊帶（USB）並對準相同的顯示頻率**（含 160、80、40 米，數據模式選 **USB-D** 或 **DATA-U**）。若 Horizon 透過 CAT 同時控制頻率與模式，在這三個頻段可能自動切到 DATA-L，請於 **Rig Control → Frequency/Mode Control** 改選 **Enable frequency changes only**（見 [Horizon 使用手冊第 8 頁](https://github.com/hb9tih/Horizon-FREEDV/releases/download/v3.0/Horizon-FREEDV-3.0-User-Manual-EN.pdf#page=8)），手動將電台保持在 USB。

變更設定前先停止發射，並依下表在 Horizon 的 **MODEM** 選單配對模式：

| 通聯方式 | NBeeTV | Horizon FREEDV |
| --- | --- | --- |
| 純語音 | 接收選「自動」，TX 選「RADE V2」 | **RADEV2** |
| 語音和圖片 | 接收選「自動」，TX 選「影像」與模式 8–14，勾選「影像疊加語音」 | **Voice + image (NBeeTV)** |

Horizon 3.0 可接收模式 8–14（含模式 10）；發射預設 **Fast** 對應模式 12、**High quality** 對應模式 8 單組、**Max detail** 對應模式 9 四組。NBeeTV 與 [Horizon FREEDV 3.0](https://github.com/hb9tih/Horizon-FREEDV/releases/tag/v3.0) 的編解碼元件已通過上述兩種配置的雙向離線測試，尚未驗證兩套軟體間的實際空中通聯。

## 訊號錄音與解碼錄音檔

- **錄製訊號。** 在頻譜上方的「訊號錄音」選「錄製接收訊號 WAV…」或「錄製發射訊號 WAV…」，會存成 48 kHz、16 位元單聲道 PCM WAV（錄製完整發射請先指定存檔位置再開始發射），可直接拖回主視窗重解。
- **解碼錄音檔。** 把電台 SD 卡或網路 SDR 錄的音檔拖進主視窗，或按「解碼錄音檔…」一次選取多個檔案（macOS 可直接選資料夾，Windows／Linux 請拖進視窗）。
- 開檔前先選「接收模式」。錄音與即時接收共用設定，混合多種模式的錄音建議選「自動」。解碼時不從喇叭播放，完成後可按「儲存語音…」另存 WAV。
- 「自動」與「影像」都會搜尋短波與 FM 的新舊兩代影像模型。8 kHz、12 kHz 等錄音不必先轉檔。圖片依檔名時間（如 IC-705 的 `20261127_113349.wav`、KiwiSDR 的 `…_2026-11-25T12_48_26Z_…`）或檔案修改時間排入「最近收到」。
- **支援格式。** macOS 支援系統可讀的所有音檔（WAV、AIFF、M4A、MP3、FLAC…）；Windows／Linux 版內建 WAV 解碼並將其他格式交給 FFmpeg（Windows 隨附的精簡 FFmpeg 不支援 FLAC、MP3、AIFF，請先轉為 WAV 或改用完整版 FFmpeg）。

## 接收效果

![同一張照片經模擬短波多徑衰落通道後，新版 GPL-3.0 模型在三個模式與四個訊雜比下的畫質](docs/images/reception.png)

左欄為原圖，右邊四欄為新版 GPL-3.0 模型（模式 14 `261226-25`、模式 12 `261226-23`、模式 11 `261226-16`）經 20、10、5、0 dB 雙徑衰落通道模擬（不開跨幀合併）之畫質中位數結果。訊號變弱時細節逐步柔和模糊，至極弱時才會失去同步而漏圖。

實際空中實收紀錄（方法與細節見[技術說明](docs/TECHNICAL.md)）：

| 通道 | 錄音 | 結果 |
| --- | --- | --- |
| 短波 7、14 MHz（SSB） | 2026-11-22 至 27，三個公開 KiwiSDR 接收，八段共 13 分鐘，模式 12、13、14 | 收回 734 張；訊雜比中位數 −3.3 dB 的一段也收到 31 張 |
| FM（一對電台，接收端移動） | 2026-11-27，四趟共兩小時，模式 5、6 | 收到超過 1,200 張 |
| FM 430.300 MHz（IC-705 錄音） | 2026-11-28 至 29，35 分 30 秒，模式 15 | 解出 285 張，262 張標頭通過校驗；強訊號下與原片比較 PSNR 中位數 34.3 dB |

## 命令列工具試用

不接電台也能直接用命令列體驗：在解壓縮後的命令列工具目錄執行以下指令（macOS／Linux 範例），下載 96×72 測試圖，以模式 14 送三張、加上可重現的短波多徑衰落，並將解出的 PPM 圖片存進 `received/`：

```sh
curl -fL https://raw.githubusercontent.com/pepefrog1234/NBeeTv/v0.8.7/core/tests/data/coffee.ppm -o coffee.ppm
./nbtv-tx --mode 14 --call N0CALL --frames 3 --out tx.wav coffee.ppm
./nbtv-chan --channel poor --snr 10 --seed 42 tx.wav rx.wav
mkdir -p received
./nbtv-rx --out-dir received rx.wav
```

執行後應於 `received/` 收到三張呼號為 `N0CALL` 的圖；加上 `--model models/261226-25.bin` 即可於 `nbtv-tx` 與 `nbtv-rx` 測試新版 GPL-3.0 模型。`nbtv-rx` 亦支援直接解 12 或 48 kHz 電台錄音（8 kHz 請先以 `ffmpeg -i radio-8k.wav -ar 12000 -ac 1 -c:a pcm_s16le radio-12k.wav` 轉換）。其他工具包含 `nbtv-sim`（批次通道統計）、`nbtv-learned`（單測影像模型）、`nbtv-voice` 與 `nbtv-duplex`（語音與分頻音檔測試）。

## 開發與文件

核心以 C++20 編寫，需要 CMake 3.20 以上。在原始碼根目錄建置命令列工具並跑測試：

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

自行建置圖形介面：macOS 加 `-DNBTV_BUILD_MACOS_APP=ON`（需搭配 `-G Ninja`，見下方 macOS App 說明），Windows／Linux 加 `-DNBTV_BUILD_DESKTOP_APP=ON`；要啟用語音與 FreeDV Reporter／Spots 再加 `-DNBTV_VOICE=ON`。

含語音的 Windows／Linux 版會自動下載並靜態連結 libcurl 8.24.0 與 yyjson 0.12.0；Linux 建置時需要 OpenSSL 靜態函式庫，執行時使用系統 CA 憑證（Debian／Ubuntu 安裝 `libssl-dev` 與 `ca-certificates`）。macOS 版使用系統 Foundation 與 yyjson 0.12.0。

- [macOS App 的操作與建置](apps/macos/README.md) · [Windows／Linux App 的操作與建置](apps/desktop/README.md)
- [短波 SSB 互通規範](docs/HF-SSB.md) · [技術說明：OFDM、通道模擬與實收數據](docs/TECHNICAL.md) · [影像模型、訓練與權重](tools/learned/README.md)
- [BX4ACP 收聽卡](https://nbeetv.yakumo.tw)：上傳電台錄音申請帶數位簽章的收聽卡（[自行架設收聽卡網站](apps/web/README.md)）。

## 授權

Copyright (C) 2026 Lee (BX4ACP) and NBeeTV contributors

NBeeTV 的程式碼和新版影像模型都採 [GNU GPL 第 3 版](LICENSE)。散布時要保留著作權標示並附上授權條文；修改過的要註明改了什麼、何時改的，並以同一授權提供原始碼。

影像模型分兩代，另有幾份實驗權重：

- **新版（`models/261226-*`）**：採 GPL 第 3 版。用 CC0 照片、開放授權字型和程式產生的圖形訓練，沒有使用舊版權重。
- **實驗版（`models/261224-*`、`models/261225-*`）**：和新版一樣採 GPL 第 3 版，也用 CC0 照片訓練，沒有使用舊版權重。留作測試對照，不在下載包裡。
- **舊版（`models/261202-*` 及更早的檔案）**：用 COCO 的照片訓練，照片的授權依各作者而定。過渡期內仍隨附，之後會移除。

散布新版模型時，請保留這行標示：

> NBeeTV image models © 2026 Lee (BX4ACP), https://github.com/pepefrog1234/NBeeTv, GPL-3.0

下載包裡還包含以下第三方程式，完整條文隨下載包附上（macOS App 在 `NBTV.app/Contents/Resources`，Windows／Linux 與命令列工具在 `THIRD-PARTY-LICENSES.txt`，FFmpeg 在 `FFMPEG-LICENSE.txt`）：

| 程式 | 用在哪裡 | 授權 |
| --- | --- | --- |
| [rade_c](https://github.com/freedv/rade_c)（v2.0.0）：FreeDV RADE 語音編解碼器 C 實作與權重，© Peter B Marks、David Rowe、Mooneer Salem、Amazon | 語音（所有下載包） | BSD 兩條款 |
| [NORA V1／V2](https://github.com/ibelinp/nora-vocoder) 與 [Mondrian Full](https://github.com/ibelinp/mondrian-vocoder) 程式碼及權重，© Pieter Ibelings (N4IP) | 純語音及影像搭配 NORA V2（開發中） | MIT |
| [Opus](https://github.com/xiph/opus)（1.6.1）：語音特徵（LPCNet）與合成（FARGAN），© Xiph.Org 等 | 語音（所有下載包） | BSD 三條款 |
| [yyjson](https://github.com/ibireme/yyjson)（0.12.0）：FreeDV Reporter／Spots JSON 解析 | macOS、Windows、Linux App | MIT |
| [libcurl](https://curl.se)（8.24.0）與 [OpenSSL](https://openssl-library.org/)（Linux 靜態 TLS） | Windows／Linux App 的 FreeDV Reporter／Spots | curl 授權、Apache-2.0 |
| [Dear ImGui](https://github.com/ocornut/imgui)（© Omar Cornut）、[SDL 3](https://libsdl.org)（© Sam Lantinga）、[stb](https://github.com/nothings/stb)（© Sean Barrett） | Windows／Linux App | 依序為 MIT、zlib、公有領域或 MIT |
| [FFmpeg](https://ffmpeg.org)，含 x264、dav1d、zlib | Windows 下載包附的 `ffmpeg.exe`（獨立程式，未連進 NBeeTV） | GPL 第 2 版或更新版；完整原始碼為每一版[發佈頁](https://github.com/pepefrog1234/NBeeTv/releases)上的 `windows-ffmpeg-source.tar` |

[語音模組的第三方程式](voice/LICENSES/README.md)列出 rade_c、Opus、NORA 和 Mondrian 的版本、授權及整合時的修改。
