# RADE V1 as interference in the picture modem's cells (files only).
# Equal average audio power for picture and voice, as the app's overlay layout does.
import os, sys, site, json
site.addsitedir(os.path.expanduser('~/Library/Python/3.9/lib/python/site-packages'))
import numpy as np
from scipy import signal
from scipy.io import wavfile

SC = sys.argv[1]
FS, NFFT, CP, SYM = 12000, 256, 64, 320
B0, B1 = 8, 56
bins = np.arange(B0, B1 + 1)

rate, pic = wavfile.read(os.path.join(SC, 'in/pic11.wav'))
assert rate == FS
pic = pic.astype(np.float64) / 32768.0
iq = np.fromfile(os.path.join(SC, 'in/rade_v1_50s.iq'), dtype=np.complex64).astype(np.complex128)
voice = np.real(signal.resample_poly(iq, 3, 2))

def active(x):
    e = x ** 2
    lvl = np.convolve(e, np.ones(1200) / 1200.0, mode='same')
    m = lvl > 0.05 * np.percentile(lvl, 95)
    return float(e[m].mean()), m

pp, mp = active(pic)
pv, mv = active(voice)
print('picture: %d samples, active power %.5f; voice: %d samples (%.1f s), active power %.5f, complex rms %.3f'
      % (len(pic), pp, len(voice), len(voice) / FS, pv, np.sqrt(np.mean(np.abs(iq) ** 2))))
pic = pic / np.sqrt(pp)
voice = voice / np.sqrt(pv)

# symbol timing of the picture: cyclic-prefix correlation over the active part
start = int(np.argmax(mp))
seg = pic[start:start + 102 * SYM * 3 + SYM]
best = None
for off in range(SYM):
    s = 0.0
    for j in range(0, 300):
        a = seg[off + j * SYM: off + j * SYM + CP]
        b = seg[off + j * SYM + NFFT: off + j * SYM + NFFT + CP]
        s += float(np.dot(a, b))
    if best is None or s > best[0]:
        best = (s, off)
t0 = start + best[1]
# walk back to the first symbol of the transmission (energy onset is within one symbol of start)
print('first active sample %d, symbol phase %d -> grid origin %d (expected 12000 for 1.0 s lead)' % (start, best[1], t0))
t0 = t0 - ((t0 - 12000 + SYM // 2) // SYM) * SYM if abs(((t0 - 12000 + SYM // 2) % SYM) - SYM // 2) < 40 else t0
print('using grid origin', t0)

def demod(x, origin, nsym, adv=16):
    out = np.zeros((nsym, len(bins)), np.complex128)
    for j in range(nsym):
        a = origin + j * SYM + CP - adv
        f = np.fft.fft(x[a:a + NFFT]) / NFFT
        out[j] = f[bins]
    return out

frames = 18
FRAME = 102
grid = demod(pic, t0, frames * FRAME)
pay = np.zeros((frames * 100, len(bins)), np.complex128)
for f in range(frames):
    pay[f * 100:(f + 1) * 100] = grid[f * FRAME + 2: f * FRAME + 102]
j = np.arange(frames * 100) % 100
pilot = (bins[None, :] % 6) == (2 * (j[:, None] % 3))
pw = np.abs(pay) ** 2
data_power_k = np.array([pw[~pilot[:, i], i].mean() for i in range(len(bins))])
pilot_power = pw[pilot].mean()
D = pw[~pilot].mean()
print('picture: mean data-cell power %.6f, pilot-cell power %.6f (ratio %.2f dB); data power by carrier min %.3f max %.3f of mean'
      % (D, pilot_power, 10 * np.log10(pilot_power / D), data_power_k.min() / D, data_power_k.max() / D))
tot = pw.mean(axis=0).sum()
print('sum over 49 carriers of mean cell power %.6f (signal power 1 => expect 0.5 for a real signal); data share of power %.3f'
      % (tot, (pw[~pilot].sum()) / pw.sum()))

# voice through the same grid
nsym = (len(voice) - SYM) // SYM
V = demod(voice, 0, nsym)
vp = np.abs(V) ** 2
I_k = vp.mean(axis=0)
ratio = I_k / D          # interference power per cell relative to a data cell, equal total powers
print('\nbin  freq   interference/data-cell  (dB)   kurtosis(Re)')
rows = []
for i, b in enumerate(bins):
    re = V[:, i].real
    kurt = float(np.mean(re ** 4) / np.mean(re ** 2) ** 2)
    rows.append((int(b), b * FS / NFFT, float(ratio[i]), float(10 * np.log10(ratio[i])), kurt))
    print('%3d %7.1f   %8.4f   %7.2f   %5.2f' % rows[-1])
inside = (bins >= 16) & (bins <= 47)
print('\noverlapped carriers 16..47: mean ratio %.3f (%.2f dB => SIR %.2f dB); min %.3f max %.3f'
      % (ratio[inside].mean(), 10 * np.log10(ratio[inside].mean()), -10 * np.log10(ratio[inside].mean()), ratio[inside].min(), ratio[inside].max()))
print('edge carriers: low 8..15 ratios dB:', np.round(10 * np.log10(ratio[bins <= 15]), 1))
print('edge carriers: high 48..56 ratios dB:', np.round(10 * np.log10(ratio[bins >= 48]), 1))
print('share of voice power inside the 49 carriers: %.3f' % (vp.mean(axis=0).sum() / 0.5))

# how bursty: per-cell power relative to the carrier mean; row structure
rel = vp[:, inside] / I_k[inside][None, :]
row = rel.mean(axis=1)
print('\nper-symbol (row) mean interference over the 32 carriers: cv %.3f, 5%%/50%%/95%% = %.2f %.2f %.2f'
      % (row.std() / row.mean(), *np.percentile(row, [5, 50, 95])))
print('per-cell power / carrier mean: exponential would give cv 1.0; measured cv %.3f; 50%%/90%%/99%% = %.2f %.2f %.2f (exp: 0.69 2.30 4.61)'
      % (rel.std() / rel.mean(), *np.percentile(rel, [50, 90, 99])))
x = V[:, inside]
c1 = np.abs(np.mean(x[1:] * np.conj(x[:-1]))) / np.mean(np.abs(x) ** 2)
c2 = np.abs(np.mean(x[:, 1:] * np.conj(x[:, :-1]))) / np.mean(np.abs(x) ** 2)
cI = np.mean(x.real * x.imag) / np.mean(x.real ** 2)
print('correlation between successive symbols %.3f, adjacent carriers %.3f, Re-Im %.3f' % (c1, c2, cI))
# power correlation along time (does a strong cell predict a strong next cell?)
p = np.abs(x) ** 2
pc = np.corrcoef(p[1:].ravel(), p[:-1].ravel())[0, 1]
print('power correlation between successive symbols on the same carrier %.3f' % pc)
json.dump({'bins': [int(b) for b in bins], 'ratio': [float(r) for r in ratio], 'data_cell_power': float(D)},
          open(os.path.join(SC, 'results/m1_profile.json'), 'w'))
