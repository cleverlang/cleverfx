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


def test_exr_that_claims_a_size():
    def attribute(name, kind, body): return name + b"\0" + kind + b"\0" + struct.pack("<I", len(body)) + body
    window = struct.pack("<4i", 0, 0, 16383, 16383)
    data = b"\x76\x2f\x31\x01\2\0\0\0" + attribute(b"channels", b"chlist", b"R\0" + struct.pack("<4I", 2, 0, 1, 1) + b"\0") + \
        attribute(b"compression", b"compression", b"\3") + attribute(b"dataWindow", b"box2i", window) + b"\0" + b"\0" * 8 * 1024
    with scratch() as t:
        f = Path(t) / "a.exr"; f.write_bytes(data)
        r = subprocess.run(["/usr/bin/time", "-l", CLI, "probe", str(f)], capture_output=True, text=True, env={**os.environ, "CLEVER_ROOT": "/"})
        high = int(re.search(r"(\d+)  peak memory footprint", r.stderr)[1]) >> 20
        assert r.returncode == 1 and high < 200, f"{len(data)} bytes: {high} MB, {r.stderr[:200]}"


def segment(mark, body): return bytes((0xFF, mark)) + struct.pack(">H", len(body) + 2) + body


def jpeg(side, scans, components=1):
    """A progressive JPEG whose every scan says "nothing more in the next 16384 blocks" again and again."""
    ids = range(1, components + 1)
    head = b"\xff\xd8" + segment(0xDB, b"\0" + b"\x01" * 64) + segment(0xC2, struct.pack(">BHHB", 8, side, side, components) + b"".join(bytes((i, 0x11, 0)) for i in ids))
    # one code of one bit: DC "no difference", AC "end of band, 14 bits of length follow"
    head += segment(0xC4, b"\x00" + b"\x01" + b"\0" * 15 + b"\x00") + segment(0xC4, b"\x10" + b"\x01" + b"\0" * 15 + b"\xe0")
    blocks = (side // 8) ** 2
    body = segment(0xDA, bytes((components,)) + b"".join(bytes((i, 0)) for i in ids) + b"\0\0\0") + b"\0" * (blocks * components // 8)
    bits = 15 * (blocks // 16384)  # the code, and 14 bits of zero: a run of 16384 blocks
    ac = ((1 << -bits % 8) - 1).to_bytes((bits + 7) // 8, "big")
    for k in range(scans): body += segment(0xDA, bytes((1, k % components + 1, 0, 1, 63, 0))) + ac
    return head + body + b"\xff\xd9"


def test_jpeg_with_many_scans():
    ask({"m.obj": TRIANGLE, "a.jpg": jpeg(6144, 250)}, textured("a.jpg"), 15)


def test_many_pictures_of_nothing():
    # 30 files of about 65 kB, each 8192 x 8192: more than 10 GB when unpacked
    files = {"m.obj": TRIANGLE}
    for k in range(30):
        raw = zlib.compressobj(9); body = b"".join(raw.compress(b"\0" * 8193 * 512) for _ in range(16)) + raw.flush()
        files[f"{k}.png"] = png(8192, 8192, 8, 0, body)[:-12] + chunk(b"tEXt", b"n\0%d" % k) + chunk(b"IEND", b"")
    ask(files, "".join(textured(f"{k}.png") for k in range(30)), 60, CFXR_TEXTURE_MB="400")


def test_obj_with_many_corners_at_one_point():
    n = 120000
    ask({"m.obj": b"v 0 0 0\nv 1 0 0\nv 0 0 1\n" + b"".join(b"vt %d 0\n" % k for k in range(n)) + b"".join(b"f 1/%d 2/1 3/1\n" % (k + 1) for k in range(n))}, MESH)


def deform(points, triangles, frames=1):
    nv, nt = len(points), len(triangles)
    return b"CFXD0001" + struct.pack("<14I", 1, 1, nv, nt, frames, 24, 1, 0, 0, 0, 0, 0, 0, 0) + b"".join(struct.pack("<3I", *t) for t in triangles) + b"\0" * (8 * nv) + b"".join(struct.pack("<3f", *p) for p in points) * frames


def test_cloth_of_points_that_are_no_numbers():
    ask({"m.obj": deform([(float("nan"),) * 3] * 100000, [(0, 1, 2)])}, MESH)


def test_dust_of_many_large_puffs():
    ask({"m.obj": TRIANGLE}, MESH + "".join(f"dustpuff pos {k % 7} 0 1 radius 2 time -1 density 1\n" for k in range(512)) + "dustpuffs res 256 density 1\n", 20)


main(globals())
