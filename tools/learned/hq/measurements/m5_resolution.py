# Which picture size for a given number of channel values?  The existing models are fully convolutional, so each can be run at
# any size (not trained for it: a floor, not the final figure).  Everything is scored against the same 512x384 version of the scene.
import os, sys, site, json, random, time
site.addsitedir(os.path.expanduser('~/Library/Python/3.9/lib/python/site-packages'))
import numpy as np
import torch
import torch.nn.functional as F
from PIL import Image
ROOT = '/Users/pty11111/Documents/hf-nbtv'
sys.path.insert(0, os.path.join(ROOT, 'tools/learned'))
from model import JSCC, receive, reference_noise, widths_of
from export import read_weights, read_picture

SC = sys.argv[1]
NPHOTO = int(sys.argv[2]) if len(sys.argv) > 2 else 200
dev = torch.device('mps')
REF = (512, 384)
SIZES = [(96, 72), (128, 96), (160, 120), (192, 144), (224, 168), (256, 192), (288, 216), (320, 240), (384, 288), (448, 336), (512, 384)]
MODELS = [('261123-1', 'HF 72ch'), ('261122-4', 'HF 72ch wide'), ('261122-3', 'HF 24ch'), ('261123-4', 'HF 14ch wide'),
          ('261125-3', 'FM 18ch'), ('261126-2', 'FM 23ch'), ('261126-1', 'FM 36ch')]
VALUES_PER_SECOND = 7776 / 2.72

src = os.path.join(ROOT, 'tools/learned/data/coco/val2017')
files = sorted(os.path.join(src, f) for f in os.listdir(src) if f.lower().endswith(('.jpg', '.jpeg', '.png')))
random.Random(1).shuffle(files)
held = files[:400]                       # the photos no model was trained on (same split as prep.py)
photos = []
for p in held:
    im = Image.open(p).convert('RGB')
    w, h = im.size
    bw = min(w, h * 4 / 3); bh = bw * 3 / 4
    if bw < REF[0]:
        continue
    box = ((w - bw) / 2, (h - bh) / 2, (w + bw) / 2, (h + bh) / 2)
    photos.append((im, box))
    if len(photos) >= NPHOTO:
        break
print('photos with a 4:3 area at least %d wide: %d' % (REF[0], len(photos)), flush=True)

def at(size):
    arr = np.stack([np.asarray(im.resize(size, Image.LANCZOS, box=box, reducing_gap=3.0), np.uint8) for im, box in photos])
    return torch.from_numpy(arr).permute(0, 3, 1, 2).contiguous().float().div(255.0)

ref = at(REF)                           # [N,3,384,512] on CPU
def psnr(a, b):
    a = torch.round(a.clamp(0, 1) * 255.0); b = torch.round(b.clamp(0, 1) * 255.0)
    return 10.0 * torch.log10(255.0 ** 2 / (a - b).pow(2).mean(dim=(1, 2, 3)).clamp_min(1e-9))
def up(y):
    return y if tuple(y.shape[-2:]) == (REF[1], REF[0]) else F.interpolate(y, size=(REF[1], REF[0]), mode='bicubic', align_corners=False)

pics = {s: at(s) for s in SIZES}
out = {'ceiling': {}, 'runs': []}
for s in SIZES:
    out['ceiling']['%dx%d' % s] = float(psnr(up(pics[s]), ref).mean())
print('ceiling (picture sent perfectly, enlarged to 512x384, against the 512x384 scene):')
print('  ' + '  '.join('%s %.2f' % kv for kv in out['ceiling'].items()), flush=True)

# channel conditions: (name, kind, parameter)
SIG = 0.558          # cell SNR = total SNR x this, when picture and voice have equal power (see m1)
def conditions(shape, gen):
    c = {}
    for snr in (0.0, 5.0, 10.0, 20.0):
        c['awgn%g' % snr] = torch.full(shape, 10.0 ** (-snr / 10.0))
    for tot in (10.0, 15.0, 25.0):
        n = 1.0 / (10.0 ** (tot / 10.0) * SIG)
        clean = torch.rand(shape, generator=gen) < 0.344
        c['overlay%g' % tot] = torch.where(clean, torch.tensor(0.16 + n), torch.tensor(1.62 + n))
    return c

for name, label in MODELS:
    path = os.path.join(ROOT, 'models', name + '.bin')
    state, latent, _, arch = read_weights(path)
    model = JSCC(latent, arch, widths_of(state), read_picture(path))
    model.load_state_dict(state); model.to(dev).eval()
    for s in SIZES:
        values = latent * (s[0] // 8) * (s[1] // 8)
        if not 6000 <= values <= 125000:
            continue
        t0 = time.time()
        gen = torch.Generator().manual_seed(11)
        res = {}
        native = {}
        bs = 8 if s[0] >= 384 else 16
        shape1 = (latent, s[1] // 8, s[0] // 8)
        acc = {}
        with torch.no_grad():
            for i in range(0, len(photos), bs):
                x = pics[s][i:i + bs].to(dev)
                z = model.encode(x)
                conds = conditions((len(x),) + shape1, gen)
                for cname, var in conds.items():
                    noise = torch.randn(var.shape, generator=gen)
                    y = z + (noise * torch.sqrt(var / 2.0)).to(dev)
                    r = reference_noise(var, model.min_snr_db)
                    v, wgt, snr_db = receive(y, var.to(dev), r)
                    xh = model.dec(v, snr_db, wgt).cpu()
                    acc.setdefault(cname, [[], []])
                    acc[cname][0].append(psnr(xh, pics[s][i:i + bs]))
                    acc[cname][1].append(psnr(up(xh), ref[i:i + bs]))
        row = {'model': name, 'label': label, 'size': '%dx%d' % s, 'latent': latent, 'values': values, 'seconds': values / VALUES_PER_SECOND,
               'native': {k: float(torch.cat(v[0]).mean()) for k, v in acc.items()}, 'at512': {k: float(torch.cat(v[1]).mean()) for k, v in acc.items()}}
        out['runs'].append(row)
        print('%-9s %-13s %-8s %6d values %5.1f s | at 512x384: ' % (name, label, row['size'], values, row['seconds'])
              + ' '.join('%s %.2f' % (k, v) for k, v in row['at512'].items()) + ' | native awgn10 %.2f overlay15 %.2f | %.0f s'
              % (row['native']['awgn10'], row['native']['overlay15'], time.time() - t0), flush=True)
        json.dump(out, open(os.path.join(SC, 'results/m5_resolution.json'), 'w'))
    del model
print('done')
