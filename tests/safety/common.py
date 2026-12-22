"""Safety tests: hostile files and requests must get an error reply, never a crash, a hang or lost files.
Everything happens in a fresh temporary directory. Needs out/cleverfx-live, out/cleverfx-cli and the kernels.
CFX_LIVE and CFX_CLI name other binaries, CFX_LAUNCHER_UNDER_TEST another launcher in the repo's root, to see a test
fail on an older build."""
import json, os, re, select, subprocess, sys, tempfile, time
from pathlib import Path
ROOT = Path(__file__).resolve().parents[2]
LIVE = os.environ.get("CFX_LIVE", str(ROOT / "out/cleverfx-live"))
CLI = os.environ.get("CFX_CLI", str(ROOT / "out/cleverfx-cli"))
LAUNCHER = os.environ.get("CFX_LAUNCHER_UNDER_TEST", str(ROOT / "cleverfx"))
KERNELS = os.environ.get("CFXR_SHADERS", str(ROOT / "out/build/live"))
HEAD = "camera pos 0 -4 1 target 0 0 0 lens 50\nsky zenith 1 1 1 nadir 1 1 1\nmaterial m1 plastic col 0.5 0.3 0.2 rough 0.3\n"
BALL = HEAD + "sphere c 0 0 0 r 1 mat m1\n"


class Dead(Exception):
    pass


class Live:
    """A warm renderer: one request, one reply. Raises Dead when it crashes or takes longer than `limit` seconds."""
    def __init__(self, cwd=None, limit=20, **env):
        self.limit = limit
        self.err = tempfile.TemporaryFile()
        self.p = subprocess.Popen([LIVE, "--serve"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.err, cwd=cwd, bufsize=0,
                                  env={**os.environ, "CLEVER_ROOT": "/", "CFXR_SHADERS": KERNELS, "CFX_PRIVATE_LINKS": "1", **env})
        self.rest = b""

    def raw(self, line, limit=None):
        end = time.time() + (limit or self.limit)
        try:
            self.p.stdin.write(line + b"\n")
        except BrokenPipeError:
            raise Dead(self.why())
        while b"\n" not in self.rest:
            if not select.select([self.p.stdout], [], [], max(0, end - time.time()))[0]:
                self.p.kill(); self.p.wait()
                raise Dead(f"no answer in {limit or self.limit} s")
            more = os.read(self.p.stdout.fileno(), 1 << 20)
            if not more:
                raise Dead(self.why())
            self.rest += more
        line, self.rest = self.rest.split(b"\n", 1)
        return json.loads(line)

    def why(self):
        code = self.p.wait(); self.err.seek(0)
        return f"exit {code}: {self.err.read()[-300:].decode(errors='replace')}"

    def ask(self, limit=None, **request):
        return self.raw(json.dumps(request).encode(), limit)

    def load(self, folder, text, name="s.cfx", limit=None):
        path = Path(folder) / name
        path.write_bytes(text if isinstance(text, bytes) else text.encode())
        return self.ask(op="load", scene=str(path), limit=limit)

    def close(self):
        if self.p.poll() is None:
            self.p.stdin.close()
            try: self.p.wait(10)
            except subprocess.TimeoutExpired: self.p.kill(); self.p.wait()


def shell(*functions, then, args, **env):
    """Runs these functions of the launcher (those it has) and then a script."""
    found = [re.search(rf"^{f}\(\) \{{([^\n]*\}}$|.*?^\}}$)", Path(LAUNCHER).read_text(), re.M | re.S) for f in functions]
    return subprocess.run(["bash", "-c", "\n".join(m[0] if m else f"{f}() {{ :; }}" for m, f in zip(found, functions)) + "\n" + then, "_", *map(str, args)], capture_output=True, text=True, env={**os.environ, **env})


def scratch():
    return tempfile.TemporaryDirectory(prefix="cfx-safety-")


def main(names):
    """Runs the functions called test_* of a module, or those named on the command line."""
    wanted = sys.argv[1:]
    failed = 0
    for name, fn in list(names.items()):
        if name.startswith("test_") and (not wanted or name in wanted):
            start = time.time()
            try:
                fn(); print(f"ok    {name} ({time.time() - start:.1f} s)", flush=True)
            except Exception as e:
                failed += 1; print(f"FAIL  {name}: {type(e).__name__} {str(e)[:400]}", flush=True)
    sys.exit(1 if failed else 0)
