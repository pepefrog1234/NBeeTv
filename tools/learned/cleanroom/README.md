# Clean-Room 無版權爭議影像模型訓練套件

本目錄將新版 CC0 Clean-Room 訓練流程正式收斂入庫，解決先前短波直接初始化造成的低通表徵塌縮、小色斑流失與通道可靠度落差，並**硬性阻擋所有舊版 COCO 譜系權重（`261122-*` 至 `261202-*`）**以確保版權零污染。

## 檔案

- `prep_cleanroom.py`：支援作者張數上限（`--max-per-author`）、解析度自適應緊密局部裁切（防止千萬畫素原圖過度降採樣抹除 1～3 px 色斑）、以及預留 `+8 px` 真實邊距供線上 `0..7 px` 相位抖動，並輸出 `cleanroom_manifest_<W>.json` 雜湊收據。
- `cleanroom_ops.py`：
  - 舊版爭議權重 CRC-32 雙重攔截器（`assert_cleanroom_init`）。
  - 向量化重現 C++ `core/src/chanest.cpp:finish()` 與 `learned_frame.cpp:suppress_hq_tones()` 的純導頻殘差可靠度估計（`CppAlignedPhysicalModem`，不再洩漏上帝視角的 `|h_eff - h_hat|^2`）。
  - 線上 `0..7 px` 相位抖動、OKLab 對手色空間隨機色相旋轉、線上嚴格 `R=G=B` 灰階與低飽和度增強（`random_grayscale_and_desaturate`）、無彩色區域零色度正交損失（`achromatic_null_chroma_loss`）、`8×8` 格內高頻色度保護損失（`oklab_hi8_chroma_loss`），以及翻轉後才貼上的區塊級色斑（支援 `--no-micro-spots` 關閉次區塊微色斑以避免窄瓶頸高頻亮色交叉調變）／雙峰黑白剪影／抗鋸齒字罩。
- `train_cleanroom.py`：支援 `--stage high-snr`（高訊雜比開頻／解毒階段）、`--stage hf-balanced`（物理短波 + 跨 SNR 執行期 EMA 動態誤差平衡 `--snr-balance` + 分組新息分工 `--prog-residual-detach` + 無彩色零色度正交約束 `--achrom-weight`），同時相容既有無邊距 `.npy` 與新 `+8 px` `.npy`，並於驗證階段即時監控 `grayP99` 與 `gray_ge18` 黑白假色指標。

## 兩種使用路徑

### 路徑 A：不砍掉重練——直接從現有純 CC0 基底暖啟動救回（建議優先執行）

沿用已完成的純 CC0 基底（如 Mode 8 的 `CC0` `base8.bin`、Mode 10 的 `S2` `base10.bin`、Mode 14 的 `models/261224-20.bin`），只捨棄末端失色的 `A3/B1`、`T3/W1` 與雙解碼 `MG7A` 分支：

```sh
# 1. 先跑短程高 SNR 開頻解毒（12~38 dB 無語音干擾，打開被低 SNR 壓抑的 20 dB 強邊緣與 r=2 px 色斑基底）
python3 tools/learned/cleanroom/train_cleanroom.py \
  --mode-id 8 --stage high-snr --init /path/to/cc0_base8.bin \
  --train /path/to/train_192.npy --val /path/to/val_192.npy \
  --steps 16000 --lr 1.2e-4 --out runs/m8_clean_highsnr

# 2. 接回 C++ 對齊的物理短波通道，啟用跨 SNR 動態誤差平衡（--snr-balance 0.60），保住高頻細節同時適應多徑與語音疊加
python3 tools/learned/cleanroom/train_cleanroom.py \
  --mode-id 8 --stage hf-balanced --init runs/m8_clean_highsnr/exported.bin \
  --train /path/to/train_192.npy --val /path/to/val_192.npy \
  --steps 24000 --lr 8e-5 --snr-balance 0.60 --out runs/m8_clean_hf
```

Mode 14 可直接對版本庫內的純 CC0 單幀權重 `models/261224-20.bin`（或其未加壓黑懲罰前的上游純 MSE 權重）執行相同兩步：

```sh
python3 tools/learned/cleanroom/train_cleanroom.py \
  --mode-id 14 --stage high-snr --init models/261224-20.bin \
  --train /path/to/train_96.npy --val /path/to/val_96.npy \
  --steps 16000 --lr 1.2e-4 --silhouette-share 0.05 --out runs/m14_clean_highsnr

python3 tools/learned/cleanroom/train_cleanroom.py \
  --mode-id 14 --stage hf-balanced --init runs/m14_clean_highsnr/exported.bin \
  --train /path/to/train_96.npy --val /path/to/val_96.npy \
  --steps 24000 --lr 8e-5 --snr-balance 0.60 --silhouette-share 0.05 --out runs/m14_clean_hf
```

### 路徑 B：搭配 `+8 px` 多尺度與作者均衡資料從頭建立 Clean-Room 雙主幹

```sh
# 準備含 +8 px 相位抖動邊距與作者上限的訓練集
python3 tools/learned/cleanroom/prep_cleanroom.py \
  --train-photos /path/to/cc0_photos --author-manifest /path/to/authors.json \
  --size 192x144 --pad 8 --per-photo 4 --max-per-author 40 --out data/clean192

# 第一階段（52,000 步高 SNR 奠基，其 exported.bin 亦可用作 FM 模式無版權基底）
python3 tools/learned/cleanroom/train_cleanroom.py \
  --mode-id 8 --stage high-snr \
  --train data/clean192/train_192.npy --val data/clean192/val_192.npy \
  --steps 52000 --lr 1.8e-4 --out runs/m8_from_scratch_s1

# 第二階段（物理短波 + snr-balance）
python3 tools/learned/cleanroom/train_cleanroom.py \
  --mode-id 8 --stage hf-balanced --init runs/m8_from_scratch_s1/exported.bin \
  --train data/clean192/train_192.npy --val data/clean192/val_192.npy \
  --steps 32000 --lr 1.0e-4 --snr-balance 0.60 --out runs/m8_from_scratch_s2
```
