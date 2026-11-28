#!/bin/zsh
# Google Colab A100 訓練。從 hq/ 執行 cloud/driver.sh prepare、run，或 all 一次完成。
# HQ_ENDPOINT 可指定接手由本人透過官方 CLI 建立的 hq<寬> 會話。
# 第 1,000 步及其後每 5,000 步下載一份可續跑的快照；訓練完成先逐檔驗證，再交還 VM。
# 本機紀錄與取回的檔案在 ../run_hq<寬>/cloud_out/。
export PATH="$PATH:$HOME/.local/bin"
setopt pipefail
export PYTHONDONTWRITEBYTECODE=1
C=${0:A:h}
H=${C:h}
L=${H:h}
M=${L:h:h}/models
PY=${HQ_PYTHON:-python3}
SIZE=${HQ_SIZE:-288x216}
WIDTH=${SIZE%%x*}
NGROUPS=${HQ_GROUPS:-11}
GROUP_CH=${HQ_GROUP_CH:-8}
CLEAN_CH=${HQ_CLEAN_CH:-2}
STEPS=${HQ_STEPS:-52000}
TRAIN_SET=${HQ_TRAIN_SET:-train2017}
INIT=${HQ_INIT:-$M/261123-1.bin}
RUN=${HQ_RUN:-run_hq$WIDTH}
EXTRA=${HQ_EXTRA:-}
GATE=${HQ_GATE:-}
S=hq$WIDTH                                   # 雲端工作階段的名字
R=$L/$RUN                                    # 結果放這裡（tools/learned/run*/ 不進版本控制）
O=$R/cloud_out                               # 從雲端取回來、還沒整理的東西
VM=/content/hq
VM_OUT=/content/$RUN
VAL_LOCAL=$L/data/hq/val_$WIDTH.npy          # 本機做的驗證圖：傳上去用，雲端和本機量的就是同一批
TITLE="高畫質模型（$SIZE、$NGROUPS 組 × $GROUP_CH 個通道）"
RECIPE="--train /content/data/train_$WIDTH.npy --val /content/data/val_${WIDTH}_local.npy --groups $NGROUPS --group-ch $GROUP_CH --clean-ch $CLEAN_CH --init /content/models/init.bin --lr 1.5e-4 --ema 0.999 $EXTRA"
if [[ $RUN != run[_-]* || $RUN == *[^a-zA-Z0-9_-]* || $SIZE != <->x<-> || $STEPS != <-> ]]; then
  echo "無效的 HQ_RUN、HQ_SIZE 或 HQ_STEPS" >&2; exit 2
fi
mkdir -p "$O" || exit 1
umask 077
zmodload zsh/system || exit 1
touch "$C/.driver.lock" || exit 1
zsystem flock -t 0 -f lockfd "$C/.driver.lock" || { echo "另一個雲端驅動程式在執行" >&2; exit 1 }
print -r -- "$$" > "$C/driver.pid" || exit 1
if command -v caffeinate >/dev/null; then caffeinate -i -w $$ &!; fi
log() { echo "[$(date '+%m-%d %H:%M:%S')] $*" | tee -a "$C/driver.log" }
colab() { command colab "$@" 2>&1 | "$PY" -u "$C/redact.py"; }
alive() { "$PY" "$C/session.py" active "$S" "$O/session.endpoint" }
acquire() { "$PY" "$C/session.py" acquire "$S" "$O/session.endpoint" }
fetch() {
  local tmp="$2.partial"
  rm -f "$tmp"
  if colab download -s "$S" "$1" "$tmp" </dev/null > /dev/null 2>&1 && [[ -s $tmp ]]; then
    mv -f "$tmp" "$2"; return $?
  fi
  rm -f "$tmp"; return 1
}
finished() { fetch "$VM_OUT/exit_code" "$O/remote.exit" && [[ "$(cat "$O/remote.exit")" == (-|)<-> ]] }
put() { colab upload -s "$S" "$1" "$2" </dev/null >> "$C/cli.log" 2>&1 }
# 大檔整個傳，雲端的機器會回 500（2026-11-26：370 MB 失敗，93 MB 沒問題）：切成 48 MB 一塊，在雲端接起來，核對檢查碼。
put_big() {
  local src=$1 dst=$2 dir=$O/parts part sum tries
  rm -rf $dir
  mkdir -p $dir
  split -b 48m $src $dir/part_ || return 1
  echo "import os, shutil; shutil.rmtree('/content/parts', ignore_errors=True); os.makedirs('/content/parts')" | colab exec -s $S --timeout 120 >> $C/cli.log 2>&1 || return 1
  for part in $dir/part_*; do
    tries=0
    until put $part /content/parts/${part:t}; do
      tries=$((tries + 1))
      if [ $tries -ge 3 ]; then log "上傳 ${part:t} 失敗"; return 1; fi
      sleep 5
    done
  done
  sum=$(/sbin/md5 -q $src)
  cat > $O/join.py <<EOF
import glob
import hashlib
import os

parts = sorted(glob.glob('/content/parts/part_*'))
h = hashlib.md5()
with open('$dst.partial', 'wb') as out:
    for p in parts:
        with open(p, 'rb') as f:
            data = f.read()
        out.write(data)
        h.update(data)
assert h.hexdigest() == '$sum'
os.replace('$dst.partial', '$dst')
print('joined', len(parts), 'parts,', os.path.getsize('$dst'), 'bytes, md5', h.hexdigest(), flush=True)
EOF
  colab exec -s $S -f $O/join.py --timeout 600 > $O/join.log 2>&1
  grep -q "md5 $sum" $O/join.log || { log "雲端接起來的檔案和本機的不一樣，見 $O/join.log"; return 1 }
  echo "import shutil; shutil.rmtree('/content/parts', ignore_errors=True)" | colab exec -s $S --timeout 120 >> $C/cli.log 2>&1
  rm -rf $dir
  return 0
}
stop_vm() {
  "$PY" "$C/session.py" stop "$S" "$O/session.endpoint" || return 1
  log "已核對該 A100 已釋放"
}
next_name() {          # 當天第幾個訓練完成的模型：看各個 run 資料夾裡已經取的名字
  local day=$(date +%y%m%d) n=0 f v k
  for f in $L/run*/name.txt(N); do
    v=$(cat $f)
    if [[ $v == $day-* ]]; then k=${v#$day-}; (( k > n )) && n=$k; fi
  done
  echo $day-$((n + 1))
}

# 把程式、起點的權重、本機的驗證圖傳上去，在雲端的機器上做訓練資料，核對檢查碼。
setup() {
  local f sum_init sum_val
  [ -s $INIT ] || { log "找不到起點的權重 $INIT"; return 1 }
  [ -s $VAL_LOCAL ] || { log "本機沒有 $VAL_LOCAL：先在本機執行 prep_hq.py（見 規格.md 第 8 節）"; return 1 }
  echo 'import os; [os.makedirs(d, exist_ok=True) for d in ("/content/hq", "/content/data", "/content/models")]' | colab exec -s $S --timeout 120 >> $C/cli.log 2>&1
  for f in $H/train_hq.py $H/hq_common.py $H/prep_hq.py $H/eval_hq.py $L/model.py $L/export.py $C/vm_setup_hq.py $C/vm_train.py $C/transfers.py; do
    put $f $VM/${f:t} || { log "上傳 ${f:t} 失敗"; return 1 }
  done
  put $INIT /content/models/init.bin || { log "上傳起點的權重失敗"; return 1 }
  put_big $VAL_LOCAL /content/data/val_${WIDTH}_local.npy || { log "上傳驗證圖失敗"; return 1 }
  colab exec -s $S -f $C/vm_setup_hq.py --timeout 5400 --env "NBTV_SIZE=$SIZE" --env "NBTV_TRAIN_SET=$TRAIN_SET" > $C/setup.log 2>&1
  grep -q "準備完成" $C/setup.log || { log "雲端的資料沒做成，見 cloud/setup.log"; return 1 }
  grep -q "A100" $C/setup.log || { log "要到的不是 A100，見 cloud/setup.log"; return 1 }
  sum_init=$(/sbin/md5 -q $INIT); sum_val=$(/sbin/md5 -q $VAL_LOCAL)
  grep -q "init.bin.*$sum_init" $C/setup.log || { log "傳上去的起點權重和本機的不一樣"; return 1 }
  grep -q "val_${WIDTH}_local.npy.*$sum_val" $C/setup.log || { log "傳上去的驗證圖和本機的不一樣"; return 1 }
  if grep -q "val_$WIDTH.npy.*$sum_val" $C/setup.log; then
    log "機器準備好了：雲端重做的驗證圖和本機的完全相同（照片、切法、縮圖的程式庫都一樣）；$(grep '訓練共' $C/setup.log | head -1)"
  else
    log "機器準備好了：雲端重做的驗證圖和本機的檢查碼不同（縮圖的程式庫版本不同造成的小差異；驗證用的是傳上去的那一份）；$(grep '訓練共' $C/setup.log | head -1)"
  fi
  if [[ $TRAIN_SET == train2017 ]]; then
    local blind="blind_$WIDTH" f
    fetch "/content/data/${blind}_manifest.json" "$O/${blind}_manifest.json" || return 1
    for f in "$blind.npy" "${blind}_sources.json"; do fetch "/content/data/$f" "$O/$f" || return 1; done
    "$PY" - "$O" "$blind" <<'PYVERIFY' || return 1
import hashlib, json, sys
from pathlib import Path
import numpy as np
folder, stem = Path(sys.argv[1]), sys.argv[2]
manifest = json.loads((folder / (stem + "_manifest.json")).read_text())
names = [stem + ".npy", stem + "_sources.json"]
for name in names:
    data = (folder / name).read_bytes()
    assert manifest[name] == {"size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
sources = json.loads((folder / names[1]).read_text())["photos"]
assert len(set(sources)) == len(sources) == len(np.load(folder / names[0], mmap_mode="r")) == 200
PYVERIFY
  fi
  recipe_key > "$O/setup.ok" || return 1
  return 0
}

# 正式開跑之前先從頭跑 200 步：確認在 CUDA 上能跑、每步多久；有給 HQ_GATE 的話核對起點和本機量到的一樣。
smoke() {
  local dir logf=$C/smoke.log start ms
  dir="/content/smoke_${RUN}_$(recipe_key)"
  colab exec -s $S -f $C/vm_train.py --timeout 1800 --env NBTV_REPAIR=0 --env "NBTV_SCRIPT=train_hq.py" --env "NBTV_OUT=$dir" --env "NBTV_WAIT=0" \
    --env "NBTV_ARGS=$RECIPE --steps 200 --check-every 100 --progress-every 50 --out $dir" > $logf 2>&1
  grep -q "訓練程式結束，代碼 0" $logf || { log "$TITLE：短跑測試失敗，見 cloud/smoke.log"; return 1 }
  start=$(grep -m1 "開始之前.*awgn10:" "$logf" | sed -E 's/.*awgn10:([0-9.]+).*/\1/')
  ms=$(grep -E "^步 +200 " $logf | sed -E 's/.*每步 +([0-9.]+) ms.*/\1/')
  if [[ -z $ms || -z $start ]]; then log "短跑缺少起始分數或速度資料，請檢查 smoke.log"; return 1; fi
  if [ -n "$GATE" ] && ! $PY -c "import sys; sys.exit(0 if abs(float(sys.argv[1]) - float(sys.argv[2])) <= 0.05 else 1)" "$start" $GATE 2>/dev/null; then
    log "$TITLE：短跑測試開始之前 awgn10 是「$start」，和本機的 $GATE 不一樣，停下來；見 cloud/smoke.log"; return 1
  fi
  log "$TITLE：短跑測試通過，開始之前 awgn10 是 $start${GATE:+（本機是 $GATE）}，每步 $ms 毫秒（$STEPS 步約 $($PY -c "import sys; print('%.1f' % (float(sys.argv[1])*int(sys.argv[2])/3.6e6))" "$ms" "$STEPS") 小時）"
  recipe_key > "$O/smoke.ok" || return 1
  return 0
}

# A successful preparation is reusable only on this VM and for this exact recipe.
recipe_key() {
  { cat "$O/session.endpoint" "$H/train_hq.py" "$H/hq_common.py" "$H/prep_hq.py" "$L/model.py" "$L/export.py" "$C/vm_train.py" "$C/vm_setup_hq.py" "$C/transfers.py" || return 1
    shasum -a 256 "$INIT" "$VAL_LOCAL" || return 1
    print -r -- "$SIZE $TRAIN_SET $RECIPE $STEPS"
  } | shasum -a 256 | cut -c1-32
}
matches() { [[ -s $1 && "$(cat "$1")" == "$2" ]] }
prepare() {
  [[ -s $INIT && -s $VAL_LOCAL ]] || { log "找不到起點權重或本機驗證圖"; return 1 }
  "$PY" -c 'import torch, numpy, PIL' || return 1
  acquire || return 1
  local key=$(recipe_key)
  if ! matches "$O/setup.ok" "$key"; then setup || return 1; fi
  if ! matches "$O/smoke.ok" "$key"; then smoke || return 1; fi
  log "準備與短跑已通過"
}

checkpoint_backup() {
  local stage="$O/snapshot.stage" actual previous
  mkdir -p "$stage" || return 1
  "$PY" "$C/transfers.py" "$S" "$VM_OUT" snapshot "$stage" || return 1
  actual=$("$PY" "$C/artifacts.py" backup "$stage" "$STEPS") || return 1
  previous=$(readlink "$O/latest" 2>/dev/null)
  if [[ ! -d "$O/snapshot.$actual" ]]; then mv "$stage" "$O/snapshot.$actual" || return 1; fi
  "$PY" -c 'import os,sys; a,b=sys.argv[1:]; t=b+".next"; os.path.lexists(t) and os.unlink(t);os.symlink(a,t);os.replace(t,b)' "snapshot.$actual" "$O/latest" || return 1
  if [[ $previous == snapshot.<-> && $previous != snapshot.$actual ]]; then rm -rf "$O/$previous"; fi
  log "已保留可接續的第 $actual 步與配對的最佳模型"
}

collect() {
  local stage="$O/final.stage" f
  mkdir -p "$stage" || return 1
  fetch "$VM_OUT/manifest.json" "$stage/manifest.json" || return 1
  "$PY" "$C/transfers.py" "$S" "$VM_OUT" final "$stage" || return 1
  "$PY" "$C/artifacts.py" final "$stage" "$STEPS" || return 1
  for f in train.log log.json final.json ema.pt model.pt best.pt last.pt manifest.json; do
    # Hard links keep the entire validated staging set intact across interruptions.
    ln -f "$stage/$f" "$R/$f" || return 1
  done
  print verified > "$O/fetched" && put "$O/fetched" "$VM_OUT/fetched" || return 1
  print -r -- "$STEPS" > "$O/downloaded.ok" || return 1
  log "七項成果已下載，檢查碼、訓練步數與權重載入驗證通過"
}

train() {
  local endpoint key listing step=0 saved=0 failures=0 client=0 f code last_seen=$SECONDS token="" observed="" repairs=0
  endpoint=$(alive) || return 1
  key=$(recipe_key)
  matches "$O/smoke.ok" "$key" || { log "目前 VM 的程式與短跑尚未驗證"; return 1 }
  if ! matches "$O/started.endpoint" "$endpoint"; then
    # On a replacement VM restore the latest complete pair, and never overwrite a live worker.
    echo "import os; os.makedirs('$VM_OUT', exist_ok=True)" | colab exec -s "$S" --timeout 120 >> "$C/cli.log" 2>&1 || return 1
    listing=$(colab ls -s "$S" "$VM_OUT" </dev/null) || return 1
    if print -r -- "$listing" | grep -Eq '^(started|last.pt|exit_code)$'; then
      log "雲端已有工作，但本機無這個 endpoint 的啟動紀錄；請核對工作歸屬"; return 1
    fi
    if [[ -s $O/started.endpoint && ! -d $O/latest ]]; then
      log "前一台 VM 在首份快照下載前已回收；於替換 VM 從起點重開"
    fi
    if [[ -d $O/latest ]]; then
      saved=$("$PY" "$C/artifacts.py" backup "$O/latest" "$STEPS") || return 1
      for f in last.pt best.pt; do put_big "$O/latest/$f" "$VM_OUT/$f" || return 1; done
      if [[ -s $O/train.log ]]; then put "$O/train.log" "$VM_OUT/train.log" || return 1; fi
    fi
    print -r -- "$endpoint" > "$O/started.next" && mv "$O/started.next" "$O/started.endpoint" || return 1
  fi
  # The remote file lock and exit record make redispatch idempotent, even after the local runner restarted.
  colab exec -s "$S" -f "$C/vm_train.py" --timeout 0 --env NBTV_REPAIR=0 --env NBTV_SCRIPT=train_hq.py --env "NBTV_OUT=$VM_OUT" --env NBTV_WAIT=1 \
    --env "NBTV_ARGS=$RECIPE --steps $STEPS --check-every 1000 --progress-every 50 --resume --out $VM_OUT" >> "$C/exec.log" 2>&1 </dev/null &
  client=$!
  local prev=$(readlink "$O/latest" 2>/dev/null)
  if [[ $prev == snapshot.<-> ]]; then saved=${prev#snapshot.}; fi
  while true; do
    if finished; then
      code=$(cat "$O/remote.exit")
      if [[ $code == 74 && $repairs -lt 3 ]]; then
        (( repairs += 1 ))
        log "遠端未完成封存，保留原始檔並重新封存（第 $repairs 次）"
        colab exec -s "$S" -f "$C/vm_train.py" --timeout 600 --env "NBTV_OUT=$VM_OUT" --env NBTV_WAIT=1 --env NBTV_REPAIR=1 >> "$C/exec.log"
        continue
      fi
      if [[ $code != 0 ]]; then
        log "訓練失敗（$code）；保留 VM 與現場紀錄"
        fetch "$VM_OUT/train.log" "$O/train.log"
        checkpoint_backup
        return 1
      fi
      while ! collect; do
        log "成果尚未全部驗證，保留 VM，30 秒後重試取檔"
        alive >/dev/null || return 1
        sleep 30
      done
      return 0
    fi
    if fetch "$VM_OUT/train.log" "$O/train.log"; then
      step=$(awk '/^步 +[0-9]+/ {n=$2} END{print n+0}' "$O/train.log")
      if (( (step >= 1000 && saved < 1000) || step / 5000 > saved / 5000 )); then
        if checkpoint_backup; then prev=$(readlink "$O/latest"); saved=${prev#snapshot.}; fi
      fi
      failures=0
    else
      (( failures += 1 ))
    fi
    observed=""
    if fetch "$VM_OUT/worker.json" "$O/worker.json"; then observed=$(cat "$O/worker.json"); fi
    observed="$observed ${step:-0}"
    if [[ $token != "$observed" ]]; then token="$observed"; last_seen=$SECONDS; fi
    if (( failures >= 3 || SECONDS - last_seen >= 600 )) || ! kill -0 "$client" 2>/dev/null; then
      alive >/dev/null
      code=$?
      if [[ $code == 3 ]]; then return 3; elif [[ $code != 0 ]]; then return 1; fi
      listing=$(colab ls -s "$S" "$VM_OUT" </dev/null) || return 1
      if ! kill -0 "$client" 2>/dev/null && ! print -r -- "$listing" | grep -Fxq started; then
        log "遠端訓練未啟動，詳見 exec.log"; return 1
      fi
      if (( SECONDS - last_seen >= 600 )); then
        if print -r -- "$listing" | grep -Fxq final.json && (( repairs < 3 )); then
          (( repairs += 1 ))
          log "worker 已失聯且原始結果存在，嘗試重新封存"
          colab exec -s "$S" -f "$C/vm_train.py" --timeout 600 --env "NBTV_OUT=$VM_OUT" --env NBTV_WAIT=1 --env NBTV_REPAIR=1 >> "$C/exec.log"
          last_seen=$SECONDS
        else
          log "訓練程序連續 10 分鐘未更新存活紀錄或進度；保留 VM、下載現有快照並回報"
          checkpoint_backup
          return 1
        fi
      fi
    fi
    sleep 30
  done
}

finish() {
  local name
  matches "$O/downloaded.ok" "$STEPS" || { log "成果尚未完整下載"; return 1 }
  "$PY" "$C/artifacts.py" final "$R" "$STEPS" || return 1
  if "$PY" -c 'import json,sys; sys.exit(0 if json.load(open(sys.argv[1])).get("early_stop") else 1)' "$R/final.json"; then
    log "第 10,000 步觸發雙 AWGN 早停；全部成果已下載，未列為通過正式驗收"; return 10
  fi
  [[ -s $R/name.txt ]] || next_name > "$R/name.txt" || return 1
  name=$(cat "$R/name.txt")
  mkdir -p "$R/eval" || return 1
  "$PY" "$L/export.py" "$R/best.pt" "$R/$name.bin.new" > "$R/export.txt" 2>&1 && mv "$R/$name.bin.new" "$R/$name.bin" || return 1
  "$PY" "$H/eval_hq.py" "$R/best.pt" --val "$VAL_LOCAL" --photos "$L/data/coco/val2017" --sheet "$R/eval/sheet.png" \
    --json "$R/eval/eval.json" > "$R/eval/eval.txt" 2>&1 || return 1
  if [[ $TRAIN_SET == train2017 ]]; then
    "$PY" "$H/eval_hq.py" "$R/best.pt" --val "$O/blind_$WIDTH.npy" --prefix '' --json "$R/eval/blind.json" > "$R/eval/blind.txt" 2>&1 || return 1
  fi
  "$PY" "$H/accept_hq.py" "$R/final.json" "$R/eval/eval.json" || return 1
  log "選定模型 $name 已匯出、完成評估並通過數值驗收"
}

run() {
  local result recoveries=0
  if [[ -f $O/recoveries ]]; then recoveries=$(cat "$O/recoveries"); fi
  if matches "$O/downloaded.ok" "$STEPS"; then
    "$PY" "$C/artifacts.py" final "$R" "$STEPS" || return 1
    alive >/dev/null
    result=$?
    if [[ $result == 0 ]]; then stop_vm || return 1; elif [[ $result != 3 ]]; then return 1; fi
    finish; return $?
  fi
  while true; do
    prepare || return 1
    train
    result=$?
    if [[ $result == 0 ]]; then stop_vm && finish; return $?; fi
    if [[ $result != 3 || $recoveries -ge 3 ]]; then
      log "訓練或取檔未完成，保留現有工作與已下載的檔案"; return 1
    fi
    (( recoveries += 1 ))
    print -r -- "$recoveries" > "$O/recoveries"
    log "確認 VM 已回收，重新配置並使用最新可用快照（第 $recoveries 次）"
  done
}

case ${1:-} in
  all|run) run ;;
  prepare) prepare ;;
  acquire) acquire ;;
  setup) alive >/dev/null && setup ;;
  smoke) alive >/dev/null && smoke ;;
  train) train ;;
  finish) finish ;;
  stop)
    if [[ -e $O/started.endpoint ]] && ! matches "$O/downloaded.ok" "$STEPS"; then log "尚未完整下載，保留訓練用 VM"; exit 1; fi
    stop_vm ;;
  *) echo "用法：driver.sh all｜prepare｜run｜stop｜acquire｜setup｜smoke｜train｜finish"; exit 2 ;;
esac
