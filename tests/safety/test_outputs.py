#!/usr/bin/env python3
"""An output replaces an ordinary file once the new one is whole, and nothing else: never a directory, a link or a
device. CFX_LAUNCHER_UNDER_TEST and CFX_PACKAGER name an older launcher and packager, to see a test fail on them."""
import hashlib, http.server, os, re, subprocess, threading, time
from pathlib import Path
from common import *
LAUNCHER = os.environ.get("CFX_LAUNCHER_UNDER_TEST", str(ROOT / "cleverfx"))
PACKAGER = Path(os.environ.get("CFX_PACKAGER", ROOT / "tools/package_preview.sh"))
SMALL = dict(w=64, h=64, spp=1, denoise=False)
ARGS = ["--w", "64", "--h", "64", "--spp", "1", "--frames", "1", "--denoiser", "none"]


class Yard:
    """A folder with things of the user's in the way of an output, all of which must still be there afterwards."""
    def __init__(self, t):
        self.t = Path(t).resolve(); self.sibling = self.fill("sibling"); self.dir = self.fill("taken")
        self.file = self.t / "real.txt"; self.file.write_text("mine")
        (self.t / "dirlink").symlink_to(self.dir); (self.t / "filelink").symlink_to(self.file)
        (self.t / "nowhere").symlink_to(self.t / "missing"); os.mkfifo(self.t / "pipe")
        self.taken = [self.dir, self.t / "dirlink", self.t / "filelink", self.t / "nowhere", self.t / "pipe"]
        self.before = self.look()

    def fill(self, name):
        d = self.t / name; (d / "sub").mkdir(parents=True)
        (d / "a.txt").write_text("mine"); (d / "sub/b.txt").write_text("mine")
        return d

    def look(self):
        found = {}
        for d, dirs, files in os.walk(self.t):
            for n in dirs + files:
                p = Path(d) / n; s = p.lstat()
                if n.startswith(".cleverfx-") or not p.parts[len(self.t.parts)].startswith(("new", "s.", "stream")):
                    found[str(p)] = (s.st_mode, s.st_ino, os.readlink(p) if p.is_symlink() else p.read_text(errors="replace") if p.is_file() else "")
        return found

    def check(self, what):
        now = self.look()
        assert now == self.before, f"{what}: changed or left over: {sorted(k for k in now.keys() | self.before.keys() if now.get(k) != self.before.get(k))}"


def test_installer():
    """The install.sh that the packager writes, run on a bundle of empty programs."""
    text = PACKAGER.read_text(); script = text.split("<< 'EOF'\n", 1)[1].split("\nEOF\n", 1)[0] + "\n"
    with scratch() as t:
        y = Yard(t); b = y.t / "newbundle"
        for d in ("bin", "lib", "share/cleverfx"): (b / d).mkdir(parents=True)
        for f in ("toolchain.toml", "README-PREVIEW.md", "THIRD_PARTY_NOTICES.md"): (b / f).write_text("x")
        for f in ("cleverfx", "cleverfx-cli"): (b / "bin" / f).write_text("#!/bin/sh\n"); (b / "bin" / f).chmod(0o755)
        (b / "install.sh").write_text(script); (y.t / "newhome").mkdir()
        env = {**os.environ, "HOME": str(y.t / "newhome"), "CLEVERFX_BIN_DIR": str(y.t / "newbin"), "CLEVERFX_NO_WARM": "1"}
        def go(prefix): return subprocess.run(["bash", str(b / "install.sh"), str(prefix)], capture_output=True, text=True, env=env, cwd=y.t)
        for p in (y.dir, y.t / "dirlink", "taken", f"{y.dir}/", y.file):
            r = go(p); y.check(f"install into {p}"); assert r.returncode, f"install into {p}: {r}"
        new = y.t / "newplace"; r = go(new); assert r.returncode == 0 and (new / "bin/cleverfx").exists(), r
        (new / "out").mkdir(); (new / "out/mine.png").write_text("mine"); (new / "notes.txt").write_text("mine"); (new / "lib/old").write_text("old")
        r = go(new); assert r.returncode == 0 and not (new / "lib/old").exists(), r  # an upgrade keeps what is not CleverFX's
        assert (new / "out/mine.png").read_text() == "mine" and (new / "notes.txt").read_text() == "mine", list(new.iterdir())
        y.check("install")


main(globals())
