"""Clean-Room 訓練核心算子（無舊版權重依賴）：
1. 舊版 COCO 譜系權重防護（硬性阻擋所有舊版 CRC-32，確保 Clean-Room 零污染）
2. 與 C++ core/src/chanest.cpp 及 learned_frame.cpp 對齊的導頻殘差雜訊變異數估計（消除上帝視角 chan_err_pow 落差）
3. 感知正交 OKLab 色彩轉換、線上隨機色相旋轉（打破風景照綠底吞噬小紅斑先驗）與 8x8 格內高通色度損失
4. 線上 0..7 px 次格網相位抖動，以及翻轉後才疊加的輕量程序化微色斑／雙峰剪影／動態字罩（100% 自產無版權）
"""
from __future__ import annotations

import math
from pathlib import Path
import struct
import sys
import zlib

import numpy as np
import torch
import torch.nn.functional as F

HERE = Path(__file__).resolve().parent
LEARNED_ROOT = HERE.parent
RADAE_SRC = LEARNED_ROOT / "run_261201_radae" / "src"
for _p in (str(HERE), str(LEARNED_ROOT), str(RADAE_SRC)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import channels_radae as ch  # noqa: E402

# 所有歷史 COCO 譜系（261122-* 至 261202-*）的 CRC-32 清單：Clean-Room 訓練嚴禁載入、蒸餾或續訓
LEGACY_COPYRIGHTED_CRCS: dict[int, str] = {
    0x90DE77ED: "261122-2 (legacy v2)",
    0xFA9C93EE: "261122-3 (Mode 12 legacy)",
    0x61C93BA9: "261122-4 (Mode 13 legacy)",
    0xD6ED61D0: "261123-1 (Mode 11 legacy)",
    0x8C5E807D: "261123-4 (Mode 14 legacy)",
    0x37317BA4: "261124-7 (Merge 14 legacy)",
    0x7AA60F38: "261124-8 (Merge 12 legacy)",
    0x4F2A3A1E: "261124-9 (Merge 13 legacy)",
    0x5A2C87B2: "261124-10 (Merge 11 legacy)",
    0x1B07D3F5: "261125-3 (Mode 5/15 legacy)",
    0x8837C75A: "261126-1 (Mode 7 legacy)",
    0x4B57B5AE: "261126-2 (Mode 6 legacy)",
    0x7330F426: "261126-4 (Mode 3 legacy)",
    0x30C12C8E: "261126-5 (Mode 4 legacy)",
    0x20FB1582: "261128-1 (Mode 10 v0.4.0 legacy)",
    0x7DE331E2: "261129-1 (Mode 9 v0.4.0 legacy)",
    0xBC85E816: "261201-1 (Mode 8 legacy)",
    0xB5481D19: "261201-2 (Mode 9 legacy)",
    0x7E69D57F: "261201-3 (Mode 10 legacy)",
    0x45470107: "261202-1 (Mode 8 V2 single legacy)",
    0x0CF4BF95: "261202-2 (Mode 9 V2 single legacy)",
    0xE07E4DB5: "261202-3 (Mode 10 V2 single legacy)",
    0xBD805526: "261122-3 (Mode 12 active legacy)",
    0x8D00009A: "261122-4 (Mode 13 active legacy)",
    0xB60B3C50: "261123-4 (Mode 14 active legacy)",
    0x48037DAB: "261124-7 (Merge 14 active legacy)",
    0x1759AED1: "261124-8 (Merge 12 active legacy)",
    0x2D0E0346: "261124-9 (Merge 13 active legacy)",
    0x0D7460A5: "261124-10 (Merge 11 active legacy)",
    0x2EC0E238: "261125-3 (Mode 5/15 active legacy)",
    0xB33D1DA6: "261126-1 (Mode 7 active legacy)",
    0x62F8C6B0: "261126-2 (Mode 6 active legacy)",
    0x93C57342: "261126-4 (Mode 3 active legacy)",
    0xC2978833: "261126-5 (Mode 4 active legacy)",
}


def inspect_bin_crc(path: str | Path) -> int | None:
    p = Path(path)
    raw = p.read_bytes()
    if len(raw) >= 36 and raw[:8] in (b"NBTVLRN1", b"NBTVMRG1"):
        crc = struct.unpack("<I", raw[-4:])[0]
        if (zlib.crc32(memoryview(raw)[:-4]) & 0xFFFFFFFF) != crc:
            raise ValueError(f"{p} CRC-32 檢查碼損毀")
        return crc
    return None


def build_legacy_crc_set(models_dir: Path | None = None) -> dict[int, str]:
    """除了靜態清單外，動態掃描 models/ 內 261202 以前的歷史權重 CRC，雙重保險阻擋誤載。"""
    blocked = dict(LEGACY_COPYRIGHTED_CRCS)
    if models_dir is not None and models_dir.is_dir():
        for f in sorted(models_dir.glob("*.bin")):
            stem = f.stem
            # 261224 起為純 CC0 Clean-Room 世代；261202 及更早皆為舊版 COCO 譜系
            if stem[:6].isdigit() and int(stem[:6]) <= 261202:
                crc = inspect_bin_crc(f)
                if crc is not None:
                    blocked.setdefault(crc, f"{f.name} (legacy <= 261202)")
    return blocked


def assert_cleanroom_init(init_path: str | Path, models_dir: Path | None = None) -> int | None:
    p = Path(init_path)
    if not p.is_file():
        raise FileNotFoundError(f"找不到初始權重檔：{p}")
    blocked = build_legacy_crc_set(models_dir)
    crc = inspect_bin_crc(p)
    if crc is not None and crc in blocked:
        raise ValueError(
            f"Clean-Room 安全攔截：{p}（CRC={crc:08X}）屬於舊版爭議權重「{blocked[crc]}」，嚴禁用於續訓或初始化！"
        )
    if p.suffix in (".pt", ".pth"):
        ckpt = torch.load(p, map_location="cpu", weights_only=False)
        parent_crc = ckpt.get("parent_crc32")
        if isinstance(parent_crc, str):
            parent_crc = int(parent_crc, 16)
        if isinstance(parent_crc, int) and parent_crc in blocked:
            raise ValueError(f"Clean-Room 安全攔截：{p} 追溯到舊版爭議父權重 CRC={parent_crc:08X}！")
    return crc


# ---------------------------------------------------------------------------
# 1. OKLab 感知正交色彩空間轉換、線上隨機色相旋轉與 8x8 格內高通色度損失
# ---------------------------------------------------------------------------

def _srgb_to_linear(c: torch.Tensor) -> torch.Tensor:
    c = c.clamp(0.0, 1.0)
    return torch.where(c <= 0.04045, c / 12.92, ((c + 0.055) / 1.055).clamp_min(1e-8).pow(2.4))


def _linear_to_srgb(c: torch.Tensor) -> torch.Tensor:
    c = c.clamp(0.0, 1.0)
    return torch.where(c <= 0.0031308, c * 12.92, 1.055 * c.clamp_min(1e-8).pow(1.0 / 2.4) - 0.055)


def srgb_to_oklab(rgb: torch.Tensor) -> torch.Tensor:
    """rgb: [B, 3, H, W] in [0, 1] -> oklab [B, 3, H, W] (L in [0,1], a/b in ~[-0.4, 0.4])."""
    lin = _srgb_to_linear(rgb)
    r, g, b = lin[:, 0:1], lin[:, 1:2], lin[:, 2:3]
    l_ = (0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b).clamp_min(1e-8).pow(1.0 / 3.0)
    m_ = (0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b).clamp_min(1e-8).pow(1.0 / 3.0)
    s_ = (0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b).clamp_min(1e-8).pow(1.0 / 3.0)
    L = 0.2104542553 * l_ + 0.7936177850 * m_ - 0.0040720468 * s_
    a = 1.9779984951 * l_ - 2.4285922050 * m_ + 0.4505937099 * s_
    b_out = 0.0259040371 * l_ + 0.7827717662 * m_ - 0.8086757660 * s_
    return torch.cat([L, a, b_out], dim=1)


def oklab_to_srgb(lab: torch.Tensor) -> torch.Tensor:
    """lab: [B, 3, H, W] -> sRGB [B, 3, H, W] clamped to [0, 1]."""
    L, a, b = lab[:, 0:1], lab[:, 1:2], lab[:, 2:3]
    l_ = (L + 0.3963377774 * a + 0.2158037573 * b).clamp_min(0.0).pow(3)
    m_ = (L - 0.1055613458 * a - 0.0638541728 * b).clamp_min(0.0).pow(3)
    s_ = (L - 0.0894841775 * a - 1.2914855480 * b).clamp_min(0.0).pow(3)
    r = +4.0767416621 * l_ - 3.3077115913 * m_ + 0.2309699292 * s_
    g = -1.2684380046 * l_ + 2.6097574011 * m_ - 0.3413193965 * s_
    bl = -0.0041960863 * l_ - 0.7034186147 * m_ + 1.7076147010 * s_
    return _linear_to_srgb(torch.cat([r, g, bl], dim=1))


@torch.no_grad()
def random_hue_rotate(x: torch.Tensor, share: float, gen: torch.Generator | None = None) -> torch.Tensor:
    """在 share 比例的訓練圖上於 OKLab (a, b) 平面隨機旋轉色相，平衡自然照片的綠／藍背景偏態。"""
    if share <= 0.0:
        return x
    b = x.shape[0]
    dev = x.device
    u = torch.rand((b, 1, 1, 1), generator=gen).to(dev) if gen is not None else torch.rand((b, 1, 1, 1), device=dev)
    active = u < share
    if not active.any():
        return x
    ang = (
        (torch.rand((b, 1, 1, 1), generator=gen).to(dev) if gen is not None else torch.rand((b, 1, 1, 1), device=dev))
        * (2.0 * math.pi)
        - math.pi
    )
    ca, sa = torch.cos(ang), torch.sin(ang)
    lab = srgb_to_oklab(x)
    L, a_ch, b_ch = lab[:, 0:1], lab[:, 1:2], lab[:, 2:3]
    a_rot = ca * a_ch - sa * b_ch
    b_rot = sa * a_ch + ca * b_ch
    rotated = oklab_to_srgb(torch.cat([L, a_rot, b_rot], dim=1))
    return torch.where(active, rotated, x)


@torch.no_grad()
def random_grayscale_and_desaturate(
    x: torch.Tensor,
    gray_share: float = 0.0,
    desat_share: float = 0.0,
    gen: torch.Generator | None = None,
) -> torch.Tensor:
    """線上純黑白（R=G=B=Y）與低飽和度增強：
    解決 CC0 自然照片訓練集純灰階占比 0.00% 導致高頻黑白邊緣（招牌、建築窗格、人群）在窄瓶頸下產生亮色串擾（假色色塊）的問題。
    """
    if gray_share <= 0.0 and desat_share <= 0.0:
        return x
    b = x.shape[0]
    dev = x.device
    u = torch.rand((b, 1, 1, 1), generator=gen).to(dev) if gen is not None else torch.rand((b, 1, 1, 1), device=dev)
    is_gray = u < gray_share
    is_desat = (~is_gray) & (u < (gray_share + desat_share))
    if not (is_gray.any() or is_desat.any()):
        return x
    y = (0.299 * x[:, 0:1] + 0.587 * x[:, 1:2] + 0.114 * x[:, 2:3]).expand_as(x)
    out = torch.where(is_gray, y, x)
    if is_desat.any():
        sat = (
            (torch.rand((b, 1, 1, 1), generator=gen).to(dev) if gen is not None else torch.rand((b, 1, 1, 1), device=dev))
            * 0.45
            + 0.06
        )
        muted = (y + sat * (x - y)).clamp(0.0, 1.0)
        out = torch.where(is_desat, muted, out)
    return out


def achromatic_null_chroma_loss(pred: torch.Tensor, target: torch.Tensor) -> torch.Tensor:
    """無彩色零色度正交損失 [B]：
    僅在原圖局部 5x5 鄰域皆嚴格屬於無彩色中性灰（max(|Cb|, |Cr|) < 0.010，約 2.5/255）的區域啟動，
    完全不觸碰自然彩色照片的低彩度暗部與色斑邊界，同時強力壓制純黑白照片上像素級、4x4 與 8x8 區塊級的 (Cb^2 + Cr^2)。
    """
    p_c = _srgb_to_cbcr(pred)
    t_c = _srgb_to_cbcr(target)
    t_local = F.max_pool2d(t_c.abs().max(dim=1, keepdim=True).values, kernel_size=3, stride=1, padding=1)
    w1 = ((0.016 - t_local) / 0.012).clamp(0.0, 1.0)
    px_term = (p_c.pow(2).sum(dim=1, keepdim=True) * w1).mean(dim=(1, 2, 3))

    p_c4 = F.avg_pool2d(p_c, 4)
    w4 = F.avg_pool2d(w1, 4).pow(2)
    blk4_term = (p_c4.pow(2).sum(dim=1, keepdim=True) * w4).mean(dim=(1, 2, 3))

    p_c8 = F.avg_pool2d(p_c, 8)
    w8 = F.avg_pool2d(w1, 8).pow(2)
    blk8_term = (p_c8.pow(2).sum(dim=1, keepdim=True) * w8).mean(dim=(1, 2, 3))

    return px_term + 2.0 * blk4_term + 3.0 * blk8_term


def _srgb_to_cbcr(rgb: torch.Tensor) -> torch.Tensor:
    r, g, b = rgb[:, 0:1], rgb[:, 1:2], rgb[:, 2:3]
    y = 0.299 * r + 0.587 * g + 0.114 * b
    return torch.cat([(b - y) / 1.772, (r - y) / 1.402], dim=1)


def oklab_hi8_chroma_loss(pred: torch.Tensor, target: torch.Tensor) -> torch.Tensor:
    """逐張計算線性全頻帶 YCbCr 色度 MSE [B]。
    採用對 sRGB 100% 線性且不含高通減法的全頻帶 CbCr MSE：
    1) 徹底消除低 SNR 雜訊下非線性空間的 Jensen 彩度增益膨脹，以及高通項在 r=4px 圓斑中心的吉布斯超調（確保 E4 穩定 <= 7%）；
    2) 直接最小化與 C8 同空間的 CbCr 誤差，同時配合 r=1.4..3.2px 微色斑增強拉升 r=2px 紅斑保留率。
    """
    p_c = _srgb_to_cbcr(pred)
    t_c = _srgb_to_cbcr(target)
    return 0.50 * (p_c - t_c).pow(2).mean(dim=(1, 2, 3))


def luma_strong_edge_loss(pred: torch.Tensor, target: torch.Tensor) -> torch.Tensor:
    """逐張計算原圖相鄰亮度差 >= 16/255 處的 1-px 亮度梯度 MSE [B]。
    採用 L2 梯度平方誤差，不破壞低 SNR 條件期望（不損 Y-SSIM），同時在全網未凍結下強化編解碼器的強邊緣與字幕筆畫相位。
    """
    py = 0.299 * pred[:, 0] + 0.587 * pred[:, 1] + 0.114 * pred[:, 2]
    ty = 0.299 * target[:, 0] + 0.587 * target[:, 1] + 0.114 * target[:, 2]
    dx_p, dx_t = py[:, :, 1:] - py[:, :, :-1], ty[:, :, 1:] - ty[:, :, :-1]
    dy_p, dy_t = py[:, 1:, :] - py[:, :-1, :], ty[:, 1:, :] - ty[:, :-1, :]
    mx = (dx_t.abs() >= (16.0 / 255.0)).float()
    my = (dy_t.abs() >= (16.0 / 255.0)).float()
    num = ((dx_p - dx_t).pow(2) * mx).sum(dim=(1, 2)) + ((dy_p - dy_t).pow(2) * my).sum(dim=(1, 2))
    den = (mx.sum(dim=(1, 2)) + my.sum(dim=(1, 2))).clamp_min(16.0)
    return num / den


def _gaussian_11_smooth(a: torch.Tensor) -> torch.Tensor:
    """與评测標準一致的 11x11 (sigma=1.5) 可分離高斯平滑（無邊界填補，輸出 [B, C, H-10, W-10]）。"""
    coords = torch.arange(-5.0, 6.0, device=a.device, dtype=a.dtype)
    g = torch.exp(-(coords * coords) / (2.0 * 1.5 * 1.5))
    g = g / g.sum()
    c = a.shape[1]
    kh = g.view(1, 1, 1, 11).expand(c, 1, 1, 11)
    kv = g.view(1, 1, 11, 1).expand(c, 1, 11, 1)
    return F.conv2d(F.conv2d(a, kh, groups=c), kv, groups=c)


def low_snr_perceptual_c8_loss(pred: torch.Tensor, target: torch.Tensor) -> torch.Tensor:
    """逐張計算低訊雜比 (-3 ~ 11 dB) 11x11 高斯 Y-SSIM + 雙尺度 Charbonnier 邊緣 + 8x8 區塊色偏 C8 聯合損失 [B]。
    專門解決純 L2 RGB MSE 在 5 dB 下抹平暗部葉片紋理（Y-SSIM 偏低）與平坦天空 8x8 色塊斑駁（C8 偏高）的視覺盲點。
    """
    y = 0.299 * pred[:, 0:1] + 0.587 * pred[:, 1:2] + 0.114 * pred[:, 2:3]
    t = 0.299 * target[:, 0:1] + 0.587 * target[:, 1:2] + 0.114 * target[:, 2:3]
    d = y - t

    def _avg(z: torch.Tensor) -> torch.Tensor:
        return z.mean(dim=(1, 2, 3))

    def _char(z: torch.Tensor) -> torch.Tensor:
        return (z.square() + 2.5e-5).sqrt() - 0.005

    def _edge(z: torch.Tensor) -> torch.Tensor:
        return 0.5 * (_avg(_char(z[:, :, 1:] - z[:, :, :-1])) + _avg(_char(z[:, :, :, 1:] - z[:, :, :, :-1])))

    # 11x11 (sigma=1.5) 高斯 Y-SSIM 結構損失（1 - SSIM）
    mx = _gaussian_11_smooth(t)
    my = _gaussian_11_smooth(y)
    vx = (_gaussian_11_smooth(t * t) - mx * mx).clamp_min(0.0)
    vy = (_gaussian_11_smooth(y * y) - my * my).clamp_min(0.0)
    cov = _gaussian_11_smooth(t * y) - mx * my
    c1, c2 = 0.01 ** 2, 0.03 ** 2
    ssim_map = ((2.0 * mx * my + c1) / (mx * mx + my * my + c1)) * ((2.0 * cov + c2) / (vx + vy + c2))
    one_minus_ssim = (1.0 - ssim_map).mean(dim=(1, 2, 3)).clamp_min(0.0)

    chroma_px = _avg((pred - target - d).square())
    dcbcr_8 = F.avg_pool2d(_srgb_to_cbcr(pred) - _srgb_to_cbcr(target), 8)
    c8_blk = (dcbcr_8.square().sum(dim=1) + 2.5e-5).sqrt().mean(dim=(1, 2)) - 0.005

    luma_term = (
        _avg(d.square() * (1.0 + 0.30 * (t < 0.25).float()))
        + 0.028 * _avg(_char(d))
        + 0.35 * _avg(d).square()
    )
    grad_term = _edge(d) + 0.45 * _edge(F.avg_pool2d(d, 2))
    return luma_term + 0.90 * chroma_px + 0.11 * c8_blk + 0.055 * grad_term + 0.022 * one_minus_ssim


# ---------------------------------------------------------------------------
# 2. 線上 0..7 px 相位抖動與 100% 無版權程序化微色斑／雙峰剪影增強
# ---------------------------------------------------------------------------

def crop_with_phase_jitter(
    raw_bhwc: torch.Tensor,
    target_h: int,
    target_w: int,
    jitter_px: int = 3,
    gen: torch.Generator | None = None,
) -> torch.Tensor:
    """將 [B, H_in, W_in, 3] uint8 轉為 [B, 3, target_h, target_w] float [0,1]。
    - 若輸入已預留邊距（H_in > target_h, W_in > target_w，如 +8 px），直接逐張隨機取 0..(W_in-target_w) 真實像素偏移；
    - 若輸入剛好等於 (target_h, target_w)（相容既有 train_192.npy / train_288.npy），以 reflect pad 做 ±jitter_px 次格網相位抖動。
    """
    b, h_in, w_in, _ = raw_bhwc.shape
    dev = raw_bhwc.device
    x = raw_bhwc.permute(0, 3, 1, 2).contiguous().float().div(255.0)
    if h_in == target_h and w_in == target_w:
        if jitter_px <= 0:
            return x
        x = F.pad(x, (jitter_px, jitter_px, jitter_px, jitter_px), mode="reflect")
        h_in, w_in = x.shape[2], x.shape[3]

    max_dy = h_in - target_h
    max_dx = w_in - target_w
    if max_dy < 0 or max_dx < 0:
        raise ValueError(f"輸入影像 ({w_in}x{h_in}) 小於目標尺寸 ({target_w}x{target_h})")
    if max_dy == 0 and max_dx == 0:
        return x

    if gen is not None:
        dy = torch.randint(0, max_dy + 1, (b,), generator=gen).to(dev)
        dx = torch.randint(0, max_dx + 1, (b,), generator=gen).to(dev)
    else:
        dy = torch.randint(0, max_dy + 1, (b,), device=dev)
        dx = torch.randint(0, max_dx + 1, (b,), device=dev)

    ys = dy[:, None] + torch.arange(target_h, device=dev)[None, :]  # [B, target_h]
    xs = dx[:, None] + torch.arange(target_w, device=dev)[None, :]  # [B, target_w]
    batch_idx = torch.arange(b, device=dev)[:, None, None]
    # [B, 3, H_in, W_in] -> [B, target_h, target_w, 3] -> [B, 3, target_h, target_w]
    cropped = x.permute(0, 2, 3, 1)[batch_idx, ys[:, :, None], xs[:, None, :]]
    return cropped.permute(0, 3, 1, 2).contiguous()


@torch.no_grad()
def add_procedural_spots_and_silhouettes(
    x: torch.Tensor,
    spot_share: float = 0.06,
    silhouette_share: float = 0.03,
    gen: torch.Generator | None = None,
    return_core_mask: bool = False,
    allow_micro_spots: bool = True,
) -> torch.Tensor | tuple[torch.Tensor, torch.Tensor]:
    """100% 程序化無版權合成增強：
    1) spot_share：在自然影像上以無重疊抖動格網配置 r = 1.6..2.4 px 與 r = 3.7..4.6 px 的全色相對手色色斑（直接監督 E2 與零吉布斯超調 E4）
    2) silhouette_share：產生純 [0, 1] 雙峰高反差幾何剪影（圓、矩形），直接補強 Mode 14 test_silhouette_fading
    """
    b, _, h, w = x.shape
    dev = x.device
    core_mask = torch.zeros((b, 1, h, w), device=dev, dtype=torch.float32)
    if spot_share <= 0.0 and silhouette_share <= 0.0:
        return (x, core_mask) if return_core_mask else x

    def _rand(*sh):
        return torch.rand(sh, generator=gen).to(dev) if gen is not None else torch.rand(sh, device=dev)

    out = x.clone()
    yy = torch.arange(h, device=dev, dtype=torch.float32)[None, :, None]  # [1, H, 1]
    xx = torch.arange(w, device=dev, dtype=torch.float32)[None, None, :]  # [1, 1, W]

    # (A) 無重疊抖動格網雙半徑高彩度色斑（避免後畫底襯覆蓋先畫色斑，並回傳斑點平坦核心遮罩供無超調定標）
    if spot_share > 0.0:
        use_spot = _rand(b) < spot_share
        if use_spot.any():
            idx = use_spot.nonzero(as_tuple=False).squeeze(1)
            n_s = len(idx)
            patch = out[idx]
            cmask = torch.zeros((n_s, 1, h, w), device=dev, dtype=torch.float32)
            gx = max(2, (w - 12) // 36)
            gy = max(2, (h - 12) // 36)
            cell_w = (w - 12.0) / gx
            cell_h = (h - 12.0) / gy
            cells = [(ix, iy) for iy in range(gy) for ix in range(gx)]
            use_opp_bg = (_rand(n_s, 1, 1, 1) < 0.75).float()
            # Pass 1 & 2 per non-overlapping cell (cell spacing >= 36 px, halo radius <= 12.5 px -> zero cross-cell overwrite)
            for j_sp, (ix, iy) in enumerate(cells):
                jx = (_rand(n_s, 1, 1) - 0.5) * min(16.0, cell_w - 22.0)
                jy = (_rand(n_s, 1, 1) - 0.5) * min(16.0, cell_h - 22.0)
                cx = 6.0 + (ix + 0.5) * cell_w + jx
                cy = 6.0 + (iy + 0.5) * cell_h + jy
                is_micro = (_rand(n_s, 1, 1) < (0.52 if allow_micro_spots else 0.0))
                rad = torch.where(
                    is_micro,
                    _rand(n_s, 1, 1) * 0.85 + 1.55,  # 1.55 ~ 2.40 px (微色斑核心增益拉升)
                    _rand(n_s, 1, 1) * 1.00 + 3.65,  # 3.65 ~ 4.65 px (中色斑核心平坦度壓制吉布斯超調)
                )
                chroma_amp = _rand(n_s, 1, 1, 1) * 0.050 + 0.175
                dist = torch.sqrt((xx - cx).pow(2) + (yy - cy).pow(2))
                ang = _rand(n_s, 1, 1, 1) * (2.0 * math.pi)
                rad_bg = _rand(n_s, 1, 1) * 3.0 + 9.5  # 9.5 ~ 12.5 px 局部對手色底襯（完全落於各自格網單元內）
                alpha_bg = ((rad_bg + 2.0 - dist) / 3.0).clamp(0.0, 1.0)[:, None] * use_opp_bg
                ang_bg = ang + math.pi + (_rand(n_s, 1, 1, 1) - 0.5) * 1.0
                L_bg = _rand(n_s, 1, 1, 1) * 0.16 + 0.38
                c_bg = _rand(n_s, 1, 1, 1) * 0.040 + 0.090
                col_bg = oklab_to_srgb(torch.cat([L_bg, c_bg * torch.cos(ang_bg), c_bg * torch.sin(ang_bg)], dim=1)).clamp(0.12, 0.86)
                patch = patch * (1.0 - 0.85 * alpha_bg) + col_bg * (0.85 * alpha_bg)

                hard = (_rand(n_s, 1, 1) < 0.70).float()
                alpha = torch.where(hard > 0.5, (dist <= rad).float(), (rad + 0.5 - dist).clamp(0.0, 1.0))[:, None]
                L_s = _rand(n_s, 1, 1, 1) * 0.12 + 0.50
                col = oklab_to_srgb(torch.cat([L_s, chroma_amp * torch.cos(ang), chroma_amp * torch.sin(ang)], dim=1)).clamp(0.12, 0.86)
                patch = patch * (1.0 - alpha) + col * alpha
                core_r = torch.clamp(0.62 * rad, min=1.05)
                cmask = torch.maximum(cmask, (dist <= core_r).float()[:, None])
            out[idx] = patch
            core_mask[idx] = cmask

    # (B) 雙峰純黑白／高反差幾何剪影（保護純黑 0 與純白 1 階躍邊緣）
    if silhouette_share > 0.0:
        use_sil = (_rand(b) >= spot_share) & (_rand(b) < silhouette_share)
        if use_sil.any():
            idx = use_sil.nonzero(as_tuple=False).squeeze(1)
            n_g = len(idx)
            invert = (_rand(n_g, 1, 1, 1) < 0.5).float()
            cx = (_rand(n_g, 1, 1) * 0.5 + 0.25) * w
            cy = (_rand(n_g, 1, 1) * 0.5 + 0.25) * h
            rad = (_rand(n_g, 1, 1) * 0.22 + 0.12) * min(h, w)
            circle = ((xx - cx).pow(2) + (yy - cy).pow(2)) <= rad.pow(2)
            bx0 = (_rand(n_g, 1, 1) * 0.6 + 0.1) * w
            by0 = (_rand(n_g, 1, 1) * 0.6 + 0.1) * h
            bw = (_rand(n_g, 1, 1) * 0.25 + 0.08) * w
            bh = (_rand(n_g, 1, 1) * 0.25 + 0.08) * h
            rect = (xx >= bx0) & (xx <= bx0 + bw) & (yy >= by0) & (yy <= by0 + bh)
            fg = (circle ^ rect).float()[:, None].expand(n_g, 3, h, w)
            bimodal = torch.where(invert > 0.5, 1.0 - fg, fg)
            out[idx] = bimodal

    return (out, core_mask) if return_core_mask else out


# ---------------------------------------------------------------------------
# 2b. Clean-Room 開放授權字型疊字庫（預設排除 macOS/Windows 專有系統字型並記錄字型 SHA-256）
# ---------------------------------------------------------------------------

OPEN_LATIN_FONTS = (
    "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
)
OPEN_CJK_FONTS = (
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc",
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/noto/NotoSansCJK-Bold.ttc",
    "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
)


def _sha256_path(path: str) -> str:
    import hashlib
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def make_cleanroom_text_bank(
    count: int,
    width: int,
    height: int,
    seed: int = 1,
    latin_font: str = "",
    cjk_font: str = "",
    allow_system_fonts: bool = False,
):
    """產生 count 張無版權爭議字罩，預設僅允許開放授權字型（Liberation / DejaVu / Noto CJK 或 Pillow 內建），
    拒絕靜默退回 macOS /System/Library/Fonts 下的專有字型，並回傳 (bank_tensor, note, provenance_dict)。
    """
    import os
    import random
    from PIL import Image, ImageDraw, ImageFont

    import hq_common as hq_util

    def pick_font(explicit: str, open_candidates: tuple[str, ...], fallback_candidates: tuple[str, ...], allow_matplotlib: bool):
        if explicit:
            if not os.path.isfile(explicit):
                raise FileNotFoundError(f"指定的字型檔不存在：{explicit}")
            return explicit
        for p in open_candidates:
            if os.path.isfile(p):
                return p
        if allow_matplotlib:
            try:
                import matplotlib
                mp = os.path.join(matplotlib.get_data_path(), "fonts", "ttf", "DejaVuSans-Bold.ttf")
                if os.path.isfile(mp):
                    return mp
            except Exception:
                pass
        if allow_system_fonts:
            for p in fallback_candidates:
                if os.path.isfile(p):
                    return p
        return None

    latin = pick_font(latin_font, OPEN_LATIN_FONTS, hq_util.FONT_PATHS, allow_matplotlib=True)
    cjk = pick_font(cjk_font, OPEN_CJK_FONTS, hq_util.CJK_FONT_PATHS, allow_matplotlib=False)

    def load_f(path, sz):
        if path is not None:
            try:
                return ImageFont.truetype(path, sz)
            except Exception:
                pass
        try:
            return ImageFont.load_default(sz)
        except TypeError:
            return ImageFont.load_default()

    rnd = random.Random(seed)
    bank = np.zeros((count, 1, height, width), dtype=np.uint8)
    for n in range(count):
        im = Image.new("L", (width, height), 0)
        draw = ImageDraw.Draw(im)
        lines = rnd.randint(1, 3)
        sz = max(7, int(height * rnd.uniform(0.045, 0.165)))
        y = rnd.randint(0, max(0, height - int(lines * sz * 1.25) - 1))
        for _ in range(lines):
            use_cjk = (cjk is not None) and (rnd.random() < 0.3)
            txt = hq_util._random_line(rnd, use_cjk)
            fnt = load_f(cjk if use_cjk else latin, sz)
            try:
                l0, t0, r0, b0 = draw.textbbox((0, 0), txt, font=fnt)
            except Exception:
                l0, t0, r0, b0 = 0, 0, sz * len(txt) // 2, sz
            x = rnd.randint(0, max(0, width - (r0 - l0) - 1)) if (r0 - l0) < width else 0
            draw.text((x - l0, y - t0), txt, fill=255, font=fnt)
            y += int(sz * 1.25)
            if y >= height - sz:
                break
        bank[n, 0] = np.asarray(im, dtype=np.uint8)

    prov = {
        "latin_font": {"path": latin, "sha256": _sha256_path(latin)} if latin else {"path": "Pillow-builtin", "sha256": None},
        "cjk_font": {"path": cjk, "sha256": _sha256_path(cjk)} if cjk else None,
        "allow_system_fonts": bool(allow_system_fonts),
    }
    note = f"開放字型：{os.path.basename(latin) if latin else 'Pillow內建'}" + (
        f"、{os.path.basename(cjk)}" if cjk else "（無CJK字型）"
    )
    return torch.from_numpy(bank), note, prov


def make_cleanroom_sstv_ribbon_bank(
    count: int,
    width: int,
    height: int,
    seed: int = 17,
    latin_font: str = "",
    cjk_font: str = "",
) -> tuple[torch.Tensor, torch.Tensor]:
    """產生 count 張 100% 無版權業餘無線電 SSTV／NBeeTV 頂底不透明呼號狀態色帶遮罩 (alpha_bank, band_bank)。"""
    import os
    import random
    from PIL import Image, ImageDraw, ImageFont
    import hq_common as hq_util

    latin = latin_font if (latin_font and os.path.isfile(latin_font)) else None
    if latin is None:
        for p in OPEN_LATIN_FONTS:
            if os.path.isfile(p):
                latin = p
                break
    cjk = cjk_font if (cjk_font and os.path.isfile(cjk_font)) else None
    if cjk is None:
        for p in OPEN_CJK_FONTS:
            if os.path.isfile(p):
                cjk = p
                break

    def load_f(path, sz):
        if path is not None:
            try:
                return ImageFont.truetype(path, sz)
            except Exception:
                pass
        try:
            return ImageFont.load_default(sz)
        except TypeError:
            return ImageFont.load_default()

    rnd = random.Random(seed)
    alpha_bank = np.zeros((count, 1, height, width), dtype=np.uint8)
    band_bank = np.zeros((count, 1, height, width), dtype=np.uint8)

    for n in range(count):
        # 192x144 下有 35% 以 96x72 生成再 2x 最近鄰放大，涵蓋低解析度點陣／放大呼號色帶
        use_2x = (width == 192 and height == 144 and rnd.random() < 0.35)
        rw, rh = (96, 72) if use_2x else (width, height)
        band_h = max(10, int(round(rh * rnd.uniform(0.14, 0.19))))
        at_bottom = rnd.random() < 0.72
        y0 = (rh - band_h) if at_bottom else 0

        band_im = np.zeros((rh, rw), dtype=np.uint8)
        band_im[y0 : y0 + band_h, :] = 255

        im = Image.new("L", (rw, rh), 0)
        draw = ImageDraw.Draw(im)
        use_cjk = (cjk is not None) and (rnd.random() < 0.18)
        txt = hq_util._random_line(rnd, use_cjk)
        sz = max(7, int(round(band_h * rnd.uniform(0.66, 0.85))))
        fnt = load_f(cjk if use_cjk else latin, sz)
        try:
            l0, t0, r0, b0 = draw.textbbox((0, 0), txt, font=fnt)
        except Exception:
            l0, t0, r0, b0 = 0, 0, sz * len(txt) // 2, sz
        tw, th = max(1, r0 - l0), max(1, b0 - t0)
        x_pos = rnd.randint(2, max(2, rw - tw - 2)) if tw + 4 < rw else 1
        y_pos = y0 + max(0, (band_h - th) // 2)
        draw.text((x_pos - l0, y_pos - t0), txt, fill=255, font=fnt)
        al_np = np.asarray(im, dtype=np.uint8)
        # 50% 轉為銳利雙值點陣字，50% 保留抗鋸齒灰階字
        if rnd.random() < 0.50:
            al_np = np.where(al_np >= 110, 255, 0).astype(np.uint8)

        if use_2x:
            al_np = np.repeat(np.repeat(al_np, 2, axis=0), 2, axis=1)
            band_im = np.repeat(np.repeat(band_im, 2, axis=0), 2, axis=1)
        alpha_bank[n, 0] = al_np
        band_bank[n, 0] = band_im

    return torch.from_numpy(alpha_bank), torch.from_numpy(band_bank)


def add_sstv_colored_ribbons(
    x: torch.Tensor,
    alpha_bank: torch.Tensor,
    band_bank: torch.Tensor,
    share: float,
) -> torch.Tensor:
    """在 share 比例的訓練圖頂部或底部貼上 100% 不透明彩色 SSTV 狀態色帶與高反差彩色呼號字元。"""
    if share <= 0.0:
        return x
    b, _, _, _ = x.shape
    dev = x.device
    active = torch.rand((b, 1, 1, 1), device=dev) < share
    if not active.any():
        return x
    pick = torch.randint(0, len(alpha_bank), (b,), device=alpha_bank.device)
    alpha = alpha_bank[pick].to(dev).float().div(255.0)
    band = (band_bank[pick].to(dev).float().div(255.0) > 0.5).float()

    # 多樣化業餘無線電 SSTV 深色／彩色色帶底色（深海軍藍、純黑、深酒紅、深青綠、深紫灰）
    bg_kind = torch.randint(0, 5, (b, 1, 1, 1), device=dev)
    u1 = torch.rand((b, 1, 1, 1), device=dev)
    u2 = torch.rand((b, 1, 1, 1), device=dev)
    bg_navy   = torch.cat([0.05 * u1, 0.06 * u2, 0.16 + 0.30 * torch.rand((b,1,1,1), device=dev)], dim=1)
    bg_black  = torch.cat([0.07 * u1, 0.07 * u1, 0.08 * u2], dim=1)
    bg_maroon = torch.cat([0.18 + 0.28 * u1, 0.05 * u2, 0.06 * torch.rand((b,1,1,1), device=dev)], dim=1)
    bg_teal   = torch.cat([0.04 * u1, 0.14 + 0.22 * u2, 0.14 + 0.22 * torch.rand((b,1,1,1), device=dev)], dim=1)
    bg_slate  = torch.cat([0.12 + 0.16 * u1, 0.08 + 0.12 * u2, 0.18 + 0.24 * torch.rand((b,1,1,1), device=dev)], dim=1)
    bg = torch.where(bg_kind == 0, bg_navy,
         torch.where(bg_kind == 1, bg_black,
         torch.where(bg_kind == 2, bg_maroon,
         torch.where(bg_kind == 3, bg_teal, bg_slate))))

    # 高反差鮮明呼號字色（亮黃、純白、亮青、螢光綠、琥珀橘）
    fg_kind = torch.randint(0, 5, (b, 1, 1, 1), device=dev)
    v1 = torch.rand((b, 1, 1, 1), device=dev)
    fg_yellow = torch.cat([0.92 + 0.08 * v1, 0.88 + 0.12 * torch.rand((b,1,1,1), device=dev), 0.14 * torch.rand((b,1,1,1), device=dev)], dim=1)
    fg_white  = torch.cat([0.92 + 0.08 * v1, 0.92 + 0.08 * v1, 0.92 + 0.08 * v1], dim=1)
    fg_cyan   = torch.cat([0.12 * v1, 0.90 + 0.10 * torch.rand((b,1,1,1), device=dev), 0.90 + 0.10 * torch.rand((b,1,1,1), device=dev)], dim=1)
    fg_lime   = torch.cat([0.20 + 0.20 * v1, 0.92 + 0.08 * torch.rand((b,1,1,1), device=dev), 0.15 * torch.rand((b,1,1,1), device=dev)], dim=1)
    fg_amber  = torch.cat([0.95 + 0.05 * v1, 0.58 + 0.22 * torch.rand((b,1,1,1), device=dev), 0.10 * torch.rand((b,1,1,1), device=dev)], dim=1)
    fg = torch.where(fg_kind == 0, fg_yellow,
         torch.where(fg_kind == 1, fg_white,
         torch.where(fg_kind == 2, fg_cyan,
         torch.where(fg_kind == 3, fg_lime, fg_amber))))

    rib_rgb = bg * (1.0 - alpha) + fg * alpha
    mask = (band * active.float()).expand_as(x)
    return x * (1.0 - mask) + rib_rgb * mask


# ---------------------------------------------------------------------------
# 3. 與 C++ core/src/chanest.cpp + learned_frame.cpp 對齊的物理通道與導頻雜訊估計
# ---------------------------------------------------------------------------

class CppAlignedPhysicalModem(ch.PhysicalOfdmModem):
    """繼承 PhysicalOfdmModem 的精確 OFDM 格點與 2D Wiener 等化，但將接收端 believed_var
    改為與 C++ core/src/chanest.cpp:finish() 及 core/src/learned_frame.cpp:suppress_hq_tones()
    一致的「純導頻殘差估計」，不再洩漏上帝視角的 |h_eff - h_hat|^2 給解碼器。
    """

    def __init__(self, mode_id: int, device: torch.device):
        super().__init__(mode_id, device)
        # 預先建立散佈導頻在 (row, even_col) 上的索引與期望殘差除數 expect = max(1 + 2*G - 2*w_self, 0.05)
        pilot_rows_per_even: list[list[int]] = [[] for _ in range(ch.EVEN_CARRIERS)]
        pilot_expect_per_even: list[list[float]] = [[] for _ in range(ch.EVEN_CARRIERS)]
        pilot_val_per_even: list[list[float]] = [[] for _ in range(ch.EVEN_CARRIERS)]

        w_freq_cpu = self.w_freq.detach().cpu().numpy()
        w_time_cpu = self.w_time.detach().cpu().numpy()  # [25, rows_out, rows_in]
        est_gain_cpu = self.est_gain.detach().cpu().numpy()  # [rows, 49]
        base_grid_cpu = self.base_grid.detach().cpu().numpy()

        for j in range(self.payload_syms):
            row = j + ch.PREAMBLE_SYMS
            for i in range(ch.EVEN_CARRIERS):
                c = 2 * i
                b_bin = ch.FIRST_BIN + c
                if ch._is_pilot(j, b_bin):
                    g_val = float(est_gain_cpu[row, c])
                    w_self = float(w_freq_cpu[c, i].real * w_time_cpu[i, row, row])
                    expect = max(1.0 + (ch.PILOT_AMP ** 2) * g_val - 2.0 * w_self, 0.05)
                    pilot_rows_per_even[i].append(row)
                    pilot_expect_per_even[i].append(expect)
                    pilot_val_per_even[i].append(float(base_grid_cpu[row, c].real))

        max_p = max(len(r) for r in pilot_rows_per_even)
        p_rows = np.zeros((ch.EVEN_CARRIERS, max_p), dtype=np.int64)
        p_valid = np.zeros((ch.EVEN_CARRIERS, max_p), dtype=bool)
        p_expect = np.ones((ch.EVEN_CARRIERS, max_p), dtype=np.float32)
        p_val = np.zeros((ch.EVEN_CARRIERS, max_p), dtype=np.float32)
        p_counts = np.zeros((ch.EVEN_CARRIERS,), dtype=np.float32)
        for i in range(ch.EVEN_CARRIERS):
            cnt = len(pilot_rows_per_even[i])
            p_counts[i] = float(cnt)
            p_rows[i, :cnt] = pilot_rows_per_even[i]
            p_valid[i, :cnt] = True
            p_expect[i, :cnt] = pilot_expect_per_even[i]
            p_val[i, :cnt] = pilot_val_per_even[i]

        self.p_rows = torch.from_numpy(p_rows).to(device)        # [25, P]
        self.p_valid = torch.from_numpy(p_valid).to(device)      # [25, P]
        self.p_expect = torch.from_numpy(p_expect).to(device)    # [25, P]
        self.p_val = torch.from_numpy(p_val).to(device)          # [25, P]
        self.p_counts = torch.from_numpy(p_counts).to(device)    # [25]

        # HQ 奇數載波單音干擾抑制所需的資料格 -> 載波索引 (0..48)
        data_pos = []
        for j in range(self.payload_syms):
            for k in range(ch.FIRST_BIN, ch.LAST_BIN + 1):
                if not ch._is_pilot(j, k):
                    data_pos.append((j + ch.PREAMBLE_SYMS, k - ch.FIRST_BIN))
        val_carriers = [self.val_flat_idx[idx].item() % ch.CARRIERS for idx in range(self.value_cells_used)]
        self.val_carrier_idx = torch.tensor(val_carriers, dtype=torch.long, device=device)

    @torch.no_grad()
    def estimate_cpp_believed_grid(
        self,
        y_rx: torch.Tensor,
        h_hat: torch.Tensor,
        h_hat_pow: torch.Tensor,
        y_eq: torch.Tensor,
        quiet_carriers: bool = True,
    ) -> torch.Tensor:
        """向量化重現 C++ chanest.cpp:finish() 的 row_noise * carrier_noise * (1 + est_gain) / |h_hat|^2，
        並在 HQ 模式套用 learned_frame.cpp:suppress_hq_tones()。
        輸入形狀皆為 [B, G, rows, 49]，回傳 believed_grid [B, G, rows, 49]。
        """
        b, g, rows, _ = y_rx.shape
        dev = y_rx.device
        n_bg = b * g
        yr = y_rx.reshape(n_bg, rows, ch.CARRIERS)
        hh = h_hat.reshape(n_bg, rows, ch.CARRIERS)

        # 取出 25 個偶數載波在散佈導頻列上的觀測值：[N_bg, 25, P]
        even_idx = self.even_cols[None, :, None].expand(n_bg, ch.EVEN_CARRIERS, self.p_rows.shape[1])
        row_idx = self.p_rows[None, :, :].expand(n_bg, -1, -1)
        yr_even = yr[:, :, 0::2]  # [N_bg, rows, 25]
        hh_even = hh[:, :, 0::2]
        yr_p = yr_even.permute(0, 2, 1).gather(2, row_idx)  # [N_bg, 25, P]
        hh_p = hh_even.permute(0, 2, 1).gather(2, row_idx)
        err_p = yr_p - hh_p * self.p_val[None, :, :]
        res = (err_p.real.pow(2) + err_p.imag.pow(2)) / self.p_expect[None, :, :]  # [N_bg, 25, P]
        valid = self.p_valid[None, :, :].expand_as(res)

        # 全幀導頻中位數 global_med [N_bg, 1]
        flat_valid = res.masked_select(valid).reshape(n_bg, -1)
        global_med = flat_valid.median(dim=1, keepdim=True).values.clamp_min(1e-20)  # [N_bg, 1]

        # 各偶數載波中位數：無效格（P 僅差 1 格）填自身均值避免干擾中位數
        carrier_fill = (res * valid.float()).sum(dim=2, keepdim=True) / self.p_counts[None, :, None].clamp_min(1.0)
        res_filled = torch.where(valid, res, carrier_fill)
        med_c = res_filled.median(dim=2).values  # [N_bg, 25]
        ratio_c = med_c / global_med  # [N_bg, 25]

        bad_thresh = 1.0 + 5.0 / torch.sqrt(self.p_counts.clamp_min(1.0))[None, :]
        carrier_bad = torch.where((self.p_counts[None, :] >= 4.0) & (ratio_c > bad_thresh), 1, 0)  # [N_bg, 25]

        # 頻帶兩端乾淨載波偵測（chanest.cpp 1b：最外側 3 個偶數載波合併檢驗 kQuietEdgeMargin = 7.0）
        if quiet_carriers:
            quiet_step_thresh = 1.0 / torch.sqrt(1.0 + 5.0 / torch.sqrt(self.p_counts.clamp_min(1.0)))[None, :]
            for side in ("low", "high"):
                idxs = [0, 1, 2] if side == "low" else [24, 23, 22]
                outer_res = res_filled[:, idxs, :].reshape(n_bg, -1)
                outer_n = float(sum(int(self.p_counts[k].item()) for k in idxs))
                if outer_n >= 12.0:
                    outer_med = outer_res.median(dim=1).values
                    edge_ok = (outer_med / global_med.squeeze(1)) < (1.0 / (1.0 + 7.0 / math.sqrt(outer_n)))
                    if edge_ok.any():
                        order = range(ch.EVEN_CARRIERS) if side == "low" else range(ch.EVEN_CARRIERS - 1, -1, -1)
                        misses = torch.zeros(n_bg, dtype=torch.long, device=dev)
                        stopped = ~edge_ok
                        for i_c in order:
                            already_bad = (carrier_bad[:, i_c] != 0) | (self.p_counts[i_c] < 4.0)
                            stopped = stopped | already_bad
                            is_quiet = (~stopped) & (ratio_c[:, i_c] < quiet_step_thresh[:, i_c])
                            miss_now = (~stopped) & (~is_quiet)
                            misses = torch.where(is_quiet, torch.zeros_like(misses), misses + miss_now.long())
                            carrier_bad[:, i_c] = torch.where(is_quiet, torch.full_like(carrier_bad[:, i_c], 2), carrier_bad[:, i_c])
                            stopped = stopped | (misses >= 2)

        # 第 2 步：逐列突波偵測（排除 carrier_bad != 0 的載波，列平均 > 2.7 * 中位數才視為突波）
        normal_pilot = valid & (carrier_bad[:, :, None] == 0)
        row_sum = torch.zeros((n_bg, rows), device=dev)
        row_cnt = torch.zeros((n_bg, rows), device=dev)
        row_sum.scatter_add_(1, row_idx.reshape(n_bg, -1), (res * normal_pilot.float()).reshape(n_bg, -1))
        row_cnt.scatter_add_(1, row_idx.reshape(n_bg, -1), normal_pilot.float().reshape(n_bg, -1))
        payload_cnt = row_cnt[:, ch.PREAMBLE_SYMS:].clamp_min(1.0)
        payload_mean = row_sum[:, ch.PREAMBLE_SYMS:] / payload_cnt
        # 若整幀所有載波都被標成 bad，退回全導頻列平均
        any_normal = (row_cnt[:, ch.PREAMBLE_SYMS:].sum(dim=1, keepdim=True) > 0)
        row_med = payload_mean.median(dim=1, keepdim=True).values
        row_limit = 2.7 * row_med  # [N_bg, 1]
        calm_row = (payload_mean <= row_limit) & (row_cnt[:, ch.PREAMBLE_SYMS:] > 0)
        base_num = (row_sum[:, ch.PREAMBLE_SYMS:] * calm_row.float()).sum(dim=1, keepdim=True)
        base_den = (row_cnt[:, ch.PREAMBLE_SYMS:] * calm_row.float()).sum(dim=1, keepdim=True)
        base = torch.where(any_normal & (base_den > 0), base_num / base_den.clamp_min(1.0), global_med).clamp_min(1e-20)  # [N_bg, 1]

        row_noise = base.expand(n_bg, rows).clone()
        row_noise[:, ch.PREAMBLE_SYMS:] = torch.where(
            payload_mean > row_limit, payload_mean, base.expand_as(payload_mean)
        )

        # 第 3 步：在沒有突波的列上重算異常／乾淨載波的平均比值，並線性內插奇數載波
        is_calm_full = torch.ones((n_bg, rows), dtype=torch.bool, device=dev)
        is_calm_full[:, ch.PREAMBLE_SYMS:] = payload_mean <= row_limit
        calm_at_p = is_calm_full.gather(1, row_idx.reshape(n_bg, -1)).reshape_as(res) & valid
        c_mean = (res * calm_at_p.float()).sum(dim=2) / calm_at_p.float().sum(dim=2).clamp_min(1.0)
        raw_ratio = c_mean / base
        even_ratio = torch.ones((n_bg, ch.EVEN_CARRIERS), device=dev)
        even_ratio = torch.where(carrier_bad == 1, raw_ratio.clamp_min(1.0), even_ratio)
        even_ratio = torch.where(carrier_bad == 2, raw_ratio.clamp(0.01, 1.0), even_ratio)

        carrier_noise = torch.ones((n_bg, ch.CARRIERS), device=dev)
        carrier_noise[:, 0::2] = even_ratio
        carrier_noise[:, 1::2] = 0.5 * (even_ratio[:, :-1] + even_ratio[:, 1:])

        noise_grid = (
            row_noise[:, :, None] * carrier_noise[:, None, :] * (1.0 + self.est_gain[None, :, :])
        ).reshape(b, g, rows, ch.CARRIERS) / h_hat_pow.clamp_min(1e-12)

        # HQ 奇數載波單音抑制（對齊 learned_frame.cpp:suppress_hq_tones）
        if self.groups > 1:
            eq_flat = y_eq.reshape(n_bg, rows * ch.CARRIERS).index_select(1, self.val_flat_idx)
            nv_flat = noise_grid.reshape(n_bg, rows * ch.CARRIERS).index_select(1, self.val_flat_idx)
            cell_ratio = (eq_flat.real.pow(2) + eq_flat.imag.pow(2)) / (1.0 + nv_flat)
            p_sum = torch.zeros((n_bg, ch.CARRIERS), device=dev)
            c_cnt = torch.zeros((n_bg, ch.CARRIERS), device=dev)
            s_cnt = torch.zeros((n_bg, ch.CARRIERS), device=dev)
            c_idx_exp = self.val_carrier_idx[None, :].expand_as(cell_ratio)
            p_sum.scatter_add_(1, c_idx_exp, cell_ratio)
            c_cnt.scatter_add_(1, c_idx_exp, torch.ones_like(cell_ratio))
            s_cnt.scatter_add_(1, c_idx_exp, (cell_ratio > 4.0).float())
            p_mean = p_sum / c_cnt.clamp_min(1.0)
            odd_bad = torch.zeros((n_bg, ch.CARRIERS), dtype=torch.bool, device=dev)
            odd_pow = p_mean[:, 1:-1:2]
            neighbor_max = torch.maximum(p_mean[:, 0:-2:2], p_mean[:, 2::2])
            strong_ok = (4.0 * s_cnt[:, 1:-1:2]) >= float(self.payload_syms)
            odd_bad[:, 1:-1:2] = strong_ok & (odd_pow > 8.0) & (odd_pow > 4.0 * neighbor_max)
            if odd_bad.any():
                tone_mult = p_mean.reshape(b, g, 1, ch.CARRIERS)
                odd_mask = odd_bad.reshape(b, g, 1, ch.CARRIERS)
                noise_grid = torch.where(odd_mask, tone_mult * (1.0 + noise_grid) - 1.0, noise_grid)

        return noise_grid.clamp(1e-6, 1e4)

    def forward_physical_cpp(
        self,
        z: torch.Tensor,
        layout: ch.Layout,
        profile: dict,
        gen: torch.Generator | None = None,
        fixed_regime: str | None = None,
        fixed_snr_db: float | None = None,
        fixed_tone_hz: float | None = None,
        fixed_tone_db: float | None = None,
    ):
        """與 forward_physical 相同的可微分 OFDM + Watterson 短波物理層，但回傳：
        (y_vals, cpp_believed_var, mask, papr_excess, snr_3k_flat)
        其中 snr_3k_flat [B] 供訓練端做跨 SNR 動態誤差平衡（snr-balance）。
        """
        b = z.shape[0]
        g = self.groups
        dev = self.dev

        def rand(*sh):
            return torch.rand(sh, generator=gen, device="cpu").to(dev) if gen is not None else torch.rand(sh, device=dev)

        def randn(*sh):
            return torch.randn(sh, generator=gen, device="cpu").to(dev) if gen is not None else torch.randn(sh, device=dev)

        def unif(sh, lo, hi):
            return lo + (hi - lo) * rand(*sh)

        zg = z.reshape(b, g, self.group_values)
        val_cells = torch.complex(zg.index_select(2, self.val_order_re), zg.index_select(2, self.val_order_im))
        hdr_bits = (rand(b, g, ch.HEADER_CELLS, 2) > 0.5).float() * 2.0 - 1.0
        hdr_cells = torch.complex(hdr_bits[..., 0], hdr_bits[..., 1]) * (1.0 / math.sqrt(2.0))

        grid_flat = self.base_grid.reshape(1, 1, self.rows * ch.CARRIERS).expand(b, g, -1).clone()
        grid_flat.scatter_(2, self.hdr_flat_idx.view(1, 1, -1).expand(b, g, -1), hdr_cells)
        grid_flat.scatter_(2, self.val_flat_idx.view(1, 1, -1).expand(b, g, -1), val_cells)
        x_grid = grid_flat.reshape(b, g, self.rows, ch.CARRIERS)

        spec256 = torch.zeros((b, g, self.rows, ch.FFT_SIZE), dtype=torch.complex64, device=dev)
        spec256[..., ch.FIRST_BIN : ch.LAST_BIN + 1] = x_grid
        wave = torch.fft.ifft(spec256, n=ch.FFT_SIZE, dim=-1) * float(ch.FFT_SIZE)
        rms = math.sqrt(ch.MEAN_SYM_POWER)
        env = torch.abs(wave)
        papr_excess = F.relu(env / rms - 2.6).pow(2).mean()

        awgn_share = float(profile.get("awgn_share", 0.25))
        u_reg_pre = rand(b) if fixed_regime is None else None

        if fixed_regime == "clip_ssb":
            do_clip = torch.ones((b, 1, 1, 1), device=dev)
            clip_db = torch.full((b, 1, 1, 1), 4.2, device=dev)
        elif fixed_regime is not None:
            do_clip = torch.zeros((b, 1, 1, 1), device=dev)
            clip_db = torch.full((b, 1, 1, 1), 20.0, device=dev)
        else:
            clip_share = float(profile.get("clip_share", 0.25))
            sky_mask = (u_reg_pre >= awgn_share)[:, None, None, None]
            do_clip = ((rand(b, 1, 1, 1) < clip_share) & sky_mask).float()
            clip_db = unif((b, 1, 1, 1), 4.5, 9.5)

        limit = rms * torch.pow(10.0, clip_db / 20.0)
        wave = torch.where(do_clip > 0.5, wave * (limit / env.clamp_min(1e-6)).clamp(max=1.0), wave)
        x_tx = (torch.fft.fft(wave, n=ch.FFT_SIZE, dim=-1) / float(ch.FFT_SIZE))[..., ch.FIRST_BIN : ch.LAST_BIN + 1]

        total_rows = g * self.rows
        t_sec = (torch.arange(total_rows, device=dev, dtype=torch.float32) * float(ch.SYM_SECONDS))[None, :]
        f_hz = self.carrier_hz[None, :]

        if fixed_regime is not None:
            reg = fixed_regime
            if reg == "awgn":
                fading_on = torch.zeros(b, dtype=torch.bool, device=dev)
                tau1_ms, dop_hz = torch.zeros(b, device=dev), torch.full((b,), 0.1, device=dev)
            elif reg == "mpg":
                fading_on = torch.ones(b, dtype=torch.bool, device=dev)
                tau1_ms, dop_hz = torch.full((b,), 0.5, device=dev), torch.full((b,), 0.1, device=dev)
            elif reg in ("mpp", "ov1_mpp", "ov2_mpp", "clip_ssb"):
                fading_on = torch.ones(b, dtype=torch.bool, device=dev)
                tau1_ms, dop_hz = torch.full((b,), 2.0, device=dev), torch.full((b,), 1.0, device=dev)
            elif reg == "mppa":
                fading_on = torch.ones(b, dtype=torch.bool, device=dev)
                tau1_ms, dop_hz = torch.full((b,), 3.0, device=dev), torch.full((b,), 1.0, device=dev)
            elif reg == "mpd":
                fading_on = torch.ones(b, dtype=torch.bool, device=dev)
                tau1_ms, dop_hz = torch.full((b,), 4.0, device=dev), torch.full((b,), 2.0, device=dev)
            else:
                raise ValueError(f"Unknown fixed_regime={reg}")
            tau2_ms = torch.zeros(b, device=dev)
            p0_w, p1_w, p2_w = torch.full((b,), 0.5, device=dev), torch.full((b,), 0.5, device=dev), torch.zeros(b, device=dev)
            timing_ms, res_df, res_drift = torch.zeros(b, device=dev), torch.zeros(b, device=dev), torch.zeros(b, device=dev)
        else:
            fading_on = u_reg_pre >= awgn_share
            u_sky = ((u_reg_pre - awgn_share) / max(1e-6, 1.0 - awgn_share)).clamp(0.0, 1.0)
            tau1_ms = torch.where(
                u_sky < 0.16, torch.full((b,), 0.5, device=dev),
                torch.where(
                    u_sky < 0.36, torch.full((b,), 1.0, device=dev),
                    torch.where(
                        u_sky < 0.64, torch.full((b,), 2.0, device=dev),
                        torch.where(
                            u_sky < 0.80, torch.full((b,), 3.0, device=dev),
                            torch.where(u_sky < 0.90, torch.full((b,), 4.0, device=dev), unif((b,), 0.25, 4.6)),
                        ),
                    ),
                ),
            )
            dop_hz = torch.where(
                u_sky < 0.16, torch.full((b,), 0.1, device=dev),
                torch.where(
                    u_sky < 0.36, torch.full((b,), 0.5, device=dev),
                    torch.where(
                        u_sky < 0.80, torch.full((b,), 1.0, device=dev),
                        torch.where(u_sky < 0.90, torch.full((b,), 2.0, device=dev), torch.pow(10.0, unif((b,), -1.3, 0.40))),
                    ),
                ),
            )
            has_ray3 = fading_on & (u_sky >= 0.90) & (rand(b) < 0.45)
            tau2_ms = tau1_ms + unif((b,), 0.5, 1.8)
            imb_db = torch.where(u_sky >= 0.90, unif((b,), -5.0, 5.0), unif((b,), -1.5, 1.5))
            r1 = torch.pow(10.0, imb_db / 10.0)
            r2 = torch.where(has_ray3, unif((b,), 0.15, 0.45), torch.zeros(b, device=dev))
            tot_r = 1.0 + r1 + r2
            p0_w, p1_w, p2_w = 1.0 / tot_r, r1 / tot_r, r2 / tot_r
            timing_ms = torch.where(fading_on, unif((b,), -0.28, 0.42), torch.zeros(b, device=dev))
            res_df = torch.where(fading_on, unif((b,), -0.14, 0.14), torch.zeros(b, device=dev))
            res_drift = torch.where(fading_on, unif((b,), -0.22, 0.22), torch.zeros(b, device=dev))

        m_sin = 12
        sigma_f = (dop_hz / 2.0)[:, None, None]

        def rayleigh_path(power_w: torch.Tensor):
            freqs = randn(b, 1, m_sin) * sigma_f
            phases = unif((b, 1, m_sin), 0.0, 2.0 * math.pi)
            amps = torch.complex(randn(b, 1, m_sin), randn(b, 1, m_sin)) * torch.sqrt(
                (power_w.clamp_min(0.0) / (2.0 * m_sin))[:, None, None]
            )
            ang = 2.0 * math.pi * freqs * t_sec[:, :, None] + phases
            return (amps * torch.polar(torch.ones_like(ang), ang)).sum(dim=-1)

        g0, g1, g2 = rayleigh_path(p0_w), rayleigh_path(p1_w), rayleigh_path(p2_w)
        phase1 = -2.0 * math.pi * (tau1_ms[:, None] * 1e-3) * f_hz
        phase2 = -2.0 * math.pi * (tau2_ms[:, None] * 1e-3) * f_hz
        h_fading = (
            g0[:, :, None]
            + g1[:, :, None] * torch.polar(torch.ones_like(phase1), phase1)[:, None, :]
            + g2[:, :, None] * torch.polar(torch.ones_like(phase2), phase2)[:, None, :]
        )
        h_tf = torch.where(fading_on[:, None, None], h_fading, torch.ones_like(h_fading))

        t_local = (
            (torch.arange(self.rows, device=dev, dtype=torch.float32) - 0.5 * float(self.rows - 1)) * float(ch.SYM_SECONDS)
        ).repeat(g)[None, :]
        phi_tot = (
            2.0 * math.pi * (res_df[:, None] * t_local + 0.5 * res_drift[:, None] * t_local.pow(2))[:, :, None]
            + (-2.0 * math.pi * (timing_ms[:, None] * 1e-3) * f_hz)[:, None, :]
        )
        h_tf = h_tf * torch.polar(torch.ones_like(phi_tot), phi_tot)

        if fixed_regime == "clip_ssb":
            use_ssb = torch.ones((b, 1), device=dev)
            f_lo, f_hi, tilt_db = torch.full((b, 1), 430.0, device=dev), torch.full((b, 1), 2380.0, device=dev), torch.zeros((b, 1), device=dev)
        elif fixed_regime is not None:
            use_ssb = torch.zeros((b, 1), device=dev)
            f_lo, f_hi, tilt_db = torch.full((b, 1), 250.0, device=dev), torch.full((b, 1), 2750.0, device=dev), torch.zeros((b, 1), device=dev)
        else:
            ssb_share = float(profile.get("ssb_share", 0.25))
            use_ssb = ((rand(b, 1) < ssb_share) & fading_on[:, None]).float()
            f_lo, f_hi, tilt_db = unif((b, 1), 270.0, 410.0), unif((b, 1), 2360.0, 2700.0), unif((b, 1), -1.5, 1.5)

        low_drop_db = -18.0 * F.relu((f_lo - f_hz) / 95.0).pow(1.6)
        high_drop_db = -20.0 * F.relu((f_hz - f_hi) / 140.0).pow(1.6)
        pass_tilt_db = tilt_db * ((f_hz - 1500.0) / 1125.0)
        ssb_amp = torch.pow(10.0, torch.clamp(low_drop_db + high_drop_db + pass_tilt_db, min=-26.0) / 20.0)
        edge_disp = 0.45 * (F.relu((f_lo - f_hz) / 95.0) - F.relu((f_hz - f_hi) / 140.0))
        ssb_resp = torch.where(use_ssb > 0.5, torch.polar(ssb_amp, edge_disp), torch.ones((b, ch.CARRIERS), dtype=torch.complex64, device=dev))
        h_tf = (h_tf * ssb_resp[:, None, :]).reshape(b, g, self.rows, ch.CARRIERS)

        if fixed_snr_db is not None:
            snr_3k = torch.full((b, 1, 1, 1), float(fixed_snr_db), device=dev)
            is_v1 = torch.full((b, 1, 1, 1), fixed_regime == "ov1_mpp", dtype=torch.bool, device=dev)
            is_v2 = torch.full((b, 1, 1, 1), fixed_regime == "ov2_mpp", dtype=torch.bool, device=dev)
            v1_gain_db = torch.full((b, 1, 1, 1), -2.0, device=dev)
            v2_gain_db = torch.full((b, 1, 1, 1), -4.5 if self.mode_id == 11 else -3.0, device=dev)
            v1_bpf = torch.zeros((b, 1, 1, 1), dtype=torch.bool, device=dev)
            imp_active = torch.zeros((b, g, self.rows, 1), device=dev)
            imp_var = torch.zeros((b, 1, 1, 1), device=dev)
        else:
            v1_share = float(profile.get("v1_share", 0.16))
            v2_share = float(profile.get("v2_share", 0.20))
            u_ov = rand(b, 1, 1, 1)
            is_v1 = u_ov < v1_share
            is_v2 = (u_ov >= v1_share) & (u_ov < v1_share + v2_share)
            ov_lo, ov_hi = profile.get("overlay_snr", (0.0, 28.0))
            snr_lo, snr_hi = float(profile.get("snr_lo", -6.0)), float(profile.get("snr_hi", 28.0))
            snr_3k = torch.where(is_v1 | is_v2, unif((b, 1, 1, 1), ov_lo, ov_hi), unif((b, 1, 1, 1), snr_lo, snr_hi))
            v1_gain_db = unif((b, 1, 1, 1), -4.0, 0.5)
            v2_gain_db = unif((b, 1, 1, 1), -5.5, -1.5)
            v1_bpf = rand(b, 1, 1, 1) < 0.35

            imp_share = float(profile.get("impulse_share", 0.15))
            has_imp = (rand(b, 1, 1, 1) < imp_share).float()
            trig = (rand(b * g, 1, self.rows) < 0.035).float()
            imp_active = F.max_pool1d(trig, kernel_size=3, stride=1, padding=1).reshape(b, g, self.rows, 1) * has_imp
            imp_var = torch.pow(10.0, unif((b, 1, 1, 1), 12.0, 24.0) / 10.0) * (ch.MEAN_SYM_POWER / 64.0)

        sigma2_bin = (ch.MEAN_SYM_POWER / 64.0) * torch.pow(10.0, -snr_3k / 10.0)
        ssb_pow = torch.abs(ssb_resp)[:, None, None, :].pow(2)
        thermal_var = sigma2_bin * (0.996 * ssb_pow + 0.004)
        h_pow = torch.abs(h_tf).pow(2)
        v1_prof = torch.where(v1_bpf, self.v1_prof_on[None, None, None, :], self.v1_prof_off[None, None, None, :])
        v1_var = h_pow * v1_prof * torch.pow(10.0, v1_gain_db / 10.0)
        v2_var = h_pow * self.v2_prof[None, None, None, :] * torch.pow(10.0, v2_gain_db / 10.0)
        voice_var = torch.where(is_v1, v1_var, torch.where(is_v2, v2_var, torch.zeros_like(h_pow)))
        isi_excess = (F.relu(tau1_ms - 3.6).pow(2) * 0.012 + F.relu(dop_hz - 1.3).pow(2) * 0.006)[:, None, None, None] * h_pow

        total_cell_var = thermal_var + voice_var + imp_active * imp_var * ssb_pow + isi_excess
        noise_complex = torch.complex(randn(b, g, self.rows, ch.CARRIERS), randn(b, g, self.rows, ch.CARRIERS)) * torch.sqrt(
            total_cell_var / 2.0
        )

        # 連續窄頻單音干擾 QRM（含非整數頻格 Dirichlet 頻譜洩漏與跨符號相位遞進，對齊 sim/channel.cpp）
        tone_grid = None
        tone_share = float(profile.get("tone_share", 0.0)) if fixed_regime is None else 0.0
        if fixed_tone_hz is not None or tone_share > 0.0:
            if fixed_tone_hz is not None:
                has_tone = torch.ones((b,), dtype=torch.bool, device=dev)
                tone_hz = torch.full((b,), float(fixed_tone_hz), device=dev)
                tone_db = torch.full((b,), float(fixed_tone_db if fixed_tone_db is not None else 6.0), device=dev)
            else:
                has_tone = rand(b) < tone_share
                tone_hz = unif((b,), 350.0, 2650.0)
                t_lo, t_hi = profile.get("tone_db", (-2.0, 9.0))
                tone_db = unif((b,), float(t_lo), float(t_hi))
            if has_tone.any():
                df_hz = float(ch.SAMPLE_RATE) / float(ch.FFT_SIZE)
                f_bin = tone_hz / df_hz  # [B]
                bins = torch.arange(ch.FIRST_BIN, ch.LAST_BIN + 1, device=dev, dtype=torch.float32)  # [49]
                delta = f_bin[:, None] - bins[None, :]  # [B, 49]
                near_zero = delta.abs() < 1e-5
                safe_d = torch.where(near_zero, torch.ones_like(delta), delta)
                mag = torch.sin(math.pi * safe_d) / (float(ch.FFT_SIZE) * torch.sin(math.pi * safe_d / float(ch.FFT_SIZE)))
                ang = math.pi * safe_d * ((float(ch.FFT_SIZE) - 1.0) / float(ch.FFT_SIZE))
                dirichlet = torch.where(near_zero, torch.ones_like(delta, dtype=torch.complex64), torch.polar(mag, ang))
                phi0 = unif((b, 1), 0.0, 2.0 * math.pi)
                sym_phi = phi0 + 2.0 * math.pi * tone_hz[:, None] * t_sec  # [B, G*R]
                sym_rot = torch.polar(torch.ones_like(sym_phi), sym_phi).reshape(b, g, self.rows, 1)
                amp = torch.sqrt(float(ch.MEAN_SYM_POWER) * torch.pow(10.0, tone_db / 10.0)) * has_tone.float()
                tone_grid = amp[:, None, None, None] * sym_rot * dirichlet[:, None, None, :] * ssb_resp[:, None, None, :]

        y_rx = h_tf * x_tx + noise_complex + (tone_grid if tone_grid is not None else 0.0)

        # 2D Wiener 導頻內插與 ZF 等化
        y_even = y_rx.index_select(3, self.even_cols)
        ls_est = y_even * self.known_inv[None, None, :, :]
        he = torch.einsum("iro,bgri->bgoi", self.w_time_c, ls_est)
        h_hat = torch.einsum("ci,bgri->bgrc", self.w_freq, he)
        h_hat_pow = (h_hat.real.pow(2) + h_hat.imag.pow(2)).clamp_min(1e-8)
        y_eq = y_rx * torch.conj(h_hat) / h_hat_pow

        # 核心差異：使用與 C++ chanest.cpp 相同的純導頻殘差法估計 believed_grid
        believed_grid = self.estimate_cpp_believed_grid(y_rx, h_hat, h_hat_pow, y_eq, quiet_carriers=True)

        eq_flat = y_eq.reshape(b, g, self.rows * ch.CARRIERS).index_select(2, self.val_flat_idx)
        bv_flat = believed_grid.reshape(b, g, self.rows * ch.CARRIERS).index_select(2, self.val_flat_idx)
        vals_inter = torch.stack([eq_flat.real, eq_flat.imag], dim=-1).reshape(b, g, self.group_values)
        bvar_inter = bv_flat.repeat_interleave(2, dim=-1)

        y_vals = vals_inter.index_select(2, self.inv_val_order).reshape_as(z)
        believed_var = bvar_inter.index_select(2, self.inv_val_order).reshape_as(z).clamp(1e-6, 1e4)

        if fixed_regime is None:
            lost_share = float(profile.get("lost_share", 0.16))
            lost_max = float(profile.get("lost_max", 0.70))
            lost_lo, lost_hi = profile.get("lost_db", (12.0, 38.0))
            if lost_share > 0.0:
                has_lost = rand(b, 1, 1, 1) < lost_share
                lost_frac = unif((b, 1, 1, 1), 0.0, lost_max)
                lost_mask = has_lost & (rand(*z.shape) < lost_frac)
                rel_mult = torch.pow(10.0, unif((b, 1, 1, 1), lost_lo, lost_hi) / 10.0)
                extra_var = (believed_var * (rel_mult - 1.0)).clamp(1e-5, 1e4)
                y_vals = torch.where(lost_mask, y_vals + randn(*z.shape) * torch.sqrt(extra_var / 2.0), y_vals)
                believed_var = torch.where(lost_mask, (believed_var + extra_var).clamp_max(1e4), believed_var)

        mask = None
        if g > 1 and fixed_regime is None:
            full_share = float(profile.get("full_share", 0.50))
            join_share = float(profile.get("join_share", 0.10))
            drop_share = float(profile.get("drop_share", 0.20))
            drop_p = float(profile.get("drop_p", 0.15))
            u_k = rand(b)
            if g == 11:
                # Mode 10 原生驗收重點檢查 k=1, k=4 與 k=11：明確強化這三個關鍵階段的覆蓋率
                rem = (1.0 - full_share)
                k_rand = (rand(b) * g).long().clamp(0, g - 1) + 1
                k_got = torch.where(
                    u_k < full_share,
                    torch.full((b,), 11, dtype=torch.long, device=dev),
                    torch.where(
                        u_k < full_share + 0.22 * rem,
                        torch.ones((b,), dtype=torch.long, device=dev),
                        torch.where(
                            u_k < full_share + 0.50 * rem,
                            torch.full((b,), 4, dtype=torch.long, device=dev),
                            k_rand,
                        ),
                    ),
                )
            else:
                k_got = torch.where(
                    u_k < full_share,
                    torch.full((b,), g, dtype=torch.long, device=dev),
                    (rand(b) * g).long().clamp(0, g - 1) + 1,
                )
            idx_g = torch.arange(g, device=dev)[None, :]
            start_g = torch.zeros_like(k_got)
            if join_share > 0:
                mid = (k_got < g) & (rand(b) < join_share)
                later = 1 + (rand(b) * (g - k_got).float()).long()
                start_g = torch.where(mid, later, start_g)
            received = (idx_g >= start_g[:, None]) & (idx_g < (start_g + k_got)[:, None])
            dropping = (rand(b, 1) < drop_share) & (rand(b, g) < drop_p)
            received = received & ~dropping
            received = received | (~received.any(dim=1, keepdim=True) & (idx_g == start_g[:, None]))
            mask = received.repeat_interleave(layout.group_ch, dim=1)[:, :, None, None]

        # 有效訊雜比估計（考慮語音干擾或強單音 QRM 降低的等效 SNR，供 snr-balance 與極弱損失分桶）
        eff_snr_t = torch.where(is_v1 | is_v2, torch.minimum(snr_3k, torch.full_like(snr_3k, 6.0)), snr_3k)
        if tone_grid is not None:
            tone_eff = (2.0 - 0.5 * tone_db).clamp(-6.0, 6.0)[:, None, None, None]
            eff_snr_t = torch.where(has_tone[:, None, None, None], torch.minimum(eff_snr_t, tone_eff), eff_snr_t)
        eff_snr_db = eff_snr_t.reshape(b)
        return y_vals, believed_var, mask, papr_excess, eff_snr_db

    def forward_eval_cpp(self, z: torch.Tensor, layout: ch.Layout, spec: str, gen: torch.Generator):
        b = z.shape[0]
        dev = self.dev
        if spec == "tone_mpp5":
            y_vals, believed_var, _, _, _ = self.forward_physical_cpp(
                z, layout, {}, gen=gen, fixed_regime="mpp", fixed_snr_db=5.0, fixed_tone_hz=1350.0, fixed_tone_db=6.0
            )
            return y_vals, believed_var, None
        if spec.startswith("awgn_m") and "@" not in spec:
            snr_neg = -float(spec[len("awgn_m"):])
            y_vals, believed_var, _, _, _ = self.forward_physical_cpp(
                z, layout, {}, gen=gen, fixed_regime="awgn", fixed_snr_db=snr_neg
            )
            return y_vals, believed_var, None
        kind, val, mask_1d = ch.parse_eval_spec(spec, self.groups)
        if kind == "lost":
            y_vals, believed_var, _, _, _ = self.forward_physical_cpp(z, layout, {}, gen=gen, fixed_regime="awgn", fixed_snr_db=12.0)
            frac = val / 100.0
            lost_mask = torch.rand(z.shape, generator=gen, device="cpu").to(dev) < frac
            extra_var = 10.0 ** (26.0 / 10.0)
            nz = torch.randn(z.shape, generator=gen, device="cpu").to(dev)
            y_vals = torch.where(lost_mask, y_vals + nz * math.sqrt(extra_var / 2.0), y_vals)
            believed_var = torch.where(lost_mask, (believed_var + extra_var).clamp_max(1e4), believed_var)
        else:
            y_vals, believed_var, _, _, _ = self.forward_physical_cpp(z, layout, {}, gen=gen, fixed_regime=kind, fixed_snr_db=val)

        mask = None
        if mask_1d is not None:
            mask = mask_1d.to(dev)[None, :].repeat_interleave(layout.group_ch, dim=1)[:, :, None, None].expand(b, -1, 1, 1)
        return y_vals, believed_var, mask
