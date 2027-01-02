# 語音模組用到的第三方程式

啟用 `-DNBTV_VOICE=ON` 會把下列第三方程式和權重編入執行檔。它們的授權與 NBeeTV 的 GPL-3.0 相容。
散佈時請保留版權聲明及授權條文。macOS App 隨附於 `Contents/Resources/`，Windows、Linux 桌面版與各平台命令列工具則合併於 `THIRD-PARTY-LICENSES.txt`。
NBeeTV 本身的 GPLv3 全文另附於 `LICENSE`。散佈執行檔時也須依 [GPLv3 第 6 條](https://www.gnu.org/licenses/gpl-3.0.html#section6) 提供對應原始碼。

| 程式 | 來源 | 授權 | 這裡的檔案 |
| --- | --- | --- | --- |
| rade_c：RADE（Radio Autoencoder）的 C 實作與它的權重 | [v2.0.0（提交 9d7a950）](https://github.com/freedv/rade_c/tree/9d7a950dd6139d3a054a57a98aa19fae52471f6c) | BSD 兩條款 | `rade_c-LICENSE.txt`（儲存庫的授權檔）、`rade_c-source-notice.txt`（原始檔的版權聲明與條款） |
| Opus：語音的特徵（LPCNet）與合成（FARGAN） | [1.6.1 原始碼與模型權重](https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz) | BSD 三條款 | `opus-COPYING.txt` |
| NORA V1、V2 程式與權重（含影像搭配 NORA V2） | [NORA 7b4b3d1](https://github.com/ibelinp/nora-vocoder/blob/7b4b3d1b586c09af5b8a7cbb3471dc47038e32d9/README.md#license) | MIT | [nora-mondrian-LICENSE.txt](nora-mondrian-LICENSE.txt) |
| Mondrian Full 1.0 程式與權重 | [Mondrian c3c62ee](https://github.com/ibelinp/mondrian-vocoder/blob/c3c62eeb885149a9dfc23cc3eafc27180d6a678c/README.md#license) | MIT | [nora-mondrian-LICENSE.txt](nora-mondrian-LICENSE.txt) |

NORA by Pieter Ibelings (N4IP)。NORA 與 Mondrian 使用相同的 MIT 條文和版權聲明。兩個專案另以 CC BY 4.0 授權的範例及測試錄音均未隨附。
詳見[來源與修改記錄](../third_party/README.md)及[權重 SHA-256](../cmake/nora.cmake)。

rade_c 與 Opus 的版本、下載網址與 SHA-256 見 [sources.cmake](../cmake/sources.cmake)。NBeeTV 透過 rade_c 的 `rade_speech.h` 使用 LPCNet 與 FARGAN。
[建置腳本](../CMakeLists.txt)會依照 rade_c 的要求調高 Opus `dnn/nnet.c` 的神經網路層輸入上限。
Windows 使用靜態連結，建置時也會移除 `rade_api.h` 與 `rade_speech.h` 供動態函式庫使用的匯入與匯出標記。
