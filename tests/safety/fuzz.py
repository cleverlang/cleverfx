#!/usr/bin/env python3
"""Damages valid files and decodes them with tests/safety/fuzz: any trap, stop of more than 5 s of processor time or
footprint above 2 GB is a finding. A run is repeatable: a case depends on its seed file and number only.

  fuzz.py SEEDS [-n CASES] [-k KIND,..] [-o OUT]     every file in the folder SEEDS, CASES each (default 50000)

Needs CLEVER_BIN. The kind is the file's suffix. Each finding leaves the damaged file in OUT."""
import argparse, os, re, resource, select, subprocess, sys, time
from pathlib import Path
ROOT = Path(__file__).resolve().parents[2]
KINDS = {"obj", "glb", "png", "jpg", "hdr", "exr", "cgeo", "cfxtake", "cfxvol", "strands", "cfx", "ttf", "json", "toml", "blend", "usda", "raw"}


def cpu(pid):
    out = subprocess.run(["/bin/ps", "-o", "time=,rss=", "-p", str(pid)], capture_output=True, text=True).stdout.split()
    if len(out) < 2: return 0, 0
    parts = [float(x) for x in re.split("[:-]", out[0])]
    return sum(x * 60 ** i for i, x in enumerate(reversed(parts))), int(out[1]) // 1024


def run(exe, kind, seed, cases, keep):
    """Runs all cases, starting again after each finding."""
    at, found, good, start = 0, {}, 0, time.time()
    while at < cases and sum(found.values()) < 40:
        err = open(keep / "stderr", "wb+")
        p = subprocess.Popen([exe, kind, str(seed)[1:], str(at), str(cases - at)], stdout=subprocess.PIPE, stderr=err, bufsize=0, env={**os.environ, "CLEVER_ROOT": "/"})
        rest, now, seen, used, why, high = b"", at, time.time(), 0, None, 0
        while True:
            if select.select([p.stdout], [], [], 1)[0]:
                more = os.read(p.stdout.fileno(), 1 << 16)
                if not more: break
                lines = (rest + more).split(b"\n"); rest = lines.pop()
                if lines:
                    if lines[-1].startswith(b"done"): good += int(lines[-1].split()[1]); now = cases
                    else: now = int(lines[-1])
                    seen = time.time(); used = None
            else:
                t, mb = cpu(p.pid); used = t if used is None else used; high = max(high, mb)
                if mb > 2048: why = f"{mb} MB"
                elif t - used > 5: why = "more than 5 s"
                if why: p.kill(); break
        code = p.wait(); err.seek(0); text = err.read()[-400:].decode(errors="replace").strip(); err.close()
        if now >= cases: at = cases; break
        why = why or f"exit {code} {text.splitlines()[0] if text else ''}"
        key = re.sub(r"\d+ (?=MB)", "", why)[:200]; found[key] = found.get(key, 0) + 1
        if found[key] == 1:
            bad = keep / f"{seed.stem}-{now}{seed.suffix}"
            bad.write_bytes(subprocess.run([exe, kind, str(seed)[1:], str(now), "dump"], capture_output=True, env={**os.environ, "CLEVER_ROOT": "/"}).stdout)
            print(f"  FINDING {seed.name} case {now}: {why} -> {bad}", flush=True)
        at = now + 1
    print(f"{'ok  ' if not found else 'FAIL'}  {seed.name}: {at} cases, {time.time() - start:.0f} s" + "".join(f"\n      {n} x {k}" for k, n in found.items()), flush=True)
    return not found


def main():
    a = argparse.ArgumentParser(); a.add_argument("seeds", type=Path); a.add_argument("-n", type=int, default=50000); a.add_argument("-k", default=""); a.add_argument("-o", type=Path, default=Path("fuzz-out")); a.add_argument("-x", help="the built driver"); a = a.parse_args()
    a.o.mkdir(parents=True, exist_ok=True); exe = a.x
    if not exe:
        subprocess.run([os.environ["CLEVER_BIN"], "build", str(ROOT / "tests/safety/fuzz"), "--target", "exe", "--release", "--no-lock", "-o", str(a.o / "bin")], check=True)
        exe = str(a.o / "bin/cleverfx_fuzz")
    seeds = [p.resolve() for p in sorted(a.seeds.iterdir()) if p.suffix[1:] in KINDS and (not a.k or p.suffix[1:] in a.k.split(","))]
    results = [run(exe, "usd" if p.suffix == ".usda" else p.suffix[1:], p, a.n, a.o) for p in seeds]
    print(f"{len(seeds)} files, {results.count(False)} with findings"); sys.exit(0 if all(results) else 1)


main()
