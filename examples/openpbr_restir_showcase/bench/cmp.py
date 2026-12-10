import sys, OpenImageIO as oiio, numpy as np
# usage: cmp.py REF [--rows a:b] IMG...   (rows as fractions of height, top=0)
def load(p):
    a = oiio.ImageBuf(p).get_pixels(oiio.FLOAT).astype(np.float64)
    return a[::-1] if p.endswith(".pfm") else a  # PFM rows are stored bottom-up
args = sys.argv[1:]
ref = load(args[0]); rest = args[1:]
r0, r1 = 0.0, 1.0
if rest and rest[0] == '--rows':
    r0, r1 = map(float, rest[1].split(':')); rest = rest[2:]
H = ref.shape[0]
sl = slice(int(r0 * H), int(r1 * H))
enc = lambda c: np.where(c <= 0.0031308, c * 12.92, 1.055 * np.clip(c, 0, None) ** (1 / 2.4) - 0.055)
def psnr(a, b):
    x, y = enc(np.clip(a, 0, 1)), enc(np.clip(b, 0, 1))
    return 10 * np.log10(1 / ((x - y) ** 2).mean())
R = ref[sl]
for p in rest:
    img = load(p)[sl]
    rel = (img.mean() - R.mean()) / R.mean()
    rmse = np.sqrt(((img - R) ** 2).mean()) / R.mean()
    print(f'{p.split("/")[-1]:24s} mean {100*rel:+.2f}%  PSNR {psnr(img, R):6.2f} dB  relRMSE {rmse:.4f}')
