# 在 Colab 的機器上準備短波高畫質模式的訓練資料（用 colab exec -f 執行）。環境變數：
#   NBTV_SIZE        畫面大小（預設 288x216）
#   NBTV_TRAIN_SET   train2017（預設：COCO train2017 的 4 萬張照片 × 3 張小圖，約 22 GB）或 val2017（4,600 張 × 16，約 14 GB）
#   NBTV_MAX_PHOTOS  train2017 用幾張照片（預設 40000）；NBTV_PER_PHOTO 每張切幾張（預設：train2017 是 3，val2017 是 16）
# 照片從 cocodataset.org 直接下載到雲端的機器，不經過自己的電腦：val2017 是 816 MB，train2017 是 19 GB。
# 已完成同一份訓練資料時重用。磁碟不足時回報，保留指定資料集。最後印出檢查碼與機器的規格供比對。
# 另外試著裝中日文的字型（訓練時疊字用；裝不起來就只用英數字，不影響其他部分）。
import hashlib
import json
import tempfile
from pathlib import Path
import os
import shutil
import subprocess
import sys
import time
import zipfile

ROOT = os.environ.get("NBTV_ROOT", "/content/hq")
DATA = os.environ.get("NBTV_DATA", "/content/data")
COCO = os.environ.get("NBTV_COCO", "/content/coco")
WORK = os.environ.get("NBTV_WORK", "/content")          # 下載的壓縮檔暫時放這裡；看磁碟剩多少也是看這裡
SIZE = os.environ.get("NBTV_SIZE", "288x216")
TRAIN_SET = os.environ.get("NBTV_TRAIN_SET", "train2017")
MAX_PHOTOS = os.environ.get("NBTV_MAX_PHOTOS", "40000")
PER_PHOTO = os.environ.get("NBTV_PER_PHOTO", "")        # 沒有給：train2017 每張 3 張、val2017 每張 16 張（prep_hq.py 的預設）
WIDTH = SIZE.lower().split("x")[0]
os.makedirs(DATA, exist_ok=True)
os.makedirs(COCO, exist_ok=True)
t0 = time.time()


def fetch(name):
    """下載並解開 COCO 的一包照片；已經有的話跳過。"""
    expected = {"val2017": 5000, "train2017": 118287}[name]
    folder = Path(COCO) / name
    if folder.is_dir() and len(list(folder.glob("*.jpg"))) == expected:
        return
    zip_path = Path(WORK) / f"{name}.zip"
    subprocess.run(["wget", "--tries=3", "--timeout=60", "-q", "-O", str(zip_path),
                    f"https://s3.amazonaws.com/images.cocodataset.org/zips/{name}.zip"], check=True)
    with zipfile.ZipFile(zip_path) as z:
        names = [n for n in z.namelist() if n.endswith(".jpg")]
        if len(names) != expected or any(not n.startswith(name + "/") or len(Path(n).parts) != 2 for n in names):
            raise RuntimeError(f"{name} 照片清單不完整")
        z.extractall(COCO, members=names)
    zip_path.unlink()
    print(f"{name} 解開完成：{expected} 張照片", flush=True)


if TRAIN_SET not in {"train2017", "val2017"}:
    raise ValueError(f"不認識的訓練集 {TRAIN_SET}")
train_path = f"{DATA}/train_{WIDTH}.npy"
marker = Path(DATA) / f"prepared_{WIDTH}.json"
blind_count = 200 if TRAIN_SET == "train2017" else 0
recipe = dict(blind_count=blind_count, size=SIZE, train_set=TRAIN_SET, max_photos=MAX_PHOTOS, per_photo=PER_PHOTO,
              prep_sha256=hashlib.sha256((Path(ROOT) / "prep_hq.py").read_bytes()).hexdigest())
fresh = marker.exists() and json.loads(marker.read_text()) == recipe
required = [f"{prefix}_{WIDTH}.npy" for prefix in ("train", "val", "val_boxw")]
if blind_count:
    required += [f"blind_{WIDTH}.npy", f"blind_{WIDTH}_sources.json"]
if not fresh or not all((Path(DATA) / f).is_file() for f in required):
    fetch("val2017")
    if TRAIN_SET == "train2017":
        fetch("train2017")
    # Write the training array and validation inputs into staging first; a partial mmap can have full file length.
    with tempfile.TemporaryDirectory(prefix="prep-", dir=DATA) as stage:
        cmd = [sys.executable, f"{ROOT}/prep_hq.py", "--size", SIZE, "--val-photos", f"{COCO}/val2017", "--out", stage,
               "--train-photos", f"{COCO}/{TRAIN_SET}"]
        if TRAIN_SET == "train2017":
            cmd += ["--max-photos", MAX_PHOTOS, "--blind-count", str(blind_count)]
        if PER_PHOTO:
            cmd += ["--per-photo", PER_PHOTO]
        subprocess.run(cmd, check=True)
        for name in required:
            (Path(stage) / name).replace(Path(DATA) / name)
    marker.write_text(json.dumps(recipe))
    print(f"小圖做好了（訓練用的照片來自 {TRAIN_SET}）", flush=True)

if blind_count:
    manifest = {}
    for name in (f"blind_{WIDTH}.npy", f"blind_{WIDTH}_sources.json"):
        path = Path(DATA) / name
        manifest[name] = {"size": path.stat().st_size, "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}
    (Path(DATA) / f"blind_{WIDTH}_manifest.json").write_text(json.dumps(manifest))

r = subprocess.run("apt-get install -y -qq fonts-noto-cjk > /dev/null 2>&1; fc-list | grep -ci 'noto.*cjk'", shell=True, capture_output=True, text=True)
print("中日文字型：" + ("有" if r.stdout.strip() not in ("", "0") else "沒有裝起來（疊字只用英數字）"), flush=True)


def md5(path):
    h = hashlib.md5()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 24), b""):
            h.update(block)
    return h.hexdigest()


for path in (f"{DATA}/val_{WIDTH}.npy", f"{DATA}/val_{WIDTH}_local.npy", "/content/models/init.bin", train_path):
    if os.path.exists(path):
        print(f"{os.path.basename(path)}：{os.path.getsize(path)} 位元組" + ("" if path == train_path else f"，md5 {md5(path)}"), flush=True)
    else:
        print(f"{os.path.basename(path)}：沒有這個檔案", flush=True)
for cmd in (["nvidia-smi", "--query-gpu=name,memory.total", "--format=csv,noheader"],
            ["bash", "-c", f"nproc; free -g | sed -n 2p; df -h {WORK} | tail -1"]):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True)
        print(r.stdout.strip(), r.stderr.strip(), flush=True)
    except OSError as e:
        print(f"{cmd[0]}：{e}", flush=True)
import numpy  # noqa: E402
import PIL  # noqa: E402
import torch  # noqa: E402

print("Pillow", PIL.__version__, "numpy", numpy.__version__, "PyTorch", torch.__version__, "CUDA", torch.cuda.is_available(), flush=True)
print("[vm] 準備完成", flush=True)
