#!/usr/bin/env python3
"""Render BENCH_SESSION_FINAL.md from the JSON written by bench_session_final.py.

  python3 tools/bench/report_session_final.py out/bench/v2.json > BENCH_SESSION_FINAL.md
"""

import json
from pathlib import Path
import sys


def fmt_ms(v):
    return f"{v:,.1f}"


def main():
    data = json.loads(Path(sys.argv[1]).read_text())
    out = []
    w = out.append
    w("# CleverFX v2: warm session and render profiles (1080p, M5 Max)")
    w("")
    w(f"Measured {data['date']} on {data['device']} at {data['resolution'][0]}x{data['resolution'][1]}, "
      "with `tools/bench/bench_session_final.py`. Regenerate this file with "
      "`tools/bench/report_session_final.py`.")
    w("")
    w("**Read the timings as upper bounds.** Other jobs shared the GPU throughout, so each row records the "
      "`Device Utilization %` that `ioreg` reported just before the block. Every block read 99–100%. "
      "Times are medians, with the minimum alongside. Image quality does not depend on load.")
    w("")

    w("## 1. Cold process vs warm session")
    w("")
    w("Studio scene, 1080p. *Cold* is a fresh `./cleverfx render --frames 1` process: it compiles CleverLang, "
      "exports, builds the BVH and BLASes, creates the PSOs and initializes OIDN. *Warm* is a `render` request "
      "to the session daemon, timed from request to PNG on disk.")
    w("")
    w("| Path | Profile | Wall (median) | Min | GPU busy |")
    w("| --- | --- | ---: | ---: | ---: |")
    for key, row in data["cold_cli"].items():
        w(f"| cold CLI process | {key} | {fmt_ms(row['wall_ms'])} ms | {fmt_ms(row['min_ms'])} ms | {row['gpu_busy']}% |")
    w(f"| session, first request (daemon start + load) | fast1 | {fmt_ms(data['session_first_render_ms'])} ms | | |")
    for sc in data["scenes"]:
        name = Path(sc["scene"]).name
        for prof in ("fast", "final"):
            r = sc[f"camera_tweak_{prof}"]
            spp = 1 if prof == "fast" else 4
            w(f"| session camera tweak, {name} | {prof}{spp} | **{fmt_ms(r['wall_ms'])} ms** | {fmt_ms(r['min_ms'])} ms "
              f"| {r['gpu_busy']}% |")
    w("")
    w("A camera tweak is a request-local `view` that differs on every request, so tier is `reused` and the "
      "pipeline re-traces, denoises, tonemaps and writes the PNG. The mission target is under 120 ms; the "
      "`fast` rows are the ones that apply.")
    w("")

    w("## 2. Session tiers")
    w("")
    w("These are edits to a copy of the studio IR, with a fast profile and a median over the listed runs. "
      "*Scene* is the IR re-read, re-export and diff. *TLAS GPU* is the measured acceleration-structure "
      "build time on the GPU.")
    w("")
    w("| Tier | Edit | Wall | Daemon | Scene | TLAS GPU | BLAS built | GPU busy |")
    w("| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |")
    edits = {"reused": "camera only (request `view`)", "updated": "material colour",
             "rebuilt_tlas": "move an object", "reloaded": "change a shape's radius"}
    for tier, row in data["tiers"].items():
        w(f"| `{tier}` | {edits[tier]} | {fmt_ms(row['wall_ms'])} ms | {fmt_ms(row['daemon_ms'])} ms | "
          f"{fmt_ms(row['scene_ms'])} ms | {row['tlas_gpu_ms']:.2f} ms | {row['blas_built']} | {row['gpu_busy']}% |")
    w("")

    w("## 3. Profiles: wall time and quality vs a 128-spp path reference")
    w("")
    w("Every row renders the same view through the warm session, with the same seed. PSNR and SSIM come from "
      "FFmpeg on the tonemapped 8-bit PNG against `path` at 128 spp plus OIDN. *Luma ratio* is the mean luma "
      "divided by the reference's, so values below 1 mean lost energy. *Fireflies* counts isolated "
      "bright pixels.")
    w("")
    w("Shipped rows use the defaults. *as-specified* rows add the mission's 1/2 bounce cap and the "
      "2-level à-trous exchange. Two more rows isolate each stage.")
    w("")
    for sc in data["scenes"]:
        w(f"### {Path(sc['scene']).name}")
        w("")
        w("| Profile | spp | Variant | Wall | Min | Trace | OIDN | PSNR dB | SSIM | Luma ratio | Fireflies | GPU busy |")
        w("| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        for r in sc["profiles"]:
            psnr = "ref" if r["variant"] == "reference" else f"{r['psnr']:.2f}"
            ssim = "ref" if r["variant"] == "reference" else f"{r['ssim']:.4f}"
            w(f"| {r['profile']} | {r['spp']} | {r['variant']} | {fmt_ms(r['wall_ms'])} ms | {fmt_ms(r['min_ms'])} ms | "
              f"{fmt_ms(r['trace_ms'])} | {fmt_ms(r['denoise_ms'])} | {psnr} | {ssim} | {r['mean_luma_ratio']:.3f} | "
              f"{r['fireflies']} | {r['gpu_busy']}% |")
        w("")

    w("## 4. Findings")
    w("")
    w(FINDINGS)
    w("")
    w("## Method")
    w("")
    w("- Session timings are measured in the Python client around `Session.call`. The daemon's own `ms.total` "
      "is in the JSON.")
    w("- Each profile configuration gets one untimed warm-up first. Switching OIDN quality creates its "
      "filter once, then caches it.")
    w("- The reference and every test frame share a view and seed 1, so differences come from sampling "
      "and filtering, not framing.")
    w("- `optics_showcase` is not bit-deterministic at the raw-trace level: two identical runs differ in "
      "64–288 bytes, at 51.8 dB PSNR. The v1.1.0 binary does the same, so this predates the branch. Repeated "
      "session runs spread from 37.84 to 38.20 dB, so treat its differences under about 0.4 dB as noise.")
    w(f"- Raw data: `{sys.argv[1]}` (not committed; `out/` is ignored).")
    print("\n".join(out))


FINDINGS = """\
All numbers below come from the tables above. In every block the GPU read 99–100% busy from other
jobs, so treat wall times as upper bounds. PSNR and SSIM are unaffected by load.

- **Warm session vs cold process.** A cold CLI frame takes 3.8–4.8 s. Once the daemon is warm, a `fast`
  camera tweak has a median of 92 ms on optics, 139 ms on vault and 168 ms on studio. The minimums are
  58, 98 and 110 ms. The cold figure is a whole CLI process that also encodes an mp4. The fairer
  comparison is the session's own first request, at 2.07 s, which makes warm tweaks about 12–22× faster.
  The 120 ms target is met on optics, and by every minimum, but not by the loaded studio or vault
  medians. `tools/test_session.py` measured a 63.6 ms median on its four-primitive test scene, also at
  100% utilization; that scene is faster because it is small, not because the GPU was quieter.
- **Tiers behave as designed.** A material edit rebuilds 0 BLASes and no TLAS. A move rebuilds the TLAS
  only, at **0.70 ms GPU**, against the 2 ms target. A new shape builds exactly 1 BLAS. In the edit
  tiers, about 85–117 ms of *Scene* time is the IR re-export and diff on the CPU.
- **`fast` misses "<50 ms at 1080p".** Median wall time is 97–171 ms. The trace alone is 26–54 ms at
  1 spp, fast OIDN is 17–28 ms, and the PNG write takes about 20 ms on a quiet GPU and up to 40 ms
  under load. Even unloaded, the fixed denoise and encode costs leave no room inside 50 ms.
- **`final` at 4 spp misses "<180 ms/frame".** Medians are 255–317 ms under load, with minimums of
  203–275 ms. Development runs on studio measured 120–175 ms, but their GPU load was not recorded.
- **The hybrid as specified loses to plain path tracing at equal spp.** This is the 1/2 bounce cap
  plus a 2-level à-trous exchange before OIDN, at 4 spp. Each difference is measured against
  shipped `final` at 4 spp:

  | Variant | studio | kinetic_vault | optics_showcase |
  | --- | ---: | ---: | ---: |
  | As specified | −4.8 dB (30.97 vs 35.79) | −4.0 dB (22.00 vs 25.96) | −0.2 dB (within noise) |
  | Cap only | −4.4 dB | −0.8 dB | −0.3 dB |
  | Exchange only | −0.9 dB | −3.6 dB | about 0 |

  - *The bounce cap* removes energy that OIDN cannot restore. The luma ratio falls to 0.993 on studio
    and 0.957 on vault.
  - *A spatial exchange before OIDN* is a correlated pre-filter. The OIDN networks expect independent
    per-pixel Monte Carlo noise, so they keep correlated noise as texture. During development, studio
    at 4 spp was 35.73 dB unfiltered, and four exchange designs scored:
    - a full-value exchange: 27.5–30.0 dB;
    - a firefly-flagged pair exchange: 32.6 dB;
    - an excess-only exchange, which moves only luminance above 4× the second-brightest neighbour,
      as shipped: 34.8 dB;
    - with stricter thresholds, the score converged *to* the unfiltered value, never above it.
  - The exchange itself is exact. Its energy audit holds the image total to 1e-8–1e-11 relative, and
    `tools/test_session.py` checks this.
  - *The same exchange after OIDN* (luminance-stopped, 1–2 levels) was within ±0.03 dB on vault and
    studio and lost 0.4–0.8 dB on optics, so it was dropped.
- **Shipped defaults.** `final` uses the scene's full bounce budget, high OIDN and no exchange. At N spp
  it is therefore the same estimator as `path` at N spp (bit-identical on studio during
  development). It is a preset, not a new estimator. The specified stages stay available as
  opt-ins: `--profile final --bounce-cap 1,2 --atrous 2`, or `bounce_cap` / `atrous` in a session
  request.
- **Quality ladder (studio / vault / optics):**
  - `final` at 8 spp is +1.8 / +1.4 / +2.2 dB over `final` at 4 spp.
  - `path` at 32 spp adds +4.5 / +2.4 / +3.8 dB over `final` at 8 spp, at 2.8–4.1× the wall time.
  - `fast` at 1 spp is fine for blocking on studio and optics (27.6 / 32.7 dB). On vault (17.3 dB,
    luma ratio 0.83) the cap visibly darkens the glass-heavy set.
"""

if __name__ == "__main__":
    main()
