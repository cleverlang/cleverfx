// Spectral optics for the optical megakernel and wavefront pipelines.
//
//  * Deferred hero-wavelength dispersion (after Wilkie et al. 2014). Paths stay RGB until
//    they are transmitted through a dispersive dielectric. There the path draws one hero
//    wavelength, refracts with the Cauchy index n(lambda) and carries the Rec.709 weight of
//    that wavelength from then on. Secondary wavelengths would have zero probability density
//    through a specular dispersive event, so the estimator collapses to the hero wavelength.
//    The wavelength is a fixed sampler dimension of the path, so every later dispersive
//    interface (the prism's exit face, for example) sees the same lambda without extra state.
//  * Airy thin-film interference integrated against the CIE observer in closed form
//    (Belcour and Barla 2017). The sensitivity curves are represented by Gaussians over
//    wavenumber, whose cosine transform is analytic. tools/gen_spectral.py derives every
//    constant below from published formulas.
#pragma once

constant constexpr uint SPECTRAL = 1u << 31;          // path throughput carries a wavelength weight
constant constexpr uint SPECTRAL_DIM = 223u;          // sampler dimension of the hero wavelength

// Wavelength pdf proportional to sech^2(K (lambda - 538 nm)) over [360, 830] nm.
constant constexpr float SPEC_K = 0.0072f, SPEC_CENTER = 538.0f;
constant constexpr float SPEC_TA = -0.85691063f, SPEC_TB = 0.97059135f;
// Reciprocal Rec.709 response to the equal-energy spectrum, so E[weight] = (1, 1, 1).
constant constexpr float3 SPEC_INV_WHITE = float3(7.792096841e-03f, 9.847968364e-03f, 1.029686991e-02f);

static float spec_lobe(float l, float mu, float s1, float s2) {
    float t = (l - mu) / (l < mu ? s1 : s2);
    return exp(-0.5f * t * t);
}

// CIE 1931 2-degree observer, Wyman, Sloan and Shirley (2013) multi-lobe fit.
static float3 spec_cmf(float l) {
    return float3(1.056f * spec_lobe(l, 599.8f, 37.9f, 31.0f) + 0.362f * spec_lobe(l, 442.0f, 16.0f, 26.7f)
                      - 0.065f * spec_lobe(l, 501.1f, 20.4f, 26.2f),
                  0.821f * spec_lobe(l, 568.8f, 46.9f, 40.5f) + 0.286f * spec_lobe(l, 530.9f, 16.3f, 31.1f),
                  1.217f * spec_lobe(l, 437.0f, 11.8f, 36.0f) + 0.681f * spec_lobe(l, 459.0f, 26.0f, 13.8f));
}

static float3 spec_xyz_to_rec709(float3 c) {
    return float3(dot(float3(3.2404542f, -1.5371385f, -0.4985314f), c),
                  dot(float3(-0.9692660f, 1.8760108f, 0.0415560f), c),
                  dot(float3(0.0556434f, -0.2040259f, 1.0572252f), c));
}

static float spec_wavelength(float u) {
    return SPEC_CENTER + atanh(clamp(mix(SPEC_TA, SPEC_TB, u), -0.999999f, 0.999999f)) / SPEC_K;
}

static float spec_pdf(float l) {
    float c = cosh(SPEC_K * (l - SPEC_CENTER));
    return SPEC_K / (c * c * (SPEC_TB - SPEC_TA));
}

// Rec.709 weight of one wavelength sample. Saturated hues are outside Rec.709, so some
// components are negative; they average out over samples and are clamped only at output.
static float3 spec_weight(float l) {
    return spec_xyz_to_rec709(spec_cmf(l)) * SPEC_INV_WHITE / spec_pdf(l);
}

// Cauchy n(lambda) = A + B / lambda^2 through n_d at 587.6 nm with Abbe number V_d
// = (n_d - 1) / (n_F - n_C), using the F (486.1 nm) and C (656.3 nm) lines.
static float spec_cauchy(float nd, float abbe, float lambdaNm) {
    float l = lambdaNm * 1e-3f;
    const float invF2 = 1.0f / (0.4861f * 0.4861f), invC2 = 1.0f / (0.6563f * 0.6563f);
    const float invD2 = 1.0f / (0.5876f * 0.5876f);
    float b = (nd - 1.0f) / (abbe * (invF2 - invC2));
    return nd + b * (1.0f / (l * l) - invD2);
}

// Normalized XYZ sensitivity to cos(2 pi x nu + phi) for an optical path difference x in um:
// int cmf(lambda) cos(2 pi x / lambda + phi) dlambda / int cmf(lambda) dlambda.
static float3 film_sensitivity(float x, float phi) {
    float x2 = x * x, w = 2.0f * M_PI_F * x;
    return float3(0.4356235f * exp(-0.0939157f * x2) * cos(w * 1.6326894f + phi) +
                  0.1685845f * exp(-0.1911320f * x2) * cos(w * 2.2374912f + phi) +
                  0.3957920f * exp(-0.1439594f * x2) * cos(w * 1.7364722f + phi),
                  0.1025766f * exp(-0.1024432f * x2) * cos(w * 1.6689875f + phi) +
                  0.8974234f * exp(-0.3188192f * x2) * cos(w * 1.8016892f + phi),
                  1.0550648f * exp(-0.2251960f * x2) * cos(w * 2.2150353f + phi) -
                  0.0550648f * exp(-0.0332001f * x2) * cos(w * 2.2143463f + phi));
}

// Normalized XYZ -> Rec.709 with rows scaled so a flat spectrum maps to (1, 1, 1).
static float3 film_rgb(float3 c) {
    return float3(dot(float3(2.6329733f, -1.2334626f, -0.3995107f), c),
                  dot(float3(-1.0485005f, 2.0041646f, 0.0443358f), c),
                  dot(float3(0.0620425f, -0.2246638f, 1.1626214f), c));
}

// Airy series of one polarization: |r12 + t12 t21 r23 e^{i d} / (1 - r21 r23 e^{i d})|^2
// = C0 + sum_m C_m 2 cos(m (d + phi)) with C_m = (Rs - T121) sqrt(R12 R23)^m, integrated
// against the observer term by term.
static float3 airy_series(float R12, float R23, float phi, float opd) {
    float T121 = 1.0f - R12, r123 = sqrt(R12 * R23);
    float Rs = T121 * T121 * R23 / max(1.0f - R12 * R23, 1e-6f);
    float3 sum = float3(R12 + Rs);
    float cm = Rs - T121;
    for (uint m = 1; m <= 4; ++m) {
        cm *= r123;
        sum += cm * 2.0f * film_sensitivity(float(m) * opd, float(m) * phi);
    }
    return sum;
}

// Reflectance (Rec.709, unpolarized) of a film of index eta2 and thickness dNm between the
// incident medium eta1 and a dielectric base eta3. cos1 is the incident cosine.
static float3 airy_dielectric(float cos1, float eta1, float eta2, float eta3, float dNm) {
    float s1 = 1.0f - cos1 * cos1;
    float s2 = (eta1 / eta2) * (eta1 / eta2) * s1;
    if (s2 >= 1.0f) return float3(1.0f);                 // total reflection at the film
    float cos2 = sqrt(1.0f - s2);
    float rs12 = (eta1 * cos1 - eta2 * cos2) / (eta1 * cos1 + eta2 * cos2);
    float rp12 = (eta2 * cos1 - eta1 * cos2) / (eta2 * cos1 + eta1 * cos2);
    float s3 = (eta2 / eta3) * (eta2 / eta3) * s2;
    float Rs23 = 1.0f, Rp23 = 1.0f, ps23, pp23;
    if (s3 < 1.0f) {
        float cos3 = sqrt(1.0f - s3);
        float rs23 = (eta2 * cos2 - eta3 * cos3) / (eta2 * cos2 + eta3 * cos3);
        float rp23 = (eta3 * cos2 - eta2 * cos3) / (eta3 * cos2 + eta2 * cos3);
        Rs23 = rs23 * rs23;
        Rp23 = rp23 * rp23;
        ps23 = rs23 < 0.0f ? M_PI_F : 0.0f;
        pp23 = rp23 < 0.0f ? M_PI_F : 0.0f;
    } else {
        // Total internal reflection at the base: unit magnitude with the Goos-Haenchen phase.
        float b = sqrt(s3 - 1.0f);
        ps23 = -2.0f * atan2(eta3 * b, eta2 * cos2);
        pp23 = -2.0f * atan2(eta2 * b, eta3 * cos2);
    }
    // Phase of r21 = -r12.
    float ps21 = rs12 > 0.0f ? M_PI_F : 0.0f, pp21 = rp12 > 0.0f ? M_PI_F : 0.0f;
    float opd = 2.0f * eta2 * cos2 * dNm * 1e-3f;
    float3 xyz = 0.5f * (airy_series(rs12 * rs12, Rs23, ps21 + ps23, opd) +
                         airy_series(rp12 * rp12, Rp23, pp21 + pp23, opd));
    return saturate(film_rgb(xyz));
}

// A dielectric film over a conductor whose normal-incidence reflectance is f0 per channel.
// The conductor reflection is modelled with a pi phase shift, evaluated once per channel.
static float3 airy_conductor(float cos1, float eta2, float3 f0, float dNm) {
    float s2 = (1.0f - cos1 * cos1) / (eta2 * eta2);
    float cos2 = sqrt(1.0f - s2);
    float rs12 = (cos1 - eta2 * cos2) / (cos1 + eta2 * cos2);
    float rp12 = (eta2 * cos1 - cos2) / (eta2 * cos1 + cos2);
    float ps21 = rs12 > 0.0f ? M_PI_F : 0.0f, pp21 = rp12 > 0.0f ? M_PI_F : 0.0f;
    float opd = 2.0f * eta2 * cos2 * dNm * 1e-3f;
    float3 result;
    for (uint c = 0; c < 3; ++c) {
        float3 xyz = 0.5f * (airy_series(rs12 * rs12, f0[c], ps21 + M_PI_F, opd) +
                             airy_series(rp12 * rp12, f0[c], pp21 + M_PI_F, opd));
        result[c] = film_rgb(xyz)[c];
    }
    return saturate(result);
}
