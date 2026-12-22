#!/usr/bin/env python3
"""The C film writers on their own, below the checks in CleverLang: the HAL (AVFoundation and ffmpeg), movie.m and the
classic engine. A film takes the place of an ordinary file once it is whole, and nothing else changes.
CFX_BUILD names another tree's `out`, to see a test fail on an older build."""
import os, shutil, signal, subprocess
from pathlib import Path
from common import *
OUT = Path(os.environ.get("CFX_BUILD", ROOT / "out"))
HOME = tempfile.TemporaryDirectory(prefix="cfx-films-")
DRIVER = Path(HOME.name) / "film_driver"
(Path(HOME.name) / "s.cfx").write_text(BALL)
WRITERS = ("hal", "ffmpeg", "movie", "classic")


def build():
    if DRIVER.exists(): return
    lib = subprocess.run(["pkg-config", "--variable=libdir", "json-c"], capture_output=True, text=True, check=True).stdout.strip()
    frames = [x for f in ("Metal", "MetalFX", "AVFoundation", "CoreMedia", "CoreVideo", "Foundation", "Accelerate") for x in ("-framework", f)]
    subprocess.run(["clang", "-O1", str(Path(__file__).with_name("film_driver.c")), *(str(OUT / f"build/live/{o}.o") for o in ("hal_common", "hal_metal", "movie")),
                    f"{lib}/libjson-c.a", *frames, "-o", str(DRIVER)], check=True)


def start(writer, target, frames=3, full="-", halt=False, **env):
    """The process that writes a film to `target`. With halt it stops halfway, still open."""
    env = {**os.environ, **env}
    if writer != "classic":
        build(); return subprocess.Popen([DRIVER, writer, str(target), str(frames), full] + ["halt"] * halt, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    return subprocess.Popen([OUT / "cleverfx-rt", "--scene", str(Path(HOME.name) / "s.cfx"), "--out", str(target), "--w", "320", "--h", "240", "--spp", "1", "--denoiser", "none",
                             "--frames", "100000" if halt else str(frames)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, cwd=HOME.name)


def film(writer, target, **a):
    p = start(writer, target, **a)
    try: out, err = p.communicate(timeout=90)
    except subprocess.TimeoutExpired: p.kill(); p.communicate(); raise
    return p.returncode, err.decode(errors="replace")[-300:]


def look(t):
    found = {}
    for d, dirs, files in os.walk(t):
        for n in dirs + files:
            p = Path(d) / n; s = p.lstat()
            found[str(p.relative_to(t))] = (s.st_mode, s.st_ino, os.readlink(p) if p.is_symlink() else p.read_bytes() if p.is_file() else b"")
    return found


def tree(t):
    """A user's folder with every kind of thing that can be in the way."""
    t = Path(t).resolve()
    for d in ("taken.mp4/sub", "sibling/sub", "locked"): (t / d).mkdir(parents=True)
    for f in ("taken.mp4/a.txt", "taken.mp4/sub/b.txt", "sibling/a.txt", "sibling/sub/b.txt", "real.txt", "old.mp4", "locked/old.mp4", "protected.mp4"): (t / f).write_text("mine")
    (t / "dirlink.mp4").symlink_to(t / "sibling"); (t / "filelink.mp4").symlink_to(t / "real.txt"); (t / "nowhere.mp4").symlink_to(t / "missing.txt")
    (t / "empty.mp4").mkdir(); os.mkfifo(t / "pipe.mp4"); (t / "protected.mp4").chmod(0o444); (t / "locked").chmod(0o555)
    return t


def refused(writer, names):
    with scratch() as t:
        t = tree(t); before = look(t); wrong = []
        try:
            for name in names:
                (code, err), now = film(writer, t / name), look(t)
                if now != before: wrong.append(f"{name}: changed {sorted(k for k in now.keys() | before.keys() if now.get(k) != before.get(k))}")
                elif code == 0: wrong.append(f"{name}: no error")
                elif code < 0: wrong.append(f"{name}: signal {-code}")
                if now != before: break
        finally: (t / "locked").chmod(0o755)
        assert not wrong, f"{writer}: {wrong}"


def every(check, *a):
    bad = []
    for w in WRITERS:
        try: check(w, *a)
        except Exception as e: bad.append(f"{type(e).__name__} {e}")
    assert not bad, " || ".join(bad)


def test_directory(): every(refused, ["taken.mp4", "empty.mp4", "taken.mp4/", "sibling/../taken.mp4"])
def test_link_to_directory(): every(refused, ["dirlink.mp4", "dirlink.mp4/"])
def test_link_to_file(): every(refused, ["filelink.mp4", "nowhere.mp4"])
def test_pipe(): every(refused, ["pipe.mp4"])
def test_missing_parent(): every(refused, ["missing/new.mp4", "real.txt/new.mp4"])
def test_protected(): every(refused, ["locked/new.mp4", "locked/old.mp4", "protected.mp4"])


def test_new_and_old_file():
    def check(writer):
        with scratch() as t:
            t = tree(t)
            try:
                for name in ("new.mp4", "old.mp4", "new.mp4", "sibling/it is %d; $(touch x) \"new\".mp4"):
                    before = look(t); code, err = film(writer, t / name); now = look(t)
                    assert code == 0 and b"ftyp" in now.pop(name)[2][:16], f"{writer} {name}: {code} {err}"
                    before.pop(name, 0); assert now == before, f"{writer} {name}: {sorted(now.keys() ^ before.keys())}"
            finally: (t / "locked").chmod(0o755)
    every(check)


def test_failed_film_keeps_the_old_one():
    def check(writer):
        with scratch() as t:
            t = tree(t); before = look(t); env = {}
            try:
                if writer == "ffmpeg":  # an encoder that stops with an error after it has begun its file
                    env["FFMPEG"] = str(Path(HOME.name) / "encoder"); Path(env["FFMPEG"]).write_text('#!/bin/sh\nfor o; do :; done\nhead -c 400000 > "$o"\nexit 1\n'); Path(env["FFMPEG"]).chmod(0o755)
                if writer == "classic":  # a stream whose second row is no frame
                    rows = Path(HOME.name) / "rows.jsonl"; rows.write_text("{}\nnonsense\n")
                    p = subprocess.run([OUT / "cleverfx-rt", "--scene", str(Path(HOME.name) / "s.cfx"), "--stream", str(rows), "--out", str(t / "old.mp4"), "--w", "320", "--h", "240", "--spp", "1", "--denoiser", "none"], capture_output=True, timeout=90)
                    code, err = p.returncode, p.stderr[-300:].decode(errors="replace")
                else: code, err = film(writer, t / "old.mp4", frames=200, full="-" if env else "200000", **env)
                now = look(t); assert now == before, f"{writer}: changed {sorted(k for k in now.keys() | before.keys() if now.get(k) != before.get(k))}, exit {code} {err}"
                assert code > 0, f"{writer}: exit {code} {err}"
            finally: (t / "locked").chmod(0o755)
    every(check)


def test_cancelled_halfway():
    """Killed while the film is open. A folder `.cleverfx-*` of the writer's own may stay, nothing else."""
    def check(writer):
        for how in (signal.SIGTERM, signal.SIGINT, signal.SIGKILL):
            with scratch() as t:
                t = tree(t); before = look(t)
                try:
                    p = start(writer, t / "old.mp4", halt=True)
                    if writer == "classic": time.sleep(4)
                    else: assert p.stdout.readline() == b"halfway\n", writer
                    assert p.poll() is None, f"{writer}: ended early: {p.stderr.read()[-300:]}"
                    p.send_signal(how); p.communicate(timeout=30)
                    time.sleep(.3); now = {k: v for k, v in look(t).items() if not k.startswith(".cleverfx-")}
                    assert now == before, f"{writer} {how.name}: changed {sorted(k for k in now.keys() | before.keys() if now.get(k) != before.get(k))}"
                    if writer == "classic" and how != signal.SIGKILL: assert look(t) == before, f"{writer} {how.name}: left {sorted(look(t).keys() - before.keys())}"
                finally: (t / "locked").chmod(0o755)
    every(check)


def test_directory_that_appears_late():
    """The target becomes a directory after the writer has looked at it."""
    def check(writer):
        with scratch() as t:
            target = Path(t).resolve() / "late.mp4"; p = start(writer, target, frames=400)
            end = time.time() + 60  # it looks at the target first and then makes its own folder, however busy the machine is
            while not list(Path(t).glob(".cleverfx-*")) and p.poll() is None and time.time() < end: time.sleep(.005)
            if p.poll() is not None or target.exists(): p.kill(); p.communicate(); raise AssertionError(f"{writer}: the film took its place before it was whole")
            target.mkdir(); (target / "a.txt").write_text("mine"); p.communicate(timeout=90)
            assert (target / "a.txt").read_text() == "mine" and p.returncode > 0, f"{writer}: exit {p.returncode}"
            assert os.listdir(t) == ["late.mp4"], os.listdir(t)
    every(check)


main(globals())
