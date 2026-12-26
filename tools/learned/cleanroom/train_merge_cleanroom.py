"""Clean-Room 跨幀合併網路（NBTVMRG1 Structure 1，單次影像解碼）訓練器。

與舊 train_merge.py 的三大差異：
1. 硬性檢查配對單幀模型須為無版權爭議的 Clean-Room 權重（assert_cleanroom_init）。
2. 在合成短片 make_clips 之上加入 15% 的整幀與半畫面曝光／白平衡突變（±14..48 灰階），
   讓潛在空間 Gate 直接學會關閉曝光突變區域的歷史幀權重，免除 MG7A 雙次影像解碼。
3. 訓練與驗證迴路同步納入 C++ core/src/learned_merge.cpp 的 local_motion 2x2 局部變動壓抑，
   並透過 CppAlignedPhysicalModem 模擬真實連續 K 幀 Watterson 多徑、PA 削波與 C++ 導頻殘差雜訊估計。
"""
from __future__ import annotations

import argparse
import copy
import json
import math
from pathlib import Path
import sys
import time

import numpy as np
import torch
import torch.nn.functional as F

HERE = Path(__file__).resolve().parent
LEARNED_ROOT = HERE.parent
REPO_ROOT = LEARNED_ROOT.parent.parent
RADAE_SRC = LEARNED_ROOT / "run_261201_radae" / "src"
for _p in (str(HERE), str(LEARNED_ROOT), str(RADAE_SRC)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import channels_radae as ch  # noqa: E402
from cleanroom_ops import CppAlignedPhysicalModem, assert_cleanroom_init, crop_with_phase_jitter  # noqa: E402
from clips import H, W, make_clips  # noqa: E402
from export import read_weights  # noqa: E402
from export_merge import read_merge, write_merge  # noqa: E402
from merge import STRUCTURE, Gate, fuse  # noqa: E402
from model import JSCC, psnr_uint8, receive, widths_of  # noqa: E402


def apply_exposure_jumps(clips: torch.Tensor, share: float = 0.16, gen: torch.Generator | None = None) -> torch.Tensor:
    """在 share 比例的短片 [B, K, 3, H, W] 中，從隨機幀起注入整幀或半畫面曝光／白平衡跳變（±14..52 階），
    使潛在空間 Gate 直接在進解碼器前偵測並切斷舊曝光殘留。
    """
    if share <= 0.0:
        return clips
    b, k_frames, _, h, w = clips.shape
    dev = clips.device

    def _rand(*sh):
        return torch.rand(sh, device=dev, generator=gen)

    active = _rand(b) < share
    if not active.any():
        return clips
    jump_at = 1 + (_rand(b) * (k_frames - 1)).long().clamp(max=k_frames - 1)
    later = (torch.arange(k_frames, device=dev)[None, :] >= jump_at[:, None]) & active[:, None]  # [B, K]

    sign = torch.where(_rand(b, 1, 1, 1, 1) < 0.5, -1.0, 1.0)
    amp = (_rand(b, 1, 1, 1, 1) * (38.0 / 255.0) + (14.0 / 255.0)) * sign  # ±14..52 / 255
    # 少數帶微幅白平衡色溫偏移
    wb = (_rand(b, 1, 3, 1, 1) - 0.5) * (10.0 / 255.0)
    delta = amp + wb  # [B, 1, 3, 1, 1]

    # 70% 整幀曝光突變（如相機自動曝光），30% 局部漸層／半畫面光影變化（如走過窗邊）
    regional = (_rand(b, 1, 1, 1, 1) < 0.30)
    xs = torch.linspace(0.0, 1.0, w, device=dev)[None, None, None, None, :]
    flip_dir = (_rand(b, 1, 1, 1, 1) < 0.5)
    ramp = torch.where(flip_dir, xs, 1.0 - xs)
    spatial_mask = torch.where(regional, (ramp * 1.6 - 0.2).clamp(0.0, 1.0), torch.ones_like(ramp))

    shifted = (clips + delta * spatial_mask).clamp(0.0, 1.0)
    return torch.where(later[:, :, None, None, None], shifted, clips)


def cpp_local_motion_gates(
    gate_net: Gate,
    y: torch.Tensor,
    var: torch.Tensor,
    have: torch.Tensor,
    raw_override: torch.Tensor | None = None,
) -> tuple[torch.Tensor, torch.Tensor]:
    """對齊 C++ core/src/learned_merge.cpp 的 local_motion 2x2 區塊卡方檢定與局部峰值壓抑。"""
    raw = gate_net.estimate(y, var, have) if raw_override is None else raw_override
    g = gate_net.gates(raw, var, have)  # [B, K-1, C, 9, 12]

    with torch.no_grad():
        y0, v0 = y[:, 0:1], var[:, 0:1]
        yp, vp = y[:, 1:], var[:, 1:]
        here = have[:, :, None, None, None]
        vp_safe = torch.where(here, vp, torch.ones_like(vp))
        d2 = (y0 - torch.where(here, yp, y0)).pow(2)
        noise = 0.5 * (v0 + vp_safe)
        # 每個網格對 C 個通道求和：(d^2 / noise).sum(dim=2) -> [B, K-1, 9, 12]
        norm_res = (d2 / noise.clamp_min(1e-12)).sum(dim=2)
        latent_c = y.shape[2]
        # 2x2 區塊總和 > 8 * latent，再展開回涵蓋該 2x2 的四個格點
        b_cnt, slots, gh, gw = norm_res.shape
        nr_flat = norm_res.reshape(b_cnt * slots, 1, gh, gw)
        sum2x2 = F.avg_pool2d(nr_flat, kernel_size=2, stride=1) * 4.0  # [N, 1, 8, 11]
        trig2x2 = (sum2x2 > (8.0 * latent_c)).float()
        local_change = (F.max_pool2d(F.pad(trig2x2, (1, 1, 1, 1)), kernel_size=2, stride=1) > 0.5).reshape(b_cnt, slots, gh, gw)

        guess_all = raw.mean(dim=(2, 3), keepdim=True)  # [B, K-1, 1, 1]
        peak = raw.amax(dim=(2, 3), keepdim=True)
        active_slot = ((peak - guess_all) >= 1.6) & have[:, :, None, None]
        local_mask = local_change & active_slot
        damp = ((guess_all + 1.6 - raw) / 0.9).clamp(0.0, 1.0)
        mult = torch.where(local_mask, damp, torch.ones_like(damp))[:, :, None, :, :]

    return raw, g * mult


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--mode-id", type=int, default=14, choices=[11, 12, 13, 14])
    p.add_argument("--model", required=True, help="配對的 Clean-Room 單幀 .bin 權重")
    p.add_argument("--init-gate", default="", help="選填：既有 Clean-Room 合併器 .bin 熱啟動（嚴禁舊版 COCO 權重）")
    p.add_argument("--train", required=True)
    p.add_argument("--val", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--frames", type=int, default=4)
    p.add_argument("--steps", type=int, default=6000)
    p.add_argument("--batch", type=int, default=64)
    p.add_argument("--lr", type=float, default=1e-3)
    p.add_argument("--warmup", type=int, default=200)
    p.add_argument("--motion", type=float, default=1.0)
    p.add_argument("--cut-share", type=float, default=0.10)
    p.add_argument("--exposure-share", type=float, default=0.16)
    p.add_argument("--ema", type=float, default=0.998)
    p.add_argument("--seed", type=int, default=47)
    p.add_argument("--check-every", type=int, default=1000)
    p.add_argument("--device", default="auto")
    args = p.parse_args()

    assert_cleanroom_init(args.model, REPO_ROOT / "models")
    out_dir = Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)
    log_path = out_dir / "train.log"

    def say(msg: str):
        print(msg, flush=True)
        with log_path.open("a", encoding="utf-8") as f:
            f.write(msg + "\n")

    dev = torch.device("cuda" if (args.device == "auto" and torch.cuda.is_available()) else (
        "mps" if (args.device == "auto" and torch.backends.mps.is_available()) else (args.device if args.device != "auto" else "cpu")
    ))
    modem_dev = dev if dev.type == "cuda" else torch.device("cpu")
    torch.manual_seed(args.seed)
    rng = np.random.default_rng(args.seed)

    state, C, model_id, arch = read_weights(args.model)
    single_net = JSCC(C, arch, widths_of(state)).to(dev).eval().requires_grad_(False)
    single_net.load_state_dict(state)

    K = args.frames
    gate = Gate(C, K, width=128, depth=2, rule_width=32).to(dev)
    if args.init_gate:
        g_crc = assert_cleanroom_init(args.init_gate, REPO_ROOT / "models")
        g_init, _, _ = read_merge(args.init_gate)
        gate.load_state_dict(g_init.state_dict(), strict=True)
        gate.to(dev).train()
        say(f"[Clean-Room Merge 熱啟動驗證通過] 載入初始 Gate {args.init_gate} (CRC={g_crc:08X})")
    ema = copy.deepcopy(gate).requires_grad_(False)
    opt = torch.optim.AdamW(gate.parameters(), lr=args.lr, weight_decay=1e-5)
    use_amp = (dev.type == "cuda")

    modem = CppAlignedPhysicalModem(args.mode_id, modem_dev)
    train_np = np.load(args.train, mmap_mode="r")
    val_np = np.load(args.val)
    if val_np.shape[1] > H or val_np.shape[2] > W:
        dy0, dx0 = (val_np.shape[1] - H) // 2, (val_np.shape[2] - W) // 2
        val_np = val_np[:, dy0 : dy0 + H, dx0 : dx0 + W, :]
    val_t = torch.from_numpy(np.ascontiguousarray(val_np[:200])).permute(0, 3, 1, 2).float().div(255.0).to(dev)

    ref_lo, ref_hi = 10.0 ** (-30.0 / 10.0), 10.0 ** (-single_net.min_snr_db / 10.0)
    profile = {"snr_lo": -6.0, "snr_hi": 28.0, "clip_share": 0.30, "ssb_share": 0.35, "v1_share": 0.12, "v2_share": 0.16, "impulse_share": 0.15}

    def decode_single(fused: torch.Tensor, fused_var: torch.Tensor) -> torch.Tensor:
        ref = fused_var.detach().flatten(1).median(dim=1).values.clamp(ref_lo, ref_hi)
        v, weight, snr_db = receive(fused, fused_var, ref)
        with torch.autocast(device_type="cuda", dtype=torch.bfloat16, enabled=use_amp):
            return single_net.dec(v, snr_db, weight).float()

    def eval_suite(net_g: Gate):
        net_g.eval()
        res = {}
        with torch.no_grad():
            n_ev = min(128, len(val_t))
            g_eval = torch.Generator(device=dev).manual_seed(11)
            c_static = make_clips(val_t[:n_ev], K, g_eval, static_only=True)
            c_motion = make_clips(val_t[:n_ev], K, g_eval, motion=args.motion, cut_share=0.12)
            c_expose = apply_exposure_jumps(make_clips(val_t[:n_ev], K, g_eval, static_only=True), share=1.0, gen=g_eval)
            for label, clips in (("static_mpp5", c_static), ("motion_mpp5", c_motion), ("exposure_mpp5", c_expose)):
                z_c = single_net.encode(clips.reshape(n_ev * K, 3, H, W)).reshape(n_ev, K, C, 9, 12)
                gen_c = torch.Generator().manual_seed(77)
                y_r, bv_r, have_r = modem.forward_clip(z_c.to(modem_dev), profile, gen=gen_c, fixed_regime="mpp", fixed_snr_db=5.0)
                y_d, bv_d, have_d = y_r.to(dev), bv_r.to(dev), have_r.to(dev)
                _, g_w = cpp_local_motion_gates(net_g, y_d, bv_d, have_d)
                fused, fvar = fuse(y_d, bv_d, g_w)
                out_m = decode_single(fused, fvar)
                out_s = decode_single(y_d[:, 0], bv_d[:, 0])
                tgt = clips[:, K - 1]
                res[label] = float(psnr_uint8(out_m, tgt).mean().item())
                res[label + "_delta"] = res[label] - float(psnr_uint8(out_s, tgt).mean().item())
        net_g.train()
        return res

    say(f"=== Clean-Room Merge Trainer | Mode {args.mode_id} paired with {model_id:08X} | steps={args.steps} dev={dev} ===")
    say("Start: " + json.dumps(eval_suite(ema)))
    t0 = time.time()

    for step in range(args.steps):
        lr = args.lr * ((step + 1) / args.warmup if step < args.warmup else (
            0.02 + 0.98 * 0.5 * (1.0 + math.cos(math.pi * (step - args.warmup) / max(1, args.steps - args.warmup)))
        ))
        for pg in opt.param_groups:
            pg["lr"] = lr

        idx = rng.integers(0, len(train_np), size=args.batch)
        raw_b = torch.from_numpy(np.array(train_np[np.sort(idx)])).to(dev)
        x = crop_with_phase_jitter(raw_b, H, W, jitter_px=3)
        flip = torch.rand((args.batch, 1, 1, 1), device=dev) < 0.5
        x = torch.where(flip, x.flip(3), x)
        gray_m = torch.rand((args.batch, 1, 1, 1), device=dev) < 0.16
        if gray_m.any():
            x_y = (0.299 * x[:, 0:1] + 0.587 * x[:, 1:2] + 0.114 * x[:, 2:3]).expand_as(x)
            x = torch.where(gray_m, x_y, x)

        with torch.no_grad():
            clips = make_clips(x, K, motion=args.motion, cut_share=args.cut_share)
            clips = apply_exposure_jumps(clips, share=args.exposure_share)
            with torch.autocast(device_type="cuda", dtype=torch.bfloat16, enabled=use_amp):
                z_chrono = single_net.encode(clips.reshape(args.batch * K, 3, H, W)).float().reshape(args.batch, K, C, 9, 12)
            z_rev = z_chrono.flip(1).contiguous()
            changed = (z_rev[:, :1] - z_rev[:, 1:]).pow(2).mean(dim=2)
            cut_trap = changed.mean(dim=(1, 2, 3)) > 0.12
            y_m, bv_m, have_m = modem.forward_clip(z_chrono.to(modem_dev), profile, force_cut_trap=cut_trap.to(modem_dev))
            y, believed, have = y_m.to(dev), bv_m.to(dev), have_m.to(dev)
            target = clips[:, K - 1].contiguous()

        raw_est = gate.estimate(y, believed, have)
        spread = torch.pow(10.0, raw_est)
        score = torch.log(spread) + (changed + 1e-4) / spread
        guess_loss = (score * have[:, :, None, None]).sum() / (have.sum() * 108).clamp_min(1)

        _, g_w = cpp_local_motion_gates(gate, y, believed, have, raw_override=raw_est.detach())
        fused, fused_var = fuse(y, believed, g_w)
        pred = decode_single(fused, fused_var)
        # 逐像素 MSE + 整幀曝光均值偏差保護（防止曝光突變殘留，無需二次解碼！）
        img_mse = (pred - target).pow(2).mean(dim=(1, 2, 3))
        dc_err = (pred - target).mean(dim=(1, 2, 3)).pow(2)
        loss = (img_mse + 0.35 * dc_err).mean()

        opt.zero_grad(set_to_none=True)
        (guess_loss + loss).backward()
        torch.nn.utils.clip_grad_norm_(gate.estimator.parameters(), 5.0)
        torch.nn.utils.clip_grad_norm_(gate.rule.parameters(), 1.0)
        opt.step()

        done = step + 1
        if done % 5 == 0 or done == args.steps:
            w_e = 1.0 - (args.ema ** 5)
            with torch.no_grad():
                for ap, cp in zip(ema.parameters(), gate.parameters()):
                    ap.lerp_(cp, w_e)

        if done % args.check_every == 0 or done == args.steps:
            ev = eval_suite(ema)
            say(f"Step {done:5d}/{args.steps} ({(time.time()-t0)/60:.1f}m) | " + " ".join(f"{k}:{v:+.2f}" if "delta" in k else f"{k}:{v:.2f}" for k, v in ev.items()))

    bin_out = out_dir / "exported_merge.bin"
    crc = write_merge(str(bin_out), {k: v.detach().cpu() for k, v in ema.state_dict().items()}, C, True, model_id)
    (out_dir / "merge_receipt.json").write_text(
        json.dumps({"mode_id": args.mode_id, "paired_model_id": f"{model_id:08X}", "merge_crc32": f"{crc:08X}", "steps": args.steps}, indent=2)
    )
    say(f"=== Merge 完成 | exported_merge.bin CRC={crc:08X} (paired with {model_id:08X}) ===")


if __name__ == "__main__":
    main()
