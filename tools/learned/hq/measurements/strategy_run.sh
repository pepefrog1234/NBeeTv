#!/bin/zsh
# 規格.md 3.4 的小實驗：96×72、72 個通道，每一種都從模式 11 的模型出發訓練 4,000 步，量同樣的 800 張驗證小圖。
# 用法：strategy_run.sh <輸出資料夾> [要跑哪幾個，預設全部]      例：strategy_run.sh /tmp/strategy v3_classes v5_balanced
# 在 Apple 晶片的 GPU 上每一個約 8–13 分鐘（M4 Max）。結果是各資料夾裡的 final.json（final_ema 是權重的移動平均）。
export PYTHONDONTWRITEBYTECODE=1
OUT=${1:?要給輸出資料夾}; shift
HQ=${0:A:h:h}
cd $HQ || exit 1
COMMON=(--train ../data/train.npy --val ../data/val.npy --init ../../../models/261123-1.bin --steps 4000 --lr 1e-4 --warmup 300 --ema 0.999
        --check-every 2000 --batch 64 --text-share 0 --data-on device --overlay-share 0.6)
CHK=awgn0,awgn10,awgn20,fade5,ov8,ov15,ov25,ovf15,ovb15
MORE=$CHK,awgn10@4,ov15@1,ov15@2,ov15@4,ov15!0
RANDOM_MAP=(--groups 1 --group-ch 72 --clean-ch 0 --spill 0.344 --norm whole --slow-share 0 --full-share 1 --drop-share 0 --checks $CHK)   # 值隨機打散：每個值有 34.4% 落在兩端
GROUPED=(--groups 9 --group-ch 8 --clean-ch 2 --spill 0.085 --norm block --ref-quantile 0.1 --checks $MORE)
typeset -A V
V[v0_control]="${RANDOM_MAP[*]} --ref-quantile 0.5 --overlay-share 0"
V[v1_overlay]="${RANDOM_MAP[*]} --ref-quantile 0.5"
V[v2_quantile]="${RANDOM_MAP[*]} --ref-quantile 0.1"
V[v3_classes]="--groups 1 --group-ch 72 --clean-ch 22 --spill 0.013 --norm block --ref-quantile 0.1 --slow-share 0 --full-share 1 --drop-share 0 --checks $CHK"
V[v4_groups]="${GROUPED[*]} --k-balance 0"
V[v5_balanced]="${GROUPED[*]} --k-balance 1"
V[v6_noprefix]="${GROUPED[*]} --full-share 1"
mkdir -p $OUT
for name in ${@:-v0_control v1_overlay v2_quantile v3_classes v4_groups v5_balanced v6_noprefix}; do
  [ -n "${V[$name]}" ] || { echo "沒有這個實驗：$name"; exit 2 }
  rm -rf $OUT/$name
  /usr/bin/python3 train_hq.py $COMMON ${=V[$name]} --out $OUT/$name > $OUT/$name.out 2>&1
  echo "$name 結束，代碼 $?"
done
