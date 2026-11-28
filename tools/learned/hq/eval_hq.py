# 量 train_hq.py 訓練出來的模型（檢查點 .pt）。在模型層加入雜訊，估測壓力測項另擾動接收端使用的變異數。
#
# 用法：python3 eval_hq.py run_hq288/ema.pt --val data/hq/val_288.npy
#           [--checks 清單]            驗證的情形（寫法見 hq_common.py）；不給就用和訓練時相同的那一組
#           [--prefix ov15,ovb15,awgn10]  這幾種情形各列出「只收到前 1、2、…、全部的組」的畫質（畫面一幀一幀變清楚的過程）
#           [--photos val2017 --held 400]  另外和 512×384 的原景比（解出來的畫面用 bicubic 放大）：不同解析度的模型要這樣才能互相比
#           [--sheet 圖.png --count 6]     存一張對照圖：每列一張畫面，由左到右是原圖、只收到前 1、2、4、7 組、全部
#           [--device auto] [--count-val N]
#           [--stress 自訂清單]（預設測缺值、缺組與估測誤差，給空字串可略過）
# 各表都印在終端機上，加 --json 檔名 另外存一份。
import argparse
import json
import os
import random
import sys
import zlib

import numpy as np
import torch
import torch.nn.functional as F

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.append(os.path.dirname(HERE))
from model import JSCC, MAX_SNR_DB, psnr_uint8  # noqa: E402

import hq_common as hq  # noqa: E402

p = argparse.ArgumentParser()
p.add_argument("checkpoint")
p.add_argument("--val", required=True)
p.add_argument("--checks", default="")
p.add_argument("--stress", default=None)
p.add_argument("--prefix", default="ov15,ovb15,awgn10")
p.add_argument("--photos", default="")
p.add_argument("--held", type=int, default=400)
p.add_argument("--sheet", default="")
p.add_argument("--count", type=int, default=6)
p.add_argument("--count-val", type=int, default=0)
p.add_argument("--device", default="auto")
p.add_argument("--json", default="")
args = p.parse_args()
if args.count <= 0 or args.held <= 0 or args.count_val < 0:
    p.error("--count 與 --held 必須大於零，--count-val 不可為負")

name = args.device if args.device != "auto" else ("cuda" if torch.cuda.is_available() else ("mps" if torch.backends.mps.is_available() else "cpu"))
dev = torch.device(name)
ckpt = torch.load(args.checkpoint, map_location="cpu")
if "hq" not in ckpt:
    raise SystemExit("這個檢查點不是 train_hq.py 存的（沒有分組的資料）")
info = ckpt["hq"]
PIC_W, PIC_H = ckpt["picture"]
layout = hq.Layout(info["groups"], info["group_ch"], info["clean_ch"], (PIC_H // 8, PIC_W // 8))
model = JSCC(layout.latent, 2, tuple(ckpt["widths"]), (PIC_W, PIC_H))
model.load_state_dict(ckpt["model"])
model.to(dev).eval()
cfg = hq.ChannelConfig(**info.get("channel", {"spill": info.get("spill", 0.085)}))
REF_LO, REF_HI = 10.0 ** (-info.get("max_snr_db", MAX_SNR_DB) / 10.0), 10.0 ** (-model.min_snr_db / 10.0)
print(f"{args.checkpoint}：第 {ckpt.get('step', '?')} 步；畫面 {PIC_W}×{PIC_H}；{layout.describe()}；"
      f"參考雜訊取前 {info['ref_quantile']:g}；正規化 {info['norm']}；裝置 {dev}")


def encode(x):
    return hq.normalize(model.enc(x), layout, info["norm"])


def decode(z, var, believed, mask, noise):
    y = z + noise * torch.sqrt(var / 2.0)
    ref = hq.reference_hq(believed, mask, info["ref_quantile"], REF_LO, REF_HI)
    v, weight, snr_db = hq.receive_hq(y, believed, mask, ref)
    return model.dec(v, snr_db, weight)


checks_text = args.checks or info.get("checks") or hq.default_checks(layout, overlay=cfg.overlay_share > 0)
checks = hq.parse_checks(checks_text, layout)
full_cases = {(c["kind"], c["snr"]): i for i, c in enumerate(checks) if c["k"] == layout.groups and not c["missing"]}


def paired_index(check):
    # 同一次傳輸過程共享波形。歷史主表有整張的測項時沿用它的種子，其餘由情境名稱固定決定。
    kind = {"ove": "ov", "ovm": "ov", "ovbp": "ovb"}.get(check["kind"], check["kind"])
    snr = check["snr"] if kind != "lost" else 0.0
    return full_cases.get((kind, snr), zlib.crc32(f"{kind}:{snr:g}".encode("ascii")))


def run(pictures, cases, score, paired=False):
    """pictures：uint8 [N,高,寬,3]（CPU）。每種情形回傳 score(解出來的, 原圖, 第幾張起) 的結果接起來。"""
    got = {c["name"]: [] for c in cases}
    batch = 100 if PIC_W * PIC_H <= 192 * 144 else 50
    with torch.no_grad():
        for i in range(0, len(pictures), batch):
            x = pictures[i:i + batch].to(dev).permute(0, 3, 1, 2).contiguous().float().div(255.0)
            z = encode(x)
            for ci, check in enumerate(cases):
                seed_index = paired_index(check) if paired else ci
                gen = torch.Generator().manual_seed(7000 + 131 * seed_index + i)
                var, believed, mask = hq.check_channel(check, len(x), layout, cfg, gen)
                noise = torch.randn(z.shape, generator=gen)
                observed = var.to(dev)
                estimated = observed if believed is var else believed.to(dev)
                out = decode(z, observed, estimated, mask.to(dev), noise.to(dev))
                got[check["name"]].append(score(out, x, i))
    return got


val = np.load(args.val)
if val.ndim != 4 or val.shape[1:] != (PIC_H, PIC_W, 3) or val.dtype != np.uint8 or len(val) == 0:
    p.error(f"--val 須為非空的 uint8 [N,{PIC_H},{PIC_W},3] 陣列")
if args.count_val > 0:
    val = val[:args.count_val]
val = torch.from_numpy(np.ascontiguousarray(val))
report = {}

# 一、和訓練時相同的驗證情形
res = run(val, checks, lambda out, x, i: psnr_uint8(out, x).cpu())
report["checks"] = {k: float(torch.cat(v).mean()) for k, v in res.items()}
print(f"\n驗證圖 {len(val)} 張，PSNR（dB）：")
print("  " + "  ".join(f"{k}:{v:.2f}" for k, v in report["checks"].items()) + f"  平均 {sum(report['checks'].values()) / len(report['checks']):.2f}")

stress_text = hq.stress_checks(layout, overlay=cfg.overlay_share > 0) if args.stress is None else args.stress
if stress_text:
    cases = hq.parse_checks(stress_text, layout)
    measures = run(val, cases, lambda out, x, i: psnr_uint8(out, x).cpu(), paired=True)
    report["stress"] = {}
    print("\n壓力測試，逐張 PSNR 的平均與第 1 百分位（dB）：")
    for key, chunks in measures.items():
        values = torch.cat(chunks)
        avg, p01 = float(values.mean()), float(torch.quantile(values, 0.01))
        report["stress"][key] = {"mean": avg, "p01": p01, "count": len(values)}
        print(f"  {key}  平均 {avg:.2f}  第 1 百分位 {p01:.2f}")

# 二、只收到前 k 組
if args.prefix:
    kinds = [t.strip() for t in args.prefix.split(",") if t.strip()]
    steps = list(range(1, layout.groups + 1))
    report["prefix"] = {}
    print("\n只收到前 k 組時（一組是一幀；k 幀就是發射 k 幀的時間）：")
    print("  情形      " + " ".join(f"{k:>6d}" for k in steps))
    for kind in kinds:
        pc = hq.parse_checks(",".join(f"{kind}@{k}" for k in steps), layout)
        r = run(val, pc, lambda out, x, i: psnr_uint8(out, x).cpu(), paired=True)
        row = [float(torch.cat(r[c["name"]]).mean()) for c in pc]
        report["prefix"][kind] = row
        print(f"  {kind:<9s} " + " ".join(f"{v:6.2f}" for v in row))

# 三、和 512×384 的原景比
if args.photos:
    from PIL import Image
    REF = (512, 384)
    files = sorted(os.path.join(args.photos, f) for f in os.listdir(args.photos) if f.lower().endswith((".jpg", ".jpeg", ".png")))
    random.Random(1).shuffle(files)
    small, big = [], []
    for path in files[:args.held]:
        try:
            with Image.open(path) as source:
                im = source.convert("RGB")
        except OSError:
            continue
        w, h = im.size
        bw = min(w, h * 4 / 3)
        if bw < REF[0]:
            continue
        box = ((w - bw) / 2, (h - bw * 3 / 4) / 2, (w + bw) / 2, (h + bw * 3 / 4) / 2)
        small.append(np.asarray(im.resize((PIC_W, PIC_H), Image.LANCZOS, box=box, reducing_gap=3.0), np.uint8))
        big.append(np.asarray(im.resize(REF, Image.LANCZOS, box=box, reducing_gap=3.0), np.uint8))
        if len(small) >= 200:
            break
    if not small:
        p.error("--photos 的保留照片中找不到可用的 512×384 場景")
    small = torch.from_numpy(np.stack(small))
    big = torch.from_numpy(np.stack(big)).permute(0, 3, 1, 2).contiguous().float().div(255.0)
    up = lambda y: F.interpolate(y, size=(REF[1], REF[0]), mode="bicubic", align_corners=False)
    ceiling = float(psnr_uint8(up(small.permute(0, 3, 1, 2).contiguous().float().div(255.0)), big).mean())
    ks = sorted({k for k in (4, 7, 9, layout.groups) if k <= layout.groups})
    pc = hq.parse_checks(",".join(f"{kind}@{k}" for kind in ("ov15", "ovb15", "awgn0", "awgn10", "awgn20") for k in ks), layout)
    r = run(small, pc, lambda out, x, i: psnr_uint8(up(out.cpu()), big[i:i + len(out)]), paired=True)
    report["scene512"] = {"ceiling": ceiling, "photos": len(small), "psnr": {c["name"]: float(torch.cat(r[c["name"]]).mean()) for c in pc}}
    print(f"\n和 512×384 的原景比（{len(small)} 張照片的整張範圍；這個大小傳得完美、放大之後是 {ceiling:.2f} dB）：")
    for kind in ("ov15", "ovb15", "awgn0", "awgn10", "awgn20"):
        print(f"  {kind:<7s} " + "  ".join(f"前 {k} 組 {report['scene512']['psnr'][f'{kind}@{k}']:.2f}" for k in ks))

# 四、對照圖
if args.sheet:
    from PIL import Image
    ks = [k for k in (1, 2, 4, 7) if k < layout.groups] + [layout.groups]
    picks = val[:: max(1, len(val) // args.count)][:args.count]
    pc = hq.parse_checks(",".join(f"ov15@{k}" for k in ks), layout)
    r = run(picks, pc, lambda out, x, i: torch.round(out.clamp(0, 1) * 255.0).byte().permute(0, 2, 3, 1).cpu(), paired=True)
    rows = []
    for n in range(len(picks)):
        rows.append(np.concatenate([picks[n].numpy()] + [torch.cat(r[c["name"]])[n].numpy() for c in pc], axis=1))
    Image.fromarray(np.concatenate(rows, axis=0)).save(args.sheet)
    print(f"\n對照圖存在 {args.sheet}：由左到右是原圖、疊了語音（通道 15 dB）時只收到前 {'、'.join(str(k) for k in ks[:-1])} 組、全部 {ks[-1]} 組")

if args.json:
    with open(args.json, "w") as f:
        json.dump(report, f, ensure_ascii=False, indent=1)
