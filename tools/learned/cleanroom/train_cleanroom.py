"""NBeeTV Clean-Room 無版權爭議影像模型訓練器（支援現有 CC0 基底暖啟動救回 & 從零雙階段課程訓練）。

設計重點：
1. 硬性阻擋所有舊版 COCO 譜系權重（261122-* .. 261202-*），並輸出完整 SHA-256 Clean-Room 訓練收據（receipt.json）。
2. 內建兩階段課程預設（--stage）：
   - high-snr    ：12~38 dB 高訊雜比開頻／解毒階段（無語音干擾、低衰落、完整餘弦退火至 2% LR）。
                   可直接接在現有純 CC0 基底（如 Mode 8 CC0、Mode 10 S2、Mode 14 261224-20.bin）後面跑短程，
                   打破早期強雜訊訓練造成的低通塌縮，拉回 20 dB 強邊緣與 2 px 色斑；亦可作為從零訓練的第一階段（兼產 FM 權重）。
   - hf-balanced ：物理短波適應階段（Watterson 多徑 + PA 削波 + SSB 滾降 + RADE V1/V2 + C++ 對齊導頻殘差可靠度），
                   搭配跨 SNR 執行期 EMA 動態誤差平衡（--snr-balance）與分組誤差平衡（--k-balance），防止低 SNR 梯度在 Adam
                   分母中淹沒高 SNR 細節；多組模式另支援高 SNR 後段組次新息分工（--prog-residual-detach）。
3. 線上增強依序為：0..7 px 次格網相位抖動 -> 左右翻轉 -> OKLab 隨機色相旋轉 -> 程序化微色斑／雙峰剪影 -> 翻轉後動態疊字（不鏡像字元）。
4. 驗證時除了各通道 PSNR 外，同步即時量測多位置 r=2px / 4px 紅斑保留率與 20 dB 強邊緣誤差，直接監控核心盲點指標。
"""
from __future__ import annotations

import argparse
import copy
import hashlib
import json
import math
import os
from pathlib import Path
import signal
import sys
import time

import numpy as np
import torch
import torch.nn.functional as F

HERE = Path(__file__).resolve().parent
LEARNED_ROOT = HERE.parent
REPO_ROOT = LEARNED_ROOT.parent.parent
RADAE_SRC = LEARNED_ROOT / "run_261201_radae" / "src"
HQ_DIR = LEARNED_ROOT / "hq"
for _p in (str(HERE), str(LEARNED_ROOT), str(RADAE_SRC), str(HQ_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import channels_radae as ch  # noqa: E402
from cleanroom_ops import (  # noqa: E402
    CppAlignedPhysicalModem,
    achromatic_null_chroma_loss,
    add_procedural_spots_and_silhouettes,
    assert_cleanroom_init,
    build_legacy_crc_set,
    crop_with_phase_jitter,
    low_snr_perceptual_c8_loss,
    luma_strong_edge_loss,
    make_cleanroom_sstv_ribbon_bank,
    make_cleanroom_text_bank,
    add_sstv_colored_ribbons,
    oklab_hi8_chroma_loss,
    random_grayscale_and_desaturate,
    random_hue_rotate,
)
from export import read_weights, write_weights  # noqa: E402
import hq_common as hq_util  # noqa: E402
from model import DEFAULT_WIDTHS, JSCC, MAX_SNR_DB, psnr_uint8  # noqa: E402


SNR_BIN_EDGES = (1.0, 8.0, 16.0)  # 4 個等效 SNR 分桶：[-inf, 1), [1, 8), [8, 16), [16, +inf)


def sha256_file(path: str | Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 23), b""):
            h.update(b)
    return h.hexdigest()


ALL_MODE_SPECS: dict[int, dict] = {
    **ch.MODE_SPECS,
    3:  {"payload_syms": 22,  "mult": 335,  "reals": 1728,  "w0": 64, "pic": (96, 72),   "pilots": False, "groups": 1, "clean": 0, "fm_channel": True},
    4:  {"payload_syms": 35,  "mult": 531,  "reals": 3024,  "w0": 64, "pic": (192, 144), "pilots": False, "groups": 1, "clean": 0, "fm_channel": True},
    5:  {"payload_syms": 83,  "mult": 1255, "reals": 7776,  "w0": 32, "pic": (192, 144), "pilots": False, "groups": 1, "clean": 0, "fm_channel": True},
    6:  {"payload_syms": 105, "mult": 1594, "reals": 9936,  "w0": 32, "pic": (192, 144), "pilots": False, "groups": 1, "clean": 0, "fm_channel": True},
    7:  {"payload_syms": 163, "mult": 2476, "reals": 15552, "w0": 32, "pic": (192, 144), "pilots": False, "groups": 1, "clean": 0, "fm_channel": True},
    15: {"payload_syms": 100, "mult": 1255, "reals": 7776,  "w0": 32, "pic": (192, 144), "pilots": True,  "groups": 1, "clean": 0, "fm_channel": True},
}


def forward_fm_channel(
    z: torch.Tensor,
    mode_id: int,
) -> tuple[torch.Tensor, torch.Tensor, None, torch.Tensor, torch.Tensor]:
    """純 GPU 向量化 FM／高訊雜比潛在通道（支援 Mode 3, 4, 5/15, 6, 7，涵蓋 10% 衰落谷底與 Mode 15 弱訊號剪影保護）。"""
    b = z.shape[0]
    dev = z.device
    if mode_id == 15:
        is_low = torch.rand((b,), device=dev) < 0.18
        snr_hi_draw = torch.empty((b,), device=dev).uniform_(9.0, 38.0)
        snr_lo_draw = torch.empty((b,), device=dev).uniform_(-1.0, 9.0)
        snr_db = torch.where(is_low, snr_lo_draw, snr_hi_draw)
        fading = torch.where(is_low, torch.rand((b,), device=dev) < 0.85, torch.rand((b,), device=dev) < 0.35)
    else:
        snr_db = torch.empty((b,), device=dev).uniform_(8.0, 38.0)
        fading = torch.rand((b,), device=dev) < 0.35

    sigma2 = torch.pow(10.0, -snr_db / 10.0)[:, None, None, None].expand_as(z)
    depth = torch.empty((b, 1, 1, 1), device=dev).uniform_(0.35, 1.0)
    exp_rv = -torch.log(torch.rand_like(z).clamp_min(1e-6))
    gain = torch.where(fading[:, None, None, None], ((1.0 - depth) + depth * exp_rv).clamp_min(1e-3), torch.ones_like(z))
    true_var = (sigma2 / gain).clamp(1e-6, 1e4)

    # 28% 樣本額外注入 8%~30% 衰落谷底格點（直接對齊 test_learned.cpp 的 faded 10% var=30 門檻）
    has_valley = torch.rand((b, 1, 1, 1), device=dev) < 0.28
    valley_frac = torch.empty((b, 1, 1, 1), device=dev).uniform_(0.06, 0.30)
    valley_mask = has_valley & (torch.rand_like(z) < valley_frac)
    valley_var = torch.pow(10.0, torch.empty((b, 1, 1, 1), device=dev).uniform_(14.0, 34.0) / 10.0 - 1.5)
    true_var = torch.where(valley_mask, (true_var + valley_var.clamp(5.0, 60.0)).clamp_max(1e4), true_var)

    y = z + torch.randn_like(z) * torch.sqrt(true_var / 2.0)
    est_jitter = torch.pow(10.0, torch.randn_like(z) * (0.8 / 10.0))
    believed_var = (true_var * est_jitter).clamp(1e-6, 1e4)
    papr = torch.zeros((), device=dev)
    return y, believed_var, None, papr, snr_db


@torch.no_grad()
def forward_fm_eval(
    z: torch.Tensor,
    ck: str,
    gen: torch.Generator,
) -> tuple[torch.Tensor, torch.Tensor, None]:
    dev = z.device
    z_sh = z.shape
    nz = torch.randn(z_sh, generator=gen, device="cpu").to(dev)
    if ck.startswith("fm_awgn"):
        snr_val = float(ck[len("fm_awgn"):])
        var = torch.full_like(z, 10.0 ** (-snr_val / 10.0))
        return z + nz * torch.sqrt(var / 2.0), var, None
    if ck == "fm_faded15":
        u = torch.rand(z_sh, generator=gen, device="cpu").to(dev)
        var = torch.where(u < 0.10, torch.full_like(z, 30.0), torch.full_like(z, 0.0316))
        return z + nz * torch.sqrt(var / 2.0), var, None
    if ck == "fm_poor3":
        u = torch.rand(z_sh, generator=gen, device="cpu").to(dev).clamp_min(1e-5)
        sigma2 = 10.0 ** (-3.0 / 10.0)
        var = (sigma2 / (-torch.log(u)).clamp_min(1e-3)).clamp(1e-5, 1e4)
        return z + nz * torch.sqrt(var / 2.0), var, None
    raise ValueError(f"Unknown FM eval check: {ck}")


def default_checks_for(mode_id: int, stage: str, single_group: bool = False) -> str:
    if stage == "fm" or ALL_MODE_SPECS[mode_id].get("fm_channel"):
        if mode_id == 15:
            return "fm_awgn10,fm_awgn20,fm_awgn30,fm_faded15,fm_poor3"
        return "fm_awgn10,fm_awgn20,fm_awgn30,fm_faded15"
    if single_group:
        return "awgn0@1,mpp5@1,awgn20@1,mpp20@1,ov2_mpp10@1"
    groups = ALL_MODE_SPECS[mode_id]["groups"]
    if stage == "high-snr":
        if groups > 1:
            return "awgn15,awgn20,awgn28,mpp20,mpp20@1"
        return "awgn15,awgn20,awgn28,mpp20"
    if stage == "harsh-hf-dec":
        if mode_id == 10:
            return "awgn_m3,awgn0,awgn20,mpp5,mpp20,tone_mpp5,ov2_mpp10@4,mpp10@1"
        return "awgn_m3,awgn0,awgn20,mpp5,mpp20,tone_mpp5,ov2_mpp10,mpp10@1"
    if mode_id == 8:
        return "awgn0,awgn20,mpp5,mpp20,ov2_mpp10,mpp10@1"
    if mode_id == 10:
        return "awgn0,awgn20,mpp5,mpp20,ov2_mpp10,ov2_mpp10@4,mpp10@1"
    if groups > 1:
        return "awgn0,awgn20,mpp5,mpp20,ov2_mpp10,mpp10@1"
    return "awgn0,awgn10,awgn20,mpp5,mpp20,clip_ssb12"


def parse_args():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--mode-id", type=int, required=True, choices=sorted(ALL_MODE_SPECS.keys()))
    p.add_argument("--stage", required=True, choices=["high-snr", "hf-balanced", "low-snr-dec", "harsh-hf-dec", "fm"])
    p.add_argument("--single-group", action="store_true", help="HQ 單組專用模式（8s / 9s / 10s）：全程僅傳送與重建第 0 組 (k=1)")
    p.add_argument("--train", required=True, help="訓練 .npy（支援目標大小或含 +8px 邊距的大小）")
    p.add_argument("--val", required=True, help="驗證 .npy（目標大小，或含邊距時自動置中裁切）")
    p.add_argument("--train-authors", default="", help="選填：train_authors_<W>.npy，啟用作者等權訓練抽樣")
    p.add_argument("--out", required=True)
    p.add_argument("--init", default="", help="選填：既有 Clean-Room .bin 或 .pt（嚴禁且自動攔截舊版 COCO 權重）")
    p.add_argument("--steps", type=int, default=0, help="訓練步數（0 則依 stage 自動帶入建議值）")
    p.add_argument("--batch", type=int, default=0, help="批次大小（0 則依畫面尺寸自動帶入）")
    p.add_argument("--lr", type=float, default=0.0, help="峰值學習率（0 則依 stage 與是否有 --init 自動帶入）")
    p.add_argument("--min-lr-ratio", type=float, default=0.02, help="餘弦退火終點相對峰值比例（預設 0.02，確保末期高頻收斂）")
    p.add_argument("--warmup", type=int, default=400)
    p.add_argument("--ema", type=float, default=0.999)
    p.add_argument("--seed", type=int, default=47)
    p.add_argument("--device", default="auto")
    p.add_argument("--amp", action="store_true")
    p.add_argument("--val-count", type=int, default=0)
    # 損失與分組／SNR 平衡
    p.add_argument("--snr-balance", type=float, default=-1.0, help="跨 SNR 分桶動態誤差平衡指數（hf-balanced 預設 0.60，high-snr 預設 0.0）")
    p.add_argument("--k-balance", type=float, default=0.85, help="多組模式跨收組數 k 的動態誤差平衡指數")
    p.add_argument("--oklab-hi8", type=float, default=0.18, help="OKLab 8x8 格內高頻色度保護權重（設 0 即為 100% 純 RGB MSE）")
    p.add_argument("--achrom-weight", type=float, default=0.0, help="無彩色（黑白／中性灰區域）像素與 4x4/8x8 區塊零色度正交懲罰權重")
    p.add_argument("--strong-edge", type=float, default=0.0, help="原圖相鄰亮度差 >= 16 階處的 1-px 亮度梯度 MSE 權重")
    p.add_argument("--spot-core-weight", type=float, default=0.0, help="高 SNR (24~34 dB) 雙半徑色斑核心平坦度與微色斑保留率輔助損失權重")
    p.add_argument("--no-micro-spots", action="store_true", help="僅保留 r=3.65..4.65px 區塊級色斑（避免窄瓶頸模式強塞 r=1.6px 微色點造成黑白邊緣假色串擾）")
    p.add_argument("--pixel-block-share", type=float, default=0.0, help="選填：192x144 模式以 2x2 像素塊最近鄰放大的程序化比例（兼顧低解析度點陣／放大圖）")
    p.add_argument("--sstv-ribbon-share", type=float, default=0.0, help="選填：業餘無線電 SSTV 頂底不透明彩色呼號色帶程序化比例")
    p.add_argument("--hi-snr-anchor", type=float, default=0.0, help="在 low-snr-dec 階段將 >=15 dB 高訊雜比輸出錨定至自身 Clean-Room 初始解碼器的權重")
    p.add_argument("--papr-weight", type=float, default=0.0002, help="OFDM 發射波形峰值均值比超額懲罰權重（保護 0 dB 同步前導碼功率占比）")
    p.add_argument("--full-share", type=float, default=-1.0, help="選填：覆寫多組模式收齊全組 (k=G) 的訓練抽樣比例（負值表維持階段預設）")
    p.add_argument("--prog-residual-detach", type=float, default=0.35, help="多組模式高 SNR 全組樣本中，將前組 detach 以強迫後組專責高頻細節的比例")
    p.add_argument("--freeze-enc", action="store_true", help="凍結編碼器，僅微調解碼器（鎖定收發波形與零新增失敗率）")
    p.add_argument("--m8-preview-weight", type=float, default=0.20, help="Mode 8 額外首組預覽 RGB MSE 權重（保住 k=1 首組預覽畫質）")
    # 線上增強（全部零外部版權依賴）
    p.add_argument("--phase-jitter", type=int, default=3, help="未預留 +8px 邊距時的 reflect 次格網相位抖動像素（預留邊距時自動用滿真實邊距）")
    p.add_argument("--hue-share", type=float, default=0.25, help="OKLab 隨機色相旋轉比例")
    p.add_argument("--gray-share", type=float, default=0.0, help="線上隨機轉為純黑白（R=G=B=Y）的比例（消除黑白照片彩色色塊）")
    p.add_argument("--desat-share", type=float, default=0.0, help="線上隨機降低飽和度的比例（覆蓋陰天街景／低彩度照片）")
    p.add_argument("--spot-share", type=float, default=0.06, help="程序化 r=1.5..5px 高彩度微色斑比例")
    p.add_argument("--silhouette-share", type=float, default=0.03, help="程序化雙峰黑白幾何剪影比例")
    p.add_argument("--text-share", type=float, default=0.06, help="翻轉後線上疊字比例（預設 6%，避免 20% 搶奪自然照片邊緣）")
    p.add_argument("--text-bank", type=int, default=1024)
    p.add_argument("--latin-font", default="", help="選填：指定開放授權英數字型路徑")
    p.add_argument("--cjk-font", default="", help="選填：指定開放授權中日文字型路徑")
    p.add_argument("--allow-system-fonts", action="store_true", help="允許退回作業系統內建字型（本機測試用；正式發佈建議關閉）")
    # 驗證與存檔
    p.add_argument("--checks", default="")
    p.add_argument("--check-every", type=int, default=1000)
    p.add_argument("--progress-every", type=int, default=100)
    p.add_argument("--resume", action="store_true")
    return p.parse_args()


def smart_init_cleanroom(model: JSCC, init_path: str, models_dir: Path, say) -> int | None:
    parent_crc = assert_cleanroom_init(init_path, models_dir)
    if init_path.endswith(".bin"):
        state, old_latent, _, init_arch = read_weights(init_path)
        if init_arch != 2:
            raise ValueError(f"--init 須為結構 2 權重（讀到結構 {init_arch}）")
    else:
        ckpt = torch.load(init_path, map_location="cpu", weights_only=False)
        state, old_latent = ckpt["model"], int(ckpt["latent"])

    own = model.state_dict()
    new_latent = model.latent_ch
    notes = []
    with torch.no_grad():
        for key, val in state.items():
            if key not in own:
                continue
            target = own[key]
            if target.shape == val.shape:
                target.copy_(val)
            elif key == "enc.head.bias":
                target.zero_()
                keep = min(old_latent, new_latent)
                target[:keep] = val[:keep]
            elif key == "enc.head.weight" and val.shape[1:] == target.shape[1:]:
                keep = min(old_latent, new_latent)
                if new_latent > old_latent:
                    fresh_rms = target[keep:].pow(2).mean().sqrt().clamp_min(1e-12)
                    target[keep:] *= 0.1 * val.pow(2).mean().sqrt() / fresh_rms
                target[:keep] = val[:keep]
                notes.append(f"enc.head {old_latent}->{new_latent}")
            elif key == "dec.inp.weight" and val.shape[0] == target.shape[0]:
                keep = min(old_latent, new_latent)
                scale = math.sqrt(keep / new_latent) if new_latent > old_latent else 1.0
                target.zero_()
                target[:, :keep] = val[:, :keep] * scale
                if val.shape[1] == 2 * old_latent and target.shape[1] == 2 * new_latent:
                    target[:, new_latent : new_latent + keep] = val[:, old_latent : old_latent + keep]
                notes.append(f"dec.inp {old_latent}->{new_latent}")
            else:
                raise ValueError(f"張量形狀不相容：{key} {tuple(val.shape)} vs {tuple(target.shape)}")

    tag = f"CRC={parent_crc:08X}" if parent_crc is not None else "pt-ckpt"
    say(f"[Clean-Room 驗證通過] 載入初始權重 {init_path} ({tag})" + (f" [{', '.join(notes)}]" if notes else " [形狀完全一致]"))
    return parent_crc


@torch.no_grad()
def make_red_spot_batch(pic_w: int, pic_h: int, radius: int, offsets: list[tuple[int, int]], dev: torch.device) -> torch.Tensor:
    """與 probe_chroma_ablation.cpp 相同定義的綠葉紋理背景 + RGB(210, 45, 45) 實心紅斑（多個偏移位置一次批次評估）。"""
    ys = np.arange(pic_h, dtype=np.float64)[:, None]
    xs = np.arange(pic_w, dtype=np.float64)[None, :]
    tex = (12.0 * np.sin(xs * 0.25) * np.cos(ys * 0.20)).astype(np.int32)
    base_r = np.clip(58 + tex, 0, 255).astype(np.uint8)
    base_g = np.clip(112 + tex, 0, 255).astype(np.uint8)
    base_b = np.clip(48 + tex // 2, 0, 255).astype(np.uint8)

    imgs = []
    for dx, dy in offsets:
        cx, cy = pic_w // 2 + dx, pic_h // 2 + dy
        mask = np.hypot(xs - cx, ys - cy) <= radius
        r, g, b = base_r.copy(), base_g.copy(), base_b.copy()
        r[mask], g[mask], b[mask] = 210, 45, 45
        imgs.append(np.stack([r, g, b], axis=0))
    arr = np.stack(imgs, axis=0)  # [N, 3, H, W]
    return torch.from_numpy(arr).to(dev).float().div(255.0)


@torch.no_grad()
def probe_red_spots_and_edges(
    net: JSCC,
    layout: ch.Layout,
    norm_mode: str,
    pic_w: int,
    pic_h: int,
    val_sample: torch.Tensor,
    modem: CppAlignedPhysicalModem | None,
    ref_quantile: float,
    ref_lo: float,
    ref_hi: float,
    dev: torch.device,
    single_group: bool = False,
) -> dict[str, float]:
    """回傳 16 個相位位置的 r=2px / r=4px 紅斑平均保留率與偏離度（E2, E4），以及驗證子集在 20 dB AWGN 的強邊緣誤差。"""
    offsets = [(dx, dy) for dy in (-3, -1, 1, 3) for dx in (-3, -1, 1, 3)]  # 覆蓋奇偶次格網相位共 16 點
    spot_metrics = {}
    for rad, key in ((2, "2"), (4, "4")):
        xb = make_red_spot_batch(pic_w, pic_h, rad, offsets, dev)
        z = ch.normalize_latent(net.enc(xb).float(), layout, norm_mode)
        rel = torch.ones_like(z)
        if single_group and layout.groups > 1:
            z = z.clone()
            z[:, layout.group_ch :] = 0.0
            rel[:, layout.group_ch :] = 0.0
        out_u8 = torch.round(net.dec(z, torch.full((len(offsets),), 30.0, device=dev), rel).clamp(0.0, 1.0) * 255.0)
        rets = []
        half = max(1, rad // 2)
        for idx_o, (dx, dy) in enumerate(offsets):
            cx, cy = pic_w // 2 + dx, pic_h // 2 + dy
            rg_vals = []
            for yy in range(cy - half, cy + half + 1):
                for xx in range(cx - half, cx + half + 1):
                    if math.hypot(xx - cx, yy - cy) <= max(1.0, rad * 0.6):
                        rg = float(out_u8[idx_o, 0, yy, xx].item() - out_u8[idx_o, 1, yy, xx].item())
                        rg_vals.append(rg)
            pct = 100.0 * (sum(rg_vals) / max(1, len(rg_vals))) / 165.0
            rets.append(pct)
        spot_metrics[f"spot{key}_ret"] = float(np.mean(rets))
        spot_metrics[f"E{key}"] = float(np.mean([abs(p - 100.0) for p in rets]))

    # 20 dB AWGN 強邊緣梯度誤差（原圖相鄰亮度差 >= 16 階處的帶號亮度差 MAE）
    gen = torch.Generator().manual_seed(20261225)
    z_v = ch.normalize_latent(net.enc(val_sample).float(), layout, norm_mode)
    if modem is None:
        y_v, bv_v, mk_v = forward_fm_eval(z_v, "fm_awgn20", gen)
    else:
        ck_20 = "awgn20@1" if (single_group and layout.groups > 1) else "awgn20"
        y_m, bv_m, mk_m = modem.forward_eval_cpp(z_v.to(modem.dev), layout, ck_20, gen)
        y_v, bv_v = y_m.to(dev), bv_m.to(dev)
        mk_v = mk_m.to(dev) if mk_m is not None else None
    ref = ch.reference_quantile(bv_v, mk_v, ref_quantile, ref_lo, ref_hi)
    v_in, w_in, snr_in, _ = ch.receive_preprocess(y_v, bv_v, mk_v, ref)
    pred_u8 = torch.round(net.dec(v_in, snr_in, w_in).clamp(0.0, 1.0) * 255.0)
    ref_u8 = torch.round(val_sample * 255.0)

    ref_y = 0.299 * ref_u8[:, 0] + 0.587 * ref_u8[:, 1] + 0.114 * ref_u8[:, 2]
    prd_y = 0.299 * pred_u8[:, 0] + 0.587 * pred_u8[:, 1] + 0.114 * pred_u8[:, 2]
    dx_r, dx_p = ref_y[:, :, 1:] - ref_y[:, :, :-1], prd_y[:, :, 1:] - prd_y[:, :, :-1]
    dy_r, dy_p = ref_y[:, 1:, :] - ref_y[:, :-1, :], prd_y[:, 1:, :] - prd_y[:, :-1, :]
    mx, my = dx_r.abs() >= 16.0, dy_r.abs() >= 16.0
    strong_num = (dx_p - dx_r).abs()[mx].sum() + (dy_p - dy_r).abs()[my].sum()
    strong_den = (mx.sum() + my.sum()).clamp_min(1)
    spot_metrics["strong20"] = float((strong_num / strong_den).item())

    # 純黑白照片無雜訊假色度溢散診斷（直接對齊發射端預覽「沒有雜訊時」黑白照片色塊占比）
    val_y = (0.299 * val_sample[:, 0:1] + 0.587 * val_sample[:, 1:2] + 0.114 * val_sample[:, 2:3]).expand_as(val_sample)
    z_g = ch.normalize_latent(net.enc(val_y).float(), layout, norm_mode)
    rel_g = torch.ones_like(z_g)
    if single_group and layout.groups > 1:
        z_g = z_g.clone()
        z_g[:, layout.group_ch :] = 0.0
        rel_g[:, layout.group_ch :] = 0.0
    out_g = torch.round(net.dec(z_g, torch.full((len(val_y),), 30.0, device=dev), rel_g).clamp(0.0, 1.0) * 255.0)
    sp_g = (out_g.max(dim=1).values - out_g.min(dim=1).values)
    spot_metrics["gray_p99"] = float(torch.quantile(sp_g.flatten().float(), 0.99).item())
    spot_metrics["gray_ge18"] = float((sp_g >= 18.0).float().mean().item() * 100.0)
    return spot_metrics


def main():
    args = parse_args()
    spec = ALL_MODE_SPECS[args.mode_id]
    is_fm_mode = bool(args.stage == "fm" or spec.get("fm_channel"))
    pic_w, pic_h = spec["pic"]
    groups, clean_ch = spec["groups"], spec["clean"]
    group_ch = (spec["reals"] // ((pic_w // 8) * (pic_h // 8))) // groups
    if args.single_group:
        args.k_balance = 0.0
        args.prog_residual_detach = 0.0
    widths = (64, 128, 256, 384) if spec["w0"] == 64 else DEFAULT_WIDTHS
    norm_mode = "block" if groups > 1 else "whole"
    ref_quantile = 0.10 if groups > 1 else 0.50

    if args.steps <= 0:
        if is_fm_mode or args.stage == "high-snr":
            args.steps = 16000 if args.init else 52000
        else:
            args.steps = 24000
    if args.batch <= 0:
        args.batch = 64 if pic_w <= 96 else (48 if pic_w <= 192 else 32)
    if args.lr <= 0.0:
        if is_fm_mode or args.stage == "high-snr":
            args.lr = 1.2e-4 if args.init else 1.8e-4
        else:
            args.lr = 8.0e-5
    if args.snr_balance < 0.0:
        args.snr_balance = 0.0 if args.stage in ("high-snr", "fm") else 0.60

    out_dir = Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)
    log_path = out_dir / "train.log"
    state_path = out_dir / "last.pt"

    def say(msg: str):
        try:
            print(msg, flush=True)
        except OSError:
            pass
        with log_path.open("a", encoding="utf-8") as f:
            f.write(msg + "\n")

    stop_requested = False

    def _on_sig(_sig, _frm):
        nonlocal stop_requested
        stop_requested = True

    for s in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(s, _on_sig)

    if args.device == "auto":
        dev_name = "cuda" if torch.cuda.is_available() else ("mps" if torch.backends.mps.is_available() else "cpu")
    else:
        dev_name = args.device
    dev = torch.device(dev_name)
    if dev.type == "cuda":
        torch.backends.cuda.matmul.allow_tf32 = True
        torch.backends.cudnn.allow_tf32 = True
        torch.backends.cudnn.benchmark = True

    use_amp = bool(args.amp and dev.type == "cuda")
    # Apple MPS 對複數 einsum/polar 支援有限，自動把 OFDM 物理層放在 CPU、卷積主網路留在 MPS
    modem_dev = dev if dev.type == "cuda" else torch.device("cpu")

    train_np = np.load(args.train, mmap_mode="r")
    if train_np.dtype != np.uint8 or train_np.ndim != 4 or train_np.shape[-1] != 3:
        raise SystemExit("訓練檔須為 uint8 [N, H, W, 3]")
    if train_np.shape[1] < pic_h or train_np.shape[2] < pic_w:
        raise SystemExit(f"訓練檔尺寸 {train_np.shape[2]}x{train_np.shape[1]} 小於模式 {args.mode_id} 所需的 {pic_w}x{pic_h}")
    n_train = len(train_np)

    val_np = np.load(args.val)
    if args.val_count > 0:
        val_np = val_np[: args.val_count]
    if val_np.shape[1] > pic_h or val_np.shape[2] > pic_w:
        dy0 = (val_np.shape[1] - pic_h) // 2
        dx0 = (val_np.shape[2] - pic_w) // 2
        val_np = val_np[:, dy0 : dy0 + pic_h, dx0 : dx0 + pic_w, :]
    if val_np.shape[1] != pic_h or val_np.shape[2] != pic_w:
        raise SystemExit(f"驗證檔尺寸 {val_np.shape[2]}x{val_np.shape[1]} 與模式 {args.mode_id} ({pic_w}x{pic_h}) 不符")
    val_cpu = torch.from_numpy(np.ascontiguousarray(val_np))

    # 作者等權抽樣索引（若提供或同目錄存在 train_authors_<W>.npy）
    authors_path = args.train_authors
    if not authors_path:
        auto_au = Path(args.train).parent / f"train_authors_{pic_w}.npy"
        if auto_au.is_file():
            authors_path = str(auto_au)
    author_buckets: list[np.ndarray] | None = None
    if authors_path:
        au_arr = np.load(authors_path)
        if len(au_arr) != n_train:
            raise SystemExit(f"{authors_path} 長度 {len(au_arr)} 與訓練筆數 {n_train} 不符")
        buckets: dict[int, list[int]] = {}
        for idx_i, aid in enumerate(au_arr.tolist()):
            buckets.setdefault(int(aid), []).append(idx_i)
        author_buckets = [np.asarray(v, dtype=np.int64) for v in buckets.values() if v]

    layout = ch.Layout(groups, group_ch, clean_ch, (pic_h // 8, pic_w // 8))
    modem = None if is_fm_mode else CppAlignedPhysicalModem(args.mode_id, modem_dev)
    model = JSCC(layout.latent, 2, widths, (pic_w, pic_h))

    resumed = torch.load(state_path, map_location="cpu", weights_only=False) if args.resume and state_path.exists() else None
    start_step = int(resumed["step"]) if resumed is not None else 0
    torch.manual_seed(args.seed + start_step)
    rng = np.random.default_rng(args.seed + start_step)

    parent_crc = None
    parent_sha256 = None
    if args.init and resumed is None:
        parent_crc = smart_init_cleanroom(model, args.init, REPO_ROOT / "models", say)
        parent_sha256 = sha256_file(args.init)

    model.to(dev)
    init_dec_anchor = None
    if args.hi_snr_anchor > 0.0:
        if not args.init:
            raise SystemExit("--hi-snr-anchor 需要指定已通過 Clean-Room 驗證的 --init 權重")
        init_dec_anchor = copy.deepcopy(model.dec).eval().requires_grad_(False)
    if args.freeze_enc:
        model.enc.requires_grad_(False)
    all_model_params = list(model.parameters())
    params = [p for p in all_model_params if p.requires_grad]
    try:
        opt = torch.optim.AdamW(params, lr=args.lr, weight_decay=1e-5, fused=(dev.type == "cuda"))
    except Exception:
        opt = torch.optim.AdamW(params, lr=args.lr, weight_decay=1e-5)

    ema = copy.deepcopy(model).requires_grad_(False) if args.ema > 0.0 else None
    if resumed is not None:
        model.load_state_dict(resumed["model"])
        opt.load_state_dict(resumed["opt"])
        if ema is not None and resumed.get("ema") is not None:
            ema.load_state_dict(resumed["ema"])
        parent_crc = resumed.get("parent_crc32")
        parent_sha256 = resumed.get("parent_sha256")
    ema_params = list(ema.parameters()) if ema is not None else []
    ema_every = 5
    ema_weight = 1.0 - (args.ema ** ema_every)

    low_snr_hi_profile = None
    if is_fm_mode:
        profile = {"snr_lo": 8.0, "snr_hi": 38.0}
        max_snr_db = 40.0
    elif args.stage == "high-snr":
        profile = {
            "snr_lo": 12.0,
            "snr_hi": 38.0,
            "awgn_share": 0.72,
            "clip_share": 0.0,
            "ssb_share": 0.05,
            "impulse_share": 0.0,
            "lost_share": 0.0,
            "lost_max": 0.0,
            "lost_db": (12.0, 20.0),
            "v1_share": 0.0,
            "v2_share": 0.0,
            "overlay_snr": (15.0, 35.0),
            "full_share": 0.85,
            "join_share": 0.0,
            "drop_share": 0.0,
            "drop_p": 0.0,
        }
        max_snr_db = 40.0
    elif args.stage == "harsh-hf-dec":
        # 針對惡劣短波邊界（AWGN -3 dB、部分收組、+6 dB 強單音 QRM、SSB+ALC 削波、脈衝雜訊）做解碼器微調，
        # 搭配 --freeze-enc 與 --hi-snr-anchor 鎖住 20 dB 與紅斑表現。
        profile = {
            "snr_lo": -5.5,
            "snr_hi": 8.5,
            "awgn_share": 0.30,
            "clip_share": 0.14,
            "ssb_share": 0.18,
            "impulse_share": 0.14,
            "lost_share": 0.10,
            "lost_max": 0.35,
            "lost_db": (12.0, 28.0),
            "tone_share": 0.28,
            "tone_db": (-2.0, 9.0),
            "v1_share": 0.10 if groups > 1 else 0.04,
            "v2_share": 0.14 if groups > 1 else 0.06,
            "overlay_snr": (-1.0, 10.0),
            "full_share": 0.52 if groups > 1 else 1.0,
            "join_share": 0.08,
            "drop_share": 0.14,
            "drop_p": 0.12,
        }
        low_snr_hi_profile = {
            "snr_lo": 14.0,
            "snr_hi": 30.0,
            "awgn_share": 0.50,
            "clip_share": 0.0,
            "ssb_share": 0.05,
            "impulse_share": 0.0,
            "lost_share": 0.0,
            "lost_max": 0.0,
            "lost_db": (14.0, 28.0),
            "tone_share": 0.0,
            "v1_share": 0.15 if groups > 1 else 0.05,
            "v2_share": 0.20 if groups > 1 else 0.08,
            "overlay_snr": (15.0, 30.0),
            "full_share": 0.90 if groups > 1 else 1.0,
            "join_share": 0.0,
            "drop_share": 0.0,
            "drop_p": 0.0,
        }
        max_snr_db = MAX_SNR_DB
    elif args.stage == "low-snr-dec":
        profile = {
            "snr_lo": -2.5,
            "snr_hi": 9.5,
            "awgn_share": 0.45,
            "clip_share": 0.02,
            "ssb_share": 0.02,
            "impulse_share": 0.02,
            "lost_share": 0.02,
            "lost_max": 0.25,
            "lost_db": (10.0, 24.0),
            "v1_share": 0.22 if groups > 1 else 0.06,
            "v2_share": 0.25 if groups > 1 else 0.10,
            "overlay_snr": (0.0, 10.0),
            "full_share": 0.84 if groups > 1 else 1.0,
            "join_share": 0.05,
            "drop_share": 0.06,
            "drop_p": 0.08,
        }
        low_snr_hi_profile = {
            "snr_lo": 14.0,
            "snr_hi": 30.0,
            "awgn_share": 0.50,
            "clip_share": 0.0,
            "ssb_share": 0.05,
            "impulse_share": 0.0,
            "lost_share": 0.0,
            "lost_max": 0.0,
            "lost_db": (14.0, 28.0),
            "v1_share": 0.20 if groups > 1 else 0.05,
            "v2_share": 0.25 if groups > 1 else 0.08,
            "overlay_snr": (15.0, 30.0),
            "full_share": 0.90 if groups > 1 else 1.0,
            "join_share": 0.0,
            "drop_share": 0.0,
            "drop_p": 0.0,
        }
        max_snr_db = MAX_SNR_DB
    else:
        profile = {
            "snr_lo": -6.0,
            "snr_hi": 28.0,
            "awgn_share": 0.25,
            "clip_share": 0.25,
            "ssb_share": 0.25,
            "impulse_share": 0.15,
            "lost_share": 0.16,
            "lost_max": 0.65,
            "lost_db": (12.0, 36.0),
            "v1_share": 0.16 if groups > 1 else 0.04,
            "v2_share": 0.20 if groups > 1 else 0.08,
            "overlay_snr": (0.0, 28.0),
            "full_share": 0.55 if groups == 2 else (0.40 if groups > 2 else 1.0),
            "join_share": 0.10,
            "drop_share": 0.20,
            "drop_p": 0.15,
        }
        max_snr_db = MAX_SNR_DB
    if args.full_share > 0.0:
        profile["full_share"] = float(min(1.0, args.full_share))

    ref_lo = 10.0 ** (-max_snr_db / 10.0)
    ref_hi = 10.0 ** (-model.min_snr_db / 10.0)

    text_bank = None
    text_note = "無疊字"
    font_provenance = None
    if args.text_share > 0.0:
        text_bank, text_note, font_provenance = make_cleanroom_text_bank(
            args.text_bank,
            pic_w,
            pic_h,
            seed=args.seed + 10000,
            latin_font=args.latin_font,
            cjk_font=args.cjk_font,
            allow_system_fonts=args.allow_system_fonts,
        )
        text_bank = text_bank.to(dev)

    ribbon_alpha_bank, ribbon_band_bank = None, None
    if args.sstv_ribbon_share > 0.0:
        ra_b, rb_b = make_cleanroom_sstv_ribbon_bank(
            512, pic_w, pic_h, seed=args.seed + 20000, latin_font=args.latin_font, cjk_font=args.cjk_font
        )
        ribbon_alpha_bank, ribbon_band_bank = ra_b.to(dev), rb_b.to(dev)

    checks_str = args.checks or default_checks_for(args.mode_id, args.stage, single_group=args.single_group)
    checks = [c.strip() for c in checks_str.split(",") if c.strip()]

    def sample_batch(with_spots: bool = True) -> torch.Tensor:
        if author_buckets is not None:
            chosen_au = rng.integers(0, len(author_buckets), size=args.batch)
            idx = np.array([author_buckets[a][rng.integers(0, len(author_buckets[a]))] for a in chosen_au], dtype=np.int64)
        else:
            idx = rng.integers(0, n_train, size=args.batch)
        raw = torch.from_numpy(np.array(train_np[np.sort(idx)])).to(dev)
        # 1) 0..7 px 次格網相位抖動
        x = crop_with_phase_jitter(raw, pic_h, pic_w, jitter_px=args.phase_jitter)
        # 2) 左右翻轉（必須在疊字之前，避免字元被鏡像！）
        flip = torch.rand((args.batch, 1, 1, 1), device=dev) < 0.5
        x = torch.where(flip, x.flip(3), x)
        # 3) OKLab 對手色空間隨機色相旋轉
        x = random_hue_rotate(x, args.hue_share)
        if args.pixel_block_share > 0.0 and pic_h % 2 == 0 and pic_w % 2 == 0:
            pb_mask = torch.rand((args.batch, 1, 1, 1), device=dev) < args.pixel_block_share
            if pb_mask.any():
                x_blk = F.interpolate(F.avg_pool2d(x, kernel_size=2, stride=2), scale_factor=2, mode="nearest")
                x = torch.where(pb_mask, x_blk, x)
        # 4) 程序化色斑與雙峰黑白幾何剪影
        eff_spot_share = args.spot_share if with_spots else 0.0
        x = add_procedural_spots_and_silhouettes(
            x, eff_spot_share, args.silhouette_share, allow_micro_spots=(not args.no_micro_spots)
        )
        # 5) 翻轉後疊加輕量抗鋸齒呼號／中日文字罩與業餘無線電 SSTV 彩色呼號色帶
        if text_bank is not None and args.text_share > 0.0:
            x, _ = hq_util.add_text(x, text_bank, args.text_share)
        if ribbon_alpha_bank is not None and args.sstv_ribbon_share > 0.0:
            x = add_sstv_colored_ribbons(x, ribbon_alpha_bank, ribbon_band_bank, args.sstv_ribbon_share)
        # 6) 最後套用純黑白／低飽和轉換（確保黑白街景連同高反差字元／招牌皆嚴格落在 R=G=B 無彩色流形上）
        if args.gray_share > 0.0 or args.desat_share > 0.0:
            x = random_grayscale_and_desaturate(x, args.gray_share, args.desat_share)
        return x.contiguous()

    def sample_spot_aux_batch(n_aux: int = 4) -> tuple[torch.Tensor, torch.Tensor]:
        if author_buckets is not None:
            chosen_au = rng.integers(0, len(author_buckets), size=n_aux)
            idx = np.array([author_buckets[a][rng.integers(0, len(author_buckets[a]))] for a in chosen_au], dtype=np.int64)
        else:
            idx = rng.integers(0, n_train, size=n_aux)
        raw = torch.from_numpy(np.array(train_np[np.sort(idx)])).to(dev)
        x_sp = crop_with_phase_jitter(raw, pic_h, pic_w, jitter_px=args.phase_jitter)
        x_sp, cmask = add_procedural_spots_and_silhouettes(
            x_sp, 1.0, 0.0, return_core_mask=True, allow_micro_spots=(not args.no_micro_spots)
        )
        return x_sp.contiguous(), cmask.contiguous()

    def autocast_ctx():
        return torch.autocast(device_type="cuda", dtype=torch.bfloat16, enabled=use_amp)

    def forward_step(net: JSCC, x: torch.Tensor, active_profile: dict | None = None):
        use_prof = active_profile if active_profile is not None else profile
        if args.freeze_enc:
            with torch.no_grad(), autocast_ctx():
                raw_z = net.enc(x)
        else:
            with autocast_ctx():
                raw_z = net.enc(x)
        raw_zf = raw_z.float()
        with torch.autocast(device_type="cuda", enabled=False):
            z = ch.normalize_latent(raw_zf, layout, norm_mode)
            if modem is None:
                y, bv, mk, papr, eff_snr = forward_fm_channel(z, args.mode_id)
            else:
                z_m = z if modem_dev == dev else z.to(modem_dev)
                y_m, bv_m, mk_m, papr_ex, eff_snr_m = modem.forward_physical_cpp(z_m, layout, use_prof)
                y = y_m if modem_dev == dev else y_m.to(dev)
                bv = bv_m if modem_dev == dev else bv_m.to(dev)
                mk = (mk_m if modem_dev == dev else mk_m.to(dev)) if mk_m is not None else None
                papr = papr_ex if modem_dev == dev else papr_ex.to(dev)
                eff_snr = eff_snr_m if modem_dev == dev else eff_snr_m.to(dev)
                if args.single_group and groups > 1:
                    mk = (torch.arange(layout.latent, device=dev) < group_ch)[None, :, None, None].expand(len(x), -1, 1, 1)

            # 多組模式高 SNR 新息分工：在全組收齊且等效 SNR >= 13 dB 的部分樣本上，detach 第 0 組，
            # 強迫第 1..G-1 組專責編碼第 0 組尚未涵蓋的高頻邊緣與細部色度！
            if groups > 1 and args.prog_residual_detach > 0.0 and mk is not None:
                got_groups = mk[:, ::group_ch, 0, 0].sum(dim=1)
                eligible = (got_groups == groups) & (eff_snr >= 13.0) & (
                    torch.rand(len(x), device=dev) < args.prog_residual_detach
                )
                if eligible.any():
                    y_det = y.clone()
                    y_det[:, :group_ch] = y[:, :group_ch].detach()
                    y = torch.where(eligible[:, None, None, None], y_det, y)

            ref = ch.reference_quantile(bv.detach(), mk, ref_quantile, ref_lo, ref_hi)
            v, weight, snr_db, _ = ch.receive_preprocess(y, bv.detach(), mk, ref)
            m8_prev = None
            if args.mode_id == 8 and args.m8_preview_weight > 0.0 and args.stage == "hf-balanced":
                n_p = min(12, len(x))
                first_mk = (torch.arange(layout.latent, device=dev) < group_ch)[None, :, None, None].expand(n_p, -1, 1, 1)
                ref_p = ch.reference_quantile(bv[:n_p].detach(), first_mk, ref_quantile, ref_lo, ref_hi)
                vp, wp, snrp, _ = ch.receive_preprocess(y[:n_p], bv[:n_p].detach(), first_mk, ref_p)
                m8_prev = (vp, snrp, wp, n_p)
        with autocast_ctx():
            if m8_prev is not None:
                vp, snrp, wp, n_p = m8_prev
                dec_all = net.dec(torch.cat([vp, v], dim=0), torch.cat([snrp, snr_db], dim=0), torch.cat([wp, weight], dim=0))
                prev_out, out = dec_all[:n_p].float(), dec_all[n_p:].float()
            else:
                prev_out = None
                out = net.dec(v, snr_db, weight).float()
        anchor_out = None
        if init_dec_anchor is not None and (eff_snr >= 13.5).any():
            with torch.no_grad(), autocast_ctx():
                anchor_out = init_dec_anchor(v, snr_db, weight).float()
        return out, prev_out, mk, papr, eff_snr, anchor_out

    val_batch = 64 if pic_w * pic_h <= 192 * 144 else 32
    val_diag_slice = (
        val_cpu[: min(64, len(val_cpu))].to(dev).permute(0, 3, 1, 2).contiguous().float().div(255.0)
    )

    def evaluate(net: JSCC):
        net.eval()
        got = {ck: [] for ck in checks}
        with torch.no_grad():
            for i in range(0, len(val_cpu), val_batch):
                xb = val_cpu[i : i + val_batch].to(dev).permute(0, 3, 1, 2).contiguous().float().div(255.0)
                z = ch.normalize_latent(net.enc(xb).float(), layout, norm_mode)
                z_m = z if modem_dev == dev else z.to(modem_dev)
                for ci, ck in enumerate(checks):
                    gen = torch.Generator().manual_seed(7000 + 131 * ci + i)
                    if modem is None:
                        y, bv, mk = forward_fm_eval(z, ck, gen)
                    else:
                        y_m, bv_m, mk_m = modem.forward_eval_cpp(z_m, layout, ck, gen)
                        y = y_m if modem_dev == dev else y_m.to(dev)
                        bv = bv_m if modem_dev == dev else bv_m.to(dev)
                        mk = (mk_m if modem_dev == dev else mk_m.to(dev)) if mk_m is not None else None
                    ref = ch.reference_quantile(bv, mk, ref_quantile, ref_lo, ref_hi)
                    v, w, snr_db, _ = ch.receive_preprocess(y, bv, mk, ref)
                    out = net.dec(v, snr_db, w).float()
                    got[ck].append(psnr_uint8(out, xb).cpu())
            diag = probe_red_spots_and_edges(
                net, layout, norm_mode, pic_w, pic_h, val_diag_slice, modem, ref_quantile, ref_lo, ref_hi, dev,
                single_group=args.single_group,
            )
        net.train()
        scores = {k: float(torch.cat(v).mean()) for k, v in got.items()}
        return scores, diag

    def lr_at(step_idx: int) -> float:
        if step_idx < args.warmup:
            return args.lr * (step_idx + 1) / max(1, args.warmup)
        t = (step_idx - args.warmup) / max(1, args.steps - args.warmup)
        r_min = args.min_lr_ratio
        return args.lr * (r_min + (1.0 - r_min) * 0.5 * (1.0 + math.cos(math.pi * t)))

    say(
        f"=== Clean-Room Trainer | Mode {args.mode_id} ({pic_w}x{pic_h}, {groups}x{group_ch}ch, clean={clean_ch}, w0={widths[0]}) "
        f"| stage={args.stage} | steps={args.steps} batch={args.batch} lr={args.lr:.2e}->{args.lr*args.min_lr_ratio:.2e} "
        f"| snr_bal={args.snr_balance:g} k_bal={args.k_balance:g} oklab_hi8={args.oklab_hi8:g} achrom={args.achrom_weight:g} "
        f"| hue={args.hue_share:g} gray={args.gray_share:g}/{args.desat_share:g} spot={args.spot_share:g} sil={args.silhouette_share:g} text={args.text_share:g} ({text_note}) "
        f"| author_balanced={author_buckets is not None} | dev={dev} (modem={modem_dev}) ==="
    )

    k_mse = torch.full((groups + 1,), float("nan"), device=dev)
    snr_bin_mse = torch.full((4,), float("nan"), device=dev)
    if resumed is not None:
        if resumed.get("k_mse") is not None:
            k_mse = torch.tensor(resumed["k_mse"], device=dev)
        if resumed.get("snr_bin_mse") is not None:
            snr_bin_mse = torch.tensor(resumed["snr_bin_mse"], device=dev)

    eval_target = ema if (ema is not None and resumed is not None) else model
    first_scores, first_diag = evaluate(eval_target)
    first_avg = sum(first_scores.values()) / len(first_scores)
    say(
        "Start | "
        + " ".join(f"{k}:{v:.2f}" for k, v in first_scores.items())
        + f" | avg:{first_avg:.2f} | spot2:{first_diag['spot2_ret']:.1f}%(E2={first_diag['E2']:.1f})"
        + f" spot4:{first_diag['spot4_ret']:.1f}%(E4={first_diag['E4']:.1f}) strong20:{first_diag['strong20']:.2f}"
        + f" grayP99:{first_diag['gray_p99']:.1f}(>=18:{first_diag['gray_ge18']:.2f}%)"
    )

    best_metric = resumed["best_metric"] if resumed and "best_metric" in resumed else first_avg
    best_step = resumed["best_step"] if resumed and "best_step" in resumed else start_step
    best_scores = resumed.get("best_scores", first_scores) if resumed else first_scores
    best_diag = resumed.get("best_diag", first_diag) if resumed else first_diag
    log_entries = resumed.get("log", []) if resumed else []
    elapsed_before = float(resumed.get("seconds", 0.0)) if resumed else 0.0

    def save_ckpt(filename: str, step_num: int, net_obj: JSCC, scores=None, diag=None):
        payload = {
            "model": {k: v.detach().cpu() for k, v in net_obj.state_dict().items()},
            "mode_id": args.mode_id,
            "stage": args.stage,
            "latent": layout.latent,
            "architecture": 2,
            "widths": list(widths),
            "picture": [pic_w, pic_h],
            "step": step_num,
            "parent_crc32": f"{parent_crc:08X}" if parent_crc is not None else None,
            "parent_sha256": parent_sha256,
            "hq": dict(layout.as_dict(), norm=norm_mode, ref_quantile=ref_quantile, max_snr_db=max_snr_db),
            "scores": scores,
            "diag": diag,
        }
        tmp = out_dir / (filename + ".tmp")
        torch.save(payload, tmp)
        tmp.replace(out_dir / filename)

    if resumed is None:
        save_ckpt("best.pt", 0, ema if ema is not None else model, first_scores, first_diag)
    resumed = None

    done = start_step
    last_ema_step = start_step
    t0 = time.time()
    t_last = t0
    loss_acc = 0.0
    acc_steps = 0

    def save_state():
        tmp = state_path.with_suffix(".pt.tmp")
        torch.save(
            {
                "model": model.state_dict(),
                "opt": opt.state_dict(),
                "ema": ema.state_dict() if ema is not None else None,
                "step": done,
                "best_metric": best_metric,
                "best_step": best_step,
                "best_scores": best_scores,
                "best_diag": best_diag,
                "k_mse": k_mse.detach().cpu().tolist(),
                "snr_bin_mse": snr_bin_mse.detach().cpu().tolist(),
                "parent_crc32": parent_crc,
                "parent_sha256": parent_sha256,
                "log": log_entries,
                "seconds": elapsed_before + (time.time() - t0),
            },
            tmp,
        )
        tmp.replace(state_path)
        if ema is not None:
            save_ckpt("ema.pt", done, ema)

    edges_t = torch.tensor(SNR_BIN_EDGES, device=dev)

    try:
        for step in range(start_step, args.steps):
            if stop_requested:
                raise KeyboardInterrupt
            lr = lr_at(step)
            for pg in opt.param_groups:
                pg["lr"] = lr

            x = sample_batch(with_spots=(args.spot_core_weight <= 0.0))
            step_prof = (
                low_snr_hi_profile
                if (low_snr_hi_profile is not None and (step % 25 >= (18 if args.freeze_enc else 13)))
                else profile
            )
            out, prev_out, mk, papr, eff_snr, anchor_out = forward_step(model, x, step_prof)

            rgb_err = (out - x).pow(2).mean(dim=(1, 2, 3))
            err = rgb_err
            if args.stage in ("low-snr-dec", "harsh-hf-dec"):
                lo_gate = ((11.0 - eff_snr.detach()) / 4.0).clamp(0.0, 1.0)
                if (lo_gate > 0.0).any():
                    p_err = low_snr_perceptual_c8_loss(out, x)
                    if args.stage == "harsh-hf-dec":
                        # 極低訊雜比 (<= 1 dB) 下加重純 RGB MSE 占比，抑制雜訊顆粒與單音色斑，同時保留中弱訊號結構銳度。
                        ext_lo = ((2.0 - eff_snr.detach()) / 4.0).clamp(0.0, 1.0)
                        p_weight = lo_gate * (0.75 - 0.35 * ext_lo)
                        err = (1.0 - p_weight) * err + p_weight * p_err
                    else:
                        err = (1.0 - lo_gate) * err + lo_gate * p_err
                if anchor_out is not None and args.hi_snr_anchor > 0.0:
                    hi_anchor_g = ((eff_snr.detach() - 14.0) / 3.0).clamp(0.0, 1.0)
                    err = err + (args.hi_snr_anchor * hi_anchor_g) * (out - anchor_out).pow(2).mean(dim=(1, 2, 3))
            # 僅在中高等效訊雜比（>= 8 dB）開啟次格點高頻色度與強邊緣項，確保弱訊號維持專屬目標
            hi_snr_gate = ((eff_snr.detach() - 6.0) / 4.0).clamp(0.0, 1.0)
            if args.stage in ("low-snr-dec", "harsh-hf-dec"):
                hi_snr_gate = ((eff_snr.detach() - 12.0) / 4.0).clamp(0.0, 1.0)
            if args.oklab_hi8 > 0.0:
                err = err + (args.oklab_hi8 * hi_snr_gate) * oklab_hi8_chroma_loss(out, x)
            if args.achrom_weight > 0.0:
                err = err + args.achrom_weight * achromatic_null_chroma_loss(out, x)
            if args.strong_edge > 0.0:
                err = err + (args.strong_edge * hi_snr_gate) * luma_strong_edge_loss(out, x)

            sample_w = torch.ones_like(err)

            # (A) 跨收組數 k 的執行期 EMA 平衡（避免少組大誤差犧牲收齊畫質）
            if args.k_balance > 0.0 and groups > 1 and mk is not None:
                with torch.no_grad():
                    got_k = F.one_hot(mk[:, ::group_ch, 0, 0].sum(dim=1), groups + 1).float()
                    seen_k = got_k.sum(dim=0)
                    mean_k = (got_k * rgb_err.detach()[:, None]).sum(dim=0) / seen_k.clamp_min(1.0)
                    k_mse = torch.where(seen_k > 0, torch.where(torch.isnan(k_mse), mean_k, 0.98 * k_mse + 0.02 * mean_k), k_mse)
                    ratio_k = k_mse[groups] / (got_k * torch.nan_to_num(k_mse, nan=1.0)[None, :]).sum(dim=1).clamp_min(1e-8)
                    kw = torch.nan_to_num(ratio_k, nan=1.0).clamp(0.02, 1.5).pow(args.k_balance)
                    sample_w = sample_w * kw

            # (B) 跨等效 SNR 分桶的執行期 EMA 平衡（消除低 SNR 佔據 Adam 90% 梯度平方能量的盲點）
            if args.snr_balance > 0.0:
                with torch.no_grad():
                    bins = torch.bucketize(eff_snr.detach(), edges_t)  # 0..3
                    oh_s = F.one_hot(bins, 4).float()
                    seen_s = oh_s.sum(dim=0)
                    mean_s = (oh_s * rgb_err.detach()[:, None]).sum(dim=0) / seen_s.clamp_min(1.0)
                    snr_bin_mse = torch.where(
                        seen_s > 0, torch.where(torch.isnan(snr_bin_mse), mean_s, 0.98 * snr_bin_mse + 0.02 * mean_s), snr_bin_mse
                    )
                    high_ref = snr_bin_mse[3]
                    denom_s = (oh_s * torch.nan_to_num(snr_bin_mse, nan=1.0)[None, :]).sum(dim=1).clamp_min(1e-8)
                    ratio_s = torch.where(torch.isnan(high_ref), torch.ones_like(denom_s), high_ref / denom_s)
                    sw = torch.nan_to_num(ratio_s, nan=1.0).clamp(0.05, 2.0).pow(args.snr_balance)
                    sample_w = sample_w * sw

            # 正規化批次權重均值至 1，保持有效學習率穩定
            sample_w = sample_w / sample_w.mean().clamp_min(1e-6)
            loss = (err * sample_w).mean() + args.papr_weight * papr
            if prev_out is not None:
                loss = loss + args.m8_preview_weight * F.mse_loss(prev_out, x[: len(prev_out)])
            if args.spot_core_weight > 0.0:
                x_sp, cmask = sample_spot_aux_batch(4)
                if args.freeze_enc:
                    with torch.no_grad(), autocast_ctx():
                        raw_z_sp = model.enc(x_sp)
                else:
                    with autocast_ctx():
                        raw_z_sp = model.enc(x_sp)
                z_sp = ch.normalize_latent(raw_z_sp.float(), layout, norm_mode)
                snr_sp = torch.empty((len(x_sp),), device=dev).uniform_(25.0, 34.0)
                ones_sp = torch.ones_like(z_sp)
                if args.single_group and groups > 1:
                    sg_mask = (torch.arange(layout.latent, device=dev) < group_ch)[None, :, None, None].float()
                    z_sp = z_sp * sg_mask
                    ones_sp = ones_sp * sg_mask
                with autocast_ctx():
                    out_sp = model.dec(z_sp, snr_sp, ones_sp).float()
                sp_bg_mse = (out_sp - x_sp).pow(2).mean()
                sp_core_mse = ((out_sp - x_sp).pow(2) * cmask).sum() / (cmask.sum() * 3.0).clamp_min(3.0)
                loss = loss + args.spot_core_weight * (0.25 * sp_bg_mse + 0.75 * sp_core_mse)
                if init_dec_anchor is not None and args.hi_snr_anchor > 0.0:
                    with torch.no_grad(), autocast_ctx():
                        t_sp = init_dec_anchor(z_sp, snr_sp, ones_sp).float()
                    loss = loss + (0.35 * args.hi_snr_anchor) * (out_sp - t_sp).pow(2).mean()

            opt.zero_grad(set_to_none=True)
            loss.backward()
            torch.nn.utils.clip_grad_norm_(params, 1.0)
            opt.step()
            done = step + 1

            if ema is not None and (done % ema_every == 0 or done == args.steps or (done % args.check_every == 0)):
                delta_ema = max(1, done - last_ema_step)
                w_ema = 1.0 - (args.ema ** delta_ema)
                with torch.no_grad():
                    for avg_p, cur_p in zip(ema_params, all_model_params):
                        avg_p.lerp_(cur_p, w_ema)
                last_ema_step = done

            loss_acc += float(loss.detach().item())
            acc_steps += 1

            checking = (done % args.check_every == 0) or (done == args.steps)
            if args.progress_every > 0 and (done % args.progress_every == 0) and not checking:
                spent = time.time() - t0
                eta = spent / max(1, done - start_step) * (args.steps - done)
                say(
                    f"  step {done:6d}/{args.steps} ({100.0*done/args.steps:4.1f}%) "
                    f"loss={loss_acc/acc_steps:.5f} lr={lr:.2e} "
                    f"{(time.time()-t_last)/acc_steps*1000:5.1f}ms/step elapsed={spent/60:5.1f}m eta={eta/60:5.1f}m"
                )

            if checking:
                mean_loss = loss_acc / max(1, acc_steps)
                ms_step = (time.time() - t_last) / max(1, acc_steps) * 1000.0
                loss_acc = 0.0
                acc_steps = 0

                ev_net = ema if ema is not None else model
                scores, diag = evaluate(ev_net)
                avg_psnr = sum(scores.values()) / len(scores)
                # 選模守門：除了平均 PSNR 提升，若開啟 achrom_weight 則黑白假色塊占比須同步受控；若未關 spot_core 亦守住 E2
                if args.achrom_weight > 0.0:
                    gray_cap = max(0.35, min(first_diag.get("gray_ge18", 99.0) * 0.5, 0.80))
                    gate_ok = diag["gray_ge18"] <= gray_cap
                else:
                    e2_cap = max(first_diag["E2"] + 12.0, 42.0 if pic_w <= 192 else 28.0)
                    gate_ok = diag["E2"] <= e2_cap
                improved = (avg_psnr >= best_metric) and gate_ok
                if improved:
                    best_metric = avg_psnr
                    best_step = done
                    best_scores = scores
                    best_diag = diag
                    save_ckpt("best.pt", done, ev_net, scores, diag)

                elapsed = elapsed_before + (time.time() - t0)
                entry = {
                    "step": done,
                    "loss": mean_loss,
                    "lr": lr,
                    "seconds": elapsed,
                    "psnr": scores,
                    "avg_psnr": avg_psnr,
                    "diag": diag,
                    "selected": improved,
                }
                log_entries.append(entry)
                say(
                    f"Step {done:6d} loss={mean_loss:.5f} {ms_step:5.1f}ms lr={lr:.2e} | "
                    + " ".join(f"{k}:{v:.2f}" for k, v in scores.items())
                    + f" | avg:{avg_psnr:.2f}{'*' if improved else ''} | "
                    + f"spot2:{diag['spot2_ret']:.1f}%(E2={diag['E2']:.1f}) spot4:{diag['spot4_ret']:.1f}% strong20:{diag['strong20']:.2f}"
                    + f" grayP99:{diag['gray_p99']:.1f}(>=18:{diag['gray_ge18']:.2f}%)"
                )
                (out_dir / "log.json").write_text(json.dumps(log_entries, indent=2), encoding="utf-8")
                save_state()
                t_last = time.time()

    except KeyboardInterrupt:
        save_state()
        say(f"在第 {done} 步中斷並完成原子存檔（加上 --resume 可無縫續跑）。")
        sys.exit(130)

    final_net = ema if ema is not None else model
    save_ckpt("final.pt", done, final_net, best_scores, best_diag)

    # 統一匯出終點 FP16 EMA 權重與最佳點 FP16 EMA 權重，並寫出完整 Clean-Room 稽核收據
    final_bin = out_dir / "final_ema.bin"
    final_crc = write_weights(str(final_bin), {k: v.detach().cpu() for k, v in final_net.state_dict().items()}, layout.latent, True, 2, (pic_w, pic_h))

    best_ckpt = torch.load(out_dir / "best.pt", map_location="cpu", weights_only=False)
    best_bin = out_dir / "exported.bin"
    best_crc = write_weights(str(best_bin), best_ckpt["model"], layout.latent, True, 2, (pic_w, pic_h))

    receipt = {
        "cleanroom_verified": True,
        "legacy_coco_blocked_count": len(build_legacy_crc_set(REPO_ROOT / "models")),
        "mode_id": args.mode_id,
        "stage": args.stage,
        "picture": [pic_w, pic_h],
        "layout": layout.as_dict(),
        "norm": norm_mode,
        "completed_steps": done,
        "batch": args.batch,
        "peak_lr": args.lr,
        "min_lr_ratio": args.min_lr_ratio,
        "snr_balance": args.snr_balance,
        "k_balance": args.k_balance,
        "oklab_hi8": args.oklab_hi8,
        "achrom_weight": args.achrom_weight,
        "strong_edge": args.strong_edge,
        "spot_core_weight": args.spot_core_weight,
        "no_micro_spots": bool(args.no_micro_spots),
        "hi_snr_anchor": args.hi_snr_anchor,
        "prog_residual_detach": args.prog_residual_detach,
        "augmentations": {
            "phase_jitter": args.phase_jitter,
            "hue_share": args.hue_share,
            "gray_share": args.gray_share,
            "desat_share": args.desat_share,
            "spot_share": args.spot_share,
            "silhouette_share": args.silhouette_share,
            "text_share": args.text_share,
            "font_provenance": font_provenance,
            "author_balanced": author_buckets is not None,
        },
        "parent": {
            "path": args.init or None,
            "crc32": f"{parent_crc:08X}" if parent_crc is not None else None,
            "sha256": parent_sha256,
        },
        "data_sha256": {
            "train": sha256_file(args.train),
            "val": sha256_file(args.val),
            "train_authors": sha256_file(authors_path) if authors_path else None,
        },
        "code_sha256": {
            "train_cleanroom.py": sha256_file(HERE / "train_cleanroom.py"),
            "cleanroom_ops.py": sha256_file(HERE / "cleanroom_ops.py"),
            "prep_cleanroom.py": sha256_file(HERE / "prep_cleanroom.py"),
            "model.py": sha256_file(HERE / "model.py" if (HERE / "model.py").is_file() else LEARNED_ROOT / "model.py"),
            "export.py": sha256_file(HERE / "export.py" if (HERE / "export.py").is_file() else LEARNED_ROOT / "export.py"),
        },
        "outputs": {
            "exported_best_bin": {
                "step": best_step,
                "crc32": f"{best_crc:08X}",
                "sha256": sha256_file(best_bin),
                "scores": best_scores,
                "diag": best_diag,
            },
            "final_ema_bin": {
                "step": done,
                "crc32": f"{final_crc:08X}",
                "sha256": sha256_file(final_bin),
            },
        },
    }
    (out_dir / "receipt.json").write_text(json.dumps(receipt, ensure_ascii=False, indent=2), encoding="utf-8")
    say(
        f"=== 完成 Mode {args.mode_id} ({args.stage}) | exported.bin CRC={best_crc:08X} (step {best_step}) "
        f"| final_ema.bin CRC={final_crc:08X} | Clean-Room 收據已寫入 {out_dir / 'receipt.json'} ==="
    )


if __name__ == "__main__":
    main()
