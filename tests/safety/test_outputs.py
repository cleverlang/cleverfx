#!/usr/bin/env python3
"""An output replaces an ordinary file once the new one is whole, and nothing else: never a directory, a link or a
device. CFX_LAUNCHER_UNDER_TEST and CFX_PACKAGER name an older launcher and packager, to see a test fail on them."""
import hashlib, http.server, os, re, subprocess, threading, time
from pathlib import Path
from common import *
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


def named(path, suffix):
    """The same obstacle under a name with this suffix: pictures and films are told apart by it."""
    to = path.with_name(path.name + suffix)
    if not os.path.lexists(to): path.rename(to)
    return to


def test_live_requests():
    ways = {"film": lambda o: dict(op="animate", out=o, to=0), "still": lambda o: dict(op="animate", to=0, stills=[dict(frame=0, out=o)]),
            "still linear": lambda o: dict(op="animate", to=0, stills=[dict(frame=0, linear=o)]), "render": lambda o: dict(op="render", out=o),
            "linear": lambda o: dict(op="render", linear=o), "vary": lambda o: dict(op="vary", out=o, variants=[{}], cell=[64, 64])}
    with scratch() as t:
        y = Yard(t); e = Live(); assert e.load(y.t, BALL)["ok"]
        for way, request in ways.items():
            for out in y.taken + [f"{y.dir}/", f"{y.t}/sibling/../taken", f"{y.t}/dirlink/sub"]:
                r = e.ask(**SMALL, **request(str(out)))
                y.check(f"{way} onto {out}"); assert not r["ok"], f"{way} onto {out}: {r}"
            for _ in range(2):  # made, then replaced
                r = e.ask(**SMALL, **request(str(y.t / "new.out")))
                assert r["ok"] and (y.t / "new.out").stat().st_size > 100, f"{way}: {r}"; y.check(way)
        (y.t / "new.d.json").mkdir(); (y.t / "new.d.json/x").write_text("mine")
        assert not e.ask(op="dump", out=str(y.t / "new.d"))["ok"] and (y.t / "new.d.json/x").read_text() == "mine"
        (y.t / "new-0001.png").mkdir()
        assert not e.ask(**SMALL, op="animate", out=str(y.t / "new-%04d.png"), to=2)["ok"] and (y.t / "new-0001.png").is_dir()
        e.close()


def test_failure_keeps_the_old_film():
    with scratch() as t:
        y = Yard(t); e = Live(); assert e.load(y.t, BALL)["ok"]
        film = y.t / "new.mp4"; film.write_text("old"); (y.t / "stream.jsonl").write_text("{}\n{}\nnonsense\n")
        assert not e.ask(**SMALL, op="animate", out=str(film), stream=str(y.t / "stream.jsonl"))["ok"]
        assert film.read_bytes() == b"old"; y.check("failed film")
        film.chmod(0o444)  # a file its owner protected
        assert not e.ask(**SMALL, op="animate", out=str(film), to=0)["ok"] and film.read_bytes() == b"old"
        e.close()


def test_directory_that_appears_late():
    """The target becomes a directory while the film is rendered: after every check, before the end."""
    with scratch() as t:
        y = Yard(t); e = Live(limit=60); assert e.load(y.t, BALL)["ok"]
        film = y.t / "new.mp4"; made = []

        def appear():
            time.sleep(.3)
            if not film.exists(): film.mkdir(); (film / "a.txt").write_text("mine"); made.append(1)
        w = threading.Thread(target=appear); w.start()
        r = e.ask(op="animate", out=str(film), to=200, w=320, h=180, spp=4, denoise=False); w.join()
        assert made, "the film took its place before it was finished"
        assert not r["ok"] and (film / "a.txt").read_text() == "mine", r
        y.check("late directory"); e.close()


def launch(*args, cwd=None, **env):
    return subprocess.run([LAUNCHER, *map(str, args)], capture_output=True, text=True, timeout=180, cwd=cwd, env={**os.environ, **env})


def test_launcher():
    for engine in ("live", "classic"):
        with scratch() as t:
            y = Yard(t); s = y.t / "s.cfx"; s.write_text(BALL)
            for suffix in (".mp4", ".png", ".ppm"):
                for o in [named(p, suffix) for p in (y.dir, y.t / "dirlink", y.t / "filelink")]:
                    y.before = y.look()
                    r = launch("render", s, "--engine", engine, *ARGS, "--out", o)
                    y.check(f"{engine} --out {o.name}"); assert r.returncode, f"{engine} --out {o.name}: {r.stderr[-300:]}"
                    o.rename(o.with_name(o.name[:-4]))
                y.before = y.look()
            for flag, suffix in (("--dump-frame", ".ppm"), ("--dump-frame", ".png"), ("--dump-linear", ".pfm")):
                o = named(y.dir, suffix); y.before = y.look()
                r = launch("render", s, "--engine", engine, *ARGS, "--out", y.t / "new.mp4", flag, 0, o)
                y.check(f"{engine} {flag} {o.name}"); assert r.returncode, f"{engine} {flag}: {r.stderr[-300:]}"
                o.rename(y.dir); y.before = y.look()
            (y.t / "new.link").symlink_to(y.sibling); y.before = y.look()
            for o in ("new.mp4", "new.png", "new.jpg", "new.ppm"):  # what must go on working, twice, and beside a link
                for _ in range(2):
                    r = launch("render", "s.cfx", "--engine", engine, *ARGS, "--out", o, "--dump-frame", 0, "new2.png", "--dump-linear", 0, "new2.pfm", cwd=y.t)
                    assert r.returncode == 0 and (y.t / o).stat().st_size > 100 and (y.t / "new2.png").stat().st_size > 100 and (y.t / "new2.pfm").stat().st_size > 100, r.stderr[-500:]
                y.check(f"{engine} {o}")
            r = launch("render", s, "--engine", engine, *ARGS, "--out", y.t / "new.link/new.png")
            assert r.returncode == 0 and (y.sibling / "new.png").stat().st_size > 100, r.stderr[-300:]


def test_preview():
    """`preview` fills in its own size, samples and grade before it renders: the same promises hold, for --out and
    for the name it takes when none is given."""
    with scratch() as t:
        y = Yard(t); (y.t / "s.cfx").write_text(BALL)
        def preview(*a): return launch("preview", y.t / "s.cfx", "--frames", "1", "--spp", "1", "--denoiser", "none", *a, cwd=y.t)
        for suffix in (".png", ".mp4"):
            for o in [named(p, suffix) for p in (y.dir, y.t / "dirlink", y.t / "filelink", y.t / "nowhere", y.t / "pipe")]:
                y.before = y.look(); r = preview("--out", o)
                y.check(f"preview --out {o.name}"); assert r.returncode and "cannot write" in r.stderr, f"preview --out {o.name}: {r.stderr[-300:]}"
                o.rename(o.with_name(o.name[:-4]))
            y.before = y.look()
        for o in ("new.png", "new.mp4"):  # made, then replaced
            for _ in range(2):
                r = preview("--strict", "--out", o)
                assert r.returncode == 0 and (y.t / o).stat().st_size > 1000, r.stderr[-500:]
            y.check(f"preview {o}")
        (y.t / "new.png").write_text("old"); (y.t / "s.cfx").write_text(BALL + "sphere c 0 0 0 r 1 mat nobody\n")
        assert preview("--out", y.t / "new.png").returncode and (y.t / "new.png").read_text() == "old"  # a scene at fault
        y.check("preview of a broken scene")


def test_audio_beside_a_film():
    """The film that gets the sound is private: `NAME.audio.tmp.mp4` beside it may be the user's."""
    with scratch() as t:
        y = Yard(t); d = y.t / "new-scene"; d.mkdir(); (y.t / "real.audio.tmp.mp4").write_text("mine"); y.before = y.look()
        body = shell("mux_audio", "cleanup", then="""made=(); trap cleanup EXIT; ffmpeg() { for o; do :; done; echo sound > "$o"; }; command() { echo ffmpeg; }
echo film > "$1/real.mp4"; echo /a.wav > "$1/new.list"; mux_audio "$1/real.mp4" "$1/new.list"; cat "$1/real.mp4"; rm "$1/real.mp4" """, args=[y.t])
        assert body.stdout == "sound\n", body; y.check("mux")


def test_session_and_mcp():
    with scratch() as t:
        y = Yard(t); s = y.t / "s.cfx"; s.write_text(BALL); taken = named(y.dir, ".png"); film = y.t / "film.mp4"; film.mkdir(); (film / "a").write_text("mine"); y.before = y.look()
        lines = [dict(id=i, op="render", scene=str(s), out=str(o), w=64, h=64, spp=1) for i, o in enumerate((taken, y.t / "new.png"))]
        r = subprocess.run([LAUNCHER, "session"], input="".join(json.dumps(x) + "\n" for x in lines + [dict(id=9, op="quit")]), capture_output=True, text=True, timeout=180)
        got = [json.loads(x) for x in r.stdout.splitlines() if x.startswith("{\"id\"")]
        y.check("session"); assert not got[0]["ok"] and got[1]["ok"] and got[1]["out"] == str(y.t / "new.png") and (y.t / "new.png").stat().st_size > 100, got

        def call(i, name, **a): return dict(jsonrpc="2.0", id=i, method="tools/call", params=dict(name=name, arguments=a))
        lines = [dict(jsonrpc="2.0", id=0, method="initialize", params=dict(protocolVersion="2025-06-18", capabilities={}, clientInfo=dict(name="t", version="1"))),
                 call(1, "live", requests=[dict(op="load", scene=str(s)), dict(op="animate", out=str(film), to=0, **SMALL)]),
                 call(2, "live", requests=[dict(op="load", scene=str(s)), dict(op="render", out=str(taken), **SMALL)]),
                 call(3, "live", requests=[dict(op="load", scene=str(s)), dict(op="animate", out=str(y.t / "new.mp4"), to=0, **SMALL)])]
        r = subprocess.run([LAUNCHER, "mcp"], input="".join(json.dumps(x) + "\n" for x in lines), capture_output=True, text=True, timeout=180)
        got = {x["id"]: x for x in map(json.loads, r.stdout.splitlines())}
        y.check("mcp"); assert [got[i]["result"]["isError"] for i in (1, 2, 3)] == [True, True, False], got
        assert (y.t / "new.mp4").stat().st_size > 100


def test_scaffolds_keep_a_source():
    with scratch() as t:
        y = Yard(t); d = y.t / "new"; (d / "src").mkdir(parents=True); (d / "src/main.clvr").write_text("mine")
        assert launch("init", d).returncode and (d / "src/main.clvr").read_text() == "mine"
        skill = y.t / "newskill"; skill.mkdir(); (skill / "SKILL.md").symlink_to(y.file)
        assert launch("install-skill", "--dir", skill).returncode; y.check("skill through a link")
        assert launch("install-skill", "--dir", y.t / "new2").returncode == 0 and (y.t / "new2/SKILL.md").is_file()


def test_plugin_fetch_stays_inside():
    class Quiet(http.server.BaseHTTPRequestHandler):
        def do_GET(self): self.send_response(200); self.end_headers(); self.wfile.write(b"payload")
        def log_message(self, *a): pass
    web = http.server.HTTPServer(("127.0.0.1", 0), Quiet); threading.Thread(target=web.serve_forever, daemon=True).start()
    with scratch() as t:
        y = Yard(t); home = y.t / "newplugin/clever.toml"; home.parent.mkdir()
        for path, good in (("../newowned", False), (str(y.t / "newowned"), False), ("newdata/w.bin", True)):
            home.write_text('[package]\nname = "probe"\n#: [cleverfx.plugin]\n#: name = "probe"\n#: version = "0.1.0"\n#: api = 1\n#: kind = ["sim"]\n#: doc = "d"\n#: gpu = []\n#: caps = []\n#:\n'
                            f'#: [[cleverfx.plugin.assets]]\n#: path = "{path}"\n#: url = "http://127.0.0.1:{web.server_port}/w"\n#: sha256 = "{hashlib.sha256(b"payload").hexdigest()}"\n#: size = 7\n')
            (home.parent / "newdata").mkdir(exist_ok=True); (home.parent / "newdata/w.bin.part").write_text("mine")
            r = launch("plugin", "fetch", home.parent)
            assert not (y.t / "newowned").exists(), f"{path}: written outside the plugin"
            assert (home.parent / "newdata/w.bin.part").read_text() == "mine", "removed a file of the user's"
            assert (r.returncode == 0) == good and (not good or (home.parent / "newdata/w.bin").read_bytes() == b"payload"), f"{path}: {r}"
        # a line break in the address or the name must not add a file of the manifest's choice, new or there already
        sha = hashlib.sha256(b"payload").hexdigest(); good = f"http://127.0.0.1:{web.server_port}/w"
        def manifest(name="probe", path="newdata/two.bin", url=good):
            home.write_text(f'[package]\nname = "probe"\n#: [cleverfx.plugin]\n#: name = "{name}"\n#: version = "0.1.0"\n#: api = 1\n#: kind = ["sim"]\n#: doc = "d"\n#: gpu = []\n#: caps = []\n#:\n'
                            f'#: [[cleverfx.plugin.assets]]\n#: path = "{path}"\n#: url = "{url}"\n#: sha256 = "{sha}"\n#: size = 7\n')
        for owned in (y.t / "newowned", y.file):
            row = f"\\nfetch\\tprobe\\tx\\t{owned}\\t{good}\\t{sha}\\t7"
            for bad in (dict(url=f"{good}\\t{sha}\\t7{row}"), dict(name=f"probe\\tw\\t{owned}\\t{good}\\t{sha}\\t7{row}")):
                manifest(**bad); r = launch("plugin", "fetch", home.parent)
                y.check(f"fetch plan with {bad}"); assert not (y.t / "newowned").exists() and r.returncode, r
        manifest(url=(y.t / "newlocal").as_uri()); (y.t / "newlocal").write_bytes(b"payload")
        r = launch("plugin", "fetch", home.parent); assert r.returncode and not (home.parent / "newdata/two.bin").exists(), f"read a local file: {r}"
        # a file of the plugin that is not the pinned one stays, unless the user says otherwise; a link is never followed
        two = home.parent / "newdata/two.bin"; two.write_text("mine"); manifest()
        r = launch("plugin", "fetch", home.parent); assert r.returncode and two.read_text() == "mine", r
        r = launch("plugin", "fetch", home.parent, "--force"); assert r.returncode == 0 and two.read_bytes() == b"payload", r
        (home.parent / "way").symlink_to(y.sibling); manifest(path="way/w.bin")
        for force in ([], ["--force"]): r = launch("plugin", "fetch", home.parent, *force); y.check("fetch through a link"); assert r.returncode, r
        # the plugin of a scene
        manifest(); two.unlink(); scene = y.t / "newscene"; (scene / "src").mkdir(parents=True); (scene / "src/main.clvr").write_text("")
        (scene / "clever.toml").write_text('[package]\nname = "s"\n\n[deps]\nprobe = { path = "../newplugin" }\n')
        for target in (scene, scene / "src/main.clvr"):
            r = launch("plugin", "fetch", target); assert r.returncode == 0 and two.read_bytes() == b"payload", r; two.unlink()
        # the launcher checks for itself, whatever plan it is given
        for case, (d, path, address) in dict(folder=(y.dir, "newfile", good), up=(home.parent, "../newowned", good), root=(home.parent, str(y.t / "newowned"), good),
                                             link=(home.parent, "way/newfile", good), file=(home.parent, "newdata/three", (y.t / "newlocal").as_uri()),
                                             line=(home.parent, "newdata/a\nb", good)).items():
            plan = y.t / "newplan"; plan.write_bytes(b"".join(x.encode() + b"\0" for x in ("fetch", "probe", str(d), path, address, sha, "7")))
            r = shell("cleanup", "die", "draft", "place_drafts", "physical", "package_closure", "fetch_assets", args=[plan, home.parent, CLI],
                      then='made=(); draft_from=(); draft_to=(); PLAN=$1 CLI=$3\nrun_cli() { case "$*" in *fetch-plan*) cat "$PLAN" ;; *) CLEVER_ROOT=/ "$CLI" "$@" ;; esac; }\nfetch_assets "$2" --force')
            y.check(f"plan with {case}"); assert r.returncode and not (y.t / "newowned").exists() and not (home.parent / "newdata/three").exists(), (case, r)
        y.check("fetch plan")
    web.shutdown()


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


def test_simulation_names():
    """`#@cleverfx-sim PLUGIN ID` comes from a stranger's file and becomes part of a path."""
    with scratch() as t:
        y = Yard(t); root = y.t / "newroot"; (root / "plugins/p").mkdir(parents=True); (root / "plugins/p/cleverfx-plugin.toml").write_text('id = "x"\nbaker = "bake"\n')
        bake = root / "plugins/p/bake"; bake.write_text("#!/bin/sh\n"); bake.chmod(0o755); work = y.t / "newwork"; work.mkdir()
        (work / "scene.cfx").write_text('#@cleverfx-sim x"|a/../../../../sibling/owned|" id {}\n')
        shell("bake_sims", then='ROOT=$1; bake_sims "$2"', args=[root, work])
        y.check("simulation name")


main(globals())
