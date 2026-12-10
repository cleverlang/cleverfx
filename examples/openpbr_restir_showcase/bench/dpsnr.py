# display-space PSNR (Reinhard x/(1+x), gamma 2.2) of whole images and optional row band: dpsnr.py REF IMG...
import sys, OpenImageIO as oiio, numpy as np
L = lambda p: oiio.ImageBuf(p).get_pixels(oiio.FLOAT)[::-1].astype(np.float64)
tm = lambda x: np.clip(x / (1 + x), 0, 1) ** (1 / 2.2)
ref = tm(L(sys.argv[1]))
for p in sys.argv[2:]:
    d = tm(L(p)) - ref
    print('%-18s display PSNR %6.2f dB' % (p.split('/')[-1], 10 * np.log10(1 / (d ** 2).mean())))
