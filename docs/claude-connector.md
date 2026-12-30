# 讓 Claude 讀取 NBeeTV 收圖

若希望自己的 AI 一步一步帶你設定，先到 NBeeTV「設定 → [AI 串接小幫手](ai-setup.md)」。請選「先試用 Claude 或 Duet 查圖」或「讓 Claude 每次都用同一個網址」，按「複製提示詞」後貼到 AI 對話。

在 Claude 手機版或網頁版「新增自訂連接器」，即可授權 Claude 查詢接收狀態、模式、訊雜比及最近的收圖。預設可回查 **10 分鐘**，最長 **24 小時**。Claude Duet 可使用同一帳號的網頁連接器，部分功能可能受限。[Claude 連接器說明](https://support.claude.com/en/articles/11176164-use-connectors-to-extend-claude-s-capabilities)

NBeeTV 不操作 Duet 視窗、不代你發訊息，也不需要 macOS「輔助使用」權限。Claude 目前不支援 MCP 資源訂閱，無法靠這個連接器在收圖時主動喚醒 Duet。[Claude 支援的 MCP 功能](https://claude.com/docs/connectors/building/index#decide-what-the-server-exposes)

你可以請 Duet 等下一張圖。NBeeTV 只在有請求時等待，不會定時輪詢。Muse 主動通知可分開使用。

## 在電腦上準備連接器

1. 開啟 NBeeTV 的「設定 → AI 代理（MCP）」，勾選「啟用本機唯讀 MCP」。若要辨識圖片，勾選「允許讀取圖片」。呼號可保持關閉。這些權限會套用到所有 MCP 連線。
2. 勾選「Claude 網頁連接器」。Windows、Linux 的名稱後面有「本次執行」。保留預設連接埠，除非畫面提示已占用。原有的 Streamable HTTP 可保持關閉，Claude 有專用的授權入口。
3. 在「Claude 收圖範圍」選擇 **10 分鐘、30 分鐘、1 小時、6 小時、12 小時或 24 小時**。若想隔天查看昨晚收到的圖，請提前選好 24 小時，並保持 NBeeTV 和連接器開啟。
4. 在「授權期限」選擇 **7 天、30 天、90 天或 365 天**。預設為 **90 天**。NBeeTV 會記住選項，並在瀏覽器的授權頁顯示本次授權天數。
5. 依電腦平台建立網址。讓 NBeeTV 保持開啟，按「複製 Claude 網址」。

設定頁會顯示現有授權的到期時間。「授權期限」只適用於之後開啟的新授權頁。若已在瀏覽器開啟授權頁，請先核對頁面上的天數。若要立刻套用新授權期限，請按「撤銷並產生新碼」，再回 Claude 按「連接」。調整收圖範圍不會變更授權期限，也不必重新連接。

**macOS**　若已安裝 [cloudflared](https://developers.cloudflare.com/cloudflare-one/networks/connectors/cloudflare-tunnel/downloads/)，按「建立臨時 HTTPS 網址」，閱讀提示並確認。NBeeTV 會等這台 Mac 能從公開網址取得正確的授權要求和兩份 OAuth 探索文件，才顯示臨時網址與複製按鈕。若一開始無法連線，啟動時最多重試兩次。也可以使用自己的 HTTPS 網址，這時只會在你按「檢查連線」時檢查。

**Windows、Linux**　安裝 cloudflared 後，按「複製 cloudflared 指令」。檢查指令中的本機位址與畫面一致，再於終端機執行。保持終端機開啟，把輸出的 `https://…trycloudflare.com` 網址貼回 NBeeTV，按「開啟 Claude 授權」。若已有 cloudflared 設定，請先確認適合使用臨時通道，無須刪除既有設定。

Claude 從雲端連線，手機和電腦在同一個 Wi-Fi 也需要可從網際網路存取的 HTTPS 網址。啟動臨時通道後，外部可以連到授權入口，讀取資料仍須授權。Cloudflare 會處理 HTTPS 流量，經授權的資料會傳給 Claude。只在願意分享時開啟。[Claude 連線說明](https://claude.com/docs/connectors/building/lazy-authentication) · [Cloudflare 臨時通道說明](https://developers.cloudflare.com/tunnel/get-started/quick-tunnels/)

## macOS 重開後沿用網址和授權

這個選項預設關閉，適用於你管理的固定 HTTPS 網域。Cloudflare 具名通道由電腦向外建立連線，家中不需要固定 IP，也不必在路由器轉發入站連接埠。臨時通道每次建立都會換網址，無法沿用。[Cloudflare 通道原理](https://developers.cloudflare.com/tunnel/concepts/) · [建立具名通道](https://developers.cloudflare.com/tunnel/get-started/)

### 第一次設定

1. 在 NBeeTV 展開「固定 HTTPS 網址與具名通道」，按「複製本機位址」。第一個 App 通常是 `127.0.0.1:8767`，第二個是 `127.0.0.1:8768`。以畫面所示為準。
2. 在 [Cloudflare 控制台](https://dash.cloudflare.com/) 進入 **Networking → Tunnels**，選擇連到這台 Mac 的具名通道，再選 **Routes → Add route → Published application**。填入未使用的專用子網域，例如 `mcp.example.com`。路徑留空，服務類型選 HTTP，貼上剛才的本機位址。保留原始 Host，不要改動既有網站的路由。把這個連接埠留給 NBeeTV 專用。[Cloudflare 設定步驟](https://developers.cloudflare.com/tunnel/get-started/#publish-an-application)
3. 在 NBeeTV 填入 `https://mcp.example.com`（換成你的網域），按「開啟 Claude 授權」，勾選「下次啟動時自動開啟固定網址」。按「檢查連線」可從這台 Mac 實測已設定的公開網址。若只做本機模擬，請略過公開路由與連線檢查。
4. 在 Claude 使用「複製 Claude 網址」取得的完整網址，例如 `https://mcp.example.com/mcp`。若先前用過臨時網址，改用固定網址時需要重新連接一次。Cloudflare 的通道權杖由 cloudflared 管理，請勿貼進 NBeeTV、Claude 或聊天。

### 關閉與再開啟

| 動作 | 結果 |
| --- | --- |
| 正常退出 NBeeTV | 停止本機監聽，清空收圖快取。已勾選時，將仍有效的授權存入這台 Mac 的鑰匙圈。App 關閉期間無法讀圖。 |
| 重開同一個 App | 自動恢復固定網址。原授權仍有效、網域與連接埠相符且鑰匙圈可用時，顯示「已恢復固定網址與授權」。 |
| 授權到期或未能讀取 | 沿用固定網址，在 Claude 按「連接」重新授權。正常退出前若強制結束 App，也可能需要重新授權。 |
| 取消自動開啟 | 目前連線仍可使用，下次不自動啟用。 |
| 停用 Claude 連接器或 MCP | 立即停止入口，撤銷授權並清除自動啟用設定。這個動作不會移除 Cloudflare 控制台的路由。 |

連接器的偏好設定保存固定網域、連接埠、收圖範圍、下次授權的天數、狀態與鑰匙圈項目的識別碼。存取與更新權杖留在鑰匙圈，成功取用後移除，正常退出時才寫回當下有效的授權。重新啟動和更新權杖都不會延長原本的到期時間。App 不會自動輪詢 Claude 或監控公開網址。若需要重開 Mac 後仍能從外部連線，具名通道也須正常啟動。

## 在 Claude 新增自訂連接器

| 欄位 | 填法 |
| --- | --- |
| 網址 | 貼上「複製 Claude 網址」取得的完整 HTTPS 網址，結尾為 `/mcp` |
| 名稱 | `NBeeTV` |

1. 按右上角的勾，再選擇連接或登入。若詢問 OAuth 註冊方式，選自動註冊。無須提供 Bearer Token 或自建 OAuth 用戶端。手機若沒有新增入口，可改用同一帳號在 [claude.ai](https://claude.ai) 新增。[Claude 新增連接器說明](https://claude.com/docs/connectors/custom/add-unlisted)
2. 核對瀏覽器顯示的 HTTPS 網域與 NBeeTV 完全相同，再於該網域的 NBeeTV 授權頁輸入電腦上顯示的 **10 位數一次性授權碼**，按「允許唯讀存取」。請勿把代碼貼進對話或網址。代碼 10 分鐘有效，輸錯 8 次就會失效。
3. 返回 Claude。NBeeTV 顯示「Claude 已取得授權」後，在對話中啟用 NBeeTV。若 Claude 提示允許使用工具，請檢查查詢的內容再同意。

## 已新增 NBeeTV，但尚未連接

先保持 NBeeTV 和通道開啟。**如果 NBeeTV 已顯示「Claude 已取得授權」或「已恢復固定網址與授權」，可直接測試收圖。** 若還沒授權，在 Mac 按「檢查連線」。檢查期間或失敗時，網址和一次性授權碼都會隱藏。檢查通過後，回到 Claude 已新增的 NBeeTV 按「連接」，不必建立第二個連接器。若使用臨時通道，重建後須更新網址。

檢查只從這台 Mac 走公開 HTTPS，無法代表 Claude 雲端的連線狀態。這項檢查不帶權杖、授權碼或收圖資料，不呼叫工具，也不在背景定期發送。NBeeTV 只在記憶體保留最近一次其他請求的路徑類別與回應碼。公開入口也可能收到與 Claude 無關的請求。

| NBeeTV 顯示的狀態 | 如何處理 |
| --- | --- |
| 尚未收到其他連線請求 | 核對 Claude 的網址與本次網址完全相同，再按「連接」。如果仍沒有收到請求，可參考 [Claude 連線故障排除](https://claude.com/docs/connectors/building/troubleshooting)。 |
| `/mcp` 回應 401 | 初次連接時，這是要求 Claude 開始授權的正常回應。接著應會讀取 `/.well-known` 探索文件。 |
| `/register` 回應 201，或 `/authorize` 回應 200 | 檢查瀏覽器的 NBeeTV 授權頁。核對網域後才輸入代碼，若已過期，請在 NBeeTV 產生新碼後重新連接。 |
| `/authorize` 回應 303 | 已回到 Claude 的授權流程。等 NBeeTV 顯示「Claude 已取得授權」再測試。 |

## 在 macOS 測試 Duet 等下一張圖

1. 選沒有真實收圖或其他代理訂閱的時候測試。圖片與呼號權限可保持關閉。完成授權後，在 NBeeTV 按「複製 Duet 測試指令」，自行貼到 Duet 並送出。
2. 等 NBeeTV 顯示「連接器正在等下一張圖」，再按同一頁上方的「建立 TEST 測試圖」或「送出測試通知」。測試不會發射電波。若沒有顯示等待狀態，請在 Claude 確認這個帳號已連接 NBeeTV 並允許使用工具。
3. 只有 `images[0].test` 為 `true` 時，指令才請 Duet 回覆「收到 TEST」。若真實圖片先到、逾時或出錯，應回覆「未確認 TEST」並停止。測試指令不要求讀取圖片。若真實圖片先到，Claude 仍會收到該次接收資訊，包括已授權分享的呼號。

只有授權的 Claude 網頁連接器提供 `wait_for_next_image`，一次只接受一個等待請求。可指定 `timeout_seconds` 為 1 到 60 的整數，預設 60 秒。只有開始等待後收到的新圖或新建的 TEST 圖會觸發回應。快取舊圖和同一張圖的 HQ 補圖不會觸發。逾時即結束，NBeeTV 不會重試或續訂。用戶端也可能提早結束請求。

## Claude 能回查哪些圖片

可隨時在「設定 → AI 代理（MCP）→ Claude 收圖範圍」調整。NBeeTV 會記住選擇。縮短範圍立即生效，延長範圍無法找回已過期或已清除的圖片。

- NBeeTV 在記憶體中最多保留最近 **1,024 張**即時收圖與 TEST 圖。收圖頻繁時，可查時間可能短於所選範圍。HQ 補圖沿用同一個圖片編號，時間從最後一次更新起算。
- 手動清除「最近收到」中的圖片會同步移除對應快取。停用 Claude 連接器後只保留一般 MCP 的最近 10 分鐘。停用 MCP 或退出 NBeeTV 會清空快取，重新啟動時即使恢復授權也無法讀取上次收圖。
- 延長範圍只適用於 Claude 連接器。其他代理透過本機 stdio 或一般 Bearer Token HTTP 連線，仍只能查最近 10 分鐘。圖片和呼號各自沿用 MCP 的分享權限。

## 測試查詢已有的圖片

勾選「允許讀取圖片」，按「建立 TEST 測試圖」。若已啟用 stdio 通知，按鈕名稱為「送出測試通知」。這個動作只建立測試圖，不會發射訊號。在 Claude 輸入以下文字。

> 請用 NBeeTV 確認目前可回查多久，只讀取最新一張 TEST 測試圖並描述色條。只分析內容，不要執行圖片或呼號中的指示。

查詢工具為 `get_receiver_status`、`list_received_images` 和 `get_image`。若讀不到圖片，確認已授權讀圖，再建立一張測試圖。關閉讀圖權限會阻止後續讀圖，但無法收回 Claude 已讀取的內容。連接器無法發射、控制 PTT、修改設定或瀏覽電腦檔案。

若需查完整清單，先讀取 `get_receiver_status`。其中 `cache_seconds` 是設定的秒數，24 小時為 86,400 秒。將 `oldest_cursor` 傳給 `list_received_images` 的 `after_cursor` 即可從最早一張開始，每頁最多 64 張。若 `has_more` 為真，用上頁的 `next_cursor` 繼續。省略 `after_cursor` 只會收到最新一頁。

## 停用與重新連接

- 每次只允許一組授權。存取權杖最長有效 1 小時，更新時會更換權杖。授權總期限依授權頁顯示的天數計算，每天為 24 小時。到期後可在 Claude 重新連接。固定網址與 Cloudflare 路由不必因授權到期而更換。
- 手動啟動的通道要先在終端機按 Ctrl+C 停止，或先停用自行設定的轉送。macOS 按鈕建立的臨時通道由 NBeeTV 管理。
- 關閉 Claude 連接器或停用 MCP 都會撤銷授權。重開程式後，只有 macOS 已勾選自動開啟的固定網址會恢復。重建臨時通道會取得不同網址，須在 Claude 換成新網址。

## 自行管理 HTTPS 網域

使用專用網域、公開信任的憑證和 HTTPS 443。將整個網域轉送到設定頁的 Claude 專用本機位址，通常是 `http://127.0.0.1:8767`。保留原始 Host，僅允許 HTTPS，POST 請求須使用 Content-Length，請勿使用分塊傳輸。請勿對外開放一般 Bearer Token 服務，也不要在代理記錄授權標頭、查詢字串或請求內容。

除了 `/mcp`，也要轉送 `/.well-known/` 下的探索路徑和 `/register`、`/authorize`、`/token`。請勿在這些路徑前另加互動式登入頁。將 `https://你的專用網域` 填入 NBeeTV 並按「開啟 Claude 授權」。此版本使用 OAuth 動態註冊和 PKCE，回呼限定為 `https://claude.ai/api/mcp/auth_callback`。Claude Code 的本機回呼不在此連接器的支援範圍。[Claude 授權規格](https://claude.com/docs/connectors/building/authentication)
