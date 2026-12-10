import sys, OpenImageIO as oiio, numpy as np
def load(p):
    a = oiio.ImageBuf(p).get_pixels(oiio.FLOAT).astype(np.float64)
    return a[::-1] if p.endswith('.pfm') else a
ref, img = load(sys.argv[1]).mean(2), load(sys.argv[2]).mean(2)
T = int(sys.argv[3]) if len(sys.argv) > 3 else 60
H, W = ref.shape
rows = []
for y in range(0, H, T):
    row = []
    for x in range(0, W, T):
        r, i = ref[y:y+T, x:x+T].sum(), img[y:y+T, x:x+T].sum()
        row.append(float('nan') if r < 0.01 * ref.mean() * T * T else (i - r) / r * 100)
    rows.append(row)
print('rel mean error (percent) per', T, 'px tile, rows top to bottom')
for row in rows: print(' '.join('     .' if v != v else '%+6.1f' % v for v in row))
# heatmap png: red = too bright, blue = too dark (±10%)
e = (img - ref) / np.maximum(ref, 0.02)
