# 模式 10 逐組解碼

每列是同一張照片。**從左到右依序為輸入、前 1 組、前 2 組、前 4 組、前 7 組、全部 11 組**。例如第一列可以看鳥喙和落葉的細節，第二列可以看雪地裡的樹枝和暗處的窗框。

![六張照片各自從收到第一組到全部十一組的解碼結果](mode10-cc0.sheet.png)

使用 [261226-4.bin](../../../../../models/261226-4.bin)（模式 10，CRC-32 `FC4C3131`）與 [eval_hq.py](../../eval_hq.py) 的 `ov15` 情境，在模型層模擬 RADE V1 語音干擾，通道雜訊的資料格訊雜比為 15 dB。同一列的五次解碼共用同一組雜訊，僅改變收到的組數。

| 累計收到的組數 | 1 | 2 | 4 | 7 | 11 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 六張照片各自計算 PSNR 後取平均（dB） | 21.56 | 22.98 | 24.88 | 26.41 | 27.97 |

這六張是從驗證集選出的離線示例。數值只代表圖中六張照片，不能用來推估實際無線電接收表現，也不能和早期 `pilot288` 試跑分數直接比較。

## 照片來源

六張照片在 Wikimedia Commons 均標示為作者自攝，採用 [CC0 1.0](https://creativecommons.org/publicdomain/zero/1.0/deed.zh-hant)。下表按圖中順序列出原檔和核對時的頁面版本。CC0 標示僅指來源照片。

| 列 | 原檔 | 作者 | 授權紀錄 |
| --- | --- | --- | --- |
| 1 | [American Robin eating berry, front view.JPG](https://commons.wikimedia.org/wiki/File:American_Robin_eating_berry,_front_view.JPG) | PookieFugglestein | [CC0](https://commons.wikimedia.org/w/index.php?oldid=1179372061) |
| 2 | [Varjakansaari Oulunsalo 20110106b.JPG](https://commons.wikimedia.org/wiki/File:Varjakansaari_Oulunsalo_20110106b.JPG) | Estormiz | [CC0](https://commons.wikimedia.org/w/index.php?oldid=1114451721) |
| 3 | [Sand dunes in Florianópolis.jpg](https://commons.wikimedia.org/wiki/File:Sand_dunes_in_Florian%C3%B3polis.jpg) | Mx. Granger | [CC0](https://commons.wikimedia.org/w/index.php?oldid=844633229) |
| 4 | [Castelul Iulia Hasdeu05.JPG](https://commons.wikimedia.org/wiki/File:Castelul_Iulia_Hasdeu05.JPG) | Martin Greslou | [CC0](https://commons.wikimedia.org/w/index.php?oldid=1150844741) |
| 5 | [Clear Springs Nature Preserve Pond.jpg](https://commons.wikimedia.org/wiki/File:Clear_Springs_Nature_Preserve_Pond.jpg) | Michiganguy123 | [CC0](https://commons.wikimedia.org/w/index.php?oldid=872947459) |
| 6 | [Pito para comer.jpg](https://commons.wikimedia.org/wiki/File:Pito_para_comer.jpg) | Ll1324 | [CC0](https://commons.wikimedia.org/w/index.php?oldid=1278999757) |

驗證集製作時將原圖置中裁成 4:3，以 Lanczos 縮至 288×216，存成 JPEG（品質 96、4:4:4）。對照圖第一欄保留讀回的 RGB 像素，後五欄為模型解碼結果。

## 離線重現

在專案根目錄執行以下指令。只從 PNG 讀取第一欄作為輸入，以專案內的模型重新計算其餘五欄。無須下載資料集或舊權重。製圖環境為 macOS arm64、PyTorch 2.8.0、NumPy 2.0.2、Pillow 11.3.0。不同平台的浮點運算可能使少數像素有差異。

```sh
PYTHONPATH=tools/learned OMP_NUM_THREADS=1 python3 - <<'PY'
import hashlib, subprocess, sys, tempfile
from pathlib import Path

import numpy as np
import torch
from PIL import Image
from export import read_picture, read_weights
from model import widths_of

hq = Path("tools/learned/hq")
sheet = np.asarray(Image.open(hq / "measurements/results/mode10-cc0.sheet.png"))
inputs = sheet.reshape(6, 216, 1728, 3)[:, :, :288]
assert hashlib.sha256(inputs.tobytes()).hexdigest() == "19a7c232b315d95ffd11d2ff8dc4e992a220d91074f5e5a24b0ce6ff2df2ea69"
path = "models/261226-4.bin"
state, latent, crc, arch = read_weights(path)
assert (latent, crc, arch, read_picture(path)) == (88, 0xFC4C3131, 2, (288, 216))
layout = dict(groups=11, group_ch=8, clean_ch=2, ref_quantile=0.1, norm="block")
with tempfile.TemporaryDirectory() as tmp:
    pt, val, out = (Path(tmp) / name for name in ("model.pt", "val.npy", "sheet.png"))
    np.save(val, inputs)
    torch.save(dict(model=state, picture=read_picture(path), widths=widths_of(state), hq=layout), pt)
    subprocess.run([sys.executable, hq / "eval_hq.py", pt, "--val", val, "--device", "cpu",
                    "--checks", "ov15", "--prefix", "ov15", "--stress", "", "--count", "6",
                    "--sheet", out], check=True)
    diff = np.abs(np.asarray(Image.open(out), dtype=np.int16) - sheet)
    print("RGB 最大絕對差", diff.max())
PY
```
