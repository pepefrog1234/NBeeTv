# Signal level by carrier in the over-the-air short-wave recordings: are the band edges weaker than the middle?
# "On" = inside frames the receiver reported; "off" = well before the first / after the last frame (AGC changes the level, not the shape).
import os, sys, site, wave, json
site.addsitedir(os.path.expanduser('~/Library/Python/3.9/lib/python/site-packages'))
import numpy as np
bins = np.arange(8, 57)
expect = np.where(bins % 2 == 0, 4.0 / 3.0, 1.0)
mid = (bins >= 20) & (bins <= 44)
DUR = {11: 2.72, 12: 1.04, 13: 2.72, 14: 0.6667}
args = sys.argv[1:]
while args:
    path, jl = args[0], args[1]; args = args[2:]
    rows = [json.loads(l) for l in open(jl, encoding='utf-8')]
    rows = [r for r in rows if 'end' not in r and r.get('picture')]
    w = wave.open(path, 'rb'); rate = w.getframerate()
    x = np.frombuffer(w.readframes(w.getnframes()), dtype='<i2').astype(np.float64) / 32768.0
    n, hop = 256, 128
    win = np.hanning(n)
    cols = (len(x) - n) // hop
    t = (np.arange(cols) * hop + n / 2) / rate
    S = np.empty((cols, n // 2 + 1))
    for c in range(cols):
        f = np.fft.rfft(x[c * hop:c * hop + n] * win)
        S[c] = f.real ** 2 + f.imag ** 2
    on = np.zeros(cols, bool)
    for r in rows:
        on |= (t >= r['time'] + 0.06) & (t <= r['time'] + DUR[r['mode']] - 0.02)
    first, last = rows[0]['time'], rows[-1]['time'] + DUR[rows[-1]['mode']]
    off = (t < first - 1.5) | (t > last + 1.5)
    snr_med = float(np.median([r['snr_db'] for r in rows]))
    print('\n%s: %.0f s, mode %d, %d frames, receiver SNR median %.1f dB; on %.0f s, off %.1f s'
          % (os.path.basename(path)[:44], len(x) / rate, rows[0]['mode'], len(rows), snr_med, on.sum() * hop / rate, off.sum() * hop / rate))
    son = S[on].mean(axis=0)
    shape = son[bins] / expect
    shape_db = 10 * np.log10(shape / shape[mid].mean())
    print('  (S+N) by carrier re mid-band, dB:  bins 8..15 :', np.round(shape_db[:8], 1), ' bins 48..56:', np.round(shape_db[-9:], 1))
    print('     mid-band ripple (dB) min %.1f max %.1f' % (shape_db[mid].min(), shape_db[mid].max()))
    if off.sum() > 80:
        soff = S[off].mean(axis=0)
        ns = soff[bins] / soff[bins][mid].mean()
        print('  noise shape re mid-band, dB:       bins 8..15 :', np.round(10 * np.log10(ns[:8]), 1), ' bins 48..56:', np.round(10 * np.log10(ns[-9:]), 1))
        # signal shape with the receive filter divided out: (S+N)/N shape
        q = (son[bins] / expect) / soff[bins]
        q_db = 10 * np.log10(q / q[mid].mean())
        print('  (S+N)/N by carrier re mid-band, dB: bins 8..15 :', np.round(q_db[:8], 1), ' bins 48..56:', np.round(q_db[-9:], 1))
        outs = []
        for fq in (190, 240, 281, 328, 2672, 2719, 2766, 2860, 3000, 3500):
            b = int(round(fq / (rate / n)))
            outs.append('%d Hz %.1f' % (b * rate / n, 10 * np.log10(soff[b] / soff[bins][mid].mean())))
        print('  noise outside the band re mid-band (dB): ' + '; '.join(outs))
