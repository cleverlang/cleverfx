#!/usr/bin/env python3
"""`cleverfx export` cleans up after itself, and only what it can prove to be its own, whole and idle."""
from common import *
NAMES = [f"{i:040x}" for i in range(1, 20)]


class Exports:
    """The exports of one scene; the last one made is the newest."""
    def __init__(self, t):
        self.t = Path(t).resolve(); self.base = self.t / "base"; self.base.mkdir(); self.age = 100

    def make(self, name, at=None, minutes=None, text=BALL):
        d = (at or self.base) / name; (d / "geometry").mkdir(parents=True)
        (d / "scene.cfx").write_text(text); (d / "geometry/m.obj").write_text("v 0 0 0\n"); (d / "ready").touch()
        r = shell("export_listing", then='export_listing "$1" > "$1/.cleverfx-export"', args=[d]); assert r.returncode == 0 and (d / ".cleverfx-export").stat().st_size, r
        self.age -= 1; self.touch(d, minutes or 100 + self.age); return d

    def touch(self, d, minutes):
        then = time.time() - 60 * minutes; os.utime(d / ".cleverfx-export", (then, then))

    def prune(self, newest, base=None, **env):
        r = shell("export_listing", "prune_exports", then='set -euo pipefail; prune_exports "$1" "$2"', args=[base or self.base, newest], **env)
        assert r.returncode == 0 and r.stdout == "", r
        return {p.name for p in self.base.iterdir()}


def test_old_exports_go_and_the_rest_stays():
    with scratch() as t:
        x = Exports(t); old = [x.make(n) for n in NAMES[:4]]; stay = {}
        d = x.make(NAMES[4]); (d / "film.mp4").write_text("mine"); stay["a film that the user put in it"] = d
        d = x.make(NAMES[5]); (d / "scene.cfx").write_text(BALL + "# mine\n"); stay["changed by the user"] = d
        d = x.make(NAMES[6]); (d / ".cleverfx-export").unlink(); stay["no marker"] = d
        d = x.make(NAMES[7]); (d / ".cleverfx-export").write_text(""); stay["an empty marker"] = d; x.touch(d, 150)
        d = x.make(NAMES[8]); (d / ".cleverfx-export").rename(x.t / "marker"); (d / ".cleverfx-export").symlink_to(x.t / "marker"); stay["a marker that is a link"] = d
        then = time.time() - 9000; os.utime(d / ".cleverfx-export", (then, then), follow_symlinks=False); os.utime(x.t / "marker", (then, then))
        away = x.make(NAMES[9], at=x.t / "away"); (x.base / NAMES[9]).symlink_to(away); stay["a link to an export"] = x.base / NAMES[9]
        stay["a name of the user's"] = x.make("my-pictures")
        d = x.base / NAMES[10]; d.mkdir(); (d / "a.txt").write_text("mine"); stay["a user's folder"] = d
        (x.base / "notes.txt").write_text("mine"); stay["a file"] = x.base / "notes.txt"
        stay["used in the last hour"] = x.make(NAMES[11], minutes=30)
        new = [x.make(n) for n in NAMES[12:15]]; x.touch(new[-1], 0)
        for n, d in enumerate(new[:-1]): x.touch(d, 20 - n)
        sims = x.t / "sims"; sims.mkdir(); (sims / "body").write_text("mine")  # an export links to simulations
        (old[0] / ".cleverfx-export").unlink(); (old[0] / "@sim").symlink_to(sims)
        shell("export_listing", then='export_listing "$1" > "$1/.cleverfx-export"', args=[old[0]]); x.touch(old[0], 500)
        before = {k: sorted(p.name for p in v.iterdir()) if v.is_dir() else v.read_text() for k, v in stay.items()}
        left = x.prune(new[-1])
        for d in old: assert d.name not in left and f"old.{d.name}" not in left, f"{d.name} is still there"
        for k, v in stay.items(): assert os.path.lexists(v) and before[k] == (sorted(p.name for p in v.iterdir()) if v.is_dir() else v.read_text()), f"removed: {k}"
        assert left == {v.name for v in stay.values()} | {d.name for d in new}, left
        assert (away / "scene.cfx").is_file() and (sims / "body").read_text() == "mine"


def test_the_three_newest_stay_however_old():
    with scratch() as t:
        x = Exports(t); all = [x.make(n) for n in NAMES[:5]]
        assert x.prune(all[-1]) == {d.name for d in all[2:]}


def test_what_is_in_use_or_unknown_stays():
    with scratch() as t:
        x = Exports(t); used = x.make(NAMES[0]); idle = x.make(NAMES[1]); new = [x.make(n) for n in NAMES[2:5]]
        e = Live(); assert e.ask(op="load", scene=str(used / "scene.cfx"))["ok"]
        (x.t / "bin").mkdir(); fake = x.t / "bin/lsof"; fake.write_text("#!/bin/sh\nexit 1\n"); fake.chmod(0o755)
        assert len(x.prune(new[-1], PATH=f"{x.t}/bin:{os.environ['PATH']}")) == 5, "deleted without knowing whether it is in use"
        (x.t / "link").symlink_to(x.base); assert len(x.prune(new[-1], base=x.t / "link")) == 5, "went through a link"
        left = x.prune(new[-1]); assert used.name in left and idle.name not in left, left
        assert e.ask(op="reset")["ok"]
        e.load(x.t, BALL); left = x.prune(new[-1]); assert used.name not in left and len(left) == 3, f"another scene is loaded: {left}"
        e.close()


main(globals())
