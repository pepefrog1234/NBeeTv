"""Mode 8、10 的配對微調損失（2026-12-25）。

RGB 影像是 [N, 3, H, W]、值域 [0, 1] 的浮點張量。anchor 是凍結基底在相同
通道下解出的亮度 [P, 1, H, W]，由呼叫端在 no_grad 下計算。自然收組批次
沒有額外的預覽約束，傳入 None。所有函式回傳的損失都是批次平均的純量。

control 沿用 A3 或 T3。chroma 保留原計算順序，在原損失外另加九倍色差項。
rgb 只計 RGB 均方誤差，保留各模式的預覽或收組權重。
"""

import torch
import torch.nn.functional as F


def _luma(x):
    return x[:, 0:1] * 0.299 + x[:, 1:2] * 0.587 + x[:, 2:3] * 0.114


def _avg(x):
    return x.mean((1, 2, 3))


def _charbonnier(x):
    return (x.square() + 0.000025).sqrt() - 0.005


def _edge(d):
    return 0.5 * (
        _avg(_charbonnier(d[:, :, 1:] - d[:, :, :-1]))
        + _avg(_charbonnier(d[:, :, :, 1:] - d[:, :, :, :-1]))
    )


def _detail(t, y, d):
    def sd(v):
        return (v.clamp_min(0) + 1e-6).sqrt()

    def pool(x):
        return F.avg_pool2d(x, 5, 2)

    vt = (pool(t * t) - pool(t).square()).clamp_min(0)
    vy = (pool(y * y) - pool(y).square()).clamp_min(0)
    structure = _avg((pool(d * d) - pool(d).square()).clamp_min(0) / (vt + vy + 0.03**2))
    local = _avg((sd(vt) - sd(vy)).square())
    global_sd = (sd(_avg(t.square()) - _avg(t).square()) - sd(_avg(y.square()) - _avg(y).square())).square()

    # 以兩段暗階的平均誤差差值檢查暗部層次，再單獨限制壓黑。
    low = (t < 24 / 255).float()
    high = ((t >= 40 / 255) & (t < 64 / 255)).float()
    fl, fh = _avg(low), _avg(high)
    gap = _avg(d * high) / fh.clamp_min(1e-6) - _avg(d * low) / fl.clamp_min(1e-6)
    weight = (torch.minimum(fl, fh) / 0.035).clamp(max=1.0)
    dark = (t < 64 / 255).float()
    deficit = F.relu(t.clamp_max(11 / 255) - y)
    guard = _avg(deficit.square() * dark * (t > 4 / 255)) / _avg(dark).clamp_min(0.12)
    return structure, local, global_sd, weight * gap.square(), guard


def _residual(r):
    hp = r - F.avg_pool2d(r, 3, 1, 1, count_include_pad=False)
    return F.avg_pool2d(_charbonnier(r) + 1.2 * _charbonnier(hp), 6, 6)


def _a3(pred, x, anchor):
    out = pred[-len(x):]
    t, y = _luma(x), _luma(out)
    d = y - t
    structure, local, global_sd, gap, guard = _detail(t, y, d)
    edge = _edge(d) + 0.4 * _edge(F.avg_pool2d(d, 2))
    shadow = ((0.37 - t) / 0.25).clamp(0, 1)
    err = (
        _avg(d.square() * (1 + 0.32 * shadow))
        + 0.064 * _avg(_charbonnier(d))
        + 0.50 * _avg(d).square()
        + 0.08 * _avg((out - x - d).square())
    )
    err = err + 0.066 * edge + 0.008 * structure + 0.25 * global_sd + 0.18 * local + 0.055 * gap + 3.5 * guard
    cost = err.mean()
    if anchor is not None:
        p = len(anchor)
        first = _luma(pred[:p])
        delta = first - t[:p]
        early = _avg(delta.square()) + 0.040 * _avg(_charbonnier(delta)) + 0.036 * _edge(delta)
        cost = cost + 0.26 * early.mean() + 0.23 * F.mse_loss(first, anchor)
        # 增量改善項只對收齊影像回傳梯度，首組的誤差在此作固定參考。
        cost = cost + 0.038 * F.relu(_residual(d[:p]) - 0.82 * _residual(delta.detach())).mean()
    return cost


def mode8_loss(pred, x, anchor, variant):
    """x 有 N 張。pred 先放 x[:P] 的首組預覽，再放 N 張主輸出。

    有 anchor 時 P = len(anchor)，本輪為 12，主輸出為雙組收齊。
    無 anchor 時 P = 0。rgb 只用 P 決定首組範圍，不比對教師亮度。
    """
    n = len(x)
    if variant == "control":
        return _a3(pred, x, anchor)
    if variant == "rgb":
        cost = F.mse_loss(pred[-n:], x)
        if anchor is not None:
            cost = cost + 0.26 * F.mse_loss(pred[:len(anchor)], x[:len(anchor)])
        return cost
    if variant == "chroma":
        residual = pred[-n:] - x - (_luma(pred[-n:]) - _luma(x))
        return _a3(pred, x, anchor) + 0.72 * _avg(residual.square()).mean()
    raise ValueError(f"Unknown loss variant: {variant!r}")


def _structure(y, t):
    m, n, m2, n2, mn = F.avg_pool2d(torch.cat((y, t, y * y, t * t, y * t), 1), 4).chunk(5, dim=1)
    var = (m2 + n2 - m * m - n * n).clamp_min(0)
    return _avg((var - 2 * (mn - m * n)).clamp_min(0) / (var + 0.03**2))


def _t3(out, x, k, anchor):
    t, y = _luma(x), _luma(out)
    d = y - t
    chroma = _avg((out - x - d).square())
    err = (
        _avg(d.square() * (1 + 0.30 * (t < 0.25)))
        + 0.026 * _avg(_charbonnier(d))
        + 0.09 * chroma
        + 0.4 * _avg(d).square()
    )
    grad = _edge(d) + 0.4 * _edge(F.avg_pool2d(d, 2))
    err = err + 0.044 * grad + 0.0055 * _structure(y, t)
    factor = (k.float() / 11).pow(0.72)
    cost = (err * factor).mean()
    if anchor is not None:
        p = anchor.shape[0]
        cost = cost + 0.75 * F.mse_loss(y[:p], anchor) * (p / x.shape[0])
    return cost


def mode10_loss(out, x, k, anchor, variant):
    """out 與 x 同形，k 是每張實收組數 [N]。收組權重乘入逐張損失後取平均。

    固定收組批次的前九張分別收到 1、1、2、2、3、3、4、4、4 組。
    control 與 chroma 對這九張另加教師亮度約束，rgb 不使用 anchor。
    """
    if variant == "control":
        return _t3(out, x, k, anchor)
    factor = (k.float() / 11).pow(0.72)
    if variant == "rgb":
        return (_avg((out - x).square()) * factor).mean()
    if variant == "chroma":
        residual = out - x - (_luma(out) - _luma(x))
        return _t3(out, x, k, anchor) + 0.81 * (_avg(residual.square()) * factor).mean()
    raise ValueError(f"Unknown loss variant: {variant!r}")
