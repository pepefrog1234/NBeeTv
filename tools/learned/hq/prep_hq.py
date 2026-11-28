# 短波高畫質模式的訓練資料：把照片切成指定大小（預設 288×216）的小圖，存成 uint8 陣列 [N,高,寬,3]。
#
# 用法：python3 prep_hq.py --val-photos val2017 --train-photos val2017 --out data/hq                 # 只用 COCO val2017（816 MB）
#       python3 prep_hq.py --val-photos val2017 --train-photos train2017 --max-photos 40000 --per-photo 3 --out data/hq
#                                                                                              # 建議：訓練用 train2017 的 4 萬張
# 選項：--size 寬x高（預設 288x216）、--held 保留幾張照片當驗證（預設 400）、--per-photo 每張訓練照片切幾張
#       （預設：和驗證同一個資料夾時 16，否則 3）、--max-photos 每個訓練資料夾最多用幾張照片（0 表示全部）、--threads。
#       --blind-count 200：另從訓練來源未選用的原照取中央裁圖，寫 blind_<寬>.npy 與 blind_<寬>_sources.json，供訓練完一次性評分。
# 輸出：<out>/train_<寬>.npy、<out>/val_<寬>.npy、<out>/val_boxw_<寬>.npy（每張驗證小圖在原照片上的寬度），最後印出檢查碼。
#
#  - 驗證用的照片和 ../prep.py、../prep_hi.py 是同一批：val-photos 資料夾的檔名排序後用同一個種子打散，取前 held 張。
#    每張兩張小圖：整張（置中的最大 4:3 範圍）與其中一部分；範圍不小於輸出的大小（不放大），所以和 prep_hi.py 切的範圍不完全相同。
#  - 訓練用的小圖：每張照片第一張是整張，其餘取畫面的三成到全部；範圍同樣不小於輸出的大小。比輸出還小的照片不用。
#    train-photos 可以給好幾個資料夾（逗號隔開）；其中和 val-photos 相同的那一個會扣掉保留當驗證的照片。
#  - 小圖不打散（train_hq.py 是整份隨機取的，不需要），直接寫進磁碟上的陣列，不佔主記憶體：4 萬張照片 × 3 張是 22 GB。
#  - 亂數都由固定的種子產生：同樣的照片、同樣版本的 Pillow 做出來的檔案逐位元組相同（本機與雲端可以比檢查碼）。
import argparse
import hashlib
import json
import os
import random
import tempfile
from multiprocessing.pool import ThreadPool as Pool

import numpy as np
from PIL import Image

p = argparse.ArgumentParser()
p.add_argument("--val-photos", required=True)
p.add_argument("--train-photos", required=True)
p.add_argument("--out", required=True)
p.add_argument("--size", default="288x216")
p.add_argument("--held", type=int, default=400)
p.add_argument("--per-photo", type=int, default=0)
p.add_argument("--max-photos", type=int, default=0)
p.add_argument("--blind-count", type=int, default=0)
p.add_argument("--threads", type=int, default=12)
args = p.parse_args()
W, H = (int(v) for v in args.size.lower().split("x"))
if W <= 0 or H <= 0 or W % 8 or H % 8 or W * 3 != H * 4:
    raise SystemExit("--size 要是 4:3、寬與高都是 8 的倍數，例如 288x216、384x288")
if args.held < 1 or min(args.per_photo, args.max_photos, args.blind_count) < 0 or args.threads < 1:
    raise SystemExit("保留的照片數與執行緒數必須大於零，訓練照片和裁圖數不可為負")


def photos_in(folder):
    return sorted(os.path.join(folder, f) for f in os.listdir(folder) if f.lower().endswith((".jpg", ".jpeg", ".png")))


def frame_of(path):
    """照片裡能放進去的最大 4:3 範圍（寬, 高）；打不開的回傳 None。"""
    try:
        with Image.open(path) as im:
            w, h = im.size
    except Exception:
        return None
    bw = min(w, h * 4 / 3)
    return w, h, bw, bw * 3 / 4


def crops(job):
    """一張照片切 count 張：第一張是整張，其餘取三成到全部（不小於輸出的大小）。回傳（小圖, 各張在照片上的寬度）。"""
    path, count, seed = job
    rnd = random.Random(seed)
    im = Image.open(path).convert("RGB")
    w, h = im.size
    bw = min(w, h * 4 / 3)
    bh = bw * 3 / 4
    out, widths = [], []
    for k in range(count):
        s = 1.0 if k == 0 else rnd.uniform(0.3, 1.0)
        cw, ch = max(bw * s, W), max(bh * s, H)
        left = (w - cw) / 2 if k == 0 else rnd.uniform(0, w - cw)
        top = (h - ch) / 2 if k == 0 else rnd.uniform(0, h - ch)
        out.append(np.asarray(im.resize((W, H), Image.LANCZOS, box=(left, top, left + cw, top + ch), reducing_gap=3.0), np.uint8))
        widths.append(cw)
    return np.stack(out), np.array(widths, np.float32)


def md5(path):
    digest = hashlib.md5()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 24), b""):
            digest.update(block)
    return digest.hexdigest()


def blind_photos(candidates, excluded, count):
    """從已打散的候選中取新的原圖；排除訓練與預訓練來源中同名、或不同名但位元相同的照片。"""
    blocked_names = {os.path.basename(path) for path in excluded}
    by_size = {}
    for path in excluded:
        by_size.setdefault(os.path.getsize(path), []).append(path)
    digests = {}
    selected = []
    for path in candidates:
        name = os.path.basename(path)
        if name in blocked_names:
            continue
        frame = frame_of(path)
        if frame is None or frame[2] < W:
            continue
        size = os.path.getsize(path)
        if size not in digests:
            digests[size] = {md5(p) for p in by_size.get(size, [])}
        digest = md5(path)
        if digest in digests[size]:
            continue
        digests[size].add(digest)
        blocked_names.add(name)
        selected.append(path)
        if len(selected) == count:
            return selected
    raise ValueError(f"獨立盲測需要 {count} 張照片，排除訓練與驗證來源後只找到 {len(selected)} 張")


def build(jobs, path, pool, label):
    """jobs 是（照片, 張數, 種子）的清單：切好的小圖依序寫進 path（磁碟上的陣列）。"""
    total = sum(j[1] for j in jobs)
    if total == 0:
        raise ValueError(f"{label}沒有可用的照片，請檢查資料夾、保留數與輸出大小")
    arr = np.lib.format.open_memmap(path, mode="w+", dtype=np.uint8, shape=(total, H, W, 3))
    widths = np.zeros(total, np.float32)
    at = 0
    for n, (patches, w) in enumerate(pool.imap(crops, jobs, chunksize=8)):
        arr[at:at + len(patches)] = patches
        widths[at:at + len(patches)] = w
        at += len(patches)
        if (n + 1) % 5000 == 0:
            print(f"  {label}：{n + 1}/{len(jobs)} 張照片", flush=True)
    arr.flush()
    del arr
    return total, widths


if __name__ == "__main__":
    os.makedirs(args.out, exist_ok=True)
    val_folder = os.path.realpath(args.val_photos)
    train_folders = [os.path.realpath(d.strip()) for d in args.train_photos.split(",")]
    if args.blind_count and (len(train_folders) != 1 or train_folders[0] == val_folder or not args.max_photos):
        raise SystemExit("--blind-count 需搭配單一、與 --val-photos 不同的訓練來源及正數 --max-photos")
    files = photos_in(val_folder)
    random.Random(1).shuffle(files)                      # 和 ../prep.py 相同的打散：前 held 張保留當驗證
    held, rest = files[:args.held], files[args.held:]
    # 所有陣列都完整寫出才發布；雲端準備程序以訓練檔的存在判斷是否可以開始訓練。
    with tempfile.TemporaryDirectory(prefix=".prep-", dir=args.out) as staging, Pool(args.threads) as pool:
        usable = [(f, i) for i, f in enumerate(held) if (lambda fr: fr is not None and fr[2] >= W)(frame_of(f))]
        val_jobs = [(f, 2, 10_000_000 + i) for f, i in usable]
        val_path = os.path.join(staging, f"val_{W}.npy")
        n_val, val_widths = build(val_jobs, val_path, pool, "驗證")
        widths_path = os.path.join(staging, f"val_boxw_{W}.npy")
        np.save(widths_path, val_widths)

        train_jobs, sources, publish = [], [], [val_path, widths_path]
        for d, folder in enumerate(train_folders):
            if folder == val_folder:
                chosen, per = rest, args.per_photo or 16
            else:
                chosen, per = photos_in(folder), args.per_photo or 3
                random.Random(2).shuffle(chosen)
            good = []
            inspected = 0
            for start in range(0, len(chosen), 4096):
                batch = chosen[start:start + 4096]
                frames = pool.map(frame_of, batch, chunksize=64)
                for f, fr in zip(batch, frames):
                    inspected += 1
                    if fr is not None and fr[2] >= W:
                        good.append(f)
                        if len(good) == args.max_photos:
                            break
                if args.max_photos and len(good) >= args.max_photos:
                    break
            train_jobs += [(f, per, 20_000_000 + 1_000_000 * d + i) for i, f in enumerate(good)]
            sources.append(f"{folder}：{len(good)} 張照片 × {per}（另有 {inspected - len(good)} 張太小或打不開）")
            if args.blind_count:
                blind = blind_photos(chosen[inspected:], good + files, args.blind_count)
                blind_path = os.path.join(staging, f"blind_{W}.npy")
                build([(f, 1, 0) for f in blind], blind_path, pool, "盲測")
                manifest = os.path.join(staging, f"blind_{W}_sources.json")
                with open(manifest, "w", encoding="utf-8") as out:
                    json.dump({"source_dataset": os.path.basename(folder), "photos": [os.path.basename(f) for f in blind]},
                              out, ensure_ascii=False, indent=2)
                publish.extend([blind_path, manifest])
        train_path = os.path.join(staging, f"train_{W}.npy")
        n_train, _ = build(train_jobs, train_path, pool, "訓練")
        for path in publish + [train_path]:
            os.replace(path, os.path.join(args.out, os.path.basename(path)))
    val_path = os.path.join(args.out, f"val_{W}.npy")
    train_path = os.path.join(args.out, f"train_{W}.npy")
    print(f"畫面 {W}×{H}。驗證：{len(val_jobs)} 張照片 → {n_val} 張小圖（{len(held) - len(val_jobs)} 張太小沒用）")
    for line in sources:
        print("訓練：" + line)
    print(f"訓練共 {n_train} 張小圖，{os.path.getsize(train_path) / 2 ** 30:.2f} GB")
    for path in (train_path, val_path):
        print(f"{os.path.basename(path)}：{os.path.getsize(path)} 位元組，md5 {md5(path)}")
