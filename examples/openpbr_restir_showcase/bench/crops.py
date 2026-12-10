# relRMSE of caustic crops against a reference: python crops.py REF IMG...
import sys, OpenImageIO as oiio, numpy as np
L = lambda p: oiio.ImageBuf(p).get_pixels(oiio.FLOAT)[::-1].astype(np.float64)
ref = L(sys.argv[1])
CROPS = {'card band': (slice(110, 290), slice(600, 800)), 'floor fan': (slice(330, 540), slice(360, 450))}
for p in sys.argv[2:]:
    img = L(p)
    out = []
    for name, (ys, xs) in CROPS.items():
        r, i = ref[ys, xs], img[ys, xs]
        tm = lambda x: np.clip(x / (1 + x), 0, 1) ** (1 / 2.2)  # Reinhard, display gamma
        psnr = 10 * np.log10(1 / ((tm(i) - tm(r)) ** 2).mean())
        out.append('%s mean %+5.1f%% display PSNR %5.2f dB' % (name, 100 * (i.mean() - r.mean()) / r.mean(), psnr))
    print('%-14s %s' % (p.split('/')[-1], ' | '.join(out)))
