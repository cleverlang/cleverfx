#!/usr/bin/env python3
"""Small files that ask for hours of work or many gigabytes: an answer within seconds, and less than 2 GB."""
import struct, threading, zlib
from common import *
LIMIT_MB = 2048


class Watched(Live):
    """Stops the renderer when its footprint passes the limit; `high` is the highest one seen."""
    def __init__(self, **a):
        super().__init__(**a); self.high = 0; self.over = False
        threading.Thread(target=self.watch, daemon=True).start()

    def watch(self):
        while self.p.poll() is None:
            r = subprocess.run(["/usr/bin/footprint", "-p", str(self.p.pid), "-f", "bytes"], capture_output=True, text=True).stdout
            m = re.search(r"Footprint: (\d+) B", r)
            if m:
                self.high = max(self.high, int(m[1]) >> 20)
                if self.high > LIMIT_MB: self.over = True; self.p.kill(); return
            time.sleep(.05)


def ask(files, lines, seconds=10, **env):
    """Loads and renders a scene with these files beside it; the reply, or an error that says what went wrong."""
    with scratch() as t:
        for name, data in files.items(): (Path(t) / name).write_bytes(data)
        size = sum(map(len, files.values())); e = Watched(**env); start = time.time()
        try:
            r = e.load(t, HEAD + lines, limit=seconds)
            if r["ok"]: r = e.ask(op="render", out=str(Path(t) / "o.png"), w=64, h=64, spp=1, denoise=False, limit=seconds)
        except Dead as d: raise AssertionError(f"{size} bytes: {'more than ' + str(LIMIT_MB) + ' MB' if e.over else d}, {e.high} MB after {time.time() - start:.1f} s")
        took = time.time() - start; e.load(t, BALL)  # and it goes on working
        e.close(); print(f"        {size} bytes: {took:.1f} s, {e.high} MB, {r.get('error', 'loaded')}")
        return r


MESH = "mesh path m.obj pos 0 0 0 rot 0 0 0 scale 1 1 1 mat m1\n"
TRIANGLE = b"v 0 0 0\nv 1 0 0\nv 0 0 1\nvt 0 0\nvt 1 0\nvt 0 1\nf 1/1 2/2 3/3\n"
def textured(name): return MESH.strip() + f" tex {name}\n"


def chunk(kind, body): return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))
def png(w, h, bits, color, packed): return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, bits, color, 0, 0, 0)) + chunk(b"IDAT", packed) + chunk(b"IEND", b"")


def test_png_that_claims_a_size():
    ask({"m.obj": TRIANGLE, "a.png": png(16384, 16384, 8, 6, zlib.compress(b"\0" * 1000))}, textured("a.png"))


def test_png_of_nothing():
    squeeze = zlib.compressobj(9); row = b"\0" * (1 << 20); size = 16384 * (16384 * 4 + 1); out = []
    while size > 0: out.append(squeeze.compress(row[:size])); size -= len(row)
    ask({"m.obj": TRIANGLE, "a.png": png(16384, 16384, 8, 6, b"".join(out) + squeeze.flush())}, textured("a.png"), 30)


def segment(mark, body): return bytes((0xFF, mark)) + struct.pack(">H", len(body) + 2) + body


main(globals())
