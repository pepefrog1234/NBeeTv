# NORA 與 Mondrian 語音編解碼器

以下為隨附的上游版本。程式與權重共用 [MIT 授權](../LICENSES/nora-mondrian-LICENSE.txt)。沒有隨附上游的範例錄音、測試音訊或訓練資料。

| 本機目錄 | 上游版本 | 來源目錄 | 權重檔 |
| --- | --- | --- | --- |
| `nora/` | [NORA V1 · 7b4b3d1](https://github.com/ibelinp/nora-vocoder/tree/7b4b3d1b586c09af5b8a7cbb3471dc47038e32d9) | `c/` | `weights/nora.bin` |
| `nora2/` | [NORA V2 · 7b4b3d1](https://github.com/ibelinp/nora-vocoder/tree/7b4b3d1b586c09af5b8a7cbb3471dc47038e32d9/v2) | `v2/c/` | `v2/weights/nora2.bin` |
| `mondrian/` | [Mondrian 1 · c3c62ee](https://github.com/ibelinp/mondrian-vocoder/tree/c3c62eeb885149a9dfc23cc3eafc27180d6a678c) | `c/` | `weights/mondrian.bin`（完整版 1.0，8 位元） |

## NBeeTV 整合與修改記錄（2027-01-02）

每個目錄保留與編解碼器同名的 `.c` 和 `.h`、`rx.inc`、`notch.inc` 和原始權重檔。NORA V2 另有 `tables.h`。更新時須保留下列整合方式。

* 各接收器的標頭與 `rx.inc` 加入 `overs_ended` 計數。只有上游檢出發射結束標記才會累加，單純失去同步不計。`*_rx_reset()` 將計數歸零。
* 三個 `rx.inc` 在重新取得同步時清除上一段的呼號、網格及尚未解完的識別資料。NORA V1 與 Mondrian 靜音時也會清除，並從該處重新累積完整識別區塊。NORA V2 有時到結束標記才解出呼號，`nora_codec.hpp` 只在該次接收回傳這筆新呼號及最後同步時的訊雜比，避免沿用前一台的資料。
* NORA V2 的 `nora2.c` 與 `nora2.h` 新增 `nora2_open_tx()`。單獨發射時會略過接收器初始化，減少按下發射鍵後的等待時間。接收仍使用 `nora2_open()`，兩者都用 `nora2_close()` 釋放。
* [nora.cmake](../cmake/nora.cmake) 列出權重的 SHA-256。建置時核對內容並將原始位元組編入靜態函式庫，產生的 C 檔只存在建置目錄。
* [nora_adapter.c.in](../cmake/nora_adapter.c.in) 只在各自的編譯單元內轉接檔案讀取。`*_open(NULL)` 使用內建權重。傳入實際路徑仍依上游方式從檔案讀取，供相容性測試使用。
