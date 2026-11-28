# Independent check of "which picture size for a given amount of information": an ordinary codec (AVIF) at fixed byte budgets,
# every result enlarged to 512x384 and scored against the 512x384 scene.  No model of ours is involved.
import io, os, sys, site, json, random
site.addsitedir(os.path.expanduser('~/Library/Python/3.9/lib/python/site-packages'))
import numpy as np
from PIL import Image
from multiprocessing import Pool
ROOT = '/Users/pty11111/Documents/hf-nbtv'
SC = sys.argv[1]
REF = (512, 384)
SIZES = [(96, 72), (128, 96), (160, 120), (192, 144), (224, 168), (256, 192), (288, 216), (320, 240), (384, 288), (448, 336), (512, 384)]
BUDGETS = [1000, 1500, 2000, 3000, 4000, 6000, 8000]
OVERHEAD = 0

def enc(im, q):
    b = io.BytesIO()
    im.save(b, format='AVIF', quality=q, speed=6)
    return b.getvalue()

def psnr(a, b):
    return 10 * np.log10(255.0 ** 2 / max(np.mean((a.astype(np.float64) - b.astype(np.float64)) ** 2), 1e-9))

def work(path):
    im = Image.open(path).convert('RGB')
    w, h = im.size
    bw = min(w, h * 4 / 3); bh = bw * 3 / 4
    box = ((w - bw) / 2, (h - bh) / 2, (w + bw) / 2, (h + bh) / 2)
    ref = np.asarray(im.resize(REF, Image.LANCZOS, box=box, reducing_gap=3.0))
    out = {}
    for s in SIZES:
        x = Image.fromarray(np.asarray(im.resize(s, Image.LANCZOS, box=box, reducing_gap=3.0)))   # a fresh image: no ICC profile or EXIF carried into the file
        cache = {}
        def size_at(q):
            if q not in cache:
                cache[q] = enc(x, q)
            return len(cache[q])
        for B in BUDGETS:
            lo, hi = 0, 100
            if size_at(0) > B:
                out['%dx%d/%d' % (s[0], s[1], B)] = None      # does not fit even at the lowest quality
                continue
            while hi - lo > 1:
                mid = (lo + hi) // 2
                if size_at(mid) <= B: lo = mid
                else: hi = mid
            q = hi if size_at(hi) <= B else lo
            y = Image.open(io.BytesIO(cache[q])).convert('RGB')
            if s != REF: y = y.resize(REF, Image.BICUBIC)
            out['%dx%d/%d' % (s[0], s[1], B)] = (psnr(np.asarray(y), ref), psnr(np.asarray(Image.open(io.BytesIO(cache[q])).convert('RGB')), np.asarray(x)), q, len(cache[q]))
    return out

if __name__ == '__main__':
    src = os.path.join(ROOT, 'tools/learned/data/coco/val2017')
    files = sorted(os.path.join(src, f) for f in os.listdir(src) if f.lower().endswith(('.jpg', '.jpeg', '.png')))
    random.Random(1).shuffle(files)
    photos = []
    for p in files[:400]:
        w, h = Image.open(p).size
        if min(w, h * 4 / 3) >= REF[0]: photos.append(p)
        if len(photos) >= 200: break
    with Pool(8) as pool:
        res = pool.map(work, photos, chunksize=4)
    table = {}
    print('bytes  ' + ' '.join('%9s' % ('%dx%d' % s) for s in SIZES))
    for B in BUDGETS:
        row, rown = [], []
        for s in SIZES:
            k = '%dx%d/%d' % (s[0], s[1], B)
            vals = [r[k] for r in res if r[k] is not None]
            miss = sum(1 for r in res if r[k] is None)
            if miss > len(res) * 0.02 or not vals:
                row.append('   --    '); rown.append('   --    '); table[k] = None
            else:
                a = float(np.mean([v[0] for v in vals])); n = float(np.mean([v[1] for v in vals]))
                table[k] = {'at512': a, 'native': n, 'quality': float(np.mean([v[2] for v in vals])), 'bytes': float(np.mean([v[3] for v in vals])), 'missing': miss}
                row.append('%9.2f' % a); rown.append('%9.2f' % n)
        print('%5d  ' % B + ' '.join(row) + '   <- against the 512x384 scene')
        print('       ' + ' '.join(rown) + '   <- against the picture that was encoded')
    json.dump(table, open(os.path.join(SC, 'results/m6_codec.json'), 'w'))
    print('done')
