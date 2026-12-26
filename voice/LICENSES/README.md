# 語音模組用到的第三方程式

`-DNBTV_VOICE=ON` 的建置會把下面兩份別人的程式連進執行檔（預設的建置沒有；GitHub 上 0.2.1 之後的下載包有）。它們的授權和這個專案的
GPL-3.0 相容；散佈含有它們的執行檔時要附上這裡的條文。建置已經照做了：macOS 的 app 放在 app 的 Resources 裡，
桌面 app 與命令列工具的安裝（下載包）放在 `THIRD-PARTY-LICENSES.txt` 裡。

| 程式 | 來源 | 授權 | 這裡的檔案 |
| --- | --- | --- | --- |
| rade_c：RADE（Radio Autoencoder）的 C 實作與它的權重 | [v2.0.0（提交 9d7a950）](https://github.com/freedv/rade_c/tree/9d7a950dd6139d3a054a57a98aa19fae52471f6c) | BSD 兩條款 | `rade_c-LICENSE.txt`（儲存庫的授權檔）、`rade_c-source-notice.txt`（原始檔的版權聲明與條款） |
| Opus：語音的特徵（LPCNet）與合成（FARGAN） | [1.6.1 原始碼與模型權重](https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz) | BSD 三條款 | `opus-COPYING.txt` |

版本、下載網址與 SHA-256 見 [sources.cmake](../cmake/sources.cmake)。NBeeTV 透過 rade_c 的 `rade_speech.h` 使用 LPCNet 與 FARGAN。
[建置腳本](../CMakeLists.txt)會依照 rade_c 的要求調高 Opus `dnn/nnet.c` 的神經網路層輸入上限。
Windows 使用靜態連結，建置時也會移除 `rade_api.h` 與 `rade_speech.h` 供動態函式庫使用的匯入與匯出標記。
