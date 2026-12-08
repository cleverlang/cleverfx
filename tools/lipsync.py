#!/usr/bin/env python3
"""Audio-driven lipsync curves for a rigged character (pure Python, no dependencies).

Reads a speech WAV (any rate, 8/16/24/32-bit PCM, mono or stereo) and analyses it per animation frame:
  - loudness: RMS in dB, normalised against the clip's speech level, gated below a noise floor;
  - formant balance: Goertzel band energies in the F1 region (300-900 Hz, open vowels: "ah")
    against the F2 region (1.2-3 kHz, spread vowels: "ee") and the low F2 of rounded vowels
    (500-1100 Hz, "oo"/"oh");
  - sibilance: 4-6 kHz energy ("s", "sh") keeps the jaw nearly closed with spread lips.
Then it writes ARKit-named blendshape curves plus procedural behaviour:
  jawOpen, mouthFunnel, mouthPucker, mouthStretchLeft/Right ("mouth wide"), mouthSmileLeft/Right,
  eyeBlinkLeft/Right (every ~3.5 s with jitter, plus a blink after long pauses), browInnerUp on
  emphasis, and head bone curves (pitch nods on stressed onsets, slow yaw/roll drift), in radians.

Output JSON (read by the CleverFX runtime for `mesh path "rig.glb?lipsync=FILE"`):
  {"fps": F, "frames": N, "morph": {name: [N floats]}, "bones": {"head": {"pitch": [...], ...}}}

  python3 tools/lipsync.py voice.wav curves.json [--fps 24]
  python3 tools/lipsync.py --say "Text to speak" --voice Daniel voice.wav curves.json   (macOS `say`)
"""

import argparse
import array
import json
import math
import random
import shutil
import subprocess
import sys
import tempfile
import wave
from pathlib import Path


def read_wav(path):
    with wave.open(str(path), "rb") as w:
        rate, width, channels, n = w.getframerate(), w.getsampwidth(), w.getnchannels(), w.getnframes()
        raw = w.readframes(n)
    if width == 1:
        data = [(b - 128) / 128.0 for b in raw]
    elif width == 2:
        a = array.array("h")
        a.frombytes(raw)
        if sys.byteorder == "big":
            a.byteswap()
        data = [x / 32768.0 for x in a]
    elif width == 3:
        data = [int.from_bytes(raw[i:i + 3], "little", signed=True) / 8388608.0 for i in range(0, len(raw), 3)]
    elif width == 4:
        a = array.array("i")
        a.frombytes(raw)
        if sys.byteorder == "big":
            a.byteswap()
        data = [x / 2147483648.0 for x in a]
    else:
        raise SystemExit(f"lipsync: unsupported sample width {width}")
    if channels > 1:
        data = [sum(data[i:i + channels]) / channels for i in range(0, len(data), channels)]
    return rate, data


def decimate(rate, data, target=16000):
    """Box-filter down to about `target` Hz (enough for bands up to 6 kHz)."""
    k = max(1, rate // target)
    if k == 1:
        return rate, data
    out = [sum(data[i:i + k]) / k for i in range(0, len(data) - k + 1, k)]
    return rate / k, out


def goertzel_power(block, coeffs):
    """Power at several normalised frequencies; returns a list."""
    out = []
    for c in coeffs:
        s1 = s2 = 0.0
        for x in block:
            s0 = x + c * s1 - s2
            s2 = s1
            s1 = s0
        out.append(s1 * s1 + s2 * s2 - c * s1 * s2)
    return out


BANDS = {  # Hz probes per band
    "f1": (350, 500, 650, 800),
    "round": (550, 750, 950),
    "f2": (1400, 1800, 2200, 2700),
    "sib": (4200, 5000, 5800),
}


def analyse(rate, data, fps):
    rate, data = decimate(rate, data)
    hop = rate / fps
    win = int(rate * 0.032)        # 32 ms analysis window centred on each frame
    frames = int(math.ceil(len(data) / hop))
    hann = [0.5 - 0.5 * math.cos(2 * math.pi * i / (win - 1)) for i in range(win)]
    coeffs = {b: [2 * math.cos(2 * math.pi * f / rate) for f in fs if f < rate / 2] for b, fs in BANDS.items()}
    feats = []
    for i in range(frames):
        c = int(i * hop)
        lo = max(0, c - win // 2)
        block = data[lo:lo + win]
        if len(block) < win:
            block = block + [0.0] * (win - len(block))
        rms = math.sqrt(sum(x * x for x in block) / win)
        wb = [x * h for x, h in zip(block, hann)]
        e = {b: sum(goertzel_power(wb, cs)) / max(1, len(cs)) for b, cs in coeffs.items()}
        feats.append((rms, e))
    return frames, feats


def smooth_ar(xs, fps, attack, release):
    """One-pole follower with separate attack/release time constants (seconds)."""
    a, r = 1 - math.exp(-1 / (fps * attack)), 1 - math.exp(-1 / (fps * release))
    y, out = 0.0, []
    for x in xs:
        y += (x - y) * (a if x > y else r)
        out.append(y)
    return out


def curves_from(frames, feats, fps, seed=7):
    db = [20 * math.log10(max(rms, 1e-6)) for rms, _ in feats]
    speech = sorted(db)[int(0.9 * (len(db) - 1))] if db else -20.0   # level of loud speech
    floor = speech - 34.0
    loud = [min(1.0, max(0.0, (d - floor) / (speech - floor))) ** 1.4 for d in db]
    voiced = [1.0 if d > floor + 6 else 0.0 for d in db]
    jaw, funnel, pucker, wide, smile, sib_l = [], [], [], [], [], []
    for (rms, e), l in zip(feats, loud):
        tot = e["f1"] + e["round"] + e["f2"] + e["sib"] + 1e-12
        f1, rnd, f2, sib = e["f1"] / tot, e["round"] / tot, e["f2"] / tot, e["sib"] / tot
        spread = f2 / (f2 + rnd + 1e-12)            # high: "ee"; low: "oo"
        jaw.append(l * (0.3 + 0.7 * f1) * (1 - 0.7 * sib))
        funnel.append(l * max(0.0, 0.45 - spread) * 1.3 * (1 - sib))
        pucker.append(l * max(0.0, 0.45 - spread) * 1.2 * (1 - sib))
        wide.append(l * (max(0.0, spread - 0.45) * 1.4 + 0.6 * sib))
        smile.append(0.12 + 0.12 * l)
        sib_l.append(sib)
    jaw = [min(1.0, x) for x in smooth_ar(jaw, fps, 0.035, 0.07)]
    funnel = [min(1.0, x) for x in smooth_ar(funnel, fps, 0.05, 0.09)]
    pucker = [min(1.0, x) for x in smooth_ar(pucker, fps, 0.05, 0.09)]
    wide = [min(1.0, x) for x in smooth_ar(wide, fps, 0.04, 0.08)]
    smile = smooth_ar(smile, fps, 0.4, 0.8)
    env = smooth_ar(loud, fps, 0.02, 0.25)

    # Emphasis: onsets where the slow envelope jumps; they drive nods and brow raises.
    slow = smooth_ar(loud, fps, 0.15, 0.4)
    onset = [max(0.0, env[i] - slow[i]) for i in range(frames)]
    rng = random.Random(seed)
    pitch, brow = [0.0] * frames, [0.0] * frames
    last = -10.0
    for i in range(1, frames - 1):
        t = i / fps
        if onset[i] > 0.18 and onset[i] >= onset[i - 1] and onset[i] >= onset[i + 1] and t - last > 0.9:
            last = t
            amp = min(1.0, onset[i] * 2.2)
            for k in range(int(0.7 * fps)):           # a damped nod: down then settle
                if i + k < frames:
                    u = k / fps
                    pitch[i + k] += amp * math.radians(4.5) * math.sin(math.pi * u / 0.35) * math.exp(-u / 0.25)
                    brow[i + k] = max(brow[i + k], amp * 0.7 * math.exp(-u / 0.35))
    yaw = [math.radians(3.0) * math.sin(2 * math.pi * i / fps / 6.3 + 0.8) for i in range(frames)]
    roll = [math.radians(1.6) * math.sin(2 * math.pi * i / fps / 4.7) * (0.4 + 0.6 * env[i]) for i in range(frames)]

    # Blinks: every ~3.5 s with jitter, one after a long pause; a fast close, slower open.
    blink = [0.0] * frames
    times = []
    t = rng.uniform(0.8, 1.8)
    while t < frames / fps:
        times.append(t)
        t += rng.uniform(2.6, 4.4)
    for i in range(1, frames):
        if voiced[i] and not any(voiced[max(0, i - int(1.2 * fps)):i]) and i / fps > 1:
            times.append(i / fps - 0.05)
    for tb in times:
        for i in range(int((tb - 0.1) * fps), int((tb + 0.35) * fps) + 1):
            if 0 <= i < frames:
                u = i / fps - tb
                v = (1 - (u / 0.07) ** 2) if u < 0 else math.exp(-((u / 0.16) ** 2))
                v = max(0.0, min(1.0, (u + 0.07) / 0.07 if u < 0 else v))
                blink[i] = max(blink[i], v)
    r4 = lambda xs: [round(x, 4) for x in xs]
    morph = {
        "jawOpen": r4(jaw), "mouthFunnel": r4(funnel), "mouthPucker": r4(pucker),
        "mouthStretchLeft": r4(wide), "mouthStretchRight": r4(wide),
        "mouthSmileLeft": r4(smile), "mouthSmileRight": r4([s * 0.9 for s in smile]),
        "eyeBlinkLeft": r4(blink), "eyeBlinkRight": r4(blink), "browInnerUp": r4(brow),
    }
    bones = {"head": {"pitch": r4(pitch), "yaw": r4(yaw), "roll": r4(roll)}}
    stats = {"speech_db": round(speech, 1), "voiced_fraction": round(sum(voiced) / max(1, frames), 3),
             "blinks": len(times), "nods": sum(1 for i in range(1, frames) if pitch[i] > 0 and pitch[i - 1] == 0)}
    return morph, bones, stats


def synthesize(text, voice, out_wav, rate=48000):
    if not shutil.which("say"):
        raise SystemExit("lipsync: --say needs macOS `say`")
    ffmpeg = shutil.which("ffmpeg")
    with tempfile.TemporaryDirectory() as d:
        aiff = Path(d) / "voice.aiff"
        cmd = ["say", "-o", str(aiff)] + (["-v", voice] if voice else []) + [text]
        subprocess.run(cmd, check=True)
        if ffmpeg:
            subprocess.run([ffmpeg, "-hide_banner", "-loglevel", "error", "-y", "-i", str(aiff), "-ac", "1",
                            "-ar", str(rate), "-c:a", "pcm_s16le", str(out_wav)], check=True)
        else:
            subprocess.run(["afconvert", "-f", "WAVE", "-d", f"LEI16@{rate}", "-c", "1", str(aiff), str(out_wav)],
                           check=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("wav", type=Path, help="speech WAV (written first when --say is given)")
    ap.add_argument("out", type=Path, help="curves JSON")
    ap.add_argument("--fps", type=float, default=24.0)
    ap.add_argument("--say", help="synthesize the WAV from this text with macOS `say`")
    ap.add_argument("--voice", default=None)
    ap.add_argument("--lead", type=float, default=0.0, help="seconds of silence to prepend when synthesizing")
    ap.add_argument("--seed", type=int, default=7)
    a = ap.parse_args()
    if a.say:
        a.wav.parent.mkdir(parents=True, exist_ok=True)
        synthesize(a.say, a.voice, a.wav)
        if a.lead > 0:
            rate, data = read_wav(a.wav)
            pad = [0.0] * int(a.lead * rate)
            with wave.open(str(a.wav), "wb") as w:
                w.setnchannels(1)
                w.setsampwidth(2)
                w.setframerate(rate)
                w.writeframes(array.array("h", [int(max(-1, min(1, x)) * 32767) for x in pad + data]).tobytes())
    rate, data = read_wav(a.wav)
    frames, feats = analyse(rate, data, a.fps)
    morph, bones, stats = curves_from(frames, feats, a.fps, a.seed)
    a.out.parent.mkdir(parents=True, exist_ok=True)
    a.out.write_text(json.dumps({"fps": a.fps, "frames": frames, "source": a.wav.name, "duration": len(data) / rate,
                                 "morph": morph, "bones": bones, "stats": stats}, separators=(",", ":")))
    print(f"lipsync: {a.wav.name}: {len(data) / rate:.2f} s -> {frames} frames at {a.fps:g} fps, speech {stats['speech_db']} dBFS, "
          f"voiced {100 * stats['voiced_fraction']:.0f}%, {stats['blinks']} blinks, {stats['nods']} nods -> {a.out}")


if __name__ == "__main__":
    main()
