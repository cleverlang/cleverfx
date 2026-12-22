#!/usr/bin/env python3
"""Damages scenes and the files they name, and loads and renders them in the real renderer.

  fuzz_live.py SEEDS [-n CASES] [-s SEED] [-o OUT]     SEEDS: a folder with *.cfx; other files in it are the assets

A finding is a renderer that dies, does not answer in 20 s or passes 3 GB. An error message is a right answer."""
import argparse, random, shutil, sys, collections
from pathlib import Path
A = argparse.ArgumentParser(); A.add_argument("seeds", type=Path); A.add_argument("-n", type=int, default=5000); A.add_argument("-s", type=int, default=1); A.add_argument("-o", type=Path, default=Path("fuzz-out")); A = A.parse_args(); sys.argv = sys.argv[:1]
from common import *

SORE = ["0", "-0", "1", "-1", "nan", "inf", "-inf", "1e38", "-1e38", "1e-38", "1e300", "1e-300", "4294967295", "4294967296", "-2147483649", "18446744073709551615", "18446744073709551616", "0.5", "1e9", "", "x", "../a", "/etc/hosts", "\0", "é"]


def damage(r, text, lines):
    rows = text.split("\n")
    for _ in range(r.randrange(1, 4)):
        how, i = r.randrange(8), r.randrange(len(rows)); words = rows[i].split(" ")
        numbers = [k for k, w in enumerate(words) if re.fullmatch(r"-?[\d.]+(e[-+]?\d+)?", w)]
        if how < 4 and numbers: words[r.choice(numbers)] = r.choice(SORE) if r.random() < .7 else repr(r.uniform(-10, 10) * 10 ** r.randrange(-6, 7)); rows[i] = " ".join(words)
        elif how == 4 and words: words.pop(r.randrange(len(words))); rows[i] = " ".join(words)
        elif how == 5: rows.insert(i, r.choice(lines))
        elif how == 6: rows.pop(i); rows = rows or [""]
        else: a, b = r.randrange(len(words)), r.randrange(len(words)); words[a], words[b] = words[b], words[a]; rows[i] = " ".join(words)
    return "\n".join(rows)


def high(pid):
    m = re.search(r"Footprint: (\d+) B", subprocess.run(["/usr/bin/footprint", "-p", str(pid), "-f", "bytes"], capture_output=True, text=True).stdout)
    return int(m[1]) >> 20 if m else 0


A.o.mkdir(parents=True, exist_ok=True); r = random.Random(A.s); seeds = [p.read_text() for p in sorted(A.seeds.glob("*.cfx"))]; lines = sorted({l for s in seeds for l in s.split("\n") if l and not l.startswith("#")})
seen, kinds, found = collections.Counter(), collections.Counter(), 0
with scratch() as t:
    for p in A.seeds.iterdir():
        if p.suffix != ".cfx": shutil.copy(p, t)
    e, start = None, time.time()
    for n in range(A.n):
        text = damage(r, r.choice(seeds), lines); f = Path(t) / "scene.cfx"; f.write_text(text); why = None
        if e is None: e = Live(cwd=t)
        try:
            a = e.ask(op="load", scene=str(f), asset_dir=str(t), limit=20)
            if a["ok"]: a = e.ask(op="render", out=str(Path(t) / "o.png"), w=48, h=32, spp=1, denoise=False, limit=20)
            seen[a["ok"]] += 1
            if n % 50 == 0 and (mb := high(e.p.pid)) > 3072: why = f"{mb} MB"
        except Dead as d: why = str(d).strip()
        if why:
            key = re.sub(r"\d+", "N", why)[:160]; kinds[key] += 1; found += 1
            if kinds[key] <= 3: keep = A.o / f"live-{A.s}-{n}.cfx"; keep.write_text(text); print(f"  FINDING case {n}: {why[:300]} -> {keep}", flush=True)
            e.p.kill(); e.p.wait(); e = None
            if found >= 60: break
    print(f"{'FAIL' if found else 'ok  '}  {n + 1} scenes in {time.time() - start:.0f} s: {seen[True]} rendered, {seen[False]} refused, {found} findings"); [print(f"      {c} x {k}") for k, c in kinds.most_common()]
sys.exit(1 if found else 0)
