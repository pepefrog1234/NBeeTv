"""Clean-Room CC0 多尺度與作者均衡資料準備工具（支援 +8 px 相位抖動邊距）。

解決現行 prep_hq.py 的三個資料面盲點：
1. 針對千萬畫素 CC0 原圖補回緊密局部視窗（1.5x..3.5x 目標寬度），避免一律縮小 15~30 倍把 2 px 色點與硬邊緣抹平。
2. 預設預留 +8 px 真實像素邊距（例如 Mode 8 存 200x152、Mode 10 存 296x224、Mode 14 存 104x80），供訓練每步隨機裁取
   0..7 px 次格網偏移，消除 3 級 stride-2 編碼格網的固定相位盲區。
3. 支援 --author-manifest（CSV 或 JSON 映射 檔名 -> 作者）與 --max-per-author 上限，並輸出 train_authors_<W>.npy，
   讓訓練端可執行「先抽作者、再抽照片」，與評測端的作者等權完全一致，同時寫出完整 SHA-256 Clean-Room 資料收據。
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
from multiprocessing.pool import ThreadPool as Pool
import os
from pathlib import Path
import random
import tempfile

import numpy as np
from PIL import Image


def sha256_file(path: str | Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 23), b""):
            h.update(block)
    return h.hexdigest()


def load_author_map(manifest_path: str) -> dict[str, str]:
    """讀取 CSV（含 filename/file/path 與 author/uploader 欄）或 JSON（{檔名: 作者} 或清單）。"""
    if not manifest_path:
        return {}
    p = Path(manifest_path)
    if p.suffix.lower() == ".json":
        obj = json.loads(p.read_text(encoding="utf-8"))
        if isinstance(obj, dict):
            return {os.path.basename(k): str(v) for k, v in obj.items()}
        out = {}
        for row in obj:
            if isinstance(row, dict):
                fn = row.get("filename") or row.get("file") or row.get("path") or row.get("name")
                au = row.get("author") or row.get("uploader") or row.get("user")
                if fn and au:
                    out[os.path.basename(str(fn))] = str(au)
        return out

    out = {}
    with p.open("r", encoding="utf-8", newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            fn = row.get("filename") or row.get("file") or row.get("path") or row.get("name")
            au = row.get("author") or row.get("uploader") or row.get("user")
            if fn and au:
                out[os.path.basename(fn)] = au
    return out


def author_of(path: str, author_map: dict[str, str]) -> str:
    base = os.path.basename(path)
    if base in author_map:
        return author_map[base]
    # 無 manifest 時以父資料夾或檔名前綴（若為 author__file 慣例）降級分組，否則每檔獨立
    if "__" in base:
        return base.split("__", 1)[0]
    return f"file:{base}"


def scan_photos(folder: str) -> list[str]:
    out = []
    for root, _, files in os.walk(folder):
        for fn in files:
            if fn.lower().endswith((".jpg", ".jpeg", ".png")):
                out.append(os.path.join(root, fn))
    return sorted(out)


def frame_info(path: str):
    try:
        with Image.open(path) as im:
            w, h = im.size
    except Exception:
        return None
    bw = min(float(w), float(h) * 4.0 / 3.0)
    return w, h, bw, bw * 0.75


def make_crops(job):
    """對單張原圖切出 count 張 (out_w, out_h) 小圖：
    - k == 0：全幅置中 4:3（保留整體構圖）
    - 其餘 ~35%：解析度自適應緊密局部視窗（1.4x ~ 3.6x out_w），保留 1~3 px 真實銳利邊緣與微小飽和色點
    - 其餘 ~65%：中尺度視窗（0.25 ~ 0.95 全幅）
    """
    path, count, out_w, out_h, seed, center_only = job
    rnd = random.Random(seed)
    im = Image.open(path).convert("RGB")
    w, h = im.size
    bw = min(float(w), float(h) * (float(out_w) / float(out_h)))
    bh = bw * (float(out_h) / float(out_w))
    patches = []
    for k in range(count):
        if center_only or k == 0:
            cw, ch = max(bw, float(out_w)), max(bh, float(out_h))
            left = max(0.0, (w - cw) * 0.5)
            top = max(0.0, (h - ch) * 0.5)
        else:
            if rnd.random() < 0.35:
                # 緊密局部裁切：限制降採樣倍率在 1.4x~3.6x 內，防止高畫素相機照過度低通模糊
                mult = rnd.uniform(1.35, 3.60)
                cw = min(bw, max(float(out_w), float(out_w) * mult))
            else:
                cw = max(float(out_w), bw * rnd.uniform(0.25, 0.95))
            ch = cw * (float(out_h) / float(out_w))
            left = rnd.uniform(0.0, max(0.0, w - cw))
            top = rnd.uniform(0.0, max(0.0, h - ch))
        patch = im.resize((out_w, out_h), Image.LANCZOS, box=(left, top, left + cw, top + ch), reducing_gap=3.0)
        patches.append(np.asarray(patch, dtype=np.uint8))
    return np.stack(patches)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--train-photos", required=True, help="CC0 訓練原圖資料夾（可逗號分隔多個）")
    p.add_argument("--val-photos", default="", help="獨立 CC0 驗證資料夾；不給則按作者隔離切分")
    p.add_argument("--out", required=True, help="輸出目錄")
    p.add_argument("--size", default="192x144", help="模型目標畫面寬x高（如 96x72, 192x144, 288x216）")
    p.add_argument("--pad", type=int, default=8, help="訓練小圖額外保留的像素邊距（預設 8，供線上 0..7 px 相位抖動；設 0 則無邊距）")
    p.add_argument("--per-photo", type=int, default=4, help="每張訓練原圖裁切張數（預設 4：1 全幅 + 3 多尺度/緊密局部）")
    p.add_argument("--max-photos", type=int, default=0, help="最多取用幾張訓練原圖（0 表示全部）")
    p.add_argument("--max-per-author", type=int, default=40, help="單一作者最多納入幾張訓練原圖（0 表示不限，預設 40 防單一作者壟斷）")
    p.add_argument("--val-authors", type=int, default=120, help="未指定 --val-photos 時，按作者隔離保留幾位作者作驗證")
    p.add_argument("--author-manifest", default="", help="選填：檔名對應作者的 CSV 或 JSON")
    p.add_argument("--seed", type=int, default=20261225)
    p.add_argument("--threads", type=int, default=12)
    args = p.parse_args()

    W, H = (int(v) for v in args.size.lower().split("x"))
    if W <= 0 or H <= 0 or W % 8 != 0 or H % 8 != 0 or W * 3 != H * 4:
        raise SystemExit("--size 須為 4:3 且寬高皆為 8 的倍數（例如 96x72, 192x144, 288x216）")
    if args.pad < 0 or args.pad % 2 != 0:
        raise SystemExit("--pad 須為非負偶數（建議 8 或 0）")

    train_w, train_h = W + args.pad, H + args.pad
    author_map = load_author_map(args.author_manifest)

    train_dirs = [os.path.realpath(d.strip()) for d in args.train_photos.split(",") if d.strip()]
    all_train_candidates = []
    for d in train_dirs:
        all_train_candidates.extend(scan_photos(d))

    os.makedirs(args.out, exist_ok=True)
    rnd = random.Random(args.seed)

    with Pool(args.threads) as pool:
        if args.val_photos:
            val_dir = os.path.realpath(args.val_photos)
            val_raw = scan_photos(val_dir)
            val_authors_blocked = {author_of(f, author_map) for f in val_raw if not author_of(f, author_map).startswith("file:")}
            train_raw = [
                f for f in all_train_candidates
                if os.path.realpath(f) not in set(map(os.path.realpath, val_raw))
                and author_of(f, author_map) not in val_authors_blocked
            ]
        else:
            by_author: dict[str, list[str]] = {}
            for f in all_train_candidates:
                by_author.setdefault(author_of(f, author_map), []).append(f)
            authors_list = sorted(by_author.keys())
            rnd.shuffle(authors_list)
            n_val_au = min(max(1, args.val_authors), max(1, len(authors_list) // 5))
            val_au_set = set(authors_list[:n_val_au])
            val_raw = [f for au in authors_list[:n_val_au] for f in by_author[au][:8]]
            train_raw = [f for au in authors_list[n_val_au:] for f in by_author[au]]

        rnd.shuffle(train_raw)

        # 過濾太小的圖並套用每位作者張數上限
        def filter_usable(paths: list[str], min_w: int, cap_per_author: int, max_total: int):
            selected = []
            au_counts: dict[str, int] = {}
            infos = pool.map(frame_info, paths, chunksize=64)
            for f, info in zip(paths, infos):
                if info is None or info[2] < min_w:
                    continue
                au = author_of(f, author_map)
                if cap_per_author > 0 and au_counts.get(au, 0) >= cap_per_author:
                    continue
                au_counts[au] = au_counts.get(au, 0) + 1
                selected.append((f, au))
                if max_total > 0 and len(selected) >= max_total:
                    break
            return selected

        val_usable = filter_usable(val_raw, W, cap_per_author=10, max_total=1000)
        train_usable = filter_usable(train_raw, train_w, cap_per_author=args.max_per_author, max_total=args.max_photos)
        if not train_usable or not val_usable:
            raise SystemExit(f"可用照片不足：訓練 {len(train_usable)} 張、驗證 {len(val_usable)} 張")

        author_to_id: dict[str, int] = {}
        train_author_ids = []
        for _, au in train_usable:
            aid = author_to_id.setdefault(au, len(author_to_id))
            train_author_ids.extend([aid] * args.per_photo)
        train_author_arr = np.asarray(train_author_ids, dtype=np.int32)

        val_author_map: dict[str, int] = {}
        val_author_ids = []
        for _, au in val_usable:
            vid = val_author_map.setdefault(au, len(val_author_map))
            val_author_ids.extend([vid] * 2)
        val_author_arr = np.asarray(val_author_ids, dtype=np.int32)

        with tempfile.TemporaryDirectory(prefix=".cleanprep-", dir=args.out) as staging:
            train_npy = os.path.join(staging, f"train_{W}.npy")
            val_npy = os.path.join(staging, f"val_{W}.npy")

            n_tr = len(train_usable) * args.per_photo
            tr_mm = np.lib.format.open_memmap(train_npy, mode="w+", dtype=np.uint8, shape=(n_tr, train_h, train_w, 3))
            tr_jobs = [(f, args.per_photo, train_w, train_h, args.seed + 20_000_000 + i, False) for i, (f, _) in enumerate(train_usable)]
            at = 0
            for patches in pool.imap(make_crops, tr_jobs, chunksize=16):
                tr_mm[at : at + len(patches)] = patches
                at += len(patches)
            tr_mm.flush()
            del tr_mm

            n_va = len(val_usable) * 2
            va_mm = np.lib.format.open_memmap(val_npy, mode="w+", dtype=np.uint8, shape=(n_va, H, W, 3))
            va_jobs = [(f, 2, W, H, args.seed + 10_000_000 + i, False) for i, (f, _) in enumerate(val_usable)]
            at = 0
            for patches in pool.imap(make_crops, va_jobs, chunksize=16):
                va_mm[at : at + len(patches)] = patches
                at += len(patches)
            va_mm.flush()
            del va_mm

            tr_au_path = os.path.join(staging, f"train_authors_{W}.npy")
            va_au_path = os.path.join(staging, f"val_authors_{W}.npy")
            np.save(tr_au_path, train_author_arr)
            np.save(va_au_path, val_author_arr)

            manifest = {
                "target_picture": [W, H],
                "train_stored_shape": [n_tr, train_h, train_w, 3],
                "val_stored_shape": [n_va, H, W, 3],
                "pad_px": args.pad,
                "per_photo": args.per_photo,
                "max_per_author": args.max_per_author,
                "train_photos": len(train_usable),
                "train_unique_authors": len(author_to_id),
                "val_photos": len(val_usable),
                "val_unique_authors": len(val_author_map),
                "seed": args.seed,
                "sha256": {
                    f"train_{W}.npy": sha256_file(train_npy),
                    f"val_{W}.npy": sha256_file(val_npy),
                    f"train_authors_{W}.npy": sha256_file(tr_au_path),
                    f"val_authors_{W}.npy": sha256_file(va_au_path),
                },
            }
            man_path = os.path.join(staging, f"cleanroom_manifest_{W}.json")
            Path(man_path).write_text(json.dumps(manifest, ensure_ascii=False, indent=2), encoding="utf-8")

            for fn in (train_npy, val_npy, tr_au_path, va_au_path, man_path):
                os.replace(fn, os.path.join(args.out, os.path.basename(fn)))

    print(
        f"[Clean-Room Prep 完成] 目標 {W}x{H}（訓練檔含 +{args.pad}px 相位抖動邊距 -> {train_w}x{train_h}）\n"
        f"  訓練：{len(train_usable)} 張原圖（{len(author_to_id)} 位作者）-> {n_tr} 筆裁切\n"
        f"  驗證：{len(val_usable)} 張原圖（{len(val_author_map)} 位作者，作者完全隔離）-> {n_va} 筆裁切\n"
        f"  收據：{os.path.join(args.out, f'cleanroom_manifest_{W}.json')}"
    )


if __name__ == "__main__":
    main()
