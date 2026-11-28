# Same measurement as m1 with RADE V1's own optional transmit band-pass switched on (emulated as rade_c does it:
# 101 taps, 1.2 x the carrier span around the band centre, then |x| clipped to 1).  It is off in rade_c by default and in our voice module.
import os, sys, site, json
site.addsitedir(os.path.expanduser('~/Library/Python/3.9/lib/python/site-packages'))
import numpy as np
from scipy import signal
SC = sys.argv[1]
FS, NFFT, CP, SYM = 12000, 256, 64, 320
bins = np.arange(8, 57)
prof = json.load(open(os.path.join(SC, 'results/m1_profile.json')))
D = prof['data_cell_power']          # picture data-cell power when the picture's average power is 1
iq0 = np.fromfile(os.path.join(SC, 'in/rade_v1_50s.iq'), dtype=np.complex64).astype(np.complex128)

def bpf(iq):
    n = np.arange(len(iq))
    centre, width = 1477.5, 1.2 * 29 * 50.0
    bb = iq * np.exp(-2j * np.pi * centre * n / 8000.0)
    bb = signal.lfilter(signal.firwin(101, width / 2.0, fs=8000.0), 1.0, bb)
    out = bb * np.exp(2j * np.pi * centre * n / 8000.0)
    mag = np.abs(out)
    return np.where(mag > 1.0, out / np.maximum(mag, 1e-12), out)

def profile(iq):
    v = np.real(signal.resample_poly(iq, 3, 2))
    v = v / np.sqrt(np.mean(v ** 2))
    nsym = (len(v) - SYM) // SYM
    P = np.zeros(len(bins))
    for j in range(nsym):
        a = j * SYM + CP - 16
        f = np.fft.fft(v[a:a + NFFT]) / NFFT
        P += np.abs(f[bins]) ** 2
    return P / nsym / D

for label, iq in (('BPF off (as now)', iq0), ('BPF on', bpf(iq0))):
    r = profile(iq)
    inside = (bins >= 16) & (bins <= 47)
    papr = 10 * np.log10(np.max(np.abs(iq) ** 2) / np.mean(np.abs(iq) ** 2))
    print('%s: complex rms %.3f, envelope peak/average %.2f dB' % (label, np.sqrt(np.mean(np.abs(iq) ** 2)), papr))
    print('   in-band mean %.3f (%.2f dB)' % (r[inside].mean(), 10 * np.log10(r[inside].mean())))
    print('   bins  8..15 (dB re data cell):', np.round(10 * np.log10(r[bins <= 15]), 1))
    print('   bins 48..56 (dB re data cell):', np.round(10 * np.log10(r[bins >= 48]), 1))
    edge = r[~inside]
    print('   edge mean %.4f = %.1f dB re data cell = %.1f dB re in-band; edge carriers below -15 dB re data cell: %d of 17'
          % (edge.mean(), 10 * np.log10(edge.mean()), 10 * np.log10(edge.mean() / r[inside].mean()), int((10 * np.log10(edge) < -15).sum())))
    json.dump({'bins': [int(b) for b in bins], 'ratio': [float(x) for x in r]}, open(os.path.join(SC, 'results/m1_profile_%s.json' % ('bpf' if 'on' in label else 'nobpf')), 'w'))
