"""模式 14g 的 MG7A 離線參考實作。輸入同一時間格的 L4 單幀與 MG3A 合併結果。"""
import argparse
import struct
import zlib
from pathlib import Path

import numpy as np
import torch
from torch import nn
from torch.nn import functional as F

ROOT = Path(__file__).resolve().parents[2]
HEADER = struct.Struct("<8s5I")
L4, MG3A, MG7A = 0x5CF9744B, 0x4B643E26, 0x8748FD35


def _check_weights(path, magic, crc):
    data = path.read_bytes()
    if (len(data) < 36 or not data.startswith(magic) or data[-4:] != struct.pack("<I", crc)
            or zlib.crc32(memoryview(data)[:-4]) != crc):
        raise ValueError(f"{path.name} 權重不符")
    return data


def load_model(directory=ROOT / "models"):
    """核對固定配套。前兩個檔案的 CRC 在結尾，亮度修正檔則取全檔 CRC。"""
    _check_weights(directory / "261224-20.bin", b"NBTVLRN1", L4)
    gate = _check_weights(directory / "261224-36.bin", b"NBTVMRG1", MG3A)
    if struct.unpack_from("<I", gate, 28)[0] != L4:
        raise ValueError("MG3A 配對錯誤")
    raw = (directory / "261225-1.bin").read_bytes()
    if len(raw) != HEADER.size + 3985 * 4 or HEADER.unpack_from(raw) != (b"NBMG7DC1", L4, MG3A, 1, 32, 48):
        raise ValueError("MG7A 長度、結構或配對錯誤")
    if zlib.crc32(raw) != MG7A:
        raise ValueError("MG7A 檢查碼不符")
    net = nn.Sequential(nn.Linear(32, 48), nn.SiLU(), nn.Linear(48, 48), nn.SiLU(), nn.Linear(48, 1))
    weights = np.frombuffer(raw, dtype="<f4", offset=HEADER.size).astype(np.float32)
    nn.utils.vector_to_parameters(torch.from_numpy(weights), net.parameters())
    return net.requires_grad_(False).eval()


def luma(rgb):
    return 0.299 * rgb[:, 0] + 0.587 * rgb[:, 1] + 0.114 * rgb[:, 2]


def features(single, merged, last, older):
    """與訓練時相同的 24 個當幀統計量和 8 個時序特徵。"""
    def mean(x):
        return x.flatten(1).mean(1)

    def sd(x):
        return x.flatten(1).std(1, unbiased=False)

    def edge(x):
        return (mean(x.diff(dim=2).abs()) + mean(x.diff(dim=1).abs())) * 0.5

    u, v = luma(single), luma(merged)
    diff = u - v
    delta = mean(diff)
    absolute, mad = delta.abs(), mean(diff.abs())
    coarse = F.avg_pool2d(diff[:, None], 12).flatten(1)
    spread = sd(coarse)
    rgb = merged.mean((2, 3))
    chroma = (single - merged).mean((2, 3)) - delta[:, None]
    current = torch.stack([
        absolute / 8, delta / 16, mad / 12, sd(diff) / 12, spread / 5,
        absolute / (mad + 0.5), absolute / (spread + 1) / 3,
        mean((delta.sign()[:, None] * coarse > 0).float()),
        mean((diff * delta.sign()[:, None, None] > 0).float()),
        mean(v) / 128 - 1, sd(v) / 48, sd(u) / 48, edge(u) / 12, edge(v) / 12, edge(diff) / 10,
        mean((v <= 10).float()), mean((v >= 245).float()), mean((u <= 10).float()),
        mean((u >= 245).float()), chroma.abs().mean(1) / 6,
        (rgb[:, 0] - rgb[:, 2]) / 36, (rgb[:, 1] - mean(v)) / 18,
        sd(F.avg_pool2d(diff.abs()[:, None], 12)) / 6, sd(F.avg_pool2d(diff[:, None], 4)) / 8,
    ], dim=1).clamp(-8, 8)

    recent = (last >= 0).float()
    both = recent * (older >= 0).float()
    d1, d2 = (mean(v) - last) * recent, (last - older) * both
    align = (delta * 0.5).clamp(-1, 1)
    temporal = torch.stack([
        recent, both, d1.abs() * 2, d2.abs() * 2, d1 * align * 2, d2 * align * 2,
        (d1 + d2) * align, (2 - d1.abs() - d2.abs()).relu() * both,
    ], dim=1).clamp(-5, 5)
    return torch.cat((current, temporal), dim=1), delta


@torch.inference_mode()
def correct(net, single, merged, valid, reset):
    """逐段輸入 T×3×72×96 RGB8。valid、reset 是長度 T 的布林張量。
    缺幀仍占一格，輸出以零代替。片段起點及切鏡當幀設 reset，清空先前的亮度歷史。
    """
    n = len(single)
    if n == 0 or single.shape != (n, 3, 72, 96) or merged.shape != single.shape:
        raise ValueError("需要相同長度的 96×72 畫面")
    if single.dtype != torch.uint8 or merged.dtype != torch.uint8:
        raise ValueError("輸入須為 RGB8")
    if any(x.shape != (n,) or x.dtype != torch.bool for x in (valid, reset)):
        raise ValueError("每個時間格都須標記有效與重設旗標")
    # 只保留修正前 MG3A 的全幀平均亮度。以 -1 代表缺值，全黑畫面仍是有效歷史。
    single, merged = single.contiguous().float(), merged.contiguous().float()
    link = valid & ~reset & F.pad(valid[:-1], (1, 0), value=False)
    y = luma(merged).mean((1, 2))
    last = torch.where(link, F.pad(y[:-1], (1, 0)), -1.)
    older = torch.where(link, F.pad(last[:-1], (1, 0)), -1.)
    x, delta = features(single, merged, last, older)
    shift = (net(x).flatten().sigmoid() * delta.clamp(-32, 32)).round()
    out = (merged + shift[:, None, None, None]).clamp(0, 255).byte()
    out[~valid] = 0
    return out


def reference(net):
    # 固定測試訊號，包含暗場、明暗跳變、切鏡、缺幀、單幀回退與亮暗端截斷。
    y, x = torch.meshgrid(torch.arange(72), torch.arange(96), indexing="ij")
    base = torch.stack((3*x + y, 2*y + x, 5*x - y)) % 256
    # 旗標位元 0、1、2 分別表示有效、切鏡、序列起點。
    flags = torch.tensor([5, 1, 1, 1, 1, 0, 1, 1, 3, 1, 1, 1], dtype=torch.uint8)
    m = torch.tensor([0, 0, 1, 7, 4, 0, 0, 6, -4, 0, -3, 1])
    d = torch.tensor([0, 1, 8, 24, -8, 0, 0, -26, 0, 4, -12, 48])
    merged = (base + m[:, None, None, None]).clamp(0, 255).byte()
    merged[5:7] = 0
    single = (merged.int() + d[:, None, None, None]).clamp(0, 255).byte()
    out = correct(net, single, merged, flags & 1 != 0, flags & 6 != 0)
    # 小端標頭，接著每格 1 位元組旗標及三張 HWC RGB8（單幀、合併、修正）。
    blob = bytearray(struct.pack("<8s4I", b"NBMG7RF1", MG7A, L4, MG3A, len(flags)))
    for flag, frames in zip(flags, torch.stack((single, merged, out), dim=1)):
        blob.append(int(flag))
        blob.extend(frames.permute(0, 2, 3, 1).numpy().tobytes())
    return bytes(blob)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference", type=Path, help="另存參考檔，省略時比對版本庫的參考答案")
    args = parser.parse_args()
    blob = reference(load_model())
    if args.reference:
        args.reference.write_bytes(blob)
    elif (ROOT / "core/tests/data/261225-1_ref.bin").read_bytes() != blob:
        raise SystemExit("MG7A 參考答案不符")
    print(f"261224-20 + 261224-36 + 261225-1　核對通過，參考檔 {len(blob)} 位元組")
