"""Derive the spectral constants used by runtime/optics_spectral.h.

Run with: uv run --with numpy --with scipy python3 tools/gen_spectral.py

Sources (published formulas only):
  * CIE 1931 2-degree observer, multi-lobe analytic fit of Wyman, Sloan and Shirley,
    "Simple Analytic Approximations to the CIE XYZ Color Matching Functions", JCGT 2013.
  * Belcour and Barla 2017 express the spectral integral of an Airy interference term as a
    Fourier transform of the sensitivity curves in frequency space. Here the curves are
    resampled over wavenumber nu = 1/lambda (um^-1) and fit by symmetric Gaussians, whose
    cosine transform is analytic:  int a exp(-(nu-mu)^2/2s^2) cos(2 pi x nu + phi) dnu
                                   = a s sqrt(2 pi) exp(-2 pi^2 s^2 x^2) cos(2 pi mu x + phi).
  * Wavelength sampling pdf proportional to sech^2(k (lambda - 538)) over [360, 830] nm.
"""
import numpy as np
from scipy.optimize import least_squares

def g(l, mu, s1, s2):
    s = np.where(l < mu, s1, s2)
    return np.exp(-0.5 * ((l - mu) / s) ** 2)

def cmf(l):
    x = 1.056 * g(l, 599.8, 37.9, 31.0) + 0.362 * g(l, 442.0, 16.0, 26.7) - 0.065 * g(l, 501.1, 20.4, 26.2)
    y = 0.821 * g(l, 568.8, 46.9, 40.5) + 0.286 * g(l, 530.9, 16.3, 31.1)
    z = 1.217 * g(l, 437.0, 11.8, 36.0) + 0.681 * g(l, 459.0, 26.0, 13.8)
    return np.stack([x, y, z])

M = np.array([[3.2404542, -1.5371385, -0.4985314],
              [-0.9692660, 1.8760108, 0.0415560],
              [0.0556434, -0.2040259, 1.0572252]])
LMIN, LMAX = 360.0, 830.0
lam = np.linspace(LMIN, LMAX, 47001)
dl = lam[1] - lam[0]
C = cmf(lam)
W = C.sum(axis=1) * dl                      # XYZ of the equal-energy spectrum (nm units)
rgbW = M @ W
print("// equal-energy XYZ integral", W)
print("// Rec.709 of equal-energy white", rgbW)

# Dispersion weight f(lambda) = (M cmf(lambda)) / rgbW / pdf(lambda): E[f] = (1, 1, 1).
K = 0.0072
center = 538.0
ta, tb = np.tanh(K * (LMIN - center)), np.tanh(K * (LMAX - center))
print(f"constant float SPEC_K = {K}f, SPEC_CENTER = {center}f, SPEC_TA = {ta:.8f}f, SPEC_TB = {tb:.8f}f;")
pdf = K / np.cosh(K * (lam - center)) ** 2 / (tb - ta)
f = (M @ C) / rgbW[:, None] / pdf
print("// check E_pdf[f] =", (f * pdf).sum(axis=1) * dl)
print(f"constant float3 SPEC_INV_WHITE = float3({1/rgbW[0]:.9e}f, {1/rgbW[1]:.9e}f, {1/rgbW[2]:.9e}f);")

# Wavenumber-space Gaussian fits for the Airy spectral integral.
nu = np.linspace(1 / LMAX, 1 / LMIN, 4000) * 1000.0      # um^-1
lam_nu = 1000.0 / nu
H = cmf(lam_nu) * (1000.0 / nu ** 2)                     # dlambda(nm) = 1000/nu^2 dnu
lobes = {0: 3, 1: 2, 2: 2}
init = {0: [380, 1.667, .097, 71, 2.26, .1, -16, 1.996, .08],
        1: [254, 1.758, .133, 80, 1.884, .08],
        2: [232, 2.288, .1, 143, 2.179, .04]}
fits = []
for c in range(3):
    def model(p, x):
        out = np.zeros_like(x)
        for k in range(lobes[c]):
            a, mu, s = p[3 * k:3 * k + 3]
            out += a * np.exp(-0.5 * ((x - mu) / s) ** 2)
        return out
    lo = [v for k in range(lobes[c]) for v in (-np.inf, 1.2, 0.01)]
    hi = [v for k in range(lobes[c]) for v in (np.inf, 2.8, 1.0)]
    r = least_squares(lambda p: model(p, nu) - H[c], init[c], bounds=(lo, hi), max_nfev=20000)
    err = np.abs(model(r.x, nu) - H[c]).max() / H[c].max()
    print(f"// channel {'XYZ'[c]} max rel fit error {err:.4f}")
    p = r.x.reshape(-1, 3).copy(); p[:, 2] = np.abs(p[:, 2]); fits.append(p)

def S(x, phi):
    out = np.zeros(3)
    for c in range(3):
        for a, mu, s in fits[c]:
            out[c] += a * s * np.sqrt(2 * np.pi) * np.exp(-2 * np.pi ** 2 * s ** 2 * x ** 2) * np.cos(2 * np.pi * mu * x + phi)
    return out

S0 = S(0.0, 0.0)
print("// fitted zero-OPD integral", S0, "vs exact", W)
# check against brute force at a few OPDs (x in um)
for x in [0.2, 0.5, 1.0]:
    brute = (C * np.cos(2 * np.pi * x * 1000.0 / lam)).sum(axis=1) * dl
    print(f"// opd {x} um: fit {S(x, 0)} brute {brute}")
print("// lobes (amplitude * s * sqrt(2 pi) / S0_c, mu, 2 pi^2 s^2)")
for c in range(3):
    for a, mu, s in fits[c]:
        print(f"//   {'XYZ'[c]}: {a * s * np.sqrt(2*np.pi) / S0[c]:.7f}f, {mu:.7f}f, {2*np.pi**2*s*s:.7f}f")
Mn = M * S0[None, :]
rgbS = Mn @ np.ones(3)
print("// Rec.709 matrix applied to unit-normalized XYZ, rows normalized so (1,1,1) -> white")
Mf = Mn / rgbS[:, None]
for row in Mf:
    print("//   ", ", ".join(f"{v:.7f}f" for v in row))
