# 訓練短波高畫質模式的模型：一張畫面分成好幾幀送（10–30 秒一張），可以同時疊 RADE V1 的語音。
# 網路的結構和 ../model.py 的結構 2 完全相同（所以 C++ 的推論不必改），不同的是通道值的安排與訓練時的通道，
# 見 hq_common.py 開頭與「規格.md」。資料是 prep_hq.py 切好的 uint8 陣列 [N,高,寬,3]（.npy）；畫面的大小由資料決定。
#
# 用法（建議的規格：288×216、11 組 × 每組 8 個通道、其中 2 個放頻帶兩端；從模式 11 的模型出發）：
#   python3 train_hq.py --train data/hq/train_288.npy --val data/hq/val_288.npy --groups 11 --group-ch 8 --clean-ch 2 \
#       --init ../../../models/261123-1.bin --steps 52000 --lr 1.5e-4 --ema 0.999 --check-every 1000 --progress-every 50 \
#       --resume --out run_hq288
# 在 CUDA（雲端的 A100）、Apple 晶片的 GPU（MPS）或 CPU 上都能跑：--device 不給就自己選。同一行指令再執行一次就是接續（--resume）。
#
# 和 ../train.py 一樣的地方：AdamW、學習率先升後照餘弦降到 2%、梯度裁剪、權重的移動平均（--ema，匯出用的是它）、
# 每隔 --check-every 步驗證一次、畫質比最好的時候低 --drop-db 以上就退回並把學習率減半、中斷時存狀態、
# 印出來的訊息同時寫到 --out 的 train.log。
#
# 不一樣的地方：
#  - 潛在通道分組（--groups、--group-ch、--clean-ch）：一組是空中的一幀；每組的前 clean-ch 個通道放在頻帶兩端的載波上。
#  - 訓練時每張畫面隨機決定「收到了哪幾組」：三成半全部收到（--full-share），其餘只收到前 k 組；另外有一部分隨機掉幾組
#    （--drop-share、--drop-p）。抽部分組時也模擬中途才開始連續接收（--join-share）。
#  - 損失照「收到幾組」平衡（--k-balance 1）：只收到一、兩組的畫面誤差是全部收到時的十倍上下，直接取均方誤差的話，
#    訓練的力氣大半花在它們身上，全部收到時的畫質反而被犧牲（96×72 的小實驗：白雜訊 10 dB 低 1.8 dB，見 規格.md 第三節）。
#    所以每張畫面的誤差乘上「全部收到時的平均誤差 ÷ 收到同樣組數時的平均誤差」（兩個平均都是訓練中一路累計的）：
#    全部收到的畫面權重是 1，收到愈少的權重愈小，各種情形的相對誤差一樣重。印出來的「損失」是加權之後的。
#  - 通道：六成的畫面疊了 RADE V1（--overlay-share）。被語音蓋住的值，干擾是資料格功率的 1.62 倍上下（--overlay-db、
#    --overlay-jitter）；頻帶兩端的值只吃到語音的裙邊（--skirt-db）。各幀的訊號強弱另外有慢衰落（--slow-share、--slow-db）。
#    其餘（衰落、缺值、雜訊估計的誤差）和 train.py 相同，缺值的範圍用放寬過的那一組（0 到八成、弱 10–40 dB）。
#  - 告訴解碼器的參考雜訊取「收到的值裡排在前一成的」（--ref-quantile 0.1），不是中位數。
#  - 通道值每一組、每一類各自正規化（--norm block）。
#  - 兩成的畫面疊上隨機的字（--text-share）：呼號、頻率、日期、中日文。每次驗證另外列出有字的地方的 PSNR。
#  - 訓練資料預設留在主記憶體（用 mmap 讀），每一步取一批送上 GPU：288×216 的資料有十幾到幾十 GB，放不進 GPU。
#    資料小的時候（--data-on device）整份放上 GPU，和 train.py 一樣。
#  - --amp：在 CUDA 上用 bfloat16 的自動混合精度（快 1.5 倍上下；正式的訓練建議先不用，和先前的模型同樣的條件）。
#
# 每次驗證印出來的情形（--checks，寫法見 hq_common.parse_checks）預設是：沒有語音的白雜訊 0／10／20 dB 與瑞利衰落 5 dB、
# 疊了語音時通道 8／15／25 dB、加衰落、RADE V1 的帶通濾波器打開、只收到前 1／2／一半的組、第 0 組沒收到。
# best.pt 依部署權重（有 EMA 時用 EMA）的驗證平均挑選。退回另外看當下的權重，以便及早發現發散。
# 第 10,000 步檢查暖身後的 awgn10 與 awgn20；只有兩項在每次驗證都嚴格下降才提前結束。
import argparse
import copy
import json
import math
import os
import signal
import subprocess
import sys
import time

import numpy as np
import torch

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.append(os.path.dirname(HERE))          # ../model.py、../export.py（在雲端的機器上它們和這個檔放在同一個資料夾）
from model import DEFAULT_WIDTHS, JSCC, MAX_SNR_DB, psnr_uint8, widths_of  # noqa: E402

import hq_common as hq  # noqa: E402

p = argparse.ArgumentParser()
p.add_argument("--train", required=True)
p.add_argument("--val", required=True)
p.add_argument("--out", required=True)
p.add_argument("--groups", type=int, default=11)            # 一張畫面分成幾組（幾幀）
p.add_argument("--group-ch", type=int, default=8)           # 每組幾個潛在通道；潛在通道數 = groups × group-ch
p.add_argument("--clean-ch", type=int, default=2)           # 每組的前幾個通道放在頻帶兩端（語音蓋不到）的載波上
p.add_argument("--widths", default="")                      # 各層的寬度；不給就是 model.DEFAULT_WIDTHS（32,64,128,192）
p.add_argument("--init", default="")                        # 從這份權重檔（export.py 的 .bin）出發；通道數不同也可以
p.add_argument("--steps", type=int, default=52000)
p.add_argument("--batch", type=int, default=64)
p.add_argument("--lr", type=float, default=1.5e-4)
p.add_argument("--warmup", type=int, default=1000)
p.add_argument("--ema", type=float, default=0.999)
p.add_argument("--seed", type=int, default=1)
p.add_argument("--device", default="auto")                  # auto、cuda、mps、cpu
p.add_argument("--amp", action="store_true")                # CUDA 上用 bfloat16 的混合精度
p.add_argument("--data-on", default="cpu", choices=["cpu", "device"])   # 訓練資料放哪裡
p.add_argument("--val-count", type=int, default=0)          # 只用前幾張驗證圖（0 表示全部）；試跑時用
# 通道
p.add_argument("--snr-lo", type=float, default=-6.0)        # 沒有語音時，資料格訊雜比的範圍（dB）
p.add_argument("--snr-hi", type=float, default=28.0)
p.add_argument("--overlay-share", type=float, default=0.6)  # 幾成的畫面疊了 RADE V1
p.add_argument("--overlay-snr", default="0,28")             # 疊了語音時，通道雜訊那一項的資料格訊雜比範圍
p.add_argument("--overlay-db", type=float, default=hq.OVERLAY_INBAND_DB)   # 被蓋住的格點上「語音 ÷ 資料格」（dB）
p.add_argument("--overlay-jitter", type=float, default=2.0)  # 兩邊音量的差：± 這麼多 dB
p.add_argument("--skirt-db", default="-25,-8")              # 兩端的載波上，語音的裙邊比中間低幾 dB（每張抽一個）
p.add_argument("--spill", type=float, default=0.085)        # 「被蓋住」那一類的值有幾成其實落在兩端的載波上（見 規格.md 第 4 節）
p.add_argument("--miss-share", type=float, default=0.1)     # 疊了語音的幀裡，幾成沒被接收機認出兩端比較乾淨
p.add_argument("--fade-share", type=float, default=0.75)
p.add_argument("--slow-share", type=float, default=0.5)     # 幾成的畫面各幀的訊號強弱不同
p.add_argument("--slow-db", type=float, default=4.0)        # 各幀強弱的標準差（dB）
p.add_argument("--lost-share", type=float, default=0.2)
p.add_argument("--lost-max", type=float, default=0.8)
p.add_argument("--lost-db", default="10,40")
p.add_argument("--full-share", type=float, default=0.35)    # 幾成的畫面每一組都收到（1 表示不做「只收到前 k 組」）
p.add_argument("--join-share", type=float, default=0.10)    # 抽部分組時，有幾成從中間開始連續接收
p.add_argument("--drop-share", type=float, default=0.25)    # 幾成的畫面另外隨機掉幾組
p.add_argument("--drop-p", type=float, default=0.15)        # 那些畫面裡每組掉的機率
p.add_argument("--k-balance", type=float, default=1.0)      # 各種「收到幾組」之間的平衡：0 是單純的均方誤差，1 是各種情形的相對誤差一樣重
p.add_argument("--max-snr-db", type=float, default=MAX_SNR_DB)
p.add_argument("--ref-quantile", type=float, default=0.10)  # 參考雜訊取收到的值裡排在這個比例的那一個（0.5 是中位數）
p.add_argument("--norm", default="block", choices=["block", "group", "whole"])
# 疊字
p.add_argument("--text-share", type=float, default=0.2)     # 幾成的訓練畫面疊上隨機的字
p.add_argument("--text-bank", type=int, default=768)        # 先畫好幾張字的遮罩
# 驗證、紀錄、接續
p.add_argument("--checks", default="")                      # 驗證的情形；不給就用 hq_common.default_checks
p.add_argument("--check-every", type=int, default=1000)
p.add_argument("--progress-every", type=int, default=0)
p.add_argument("--resume", action="store_true")
p.add_argument("--drop-db", type=float, default=1.0)
p.add_argument("--keep-awake", action="store_true")
args = p.parse_args()


def pair(text, what):
    try:
        values = tuple(float(v) for v in text.split(","))
    except ValueError:
        values = ()
    if len(values) == 1:
        values = (values[0], values[0])
    if len(values) != 2 or values[0] > values[1]:
        raise SystemExit(f"{what} 要一個數，或「下限,上限」")
    return values


widths = tuple(int(w) for w in args.widths.split(",")) if args.widths else DEFAULT_WIDTHS
if len(widths) != 4 or min(widths) <= 0:
    raise SystemExit("--widths 要四個正整數，例如 64,128,256,384")
if not 0.0 <= args.ema < 1.0:
    raise SystemExit("--ema 要在 0 和 1 之間，例如 0.999")
if not 0.0 < args.ref_quantile <= 0.5:
    raise SystemExit("--ref-quantile 要大於 0、不超過 0.5")
if min(args.steps, args.batch, args.check_every) <= 0 or args.drop_db < 0 or args.val_count < 0:
    raise SystemExit("步數、批次、驗證間隔必須是正數；--drop-db、--val-count 必須大於等於 0")
if any(not 0 <= value <= 1 for value in (args.join_share, args.full_share, args.drop_share, args.drop_p, args.overlay_share,
                                            args.fade_share, args.lost_share, args.lost_max, args.miss_share, args.spill,
                                            args.slow_share, args.text_share)):
    raise SystemExit("各項抽樣機率與缺值比例上限必須介於 0 和 1")
channel = hq.ChannelConfig(
    snr_lo=args.snr_lo, snr_hi=args.snr_hi, overlay_share=args.overlay_share, overlay_snr=pair(args.overlay_snr, "--overlay-snr"),
    overlay_db=args.overlay_db, overlay_jitter=args.overlay_jitter, skirt_db=pair(args.skirt_db, "--skirt-db"), spill=args.spill,
    miss_share=args.miss_share, fade_share=args.fade_share, slow_share=args.slow_share, slow_db=args.slow_db,
    lost_share=args.lost_share, lost_max=args.lost_max, lost_db=pair(args.lost_db, "--lost-db"),
    full_share=args.full_share, join_share=args.join_share, drop_share=args.drop_share, drop_p=args.drop_p)

if args.device == "auto":
    name = "cuda" if torch.cuda.is_available() else ("mps" if torch.backends.mps.is_available() else "cpu")
else:
    name = args.device
dev = torch.device(name)
if args.amp and dev.type != "cuda":
    raise SystemExit("--amp 只在 CUDA 上用")

os.makedirs(args.out, exist_ok=True)
state_path = os.path.join(args.out, "last.pt")
log_path = os.path.join(args.out, "train.log")


def say(text):
    """印到終端機，同時附加到 train.log。終端機已經關掉的話只寫檔。"""
    try:
        print(text, flush=True)
    except OSError:
        pass
    with open(log_path, "a", encoding="utf-8") as f:
        f.write(text + "\n")


stop_requested = False


def interrupted(signum, frame):
    global stop_requested
    stop_requested = True                 # 等當前的 optimizer、EMA 與紀錄都完成再存檔


STOP_SIGNALS = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)
for stop_signal in STOP_SIGNALS:
    signal.signal(stop_signal, interrupted)
if args.keep_awake:
    try:
        subprocess.Popen(["caffeinate", "-is", "-w", str(os.getpid())])
    except OSError:
        pass

# ---- 資料 ----
train_np = np.load(args.train, mmap_mode="r")               # uint8 [N,高,寬,3]
if train_np.dtype != np.uint8 or train_np.ndim != 4 or train_np.shape[-1] != 3 or min(train_np.shape) == 0:
    raise SystemExit("訓練圖需為非空的 uint8 陣列 [張數,高,寬,3]")
PIC_H, PIC_W = int(train_np.shape[1]), int(train_np.shape[2])
if PIC_H % 8 or PIC_W % 8:
    raise SystemExit("畫面的寬與高要是 8 的倍數")
n_train = len(train_np)
val_np = np.load(args.val)
if val_np.dtype != np.uint8 or val_np.shape[1:] != train_np.shape[1:] or not len(val_np):
    raise SystemExit("驗證圖需為非空的 uint8 陣列，大小與訓練圖一致")
if args.val_count > 0:
    val_np = val_np[:args.val_count]
val_cpu = torch.from_numpy(np.ascontiguousarray(val_np))    # uint8，留在 CPU，一批一批送
layout = hq.Layout(args.groups, args.group_ch, args.clean_ch, (PIC_H // 8, PIC_W // 8))
shape = (layout.latent, layout.grid_h, layout.grid_w)

config = {"groups": args.groups, "group_ch": args.group_ch, "clean_ch": args.clean_ch, "widths": list(widths), "picture": [PIC_W, PIC_H],
          "steps": args.steps, "batch": args.batch, "lr": args.lr, "warmup": args.warmup, "ema": args.ema, "max_snr_db": args.max_snr_db,
          "ref_quantile": args.ref_quantile, "norm": args.norm, "text_share": args.text_share, "amp": bool(args.amp),
          "k_balance": args.k_balance,
          "channel": channel.as_dict()}
checks_text = args.checks or hq.default_checks(layout, overlay=args.overlay_share > 0.0)
checks = hq.parse_checks(checks_text, layout)
config["checks"] = checks_text
config.update(seed=args.seed, text_bank=args.text_bank, val_count=len(val_cpu), train_count=n_train,
              data_on=args.data_on, check_every=args.check_every, drop_db=args.drop_db)

say("──── " + time.strftime("%Y-%m-%d %H:%M:%S") + " ────")
resumed = torch.load(state_path, map_location="cpu") if args.resume and os.path.exists(state_path) else None
if resumed is not None:
    old_config = resumed["config"]
    old_config["channel"].setdefault("join_share", 0.0)
    changed = [k for k in old_config if k in config and old_config[k] != config[k]]
    if changed:
        raise SystemExit(f"{state_path} 是用不同的設定（{'、'.join(changed)}）訓練的，不能接著跑；換一個 --out，或把設定改回來")
start_step = resumed["step"] if resumed is not None else 0
torch.manual_seed(args.seed + start_step)                   # 接續時換一組亂數，不重複開頭那一段
rng = np.random.default_rng(args.seed + start_step)          # 取哪幾張訓練圖
if dev.type == "cuda":
    torch.backends.cudnn.benchmark = True

chunks = None
if args.data_on == "device":
    # 整份放上 GPU，分塊（每塊小於 2^31 個元素，理由見 ../train.py）
    CHUNK = max(1000, min(40000, (2 ** 31 - 1) // (PIC_H * PIC_W * 3) // 1000 * 1000))
    chunks = [torch.from_numpy(np.array(train_np[i:i + CHUNK])).to(dev) for i in range(0, n_train, CHUNK)]
    chunk_sizes = [len(c) for c in chunks]
    chunk_probs = torch.tensor(chunk_sizes, dtype=torch.float)
    cpu_gen = torch.Generator().manual_seed(args.seed + start_step)


def next_batch():
    """一批訓練圖：[batch,3,高,寬]、0–1、連續的 NCHW（MPS 遇到 permute 之後沒有整理過的張量會出錯或變慢）。一半左右翻轉。"""
    if chunks is not None:
        k = int(torch.multinomial(chunk_probs, 1, generator=cpu_gen))
        idx = torch.randint(0, chunk_sizes[k], (args.batch,), device=dev)
        raw = torch.index_select(chunks[k], 0, idx)
    else:
        idx = np.sort(rng.integers(0, n_train, size=args.batch))
        raw = torch.from_numpy(train_np[idx]).to(dev)
    x = raw.permute(0, 3, 1, 2).contiguous().float().div(255.0)
    flip = torch.rand(args.batch, device=dev) < 0.5
    return torch.where(flip[:, None, None, None], x.flip(3), x).contiguous()


# ---- 模型 ----
model = JSCC(layout.latent, 2, widths, (PIC_W, PIC_H))
say(f"訓練 {n_train} 張、驗證 {len(val_cpu)} 張；畫面 {PIC_W}×{PIC_H}；{layout.describe()}；各層寬度 {'／'.join(str(w) for w in widths)}；"
    f"裝置 {dev}" + ("（混合精度）" if args.amp else "") + f"；訓練資料放在 {'GPU' if chunks is not None else '主記憶體'}；"
    f"學習率上限 {args.lr}；PyTorch {torch.__version__}")
say(f"通道：{channel.overlay_share:g} 的畫面疊 RADE V1（被蓋住的值干擾 {channel.overlay_db:g}±{channel.overlay_jitter:g} dB、"
    f"兩端的裙邊比它低 {-channel.skirt_db[1]:g}–{-channel.skirt_db[0]:g} dB、通道 {channel.overlay_snr[0]:g}–{channel.overlay_snr[1]:g} dB），"
    f"其餘 {channel.snr_lo:g}–{channel.snr_hi:g} dB；{channel.fade_share:g} 有衰落、{channel.slow_share:g} 各幀強弱差 {channel.slow_db:g} dB；"
    f"缺值 {channel.lost_share:g} 的畫面、每張 0–{channel.lost_max:g}、弱 {channel.lost_db[0]:g}–{channel.lost_db[1]:g} dB；"
    f"{channel.full_share:g} 全部收到、其餘抽組數，其中 {channel.join_share:g} 模擬中途開始接收；{channel.drop_share:g} 另外每組有 {channel.drop_p:g} 的機率沒收到；"
    f"參考雜訊取前 {args.ref_quantile:g}；正規化 {args.norm}；{args.text_share:g} 的畫面疊字；收到幾組之間的平衡 {args.k_balance:g}")


def embed(name, old, new):
    """各層加寬時把舊權重放進形狀較大的 new（就地修改）。和 ../train.py 相同。"""
    if old.dim() != new.dim() or any(a > b for a, b in zip(old.shape, new.shape)):
        return False
    if ".films." in name:
        half_old, half_new = old.shape[0] // 2, new.shape[0] // 2
        new[:half_old] = old[:half_old]
        new[half_new:half_new + half_old] = old[half_old:]
        return True
    if old.dim() >= 2:
        new[:old.shape[0]] = 0.0
    new[tuple(slice(0, size) for size in old.shape)] = old
    return True


def grow_latent(name, old, new, old_latent, new_latent):
    """潛在通道變多時瓶頸兩側的三個張量：舊的通道照搬，新增的從很小的值開始。和 ../train.py 相同。"""
    if name == "enc.head.bias":
        new.zero_()
        new[:old_latent] = old
    elif name == "enc.head.weight":
        if old.shape[1:] != new.shape[1:]:
            return False
        fresh_rms = new[old_latent:].pow(2).mean().sqrt().clamp_min(1e-12)
        new[old_latent:] *= 0.1 * old.pow(2).mean().sqrt() / fresh_rms
        new[:old_latent] = old
    else:
        if old.shape[0] != new.shape[0] or old.shape[1] != 2 * old_latent:
            return False
        new.zero_()
        new[:, :old_latent] = old[:, :old_latent] * math.sqrt(old_latent / new_latent)
        new[:, new_latent:new_latent + old_latent] = old[:, old_latent:]
    return True


if args.init and resumed is None:
    from export import read_weights
    state, latent, _, init_arch = read_weights(args.init)
    if init_arch != 2:
        raise SystemExit("--init 要是結構 2 的權重檔")
    own = model.state_dict()
    notes, fresh = [], []
    bottleneck = ("enc.head.weight", "enc.head.bias", "dec.inp.weight")
    with torch.no_grad():
        for key, value in state.items():
            if own[key].shape == value.shape:
                own[key].copy_(value)
            elif key in bottleneck and latent < layout.latent and widths_of(state) == widths:
                if not grow_latent(key, value, own[key], latent, layout.latent):
                    raise SystemExit(f"{key} 的形狀接不上")
            elif key in bottleneck:
                fresh.append(key)                         # 通道數不同又不是單純變多：這幾層從頭學
            elif not embed(key, value, own[key]):
                raise SystemExit(f"{key} 的形狀接不上")
    if latent < layout.latent and not fresh:
        notes.append(f"潛在通道 {latent} → {layout.latent}：舊的照搬，新增的從很小的值開始")
    if fresh:
        notes.append(f"潛在通道 {latent} → {layout.latent}：{'、'.join(fresh)} 從頭學")
    if widths_of(state) != widths:
        notes.append("各層加寬：舊權重放在前面的通道")
    say(f"從 {args.init} 出發" + (f"（{'；'.join(notes)}）" if notes else "（每個張量的形狀都相同，直接照搬）"))

model.to(dev)
params = list(model.parameters())
say(f"參數 {sum(q.numel() for q in params) / 1e6:.2f} M")
try:
    opt = torch.optim.AdamW(params, lr=args.lr, weight_decay=1e-5, fused=True)
except (RuntimeError, TypeError, ValueError):
    opt = torch.optim.AdamW(params, lr=args.lr, weight_decay=1e-5)
if resumed is not None:
    model.load_state_dict(resumed["model"])
    opt.load_state_dict(resumed["opt"])
EMA_EVERY = 10
ema = copy.deepcopy(model).requires_grad_(False) if args.ema > 0.0 else None
if ema is not None and resumed is not None:
    ema.load_state_dict(resumed["ema"])
ema_params = list(ema.parameters()) if ema is not None else []
ema_weight = 1.0 - args.ema ** EMA_EVERY
REF_LO, REF_HI = 10.0 ** (-args.max_snr_db / 10.0), 10.0 ** (-model.min_snr_db / 10.0)
# 收到 0、1、…、groups 組時的平均誤差（一路累計；還沒遇過的是 NaN）。--k-balance 用
k_mse = torch.full((layout.groups + 1,), float("nan"), device=dev)
if resumed is not None and resumed.get("k_mse") is not None:
    k_mse = torch.tensor(resumed["k_mse"], device=dev)

text_bank, text_note = (None, "")
if args.text_share > 0.0:
    text_bank, text_note = hq.make_text_bank(args.text_bank, PIC_W, PIC_H, seed=args.seed)
    text_bank = text_bank.to(dev)
    say(f"疊字用的遮罩 {len(text_bank)} 張；{text_note}")
# 驗證時疊字用另一批（固定的種子），不管訓練時有沒有疊字都量
val_bank, _ = hq.make_text_bank(64, PIC_W, PIC_H, seed=977)


def autocast():
    return torch.autocast(device_type="cuda", dtype=torch.bfloat16, enabled=args.amp)


def lr_at(step):
    if step < args.warmup:
        return args.lr * (step + 1) / args.warmup
    t = (step - args.warmup) / max(1, args.steps - args.warmup)
    return args.lr * (0.02 + 0.98 * 0.5 * (1 + math.cos(math.pi * t)))


def decode(dec, z, true_var, believed, mask, noise):
    """通道值 → 加雜訊 → 接收端的處理 → 解碼。"""
    y = z + noise * torch.sqrt(true_var / 2.0)
    ref = hq.reference_hq(believed, mask, args.ref_quantile, REF_LO, REF_HI)
    v, weight, snr_db = hq.receive_hq(y, believed, mask, ref)
    with autocast():
        out = dec(v, snr_db, weight)
    return out.float()


def encode(enc, x):
    with autocast():
        z = enc(x)
    return hq.normalize(z.float(), layout, args.norm)


# ---- 驗證 ----
VAL_BATCH = 100 if PIC_W * PIC_H <= 192 * 144 else 50
TEXT_CHECK = next((c for c in checks if c["name"] == "ov15"),
                  next((c for c in checks if c["kind"] == "ov" and c["k"] == layout.groups and not c["missing"]), checks[0]))


def evaluate(net):
    """各種驗證情形的平均 PSNR，另外一項「有字的地方」（TEXT_CHECK 那一種情形、驗證圖疊上固定的字，只算有字的範圍）。"""
    net.eval()
    got = {c["name"]: [] for c in checks}
    text_got = []
    with torch.no_grad():
        for i in range(0, len(val_cpu), VAL_BATCH):
            x = val_cpu[i:i + VAL_BATCH].to(dev).permute(0, 3, 1, 2).contiguous().float().div(255.0)
            z = encode(net.enc, x)
            for ci, check in enumerate(checks):
                gen = torch.Generator().manual_seed(7000 + 131 * ci + i)
                var, believed, mask = hq.check_channel(check, len(x), layout, channel, gen)
                noise = torch.randn(z.shape, generator=gen)
                var = var.to(dev)
                out = decode(net.dec, z, var, believed.to(dev), mask.to(dev), noise.to(dev))
                got[check["name"]].append(psnr_uint8(out, x).cpu())
            gen = torch.Generator().manual_seed(9000 + i)
            xt, area = hq.add_text(x, val_bank, 1.0, gen)
            var, believed, mask = hq.check_channel(TEXT_CHECK, len(x), layout, channel, gen)
            noise = torch.randn(z.shape, generator=gen)
            var = var.to(dev)
            out = decode(net.dec, encode(net.enc, xt), var, believed.to(dev), mask.to(dev), noise.to(dev))
            err = ((torch.round(out.clamp(0, 1) * 255.0) - torch.round(xt * 255.0)) ** 2 * area).sum(dim=(1, 2, 3))
            text_got.append((10.0 * torch.log10(255.0 ** 2 / (err / (3.0 * area.sum(dim=(1, 2, 3)).clamp_min(1.0))).clamp_min(1e-9))).cpu())
    net.train()
    return {name: float(torch.cat(v).mean()) for name, v in got.items()}, float(torch.cat(text_got).mean())


def psnr_text(ev, text_psnr, raw=None):
    line = "  ".join(f"{k}:{v:.2f}" for k, v in ev.items()) + f"  平均 {sum(ev.values()) / len(ev):.2f}"
    if raw is not None:
        line += f"｜當下的權重 平均 {sum(raw.values()) / len(raw):.2f}"
    return line + f"｜有字的地方（{TEXT_CHECK['name']}）{text_psnr:.2f}"


def hms(seconds):
    seconds = int(seconds + 0.5)
    return f"{seconds // 3600}:{seconds % 3600 // 60:02d}:{seconds % 60:02d}"


def snapshot():
    return (copy.deepcopy(model.state_dict()), copy.deepcopy(opt.state_dict()),
            copy.deepcopy(ema.state_dict()) if ema is not None else None, k_mse.clone())


def write(payload, path):
    torch.save(payload, path + ".tmp")
    os.replace(path + ".tmp", path)


def export_checkpoint(step, weights):
    """存成 eval_hq.py 與 ../export.py 讀的檢查點。「hq」那一項是這個模式另外要知道的安排（核心整合時寫進模式表）。"""
    return {"model": weights, "latent": layout.latent, "architecture": 2,
            "widths": list(widths), "picture": [PIC_W, PIC_H], "step": step,
            "hq": dict(layout.as_dict(), ref_quantile=args.ref_quantile, norm=args.norm, max_snr_db=args.max_snr_db,
                       spill=args.spill, checks=checks_text, channel=channel.as_dict())}


def save(name, step, source=None):
    write(export_checkpoint(step, (model if source is None else source).state_dict()), os.path.join(args.out, name))


def candidate(step, scores, text_psnr):
    source = ema if ema is not None else model
    weights = {name: value.detach().to("cpu", copy=True) for name, value in source.state_dict().items()}
    return {"step": step, "psnr": scores, "text": text_psnr, "weights": weights}


def average(scores):
    return sum(scores.values()) / len(scores)


TREND_STEP = 10_000


def awgn_trend(history):
    """使用驗證時未取整的部署權重分數。漏了某次驗證或某項分數時保留缺值，避免誤判連續下降。"""
    scheduled = set(range(args.check_every, TREND_STEP, args.check_every))
    scheduled.update((args.warmup, TREND_STEP))
    steps = sorted(step for step in scheduled if max(1, args.warmup) <= step <= TREND_STEP)
    key = "psnr_ema" if ema is not None else "psnr"
    scores = {entry["step"]: entry[key] for entry in history if key in entry}
    result = {"steps": steps, "source": "ema" if ema is not None else "raw"}
    falling = len(steps) >= 3
    for name in ("awgn10", "awgn20"):
        values = [scores.get(step, {}).get(name) for step in steps]
        values = [v if v is not None and math.isfinite(v) else None for v in values]
        result[name] = values
        if None in values or any(b >= a for a, b in zip(values, values[1:])):
            falling = False
    result["both_declining"] = falling
    return result


def save_log():
    path = os.path.join(args.out, "log.json")
    with open(path + ".tmp", "w") as f:
        json.dump(log, f)
    os.replace(path + ".tmp", path)


def training_random_state():
    state = {"cpu": torch.get_rng_state(), "numpy": rng.bit_generator.state, "device": dev.type}
    if dev.type == "cuda":
        state["accelerator"] = torch.cuda.get_rng_state(dev)
    elif dev.type == "mps":
        state["accelerator"] = torch.mps.get_rng_state()
    if chunks is not None:
        state["chunk"] = cpu_gen.get_state()
    return state


def restore_random_state(state):
    torch.set_rng_state(state["cpu"])
    rng.bit_generator.state = state["numpy"]
    if chunks is not None:
        cpu_gen.set_state(state["chunk"])
    if state["device"] != dev.type:
        say("換了裝置，沿用 CPU 取樣的狀態；新裝置使用接續步數的亂數種子")
    elif dev.type == "cuda":
        torch.cuda.set_rng_state(state["accelerator"], dev)
    elif dev.type == "mps":
        torch.mps.set_rng_state(state["accelerator"])


say(f"驗證的情形：{checks_text}（寫法見 hq_common.py；疊了語音時整個訊號對 3 kHz 雜訊的訊雜比是這裡的數字加 2.5 dB）")
first, first_text = evaluate(model)
best_metric = average(first)
best_state = snapshot()
best_state_step = start_step
lr_scale, rollbacks, log, elapsed_before = 1.0, 0, [], 0.0
if resumed is None:
    say("開始之前  " + psnr_text(first, first_text))
    selected = candidate(0, first, first_text)
else:
    say(f"從第 {start_step} 步接著跑（已經跑了 {hms(resumed['seconds'])}）  " + psnr_text(first, first_text))
    lr_scale, rollbacks = resumed["lr_scale"], resumed["rollbacks"]
    log, elapsed_before = resumed["log"], resumed["seconds"]
    if "rollback" in resumed:
        best_state, best_state_step, best_metric = resumed["rollback"]
        selected = resumed["selected"]
        restore_random_state(resumed["random"])
    else:
        # 舊 last.pt 沒有歷史最佳的模型、最佳化器與亂數。由接續點重新開始比較。
        say("舊狀態沒有完整的歷史最佳與亂數，從這次接續的權重重新選模")
        scores, text_psnr = evaluate(ema) if ema is not None else (first, first_text)
        selected = candidate(start_step, scores, text_psnr)
write(export_checkpoint(selected["step"], selected["weights"]), os.path.join(args.out, "best.pt"))
if ema is not None:
    say("每次驗證列出權重的移動平均；最新的存成 ema.pt，驗證平均最佳的存成 best.pt 供匯出")
interval = resumed.get("interval", (0., 0., 0, 0)) if resumed is not None else (0., 0., 0, 0)
early_stop = resumed.get("early_stop") if resumed is not None else None
resumed = None
loss_acc = torch.tensor(interval[0], device=dev)
progress_acc = torch.tensor(interval[1], device=dev)
acc_steps, progress_steps = interval[2:]
done = start_step
t0 = time.time()
t_last = t0


def save_state():
    write({"model": model.state_dict(), "opt": opt.state_dict(), "ema": ema.state_dict() if ema is not None else None,
           "step": done, "lr_scale": lr_scale, "best_metric": average(selected["psnr"]), "best_step": selected["step"], "rollbacks": rollbacks,
           "selected": selected, "rollback": (best_state, best_state_step, best_metric), "random": training_random_state(),
           "interval": (loss_acc.item(), progress_acc.item(), acc_steps, progress_steps),
           "log": log, "early_stop": early_stop, "seconds": elapsed_before + time.time() - t0, "config": config, "k_mse": k_mse.tolist()}, state_path)
    if ema is not None:
        save("ema.pt", done, ema)


try:
    for step in range(start_step, start_step if early_stop else args.steps):
        if stop_requested:
            raise KeyboardInterrupt
        lr = lr_at(step) * lr_scale
        for group in opt.param_groups:
            group["lr"] = lr
        x = next_batch()
        if text_bank is not None:
            x, _ = hq.add_text(x, text_bank, args.text_share)
        true_var, believed, mask = hq.sample_channel(args.batch, layout, channel, dev)
        z = encode(model.enc, x)
        out = decode(model.dec, z, true_var, believed, mask, torch.randn_like(z))
        err = ((out - x) ** 2).mean(dim=(1, 2, 3))                     # 每張畫面的均方誤差
        if args.k_balance > 0.0 and layout.groups > 1:
            with torch.no_grad():
                got = torch.nn.functional.one_hot(mask[:, ::layout.group_ch, 0, 0].sum(dim=1), layout.groups + 1).float()   # [batch, 組數+1]
                seen = got.sum(dim=0)
                mean = (got * err.detach()[:, None]).sum(dim=0) / seen.clamp_min(1.0)
                k_mse = torch.where(seen > 0, torch.where(torch.isnan(k_mse), mean, 0.98 * k_mse + 0.02 * mean), k_mse)
                ratio = k_mse[layout.groups] / (got * torch.nan_to_num(k_mse, nan=1.0)[None, :]).sum(dim=1)
                weight = torch.nan_to_num(ratio, nan=1.0).clamp(0.01, 1.0) ** args.k_balance
            loss = torch.mean(err * weight)
        else:
            loss = torch.mean(err)
        opt.zero_grad(set_to_none=True)
        loss.backward()
        torch.nn.utils.clip_grad_norm_(params, 1.0)
        opt.step()
        done = step + 1
        if ema is not None and done % EMA_EVERY == 0:
            with torch.no_grad():
                for averaged, current in zip(ema_params, params):
                    averaged.lerp_(current, ema_weight)
        loss_acc += loss.detach()
        progress_acc += loss.detach()
        acc_steps += 1
        progress_steps += 1

        trend_checkpoint = args.steps >= TREND_STEP and done in (args.warmup, TREND_STEP)
        checking = done % args.check_every == 0 or done == args.steps or trend_checkpoint
        if args.progress_every > 0 and done % args.progress_every == 0 and not checking:
            recent = progress_acc.item() / progress_steps
            spent = time.time() - t0
            remaining = spent / (done - start_step) * (args.steps - done)
            say(f"  步 {done:6d}/{args.steps}（{100.0 * done / args.steps:4.1f}%）  損失 {recent:.5f}  "
                f"每步 {(time.time() - t_last) / acc_steps * 1000:5.1f} ms  已經跑了 {hms(elapsed_before + spent)}  還要約 {hms(remaining)}")
            progress_acc.zero_()
            progress_steps = 0

        if checking:
            mean_loss = loss_acc.item() / acc_steps
            ms_per_step = (time.time() - t_last) / acc_steps * 1000
            loss_acc.zero_()
            progress_acc.zero_()
            acc_steps = 0
            progress_steps = 0
            ev, ev_text = evaluate(model)
            ev_ema, ev_ema_text = evaluate(ema) if ema is not None else (None, None)
            metric = average(ev)
            note = ""
            if not (math.isfinite(metric) and math.isfinite(mean_loss)) or metric < best_metric - args.drop_db:
                model.load_state_dict(best_state[0])
                opt.load_state_dict(copy.deepcopy(best_state[1]))
                if ema is not None:
                    ema.load_state_dict(best_state[2])
                k_mse = best_state[3].to(dev).clone()
                lr_scale *= 0.5
                rollbacks += 1
                note = f"  ← 發散，退回第 {best_state_step} 步，學習率係數 {lr_scale:g}"
            else:
                if metric > best_metric:
                    best_metric = metric
                    best_state = snapshot()
                    best_state_step = done
                scores, text_psnr = (ev_ema, ev_ema_text) if ema is not None else (ev, ev_text)
                if average(scores) > average(selected["psnr"]):
                    selected = candidate(done, scores, text_psnr)
                    write(export_checkpoint(done, selected["weights"]), os.path.join(args.out, "best.pt"))
            elapsed = elapsed_before + time.time() - t0
            entry = {"step": done, "loss": mean_loss, "seconds": elapsed, "lr": lr, "psnr": ev, "text": ev_text, "rolled_back": bool(note)}
            if ev_ema is not None:
                entry["psnr_ema"], entry["text_ema"] = ev_ema, ev_ema_text
            log.append(entry)
            say(f"步 {done:6d}  損失 {mean_loss:.5f}  {elapsed / 60:5.1f} 分  每步 {ms_per_step:5.1f} ms  學習率 {lr:.2e}  "
                + (psnr_text(ev, ev_text) if ev_ema is None else psnr_text(ev_ema, ev_ema_text, ev)) + note)
            if done == TREND_STEP:
                trend = entry["awgn_trend"] = awgn_trend(log)
                if trend["both_declining"] and done < args.steps:
                    early_stop = {"reason": "awgn_decline", "step": done}
                say(f"第 {done} 步 AWGN 趨勢（{trend['source']}） " + json.dumps(trend))
                if early_stop:
                    say("awgn10 與 awgn20 自暖身結束後每次都下降，依規格提前結束並保存權重。")
                elif done < args.steps:
                    say("未達兩項持續下降的停訓條件，繼續訓練。")
            save_log()
            save_state()
            if early_stop:
                break
            t_last = time.time()
except KeyboardInterrupt:
    for stop_signal in STOP_SIGNALS:
        signal.signal(stop_signal, signal.SIG_IGN)
    save_state()
    say(f"\n在第 {done} 步中斷，狀態存在 {state_path}。加上 --resume 再執行同一行指令，就會從這裡接著跑。")
    raise SystemExit(130)

last_check = log[-1] if log else None
if last_check and last_check["step"] == done and not last_check["rolled_back"]:
    final, final_text = last_check["psnr"], last_check["text"]
    final_ema, final_ema_text = last_check.get("psnr_ema"), last_check.get("text_ema")
else:
    final, final_text = evaluate(model)
    final_ema, final_ema_text = evaluate(ema) if ema is not None else (None, None)
if done == start_step:
    save_log()                           # 雲端可能只取回了已完成或已停訓的 last.pt
save("model.pt", done)
if ema is not None:
    save("ema.pt", done, ema)
minutes = (elapsed_before + time.time() - t0) / 60
with open(os.path.join(args.out, "final.json"), "w") as f:
    json.dump({"final": final, "final_text": final_text, "final_ema": final_ema, "final_ema_text": final_ema_text, "rollbacks": rollbacks,
               "selected": selected["psnr"], "selected_text": selected["text"], "best_step": selected["step"],
               "selected_source": "ema" if ema is not None else "raw", "minutes": minutes, "config": config,
               "completed_steps": done, "planned_steps": args.steps, "early_stop": early_stop}, f)
say("最後的模型  " + psnr_text(final, final_text))
if final_ema is not None:
    say("權重的移動平均  " + psnr_text(final_ema, final_ema_text))
outcome = "依 AWGN 走勢提前結束" if early_stop else "完成"
say(f"{outcome}（{done}/{args.steps} 步）；退回 {rollbacks} 次；共 {minutes:.1f} 分。模型存在 {os.path.join(args.out, 'model.pt')}"
    + (f"，移動平均的那一份是 {os.path.join(args.out, 'ema.pt')}" if ema is not None else ""))
