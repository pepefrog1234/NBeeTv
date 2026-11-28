# 短波高畫質模式（多幀一張、可以疊加 RADE V1 的語音）共用的部分：
# 潛在通道的分組與分類、功率的正規化、訓練與驗證用的通道、接收端交給解碼器之前的處理、訓練時疊上去的字。
# train_hq.py 與 eval_hq.py 都用這裡的函式；設計的理由與量到的數字在同一個資料夾的「規格.md」。
#
# 一張畫面的潛在張量是「通道 × 列 × 行」，通道分成 groups 組，每組 group_ch 個；一組就是空中的一幀（子幀）。
# 每組的前 clean_ch 個通道放在頻帶兩端的載波上（RADE V1 蓋不到，比較乾淨），其餘的放在被語音蓋住的載波上。
# 網路本身和 model.py 的結構 2 完全相同（JSCC），只是「通道值怎麼正規化」與「接收端告訴解碼器什麼」不同：
#   * 正規化：每一組、每一類各自正規化成每個實數均方值 1/2（normalize 的 "block"）。每一幀的功率因此都相同，
#     頻帶兩端與中間的資料格功率也相同（頻譜是平的，語音受到的干擾和現在的模式一樣）。
#   * 參考的雜訊：收到的值裡，雜訊變異數由小到大排在第 ref_quantile（預設一成）的那一個（現有的模式用中位數）。
#     疊了語音之後六、七成的值都很吵，中位數會落在吵的那一群上，解碼器就不知道哪些值其實是乾淨的。
#   * 還沒收到的組：值是 0、可靠程度是 0（receive_hq 的 mask）。
# 核心（C++）要照同樣的規則做，見 規格.md 第 7 節。
import os
import random
import re

import numpy as np
import torch
import torch.nn.functional as F

# ---- 量到的數字（measurements/m1_interference.py、m1b_bpf.py；RADE V1 與畫面的平均功率相同） ----
# 被語音蓋住的 32 個載波（第 16–47 格）上，「語音落在這一格的功率 ÷ 畫面資料格的功率」平均是 1.62（2.1 dB）
OVERLAY_INBAND_DB = 2.1
# 對同一段 RADE V1 訊號套用 Python 帶通濾波器原型後，32 個中間載波的平均（m1_profile_bpf.json）。
BPF_PROTOTYPE_INBAND_DB = 2.38075
# 頻帶兩端 17 個載波（第 8–15、48–56 格）上的同一個比值（dB）。RADE V1 發射端的帶通濾波器關著（rade_c 的預設，也是現在語音模組的做法）
EDGE_DB_BPF_OFF = [-8.8, -8.8, -8.2, -7.6, -8.0, -6.9, -7.0, -4.6, -5.0, -7.2, -7.8, -8.3, -8.8, -9.2, -9.3, -9.5, -9.5]
# 帶通濾波器打開時（照 rade_c 的做法模擬：101 階、載波範圍的 1.2 倍，之後大小削在 1 以內）
EDGE_DB_BPF_ON = [-17.4, -17.2, -16.6, -15.9, -13.7, -10.5, -8.4, -4.8, -4.8, -8.0, -10.6, -13.4, -15.8, -16.9, -17.3, -18.4, -18.5]


def _edge_shape(profile_db):
    """各載波相對於這 17 個的平均值的倍數（線性），以及平均值相對於中間載波的 dB。"""
    lin = np.power(10.0, np.asarray(profile_db, dtype=np.float64) / 10.0)
    mean = lin.mean()
    return torch.tensor(lin / mean, dtype=torch.float32), float(10.0 * np.log10(mean) - OVERLAY_INBAND_DB)


EDGE_SHAPE, EDGE_MEAN_DB = _edge_shape(EDGE_DB_BPF_OFF)            # 平均比中間低 9.8 dB
EDGE_SHAPE_BPF, EDGE_MEAN_BPF_DB = _edge_shape(EDGE_DB_BPF_ON)     # 平均比中間低 13.2 dB（一半的載波低 17 dB 以上）


class Layout:
    """潛在通道的安排。grid 是潛在張量的（列數, 行數）＝畫面的（高, 寬）÷ 8。"""

    def __init__(self, groups, group_ch, clean_ch, grid):
        if groups < 1 or group_ch < 1 or not 0 <= clean_ch <= group_ch:
            raise ValueError("groups、group_ch 要是正整數，clean_ch 在 0 和 group_ch 之間")
        self.groups, self.group_ch, self.clean_ch = int(groups), int(group_ch), int(clean_ch)
        self.grid_h, self.grid_w = int(grid[0]), int(grid[1])
        self.latent = self.groups * self.group_ch
        index = torch.arange(self.latent)
        self.is_clean = (index % self.group_ch) < self.clean_ch        # [通道]：這個通道是不是放在兩端的載波上
        self.group_of = index // self.group_ch

    @property
    def values_per_group(self):
        return self.group_ch * self.grid_h * self.grid_w

    def describe(self):
        return (f"{self.groups} 組 × 每組 {self.group_ch} 個通道（其中 {self.clean_ch} 個放頻帶兩端）＝ {self.latent} 個通道；"
                f"每組 {self.values_per_group} 個實數，整張 {self.groups * self.values_per_group} 個")

    def as_dict(self):
        return {"groups": self.groups, "group_ch": self.group_ch, "clean_ch": self.clean_ch}


def normalize(z, layout, mode="block"):
    """編碼器的輸出 → 通道值。每個實數的均方值是 1/2（兩個一組就是平均功率 1 的格點）。
    whole：整張一起（現有模式的做法）；group：每組各自；block：每組再分兩類各自。"""
    if mode == "whole":
        return z * torch.sqrt(0.5 / (z.pow(2).mean(dim=(1, 2, 3), keepdim=True) + 1e-9))
    b, c, h, w = z.shape
    zg = z.reshape(b, layout.groups, layout.group_ch, h, w)
    a = layout.clean_ch
    if mode == "group" or a == 0 or a == layout.group_ch:
        zg = zg * torch.sqrt(0.5 / (zg.pow(2).mean(dim=(2, 3, 4), keepdim=True) + 1e-9))
        return zg.reshape(b, c, h, w)
    if mode != "block":
        raise ValueError("正規化的方式要是 whole、group 或 block")
    clean, covered = zg[:, :, :a], zg[:, :, a:]
    clean = clean * torch.sqrt(0.5 / (clean.pow(2).mean(dim=(2, 3, 4), keepdim=True) + 1e-9))
    covered = covered * torch.sqrt(0.5 / (covered.pow(2).mean(dim=(2, 3, 4), keepdim=True) + 1e-9))
    return torch.cat([clean, covered], dim=2).reshape(b, c, h, w)


def reference_hq(believed, mask, quantile, lo, hi):
    """告訴解碼器的雜訊變異數（每張一個）：收到的值裡，雜訊變異數由小到大排在第「個數 × quantile」個（從 0 起算、無條件捨去）
    的那一個，夾在 [lo, hi]（解碼器認得的最高、最低訊雜比對應的雜訊）。quantile 0.5 就是現有模式的中位數（排序後的第 n/2 個）。
    位置用整數算（quantile 先化成千分之幾）：各種裝置、C++ 算出來的都是同一個位置，0.1 就是第 ⌊n／10⌋ 個。
    believed：[B,C,h,w]；mask：[B,C,1,1] 的布林值（那一組收到了沒）。"""
    flat = believed.flatten(1)
    got = mask.expand_as(believed).flatten(1)
    ordered, _ = torch.sort(torch.where(got, flat, torch.full_like(flat, float("inf"))), dim=1)
    count = got.sum(dim=1)
    index = torch.minimum(count * int(round(quantile * 1000.0)) // 1000, count - 1).clamp_min(0)
    return ordered.gather(1, index[:, None])[:, 0].clamp(lo, hi)


def receive_hq(y, believed, mask, ref):
    """接收端交給解碼器之前的處理。比參考值吵的值壓到相對於參考值的權重（和 model.receive 相同），沒收到的組是 0。
    回傳（壓過的值，可靠程度，告訴解碼器的訊雜比 dB）。"""
    r = ref[:, None, None, None]
    weight = ((1.0 + r) / (1.0 + believed)).clamp(max=1.0) * mask
    return y * weight, weight, -10.0 * torch.log10(ref)


class ChannelConfig:
    """訓練時的通道。各項的意思見 train_hq.py 的選項說明。"""

    def __init__(self, **kw):
        self.snr_lo, self.snr_hi = -6.0, 28.0            # 沒有疊語音時，資料格的訊雜比範圍（dB）
        self.overlay_share = 0.6                         # 幾成的畫面疊了語音
        self.overlay_snr = (0.0, 28.0)                   # 疊了語音時，通道雜訊那一項的資料格訊雜比範圍（dB）
        self.overlay_db = OVERLAY_INBAND_DB              # 被蓋住的格點上，語音 ÷ 資料格（dB）
        self.overlay_jitter = 2.0                        # 兩邊的音量差：每張在 ± 這麼多 dB 裡抽
        self.skirt_db = (-25.0, -8.0)                    # 兩端的載波上，語音的裙邊比中間低幾 dB（每張抽一個）
        self.spill = 0.085                               # 「被蓋住」那一類的值有幾成其實落在兩端的載波上
        self.miss_share = 0.1                            # 疊了語音的幀裡，幾成沒有被接收機認出「兩端比較乾淨」
        self.fade_share = 0.75                           # 幾成的畫面有衰落（各個值的雜訊不一樣大）
        self.slow_share, self.slow_db = 0.5, 4.0         # 幾成的畫面各幀的訊號強弱不同（慢衰落），各幀差幾 dB（標準差）
        self.lost_share, self.lost_max, self.lost_db = 0.2, 0.8, (10.0, 40.0)
        self.full_share = 0.35                           # 幾成的畫面每一組都收到；其餘的只收到前 k 組，k 在 1 到組數之間
        self.join_share = 0.10                           # 只收到部分畫面的情形裡，幾成從中途才開始收
        self.drop_share, self.drop_p = 0.25, 0.15        # 幾成的畫面另外隨機掉幾組；每組掉的機率
        for key, value in kw.items():
            if not hasattr(self, key):
                raise ValueError(f"沒有這個通道設定：{key}")
            setattr(self, key, value)

    def as_dict(self):
        return {k: (list(v) if isinstance(v, tuple) else v) for k, v in self.__dict__.items()}


def _uniform(shape, lo, hi, dev):
    return torch.empty(shape, device=dev).uniform_(lo, hi)


def sample_channel(count, layout, cfg, dev):
    """count 張畫面各自的通道狀態（在 dev 上算）：真正的雜訊變異數、接收端以為的雜訊變異數（都是 [count,C,h,w]，
    相對於資料格的功率 1）、以及收到了哪幾組（[count,C,1,1] 的布林值）。"""
    c, h, w, g = layout.latent, layout.grid_h, layout.grid_w, layout.groups
    full, one, per_group = (count, c, h, w), (count, 1, 1, 1), (count, g)
    spread = lambda t: t.repeat_interleave(layout.group_ch, dim=1)[:, :, None, None]      # [count,組] → [count,C,1,1]

    overlay = torch.rand(one, device=dev) < cfg.overlay_share
    snr = torch.where(overlay, _uniform(one, cfg.overlay_snr[0], cfg.overlay_snr[1], dev), _uniform(one, cfg.snr_lo, cfg.snr_hi, dev))
    noise = torch.pow(10.0, -snr / 10.0)
    # 衰落：每個值的功率增益是 (1−d) + d·指數分布，d 在 0.3 到 1 之間（1 是瑞利衰落）。和 train.py 相同
    fading = torch.rand(one, device=dev) < cfg.fade_share
    depth = _uniform(one, 0.3, 1.0, dev)
    exponential = -torch.log(torch.rand(full, device=dev).clamp_min(1e-6))
    gain = torch.where(fading, (1.0 - depth) + depth * exponential, torch.ones(full, device=dev))
    # 慢衰落：一張畫面要送十幾秒到半分鐘，各幀的訊號強弱不一樣
    slow = torch.rand((count, 1), device=dev) < cfg.slow_share
    step = torch.where(slow, torch.randn(per_group, device=dev) * cfg.slow_db, torch.zeros(per_group, device=dev))
    gain = gain * spread(torch.pow(10.0, step / 10.0))
    # 缺值：干擾、音訊斷續。一部分的畫面裡有一部分的值訊號弱很多
    burst = torch.rand(one, device=dev) < cfg.lost_share
    lost = torch.rand(full, device=dev) < _uniform(one, 0.0, cfg.lost_max, dev)
    weaker = torch.pow(10.0, -_uniform(one, cfg.lost_db[0], cfg.lost_db[1], dev) / 10.0)
    gain = torch.where(burst & lost, gain * weaker, gain)
    noise = noise / gain.clamp_min(1e-4)

    # RADE V1 的干擾。畫面和語音走同一條路、一起衰落，兩者的比例不跟著衰落變，所以這一項不除以增益
    level = torch.pow(10.0, (cfg.overlay_db + _uniform(one, -cfg.overlay_jitter, cfg.overlay_jitter, dev)) / 10.0)
    skirt = level * torch.pow(10.0, _uniform(one, cfg.skirt_db[0], cfg.skirt_db[1], dev) / 10.0)
    shape = EDGE_SHAPE.to(dev)[torch.randint(0, len(EDGE_SHAPE), full, device=dev)]
    ripple = torch.pow(10.0, torch.randn(full, device=dev) * 0.06)                 # 中間各載波之間差 ±0.6 dB 上下
    clean_class = layout.is_clean.to(dev)[None, :, None, None]
    on_edge = clean_class | (torch.rand(full, device=dev) < cfg.spill)
    interference = torch.where(on_edge, skirt * shape, level * ripple)
    zero = torch.zeros((), device=dev)
    true_var = noise + torch.where(overlay, interference, zero)

    # 接收端以為的雜訊：估計誤差的標準差 1 dB；另外有一部分的幀，接收機沒認出兩端比較乾淨，把它們當成和中間一樣吵
    believed = true_var * torch.pow(10.0, torch.randn(full, device=dev) * 0.1)
    missed = overlay & spread(torch.rand(per_group, device=dev) < cfg.miss_share)
    believed = torch.where(missed & on_edge, noise + level, believed)

    # 收到哪幾組：每一組都收到，或只收到前 k 組（發射到一半、收的人中途才看）；另外隨機掉幾組（沒收到的幀）
    k = torch.where(torch.rand(count, device=dev) < cfg.full_share, torch.full((count,), g, device=dev),
                    torch.randint(1, g + 1, (count,), device=dev))
    index = torch.arange(g, device=dev)[None, :]
    start = torch.zeros_like(k)
    if cfg.join_share > 0 and g > 1:
        mid = (k < g) & (torch.rand(count, device=dev) < cfg.join_share)
        # k 組連續收到，可從第 1…g-k 組開始；有時會在整張送完前便要顯示。
        later = 1 + (torch.rand(count, device=dev) * (g - k)).long()
        start = torch.where(mid, later, start)
    received = (index >= start[:, None]) & (index < (start + k)[:, None])
    dropping = (torch.rand((count, 1), device=dev) < cfg.drop_share) & (torch.rand(per_group, device=dev) < cfg.drop_p)
    received = received & ~dropping
    received = received | (~received.any(dim=1, keepdim=True) & (index == start[:, None]))
    return true_var, believed, spread(received)


# ---- 驗證用的情形 ----
# 寫法：<種類><訊雜比>[@k][!j]，用逗號隔開。
#   awgn10   沒有語音，白雜訊，資料格的訊雜比 10 dB（awgn99 是沒有雜訊）
#   fade5    沒有語音，瑞利衰落，平均 5 dB
#   ov15     疊了語音（功率相同、裙邊照量到的、帶通濾波器關著），通道雜訊那一項的資料格訊雜比 15 dB
#   ovf15    同上，通道雜訊那一項另外有瑞利衰落
#   ovb15    同上（沒有衰落），但 RADE V1 的帶通濾波器開著
#   ovbp15   使用相同的帶通原型兩端曲線，並將中間干擾功率調至原型量得的 +2.38 dB（ovb 沿用 +2.1 dB）
#   ove15    與 ov15 相同的實際干擾，接收端有 1 dB 估計誤差，並按 miss_share 抽取沒辨認出乾淨邊帶的子幀
#   ovm15    同上，每一個子幀都沒辨認出乾淨邊帶（壓力測試）
#   lost60、lost70：接收值中隨機 60%、70% 的雜訊變異數為 100，其餘為 0.1；數字是百分比
#   @k       只收到前 k 組；!j 表示第 j 組（從 0 起算）沒收到
# 疊了語音時，整個訊號（畫面加語音）對 3 kHz 雜訊的訊雜比 ＝ 這裡的數字 ＋ 2.5 dB；沒有語音時是 − 0.5 dB。
def parse_checks(text, layout):
    out = []
    for token in text.split(","):
        token = token.strip()
        if not token:
            continue
        if any(c["name"] == token for c in out):
            raise ValueError(f"重複的驗證情形：{token}")
        name, missing, k = token, [], layout.groups
        while "!" in name:
            name, _, j = name.rpartition("!")
            missing.append(int(j))
        if "@" in name:
            name, _, kk = name.partition("@")
            k = int(kk)
        match = re.fullmatch(r"(awgn|fade|ov|ovf|ovb|ovbp|ove|ovm|lost)([+-]?(?:\d+(?:\.\d*)?|\.\d+))", name)
        if (match is None or not 1 <= k <= layout.groups or any(not 0 <= j < layout.groups for j in missing)
                or not set(range(k)).difference(missing)):
            raise ValueError(f"不認得的驗證情形：{token}")
        kind, amount = match.group(1), float(match.group(2))
        if kind == "lost" and not 0 <= amount <= 100:
            raise ValueError(f"缺值比例要介於 0 和 100：{token}")
        out.append({"name": token, "kind": kind, "snr": amount, "k": k, "missing": missing})
    if not out:
        raise ValueError("需要至少一個驗證情形")
    return out


def default_checks(layout, overlay=True):
    half = max(1, layout.groups // 2)
    plain = f"awgn0,awgn10,awgn20,fade5,awgn10@{half}"
    if not overlay:
        return plain
    extra = "ov15@1,ov15@2," if layout.groups >= 4 else ""
    more = f"ov15@{half},ov15!0" if layout.groups >= 2 else ""
    names = f"{plain},ov8,ov15,ov25,ovf15,ovb15,{extra}{more}".rstrip(",").split(",")
    return ",".join(dict.fromkeys(names))


def stress_checks(layout, overlay=True):
    names = ["lost60", "lost70"]
    channel = "ov15" if overlay else "awgn10"
    if overlay:
        names.extend(["ove15", "ovm15", "ovbp15"])
    if layout.groups > 1:
        names.append(channel + "".join(f"!{j}" for j in range(layout.groups // 2)))
    if layout.groups > 2:
        names.append(f"{channel}!{layout.groups // 2}")
    return ",".join(names)


def check_channel(check, count, layout, cfg, gen):
    """一種驗證情形的通道狀態（在 CPU 上、用固定的亂數產生，換一台機器也算出同樣的數字）：
    回傳（真正的雜訊變異數、接收端估計的變異數 [count,C,h,w]、收到了哪幾組 [count,C,1,1]）。"""
    c, h, w, g = layout.latent, layout.grid_h, layout.grid_w, layout.groups
    full = (count, c, h, w)
    sigma2 = 10.0 ** (-min(check["snr"], 60.0) / 10.0)
    kind = check["kind"]
    if kind == "lost":
        # 現役 HF 模式的嚴重缺值壓測：各實數獨立抽取，和既有缺值實驗採用相同定義。
        noise = torch.where(torch.rand(full, generator=gen) < check["snr"] / 100.0, 100.0, 0.1)
    elif kind in ("fade", "ovf"):
        noise = sigma2 / torch.empty(full).exponential_(1.0, generator=gen).clamp_min(1e-4)
    else:
        noise = torch.full(full, sigma2)
    if kind in ("ov", "ovf", "ovb", "ovbp", "ove", "ovm"):
        shape, mean_db = (EDGE_SHAPE_BPF, EDGE_MEAN_BPF_DB) if kind in ("ovb", "ovbp") else (EDGE_SHAPE, EDGE_MEAN_DB)
        level = 10.0 ** (cfg.overlay_db / 10.0)
        skirt = level * 10.0 ** (mean_db / 10.0)
        if kind == "ovbp":
            level *= 10.0 ** ((BPF_PROTOTYPE_INBAND_DB - OVERLAY_INBAND_DB) / 10.0)
        pick = shape[torch.randint(0, len(shape), full, generator=gen)]
        on_edge = layout.is_clean[None, :, None, None] | (torch.rand(full, generator=gen) < cfg.spill)
        channel_noise = noise
        noise = channel_noise + torch.where(on_edge, skirt * pick, torch.full(full, level))
    believed = noise
    if kind in ("ove", "ovm"):
        # 獨立抽估測誤差：和 ov 用同一組種子時，真正的變異數與接著加到值上的雜訊完全相同。
        eg = torch.Generator().manual_seed(gen.initial_seed() ^ 0x45D9F3B)
        believed = noise * torch.pow(10.0, torch.randn(full, generator=eg) * 0.1)
        missed = torch.rand((count, g), generator=eg) < (1.0 if kind == "ovm" else cfg.miss_share)
        missed = missed.repeat_interleave(layout.group_ch, dim=1)[:, :, None, None]
        believed = torch.where(missed & on_edge, channel_noise + level, believed)
    received = torch.arange(g) < check["k"]
    for j in check["missing"]:
        received[j] = False
    mask = received.repeat_interleave(layout.group_ch)[None, :, None, None].expand(count, c, 1, 1)
    return noise, believed, mask


def check_state(check, count, layout, cfg, gen):
    """舊版量測工具用，只取真正的雜訊與收到的組。"""
    noise, _, mask = check_channel(check, count, layout, cfg, gen)
    return noise, mask


# ---- 訓練時疊上去的字 ----
# 現有的模型遇到字幕與文字會抹糊（tools/learned/README.md 的「已知的弱點」）；這個模式的畫面大、送得久，常常會帶呼號與說明文字，
# 所以訓練時讓一部分的畫面疊上隨機的字。字先畫成一批遮罩（make_text_bank），訓練時在 GPU 上貼（add_text）。
FONT_PATHS = (
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
    "/System/Library/Fonts/Supplemental/Arial Bold.ttf", "/System/Library/Fonts/Helvetica.ttc",
)
CJK_FONT_PATHS = (
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc", "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
    "/System/Library/Fonts/PingFang.ttc", "/System/Library/Fonts/STHeiti Medium.ttc", "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
)
CJK_SAMPLE = ("的一是在不了有和人這中大為上個國我以要他時來用們生到作地於出就分對成會可主發年動同工也能下過子說產種面而方後多定行學法所民"
              "得經十三之進著等部度家電力裡如水化高自二理起小物現實加量都兩體制機當使點從業本去把性好應開它合還因由其些然前外天政四日那"
              "社義事平形相全表間樣與關各重新線內數正心反你明看原又麼利比或但質氣第向道命此變條只沒結解問意建月公無系軍很情者最立代想已"
              "通並提直題黨程展五果料象員革位入常文總次品式活設及管特件長求老頭基資邊流路級少圖山統接知較將組見計別她手角期根論運農指幾"
              "臺灣日本東京大阪呼號短波電台天線頻率訊號報告收到謝謝再見晴雨風雲")
LETTERS = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"


def _find_font(paths):
    for path in paths:
        if os.path.exists(path):
            return path
    try:
        import matplotlib
        path = os.path.join(matplotlib.get_data_path(), "fonts", "ttf", "DejaVuSans-Bold.ttf")
        if paths is FONT_PATHS and os.path.exists(path):
            return path
    except Exception:
        pass
    return None


def _random_line(rnd, cjk):
    call = "".join(rnd.choice(LETTERS) for _ in range(rnd.randint(1, 2))) + str(rnd.randint(0, 9)) + "".join(
        rnd.choice(LETTERS) for _ in range(rnd.randint(1, 3)))
    kind = rnd.randint(0, 9)
    if cjk and kind >= 7:
        return "".join(rnd.choice(CJK_SAMPLE) for _ in range(rnd.randint(2, 9)))
    if kind == 0:
        return "CQ CQ DE " + call
    if kind == 1:
        return call + " " + rnd.choice(["73", "5/9", "59", "QSL", "TNX", "QRZ?", "K"])
    if kind == 2:
        return "%d.%03d MHz" % (rnd.choice([3, 7, 10, 14, 18, 21, 24, 28]), rnd.randint(0, 999))
    if kind == 3:
        return "20%02d-%02d-%02d %02d:%02dZ" % (rnd.randint(20, 39), rnd.randint(1, 12), rnd.randint(1, 28), rnd.randint(0, 23), rnd.randint(0, 59))
    if kind == 4:
        return rnd.choice(LETTERS[:18]) + rnd.choice(LETTERS[:18]) + "%02d" % rnd.randint(0, 99) + rnd.choice("abcdefghijklmnopqrstuvwx") * 2
    if kind == 5:
        return "".join(rnd.choice(LETTERS + LETTERS.lower() + "0123456789 .,:-/") for _ in range(rnd.randint(4, 18))).strip() or call
    return call


def make_text_bank(count, width, height, seed=1):
    """count 張「字」的遮罩（uint8 [count,1,高,寬]，0–255）。字型找不到時用 Pillow 內建的。回傳（遮罩, 用了哪些字型的說明）。"""
    from PIL import Image, ImageDraw, ImageFont
    rnd = random.Random(seed)
    latin, cjk = _find_font(FONT_PATHS), _find_font(CJK_FONT_PATHS)

    def font_of(path, size):
        if path is not None:
            try:
                return ImageFont.truetype(path, size)
            except Exception:
                pass
        try:
            return ImageFont.load_default(size)        # Pillow 10.1 以後內建的字型可以指定大小
        except TypeError:
            return ImageFont.load_default()

    bank = np.zeros((count, 1, height, width), np.uint8)
    for n in range(count):
        image = Image.new("L", (width, height), 0)
        draw = ImageDraw.Draw(image)
        lines = rnd.randint(1, 3)
        size = max(7, int(height * rnd.uniform(0.045, 0.17)))
        y = rnd.randint(0, max(0, height - int(lines * size * 1.25) - 1))
        for _ in range(lines):
            use_cjk = cjk is not None and rnd.random() < 0.3
            text = _random_line(rnd, use_cjk)
            font = font_of(cjk if use_cjk else latin, size)
            try:
                left, top, right, bottom = draw.textbbox((0, 0), text, font=font)
            except Exception:
                left, top, right, bottom = 0, 0, size * len(text) // 2, size
            x = rnd.randint(0, max(0, width - (right - left) - 1)) if right - left < width else 0
            draw.text((x - left, y - top), text, fill=255, font=font)
            y += int(size * 1.25)
            if y >= height - size:
                break
        bank[n, 0] = np.asarray(image, np.uint8)
    note = f"字型：{os.path.basename(latin) if latin else 'Pillow 內建'}" + (f"、{os.path.basename(cjk)}（中日文）" if cjk else "（沒有中日文字型）")
    return torch.from_numpy(bank), note


def add_text(x, bank, share, gen=None):
    """一批畫面 x（[B,3,高,寬]，0–1，在 GPU 上）裡，大約 share 的比例疊上遮罩庫 bank 裡隨機的一張字。
    一半的字有對比色的外框、兩成墊一條色帶，其餘直接疊。gen 是 CPU 上的亂數產生器（驗證時固定用同一組）。
    回傳（疊好的畫面, 每張有字的範圍 [B,1,高,寬]（沒疊字的是全 0））。"""
    b, dev = x.shape[0], x.device
    r = lambda *shape: torch.rand(shape, generator=gen).to(dev) if gen is not None else torch.rand(shape, device=dev)
    pick = (torch.randint(0, len(bank), (b,), generator=gen) if gen is not None else torch.randint(0, len(bank), (b,))).to(bank.device)
    alpha = bank[pick].to(dev).float().div(255.0)
    use = (r(b, 1, 1, 1) < share).float()
    alpha = alpha * use
    colour = torch.where(r(b, 1, 1, 1) < 0.6, (r(b, 3, 1, 1) < 0.5).float(), r(b, 3, 1, 1))     # 六成是純色（黑、白、紅、黃…）
    other = 1.0 - colour.mean(dim=1, keepdim=True).round().expand(-1, 3, -1, -1)                # 對比色：亮的字配黑、暗的字配白
    style = r(b, 1, 1, 1)
    outline = F.max_pool2d(alpha, 3, 1, 1) * (style < 0.5).float()
    band = (alpha.amax(dim=3, keepdim=True) > 0.5).float()
    band = F.max_pool2d(band, (5, 1), 1, (2, 0)).expand(-1, -1, -1, x.shape[3]) * ((style >= 0.5) & (style < 0.7)).float() * 0.7
    back = torch.maximum(outline, band)
    out = x * (1.0 - back) + other * back
    out = out * (1.0 - alpha) + colour * alpha
    return out, torch.maximum(F.max_pool2d(alpha, 3, 1, 1), back).gt(0.05).float()
