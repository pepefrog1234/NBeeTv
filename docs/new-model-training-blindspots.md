# NBeeTV 新版影像編碼模型訓練盲點與盲測分析報告（v2 複核整合版）

2026-12-25｜基準提交 [`3de0269`](https://github.com/pepefrog1234/NBeeTv/commit/3de0269be7c27db6d9d969b775df4da118f16321)（`main`）｜整合歷代檢查點逐版重播與可靠度對照實驗｜供編解碼與模型訓練團隊討論

> **共識結論與決策建議**：建議維持現行 Mode 8（[`261201-1.bin`](../models/261201-1.bin)）、Mode 10（[`261201-3.bin`](../models/261201-3.bin)）與 Mode 14（[`261123-4.bin`](../models/261123-4.bin) + [`261124-7.bin`](../models/261124-7.bin)）預設。結合外接碟歷代權重重播與本機實測，盲測落敗（多徑兩模式各 **0:5**、白雜訊各 **3:2**）並非接收端失步，而是兩個不同階段的疊加結果：
> 1. **基底階段（`CC0 雙組基底`、`S2`）**：在進入微調前，**20 dB 強訊號輪廓**（強邊緣誤差高出約 25%）與**細小高彩度紅斑**（斑蛾紅斑 `R−G` 已由舊版 `103.8` 降至 `71.2`）即已落後現行版。
> 2. **全網微調階段（`CC0 → A3`、`S2 → T3`）**：為改善弱訊號亮度、輪廓與預覽，此輪雖縮小了強邊緣差距，但色差項（係數 `0.08`、`0.09`）的實際梯度占比不敵亮度與邊緣目標，且選模缺乏對現行舊版收齊色差的守門限制，導致**局部色差 `C8` 在此階段決定性暴增**（無通道 `1.126 → 3.042`、`0.900 → 1.497`）。末期局部凍結（`B1`、`W1`）僅限制了後續色彩回補幅度，並非失色起點。

---

## 一、審視範圍與歷代權重退步階段定位

結合版本庫權重與外接碟歷代檢查點在十景（題本 `B01100`）收齊條件下的逐版重播，可清楚拆開「輪廓落後」與「局部失色」各自發生的階段（`C8` 為不重疊 8×8 區塊平均 `(Cb, Cr)` 歐氏距離，越低越好）：

| 模式 | 發展階段與權重 | 無通道 C8 ↓ | 多徑 5 dB C8 ↓ | 多徑 20 dB C8 ↓ | 20 dB 強邊緣誤差 ↓ | 斑蛾紅斑 R−G（原圖 119.1）↑ |
|---|---|---:|---:|---:|---:|---:|
| **Mode 8** | **現行正式版** [`261201-1.bin`](../models/261201-1.bin)（`BC85E816`） | **0.939** | **2.720** | **1.248** | **11.63** | **103.8** |
| **Mode 8** | `CC0 雙組基底`（全網微調前） | 1.126 | 2.947 | 1.444 | **14.59（先退步）** | **71.2（先掉 32.6 階）** |
| **Mode 8** | `A3`（全網弱訊號微調） | **3.042（主失色點）** | **5.775** | **3.445** | 13.12（拉回部分） | **37.6（再掉 33.6 階）** |
| **Mode 8** | **B1** [`261225-6.bin`](../models/261225-6.bin)（`EAC7AD6B`，固定前組） | 2.893 | 5.446 | 3.256 | 13.14 | 39.2 |
| **Mode 8** | `B3`（另一分支，因首組亮度 +0.071 階未採用） | 2.258 | 4.487 | 2.571 | 13.04 | — |
| **Mode 10** | **現行正式版** [`261201-3.bin`](../models/261201-3.bin)（`7E69D57F`） | **0.766** | **1.833** | **0.937** | **6.87** | **119.7** |
| **Mode 10** | `S2`（CC0 基底，全網微調前） | 0.900 | 1.923 | 1.062 | **8.62（先退步）** | — |
| **Mode 10** | `T3`（全網弱訊號微調） | **1.497（主失色點）** | **3.324** | **1.814** | 7.47（拉回部分） | — |
| **Mode 10** | **W1** [`261224-30.bin`](../models/261224-30.bin)（`A29B5E59`，固定前七組） | 1.553 | 3.365 | 1.863 | 7.42 | **78.3** |

```mermaid
flowchart LR
    A["CC0 / S2 基底階段：全網 C8 尚近舊版（1.13 / 0.90），但 20 dB 強邊緣已落後 25%，細小紅斑已先衰減"] --> B["A3 / T3 全網微調：色差項（0.08 / 0.09）梯度敵不過亮度與邊緣目標，無通道與多徑 C8 決定性暴增"]
    B --> C["B1 / W1 末期局部凍結：以弱訊號指標與前代實驗版為對照，缺舊版色差上限，無法追回已寫入共用層的失色"]
    C --> D["盲測結果：0 dB 白雜訊因亮度輪廓改善獲票；多徑與強訊號因局部失色與輪廓落差全面偏好舊版"]
```

---

## 二、已驗證的三大技術盲點與實測證據

### 盲點 1：小面積色度空間頻寬不足，且 `A3` / `T3` 全網微調的亮度—色度梯度占比失衡

* **訓練損失的實際梯度競爭**：
  * 現行舊版 `261201-1` / `261201-3` 採用**純 RGB MSE**，在 $(Y, Cb, Cr)$ 單位步階下三通道梯度能量約為 `1.00 : 1.09 : 0.83`，且逐像素等權保護藍、紅、綠。
  * 新版訓練實際使用 28,000 張 CC0 照片（84,000 筆裁切）及包含多徑、削波、SSB 滾降的混合批次；`A3`、`T3` 雖設有逐像素色差殘差項（係數 `0.08`、`0.09`），`B1`、`W1` 亦加有逐像素／4×4 色差與褪色懲罰，但**表面係數不等於實際梯度占比**。在 $Y = 0.299R + 0.587G + 0.114B$ 中藍色僅占 `11.4%`，當損失與選模優先拉抬弱訊號亮度與邊緣時，編碼器傾向壓縮 8×8 區塊內的高頻色度（尤其 `Cb` 與細小色點），換取十景多徑下 `0.03 ~ 0.12` 階的亮度 MAE 下降，卻導致 RGB PSNR 反而下跌 `1.4 ~ 1.65 dB`。

* **實測證據 A —— 官方 PyTorch 參考檔（[`core/tests/data/*_ref.bin`](../core/tests/data)）色度誤差拆解（雙向複核相符）**：
  以下為版本庫內 96×72 帶字幕測試圖重複像素放大後、解碼器輸入 10 dB 且未加雜訊（`plain`）之參考輸出拆解（`lo8` 為 8×8 區塊平均 MSE、`hi8` 為區塊內高頻殘差 MSE）：

| 模式與測試圖 | 版本 | RGB PSNR (dB) ↑ | `Y` RMSE ↓ | `Cb` RMSE ↓ | `Cr` RMSE ↓ | `Cb` MSE（`lo8` / `hi8`）↓ | 高彩度像素保留率 ↑ |
|---|---|---:|---:|---:|---:|---:|---:|
| **Mode 8** `coffee` | 舊 `261201-1` | **27.64** | **9.50** | **6.64** | **3.71** | `3.1` / `41.0` | **97.0%** |
| **Mode 8** `coffee` | 新 `261225-6` | 22.17 | 10.31 | **15.88 (+139%)** | **6.87 (+85%)** | **`48.5`** / **`203.6`** | 90.3% |
| **Mode 10** `coffee` | 舊 `261201-3` | **32.94** | 4.32 | **4.15** | **2.49** | `1.9` / `15.3` | **98.4%** |
| **Mode 10** `coffee` | 新 `261224-30` | 28.44 | **4.28** | **8.30 (+100%)** | **3.86 (+55%)** | **`14.1`** / **`54.8`** | 92.6% |
| **Mode 10** `rocket` | 舊 `261201-3` | **34.06** | 3.61 | **4.16** | **1.64** | `2.1` / `15.2` | **96.8%** |
| **Mode 10** `rocket` | 新 `261224-30` | 28.95 | **3.60** | **8.26 (+99%)** | **2.19 (+34%)** | **`14.4`** / **`53.8`** | **71.8%** |
| **Mode 10** `cat` | 舊 `261201-3` | **34.01** | 3.94 | **3.78** | **1.53** | `1.9` / `12.4` | **98.7%** |
| **Mode 10** `cat` | 新 `261224-30` | 29.32 | **3.74** | **7.79 (+106%)** | **2.33 (+52%)** | **`13.5`** / **`47.3`** | 96.0% |

* **實測證據 B —— 合成綠底紅斑半徑掃描（可由 [`probe_chroma_ablation.cpp`](../tools/learned/probe_chroma_ablation.cpp) 直接重現並套用至歷代權重）**：
  在綠葉紋理背景上放置原始紅綠差 `R − G = +165.0` 的圓形紅斑，以無通道收齊（SNR 輸入 30 dB）量測斑點中心 `R − G` 隨空間尺度的變化：

| 紅斑半徑（像素） | Mode 8 舊 `261201-1` | Mode 8 新 `261225-6` | Mode 10 舊 `261201-3` | Mode 10 新 `261224-30` | Mode 14 舊 `261123-4` | Mode 14 新 `261224-20` |
|---:|---:|---:|---:|---:|---:|---:|
| `r = 2 px` | `+118.4` (**71.8%**) | **`−40.0` (−24.2%，被染綠)** | `+169.8` (**102.9%**) | **`+3.4` (2.1%，灰褐)** | `+91.2` (**55.3%**) | **`+41.6` (25.2%)** |
| `r = 4 px` | `+199.2` (**120.7%**) | **`+24.0` (14.6%，褐化)** | `+206.4` (**125.1%**) | `+136.4` (82.7%) | `+168.0` (101.8%) | `+173.9` (105.4%) |
| `r = 8 px` | `+177.5` (107.6%) | `+156.8` (95.0%) | `+205.7` (124.7%) | `+184.1` (111.6%) | `+175.4` (106.3%) | `+182.0` (110.3%) |
| `r = 16 px` | `+169.2` (102.5%) | **`+193.3` (117.2%)** | `+185.1` (112.2%) | `+177.6` (107.6%) | `+173.6` (105.2%) | `+147.2` (89.2%) |
| `r = 28 px` | `+170.3` (103.2%) | **`+195.7` (118.6%)** | `+172.5` (104.5%) | `+172.5` (104.5%) | `+172.6` (104.6%) | `+160.2` (97.1%) |

* **與首末層權重統計互證**：新版 `enc.stem.weight` 的 DC 色度／亮度能量比下降了 24%～33%（Mode 8 `2.94 → 1.97`、Mode 10 `3.05 → 2.31`），而 `dec.out.weight` 的色度／亮度範數比提高 19%～27%（Mode 8 `0.767 → 0.972`）。因此**大面積色塊不缺飽和度（甚至達 118%），但 8×8 潛在格尺度以下的小色斑被背景色嚴重滲透**——這與盲測報告「80.3%～84.9% 新增平方色差集中於局部殘差而非全圖統一褪色」互相印證。建議在外接碟對 `CC0`、`S2`、`A3`、`T3`、`B3` 執行本工具，量化小色斑頻寬在基底與全網微調各流失多少。

---

### 盲點 2：選模判準缺少「相對現行舊版的收齊色差上限」，且首組微小亮度門檻過嚴

* **逐代相對比較的累積漂移**：訓練時每輪以 `A`、`B` 各 128 張挑選與確認，並以 174 張複驗、以 `0 dB AWGN` 與 `5 dB MPP` 等權作為主要弱訊號評分。`A3`、`T3` 選模優先看亮度、邊緣與預覽，色彩僅另列參考；後續 `B1`、`W1` 雖加入色彩條件，卻是**與已失色的前一代（`A3`、`V3`）比較**，未設「收齊後無通道與多徑 `C8` 不得劣於現行 `261201-*`」的絕對門檻，加上反覆觀察固定驗證集，使局部失色被鎖定保留。
* **`B3` 案例揭示的首組／收齊取捨失衡**：Mode 8 的 `B3` 同樣從 `A3` 出發，在 5 dB 與 20 dB 多徑下**全部十景的 `C8` 皆優於 `B1`**（無通道 `2.893 → 2.258`、多徑 5 dB `5.446 → 4.487`、20 dB `3.256 → 2.571`），僅因首組弱訊號亮度 MAE 相對 `A3` 增加 `0.071` 階（超過 `0.02` 階限制）即被捨棄。人眼無法分辨 `0.07 / 255` 階的亮度均值差，卻對近 `1.0` 階的色差改善非常敏感，顯示首組容許門檻應先依重播波動重新標定。

---

### 盲點 3：基底模型（`CC0` / `S2`）的強訊號輪廓先天落差，以及多徑下潛在色度對缺值的敏感度

1. **基底階段的強訊號天花板落差**：
   * 第一節逐版表顯示，在 `A3`、`T3` 介入前，`CC0` 與 `S2` 的 20 dB 強邊緣誤差（`14.59`、`8.62`）就顯著高於現行 `261201-1`（`11.63`）與 `261201-3`（`6.87`），且 `dec.ups.2.0.weight` 末級上取樣權重 RMS 在新版 Mode 8 僅 `0.0254`（舊版 `0.0427`）。
   * 回顧歷史脈絡，舊版 `261201-1` 繼承自 `261125-3 → 261126-1`（先在 FM `10–40 dB` 高訊雜比條件預訓練逾 15 萬步，再以短波 `radae` 純 MSE 訓練 3.6 萬步），`261201-3` 亦累積逾 18 萬步純 MSE 訓練。若從 `CC0` / `S2` 改用純 MSE 微調後，20 dB 強邊緣與細小紅斑仍追不上舊版，則需回頭檢視 `CC0` / `S2` 基底本身的總訓練步數、高訊雜比樣本配比或裁切尺度分布。
2. **多徑衰落下的通道敏感度與可靠度圖（`w`）角色釐清**：
   * 以 [`probe_chroma_ablation.cpp`](../tools/learned/probe_chroma_ablation.cpp) 在合成八色塊圖逐一抹除單一潛在通道（設該通道值與可靠度為 0，量測相對自身完整輸出的變動幅度）：
     * **Mode 8**：亮度變動總和 `Sum(dY)` 由舊版 `26.40` 降至新版 **`22.41`（−15.1%）**，色差變動總和 `Sum(dC8)` 則由 `35.92` 升至 **`54.33`（+51.3%）**。
     * **Mode 10**：亮度變動總和 `Sum(dY)` 由 `28.40` 降至 **`26.91`（−5.2%）**，色差變動總和 `Sum(dC8)` 則由 `30.72` 升至 **`52.89`（+72.2%）**。
   * **重要邊界說明（整合可靠度抹平對照實驗）**：上述 `Sum(dC8)` 與 `dec.inp` 可靠度權重 `W_rel` 的較大尺度（Mode 8 G2 `0.0635` 為舊版 `5.36×`、Mode 10 G1 `0.0408` 為舊版 `2.43×`，且早在 `CC0` / `S2` 基底即已形成）反映的是**新版色度對單通道缺值與可靠度輸入的「敏感度」較高**，但**不能反推可靠度圖的空間起伏是色差來源**。對照實驗固定第一路 `y ⊙ w` 與 `SNR`、僅抹平第二路 `w` 的空間起伏後，Mode 8 與 Mode 10 在 5、20 dB 四種多徑條件下的平均 `C8` 反而一致微升（如 Mode 8 5 dB `5.4060 → 5.4610`、Mode 10 5 dB `3.4038 → 3.4129`），證明**可靠度圖的空間資訊有助於解碼器修補多徑衰落，不應透過直接壓抑可靠度圖來救色**。

---

## 三、初版報告勘誤與已排除假說對照表

為避免團隊後續討論引用已被歷代權重或對照實驗排除的推論，茲將初版報告的 5 項修正透明列明：

| 初版推論項目 | 複核查證結果與修正 | 對下一步實驗的影響 |
|---|---|---|
| 將失色與強邊緣落後主因歸咎於 `B1`/`W1` 末期凍結 | 強邊緣在 `CC0`/`S2` 基底已落後；失色在 `A3`/`T3` 全網微調即已發生，`B1` 反而微幅回補色彩 | **必須退回 `CC0` / `S2` 基底重做配對微調**，僅在 `A3`/`T3` 之後解凍無法根治 |
| 認為 `W_rel` 膨脹在多徑下注入色偏，建議加重 `W_rel` Weight Decay | `W_rel` 尺度在色彩正常的 `CC0`/`S2` 已存在；抹平 `w` 空間起伏反而使多徑 `C8` 微升 | **撤回直接壓抑／抹平可靠度圖的處方**（重訓時另加正則化屬未測項，非優先解） |
| 誤讀 README 以為 `B1`/`W1` 僅用 174 圖、`0/5 dB` 同步通道訓練，缺削波、疊字與像素色差項 | 實際梯度訓練用 28,000 張 CC0（84,000 裁切）及含強訊號／削波／SSB 滾降之混合批；`S1` 有 20% 疊字、`A3`/`T3` 有 `0.08`/`0.09` 像素色差項 | 問題鎖定在**損失各項的實際梯度權重比**與**選模判準**，無須重造已具備的資料與通道管線 |
| 以單張放大字幕圖 `coffee.ppm` 推論 `W1` 第 8 組普遍傷色 | 十景自然照片在 5、20 dB 多徑各有 9/10 景於第 8 組改善，收齊皆優於第 7 組 | 保留逐組局部退步檢查即可，不將單一字幕放大圖外推為普遍非單調 |
| Mode 14g 靜態圖抖動外推為局部運動閃爍，並稱整機負載翻倍 | 14 張抖動（`0.3366 → 0.3871` 階）為靜態圖數據，伴隨 ±24 階曝光突變偏移由 `11.62 → 1.42` 階改善；雙解碼僅增加影像網路推論步耗時 | Mode 14（單幀 L4）與 Mode 14g（MG7A 亮度修正）應**拆開評估**，補測動態素材與實機耗時 |

---

## 四、Mode 14 與 Mode 14g 的獨立決策建議

1. **單幀模型 L4（[`261224-20.bin`](../models/261224-20.bin)）**：在 C++ [`test_silhouette_fading`](../core/tests/test_learned.cpp) 黑白剪影差通道測試收齊 22/24 幀，平均 **21.8 dB**（現行 `261123-4` 為 **23.7 dB**），未通過程式既有 `> 22.0 dB` 門檻；合成紅斑 `r = 2 px` 保留率亦由 `55.3%` 降至 `25.2%`。建議維持現行 `261123-4` 預設，待 CC0 單幀訓練補回雙峰高反差幾何與細部彩度後再行替換。
2. **亮度修正網路 MG7A（[`261225-1.bin`](../models/261225-1.bin) / [`merge_luma.py`](../tools/learned/merge_luma.py)）**：在 ±24 階整幀曝光突變測試中可將首幀亮度偏移由 `11.618` 大幅壓低至 `1.417` 階，代價是 14 張靜態圖在 5 dB 多徑下的幀間亮度抖動由 `0.3366` 微增至 `0.3871` 階，且需同時計算 `single` 與 `merged` 兩次影像解碼推論。建議將 MG7A 保留為獨立實驗分支，補齊**局部移動影片、靜態畫面、曝光突變與 C++ 實機 0.667 秒幀週期負載**四項實測後，再決定是否合入接收端。

---

## 五、下一輪單變因配對實驗與盲測驗收規劃

> **後續實測**　[歷代色斑診斷](mode8-10-paired-loss/history/README.md)涵蓋 27 份權重。[Mode 8、10 配對微調報告](mode8-10-paired-loss/README.md)記錄第一輪三種損失、千張開發驗證、十景重播及字幕檢查。[弱訊號優先實驗](mode8-10-weak-signal/README.md)另測凍結編碼器、強訊號抽樣、長程訓練與疊字。三個長程組均未通過基底驗收，未啟動新一輪人眼盲測。

**最高優先行動**：先不開新分支疊加改動，直接退回 **`CC0 雙組基底`（Mode 8）** 與 **`S2`（Mode 10）** 做嚴格單變因配對實驗，隔離「損失配比」、「強訊號抽樣／基底上限」與「凍結範圍」各自的真實貢獻：

1. **建立五方固定基準並補跑小色斑診斷**
   * 將 **現行舊版（`261201-1` / `261201-3`）**、**`CC0` / `S2`**、**`A3` / `T3`**、**`B1` / `W1`** 與 **`B3`** 並列為固定對照表，分列「首組預覽」與「收齊完整圖」指標。
   * 使用隨附的 [`probe_chroma_ablation.cpp`](../tools/learned/probe_chroma_ablation.cpp) 直接載入上述歷代權重，確認 `r = 2, 4, 8 px` 紅斑保留率在 `CC0/S2` 與 `A3/T3` 兩階段的精確落差，並以多次重播的統計波動重訂首組亮度與收齊色差的容許區間。
2. **從 `CC0` / `S2` 執行單變因控制配對微調**
   * **固定不變**：同一份 84,000 筆 CC0 裁切、抽樣順序、亂數種子、20 批複合通道配比、步數、學習率與全網更新層。
   * **第一輪只改損失**：並列比較 ① 原 `A3`/`T3` 損失、② 大幅提高逐像素色差權重之版本、③ **純 RGB MSE 對照組**。觀察純 RGB MSE 從 `CC0`/`S2` 微調後，無通道與多徑 `C8`、細小紅斑及 20 dB 強邊緣能追回現行舊版多少（若純 RGB MSE 仍卡在 `CC0`/`S2` 的強邊緣天花板，再單獨拉高強訊號批次配比或檢討基底預訓練步數）。
   * **第二輪才單獨測凍結範圍**：在色彩已達標的損失設定上，單獨比較全網更新與固定前組對首組預覽／收齊畫質的取捨。
3. **隔離全新保留集與下一輪人眼盲測設計**
   * **資料隔離**：既有開發驗證集可供日常除錯，另按**拍攝作者與近似場景**隔離一批全新保留照片，僅在候選權重完全定案後評分一次；進入盲測前，無通道與多徑 `C8`、20 dB 強邊緣、字幕圖卡與小色斑均須直接對照現行 `261201-*`。
   * **盲測結構**：讓**同一場景、同一訊噪比**分別通過白雜訊（AWGN）與多徑（MPP），隨機打散上下位置與題序；並可加測「固定舊版亮度換新版色度／固定舊版色度換新版亮度」對照組（注意 RGB 截斷邊界），直接以選票驗證色彩與強邊緣對偏好的影響權重。

---

## 六、附錄：紅斑半徑掃描與單通道抹除獨立重現工具

檔案已放置於版本庫 [`tools/learned/probe_chroma_ablation.cpp`](../tools/learned/probe_chroma_ablation.cpp)。此工具不修改核心、亦不須預先在 `LearnedCodec::hq_mode()` 登記中間權重的 CRC-32（會自動依模式套用與正式 HQ 完全一致的 `block` 分塊功率正規化），可在 macOS（AppleClang）或 Linux（GCC）單行編譯，直接對外接碟 `orca` 的歷代權重並列跑出報表：

```sh
# 1. 於專案根目錄編譯（macOS / Linux 通用，零外部相依）
c++ -O3 -std=c++20 -Wall -Wextra -Wpedantic -pthread -Icore/include -Icore/src \
  tools/learned/probe_chroma_ablation.cpp \
  core/src/bits.cpp core/src/learned_codec.cpp core/src/learned_kernels.cpp \
  core/src/learned_kernels_avx2.cpp core/src/learned_kernels_neon.cpp core/src/parallel.cpp \
  -o /tmp/probe_chroma_ablation

# 2. 不帶參數：重現本報告第二節 Mode 8、10、14 版本庫權重對照表
/tmp/probe_chroma_ablation

# 3. 帶入外接碟歷代權重並列比較（範例：Mode 8 現行 vs CC0 vs A3 vs B1 vs B3）
/tmp/probe_chroma_ablation --mode 8 \
  models/261201-1.bin /path/to/cc0.bin /path/to/a3.bin models/261225-6.bin /path/to/b3.bin
```

<details>
<summary>點擊展開 <code>tools/learned/probe_chroma_ablation.cpp</code> 完整原始碼（方便單檔直接轉交重現）</summary>

```cpp
/*
 * 獨立診斷工具：量測學習式影像模型對「不同半徑高彩度小色斑」的空間色度保留率，以及「單一潛在通道抹除」的亮度／色差敏感度。
 * 不修改核心、不須在 LearnedCodec::hq_mode() 預先登記新權重的 CRC-32，可直接餵入外接碟上的歷代中間權重（如 CC0、S2、A3、T3、B3）。
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numeric>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "learned_codec.hpp"
#include "modes.hpp"

using namespace nbtv;

namespace {

std::vector<std::uint8_t> read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

void ensure_mode_normalization(const Mode& mode, const LearnedCodec& codec, std::vector<float>& values) {
    if (codec.is_hq() || mode.groups <= 1) return;
    const int gw = mode.image_width / 8;
    const int gh = mode.image_height / 8;
    const auto group_size = static_cast<std::size_t>(mode.group_values());
    const auto clean_size = static_cast<std::size_t>(mode.clean_channels * gw * gh);
    auto norm_span = [](std::span<float> s) {
        if (s.empty()) return;
        double power = 0.0;
        for (float v : s) power += static_cast<double>(v) * static_cast<double>(v);
        power /= static_cast<double>(s.size());
        const auto scale = static_cast<float>(std::sqrt(0.5 / (power + 1e-9)));
        for (float& v : s) v *= scale;
    };
    for (int g = 0; g < mode.groups; ++g) {
        auto grp = std::span<float>(values).subspan(static_cast<std::size_t>(g) * group_size, group_size);
        norm_span(grp.first(clean_size));
        norm_span(grp.subspan(clean_size));
    }
}

void rgb_to_ycbcr(const std::uint8_t* p, double& y, double& cb, double& cr) {
    y = 0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2];
    cb = (p[2] - y) / 1.772;
    cr = (p[0] - y) / 1.402;
}

struct Metrics {
    double psnr_rgb = 0.0;
    double y_mae = 0.0;
    double c8 = 0.0;
    double chroma_gain = 1.0;
};

Metrics compute_metrics(const std::vector<std::uint8_t>& ref, const std::vector<std::uint8_t>& test, int w, int h) {
    Metrics m{};
    double mse = 0.0, y_err = 0.0;
    for (int i = 0; i < w * h; ++i) {
        for (int c = 0; c < 3; ++c) {
            const double d = static_cast<double>(ref[3 * i + c]) - test[3 * i + c];
            mse += d * d;
        }
        double yr, cbr, crr, yt, cbt, crt;
        rgb_to_ycbcr(&ref[3 * i], yr, cbr, crr);
        rgb_to_ycbcr(&test[3 * i], yt, cbt, crt);
        y_err += std::fabs(yr - yt);
    }
    mse /= (w * h * 3.0);
    m.psnr_rgb = 10.0 * std::log10(255.0 * 255.0 / std::max(mse, 1e-9));
    m.y_mae = y_err / (w * h);

    const int bw = w / 8, bh = h / 8, nb = bw * bh;
    std::vector<std::pair<double, double>> a_blk(nb), b_blk(nb);
    double sum_ax = 0.0, sum_ay = 0.0, sum_bx = 0.0, sum_by = 0.0;
    for (int by = 0; by < bh; ++by) {
        for (int bx = 0; bx < bw; ++bx) {
            double acb = 0.0, acr = 0.0, bcb = 0.0, bcr = 0.0;
            for (int dy = 0; dy < 8; ++dy) {
                for (int dx = 0; dx < 8; ++dx) {
                    const int idx = (by * 8 + dy) * w + (bx * 8 + dx);
                    double y0, cb0, cr0, y1, cb1, cr1;
                    rgb_to_ycbcr(&ref[3 * idx], y0, cb0, cr0);
                    rgb_to_ycbcr(&test[3 * idx], y1, cb1, cr1);
                    acb += cb0;
                    acr += cr0;
                    bcb += cb1;
                    bcr += cr1;
                }
            }
            acb /= 64.0;
            acr /= 64.0;
            bcb /= 64.0;
            bcr /= 64.0;
            a_blk[by * bw + bx] = {acb, acr};
            b_blk[by * bw + bx] = {bcb, bcr};
            sum_ax += acb;
            sum_ay += acr;
            sum_bx += bcb;
            sum_by += bcr;
            m.c8 += std::hypot(bcb - acb, bcr - acr);
        }
    }
    m.c8 /= nb;
    sum_ax /= nb;
    sum_ay /= nb;
    sum_bx /= nb;
    sum_by /= nb;
    double num = 0.0, den = 0.0;
    for (int i = 0; i < nb; ++i) {
        const double ax = a_blk[i].first - sum_ax, ay = a_blk[i].second - sum_ay;
        const double bx = b_blk[i].first - sum_bx, by = b_blk[i].second - sum_by;
        num += ax * bx + ay * by;
        den += ax * ax + ay * ay;
    }
    m.chroma_gain = den > 1e-9 ? num / den : 1.0;
    return m;
}

std::vector<std::uint8_t> make_red_spot_scene(int w, int h, int radius) {
    std::vector<std::uint8_t> img(static_cast<std::size_t>(w * h * 3));
    const int cx = w / 2, cy = h / 2;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int tex = static_cast<int>(12.0 * std::sin(x * 0.25) * std::cos(y * 0.20));
            int r = std::clamp(58 + tex, 0, 255);
            int g = std::clamp(112 + tex, 0, 255);
            int b = std::clamp(48 + tex / 2, 0, 255);
            if (std::hypot(x - cx, y - cy) <= radius) {
                r = 210;
                g = 45;
                b = 45;
            }
            const auto idx = static_cast<std::size_t>((y * w + x) * 3);
            img[idx + 0] = static_cast<std::uint8_t>(r);
            img[idx + 1] = static_cast<std::uint8_t>(g);
            img[idx + 2] = static_cast<std::uint8_t>(b);
        }
    }
    return img;
}

std::vector<std::uint8_t> make_color_patches(int w, int h) {
    std::vector<std::uint8_t> img(static_cast<std::size_t>(w * h * 3));
    const std::array<std::array<int, 3>, 8> colors{{
        {215, 45, 45},   // Red
        {225, 130, 35},  // Orange
        {220, 205, 40},  // Yellow
        {45, 180, 60},   // Green
        {40, 185, 195},  // Cyan
        {50, 85, 215},   // Blue
        {195, 55, 190},  // Magenta
        {205, 150, 125}, // Skin
    }};
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int bg = std::clamp(120 + static_cast<int>(18.0 * std::sin(x * 0.15) * std::cos(y * 0.15)), 0, 255);
            const auto idx = static_cast<std::size_t>((y * w + x) * 3);
            img[idx + 0] = static_cast<std::uint8_t>(bg);
            img[idx + 1] = static_cast<std::uint8_t>(bg);
            img[idx + 2] = static_cast<std::uint8_t>(bg);
        }
    }
    const int pw = std::max(8, w / 9), ph = std::max(8, h / 6);
    for (int k = 0; k < 8; ++k) {
        const int gx = k % 4, gy = k / 4;
        const int x0 = (gx + 1) * w / 5 - pw / 2;
        const int y0 = (gy + 1) * h / 3 - ph / 2;
        for (int dy = 0; dy < ph; ++dy) {
            for (int dx = 0; dx < pw; ++dx) {
                const auto idx = static_cast<std::size_t>(((y0 + dy) * w + (x0 + dx)) * 3);
                img[idx + 0] = static_cast<std::uint8_t>(colors[k][0]);
                img[idx + 1] = static_cast<std::uint8_t>(colors[k][1]);
                img[idx + 2] = static_cast<std::uint8_t>(colors[k][2]);
            }
        }
    }
    return img;
}

struct LoadedModel {
    std::string label;
    std::unique_ptr<LearnedCodec> codec;
};

bool run_suite(int mode_id, const std::vector<std::string>& paths) {
    const Mode* mode_ptr = find_mode(mode_id);
    if (!mode_ptr) {
        std::fprintf(stderr, "找不到模式 %d\n", mode_id);
        return false;
    }
    const Mode& mode = *mode_ptr;
    const int w = mode.image_width, h = mode.image_height;

    std::vector<LoadedModel> models;
    for (const auto& path : paths) {
        auto bytes = read_file(path);
        std::string err;
        auto codec = LearnedCodec::load(bytes, &err);
        if (!codec) {
            std::fprintf(stderr, "無法載入 %s：%s\n", path.c_str(), err.c_str());
            return false;
        }
        if (codec->image_width() != w || codec->image_height() != h || codec->value_count() != mode.learned_values) {
            std::fprintf(stderr, "%s 尺寸或實數個數與模式 %d 不符\n", path.c_str(), mode_id);
            return false;
        }
        models.push_back({std::filesystem::path(path).stem().string(), std::move(codec)});
    }

    auto encode_full = [&](const LearnedCodec& c, const std::vector<std::uint8_t>& rgb) {
        std::vector<float> z(static_cast<std::size_t>(c.value_count()));
        c.encode(rgb, z);
        ensure_mode_normalization(mode, c, z);
        return z;
    };

    auto decode_full = [&](const LearnedCodec& c, const std::vector<float>& z, float snr_db) {
        std::vector<float> rel(z.size(), 1.0f);
        std::vector<std::uint8_t> out(static_cast<std::size_t>(c.rgb_bytes()));
        c.decode(z, rel, snr_db, out);
        return out;
    };

    std::printf("================================================================\n");
    std::printf("Mode %d (%dx%d, groups=%d, group_ch=%d, clean_ch=%d)\n",
                mode.id, w, h, mode.groups, mode.group_channels(), mode.clean_channels);
    for (const auto& m : models) {
        const char* norm_tag = mode.groups <= 1 ? "whole-norm" : (m.codec->is_hq() ? "registered HQ" : "auto block-norm");
        std::printf("  %-14s CRC-32 = %08X (%s)\n", m.label.c_str(), m.codec->model_id(), norm_tag);
    }

    std::printf("\n[1] 綠底紅斑半徑掃描（無通道收齊 SNR=30dB，原圖斑點中心 R-G = 165.0）：\n");
    std::printf("  %-11s", "Radius");
    for (const auto& m : models) std::printf(" | %-19s", m.label.c_str());
    std::printf("\n");
    for (int rad : {2, 4, 8, 16, 28}) {
        if (rad * 2 >= h) continue;
        const auto img = make_red_spot_scene(w, h, rad);
        std::printf("  r = %2d px  ", rad);
        const int cx = w / 2, cy = h / 2, half = std::max(1, rad / 2);
        for (const auto& m : models) {
            const auto z = encode_full(*m.codec, img);
            const auto dec = decode_full(*m.codec, z, 30.0f);
            double rg_sum = 0.0;
            int cnt = 0;
            for (int y = cy - half; y <= cy + half; ++y) {
                for (int x = cx - half; x <= cx + half; ++x) {
                    if (std::hypot(x - cx, y - cy) <= std::max(1.0, rad * 0.6)) {
                        const int idx = (y * w + x) * 3;
                        rg_sum += static_cast<int>(dec[idx + 0]) - static_cast<int>(dec[idx + 1]);
                        ++cnt;
                    }
                }
            }
            const double rg = rg_sum / std::max(1, cnt);
            std::printf(" | %6.1f (%6.1f%%)   ", rg, 100.0 * rg / 165.0);
        }
        std::printf("\n");
    }

    const auto patches = make_color_patches(w, h);
    std::printf("\n[2] 八色塊無通道重建（SNR=30dB）與單一潛在通道抹除敏感度（SNR=20dB，相對自身完整輸出）：\n");
    for (const auto& m : models) {
        const auto z = encode_full(*m.codec, patches);
        const auto dec30 = decode_full(*m.codec, z, 30.0f);
        const auto clean_m = compute_metrics(patches, dec30, w, h);

        const auto base20 = decode_full(*m.codec, z, 20.0f);
        const int latent = m.codec->latent_channels();
        const int plane = (w / 8) * (h / 8);
        std::vector<double> dy(static_cast<std::size_t>(latent)), dc8(static_cast<std::size_t>(latent));
        for (int c = 0; c < latent; ++c) {
            auto z_drop = z;
            std::vector<float> rel_drop(z.size(), 1.0f);
            for (int i = 0; i < plane; ++i) {
                const auto idx = static_cast<std::size_t>(c * plane + i);
                z_drop[idx] = 0.0f;
                rel_drop[idx] = 0.0f;
            }
            std::vector<std::uint8_t> out(static_cast<std::size_t>(m.codec->rgb_bytes()));
            m.codec->decode(z_drop, rel_drop, 20.0f, out);
            const auto diff_m = compute_metrics(base20, out, w, h);
            dy[static_cast<std::size_t>(c)] = diff_m.y_mae;
            dc8[static_cast<std::size_t>(c)] = diff_m.c8;
        }
        auto sum_and_top6 = [](std::vector<double> v) {
            const double total = std::accumulate(v.begin(), v.end(), 0.0);
            std::sort(v.rbegin(), v.rend());
            const int k = std::max(1, static_cast<int>(v.size()) / 6);
            const double top = std::accumulate(v.begin(), v.begin() + k, 0.0);
            return std::make_pair(total, total > 1e-9 ? 100.0 * top / total : 0.0);
        };
        const auto [sum_y, top_y] = sum_and_top6(dy);
        const auto [sum_c, top_c] = sum_and_top6(dc8);
        std::printf("  %-14s | PSNR=%5.2fdB Y-MAE=%4.2f C8=%4.2f Gain=%5.3f | Sum(dY)=%5.2f (top1/6=%4.1f%%) Sum(dC8)=%5.2f (top1/6=%4.1f%%)\n",
                    m.label.c_str(), clean_m.psnr_rgb, clean_m.y_mae, clean_m.c8, clean_m.chroma_gain,
                    sum_y, top_y, sum_c, top_c);
    }
    std::printf("\n");
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 1) {
        return (run_suite(8, {"models/261201-1.bin", "models/261225-6.bin"}) &&
                run_suite(10, {"models/261201-3.bin", "models/261224-30.bin"}) &&
                run_suite(14, {"models/261123-4.bin", "models/261224-20.bin"}))
                   ? 0
                   : 1;
    }
    if (argc >= 4 && std::string(argv[1]) == "--mode") {
        const int mode_id = std::atoi(argv[2]);
        std::vector<std::string> paths(argv + 3, argv + argc);
        return run_suite(mode_id, paths) ? 0 : 1;
    }
    std::fprintf(stderr, "用法：%s [--mode <模式編號> <權重1.bin> <權重2.bin> ...]\n", argv[0]);
    return 2;
}
```

</details>
