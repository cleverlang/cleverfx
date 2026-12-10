#!/usr/bin/env python3
"""cleverfx viewport diff-writer: turn a viewport edit into the smallest verified source edit.

    move_object(scene, "sphere#0", (0.25, 0, 0))    translate one object
    set_camera(scene, pos, target)                  write an orbited view back

Both rewrite only numeric literals of one straight-line constructor call in the scene's `.clvr`
(or append one `c = v3(..)` / `pos = v3(..)` argument when the object sits at its default) and
return a unified diff. Nothing is assumed about which call made which object:

  1. the source is lexed (comments, strings, brackets) and every `box(Box(..))`, `sphere(..)`,
     `cyl(..)`, `rbox(..)`, `torus(..)`, `mesh(Mesh(..))`, `triMesh(..)` call is recorded with
     its chain of enclosing blocks;
  2. a call is a candidate only when it sits directly in the `runScene` body (optionally under
     `withMat(..)` or `at(<literal v3>)`), its position is absent or an all-literal `v3(..)`,
     and that literal position (plus the literal `at` offsets) equals the object's position in
     the compiled IR. Loops, `animate`, conditionals, helper functions, non-literal `at` and
     computed positions are refused by structure, never tried;
  3. each candidate edit is applied to a temporary copy of the package, compiled, and the IR is
     diffed against a baseline compiled from the same bytes: exactly one IR line may differ, it
     must be the target's, its position fields must move by the delta within 1e-4 and every
     other field, embedded mesh and stream frame must be unchanged;
  4. only then is the source replaced atomically, and only if it still holds the bytes read.

CLI:  python3 viewport/diffwriter.py SCENE move sphere#0 0.25 0 0 [--dry-run]
      python3 viewport/diffwriter.py SCENE camera PX PY PZ TX TY TZ [--dry-run]
"""

from decimal import Decimal, ROUND_HALF_EVEN
import difflib
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import ask as ask_mod  # noqa: E402
from lint import fields as ir_fields  # noqa: E402
from mesh_assets import split_assets  # noqa: E402
from scene_input import asset_directory, read_scene  # noqa: E402
from session import fingerprint  # noqa: E402

TOL = 1e-4          # verification tolerance on a moved coordinate
MATCH_TOL = 2.5e-5  # literal position vs the IR's toFixed(5) position
Q5 = Decimal("0.00001")
MAX_TRIALS = 6

# constructor -> (IR kind, record type or None for direct arguments, position fields with their
# defaults, positional index of the field for direct-argument constructors)
CTORS = {
    "box": ("box", "Box", {"c": (0, 0, 0)}, None),
    "rbox": ("rbox", "RBox", {"c": (0, 0, 0)}, None),
    "sphere": ("sphere", "Sphere", {"c": (0, 0, 0)}, None),
    "torus": ("torus", "Torus", {"c": (0, 0, 0)}, None),
    "cyl": ("cyl", "Cyl", {"a": (0, 0, 0), "b": (0, 0, 1)}, None),
    "mesh": ("mesh", "Mesh", {"pos": (0, 0, 0)}, None),
    "triMesh": ("mesh", None, {"pos": (0, 0, 0)}, 2),
}
# IR position fields that carry an object's translation, per IR kind
IR_MOVE = {"box": ("lo", "hi"), "rbox": ("c",), "sphere": ("c",), "torus": ("c",), "cyl": ("a", "b"),
           "mesh": ("pos",)}
# builders whose output this tool does not edit, by the IR kind they emit (for refusal messages)
OTHER_BUILDERS = {
    "box": "floor(), darkStudioFloor() or a preset",
    "rbox": "hollowBox(), reededWall() or a preset",
    "mesh": "sweep(), metaballs(), text3d(), character() or take()",
    "rect": "softbox() or rectLight()",
}
LOOPS = {"repeat": "a repeat(..) loop", "for": "a for loop", "while": "a while loop", "loop": "a loop"}
CONDITIONALS = {"if", "else", "when", "match", "try", "catch"}


class Refusal(Exception):
    """The edit was not made. `unverified` means it could not be checked (for example the scene
    does not compile right now), as opposed to being structurally or factually wrong."""

    def __init__(self, reason, detail=None, unverified=False):
        super().__init__(reason)
        self.reason, self.detail, self.unverified = reason, detail or [], unverified

    def as_dict(self):
        return {"ok": False, "refused": True, "unverified": self.unverified, "reason": self.reason,
                "detail": self.detail}


# ------------------------------------------------------------------ lexer

TOKEN = re.compile(r"""
    (?P<ws>\s+)
  | (?P<lc>//[^\n]*)
  | (?P<bc>/\*.*?\*/)
  | (?P<str>b?"(?:[^"\\\n]|\\.)*")
  | (?P<chr>b?'(?:[^'\\\n]|\\.)')
  | (?P<num>\d[\w]*(?:\.\d[\w]*)?)
  | (?P<id>[A-Za-z_]\w*)
  | (?P<op>==|!=|<=|>=|->|=>|\?:|!!|&&|\|\||.)
""", re.S | re.X)
PLAIN = re.compile(r"(\d+)(?:\.(\d+))?(f32)?\Z")
OPEN, CLOSE = {"(": ")", "[": "]", "{": "}"}, {")", "]", "}"}


class Tok:
    __slots__ = ("kind", "text", "start", "end", "mate")

    def __init__(self, kind, text, start, end):
        self.kind, self.text, self.start, self.end, self.mate = kind, text, start, end, None


def lex(text):
    toks, pos = [], 0
    while pos < len(text):
        m = TOKEN.match(text, pos)
        kind = m.lastgroup
        if kind not in ("ws", "lc", "bc"):
            toks.append(Tok("str" if kind == "chr" else kind, m.group(), m.start(), m.end()))
        pos = m.end()
    stack = []
    for i, t in enumerate(toks):
        if t.kind != "op":
            continue
        if t.text in OPEN:
            stack.append(i)
        elif t.text in CLOSE:
            if not stack or OPEN[toks[stack[-1]].text] != t.text:
                raise Refusal("the source has unbalanced brackets", unverified=True)
            j = stack.pop()
            toks[j].mate, t.mate = i, j
    if stack:
        raise Refusal("the source has unbalanced brackets", unverified=True)
    return toks


def line_of(text, offset):
    return text.count("\n", 0, offset) + 1


def is_op(tok, text):
    return tok.kind == "op" and tok.text == text


# ------------------------------------------------------------------ source structure

def classify_block(toks, i):
    """Describe the block opened by the `{` at token i from the tokens that lead up to it."""
    # Statements have no terminator, so gather everything back to the enclosing bracket or the
    # previous block (bracketed groups are skipped) and reason from the nearest `fun` onwards.
    j, words = i - 1, []
    while j >= 0:
        t = toks[j]
        if t.kind == "op" and t.text in (")", "]"):
            j = t.mate - 1
            continue
        if t.kind == "op" and t.text in ("{", "}", ";", "(", "[", ","):
            break
        words.append(t)
        j -= 1
    words.reverse()
    prev = toks[i - 1] if i else None
    in_fun = None
    funs = [n for n, t in enumerate(words) if t.kind == "id" and t.text == "fun"]
    if funs:
        tail = words[funs[-1] + 1:]
        name = ""
        for t in tail:
            if t.kind == "id" or is_op(t, "."):
                name += t.text
            else:
                break
        if not any(is_op(t, "=") for t in tail):
            return {"type": "fun", "name": name}
        in_fun = name  # expression-bodied: `fun f(..) = call { .. }`
    if prev is not None and is_op(prev, ")"):
        callee = toks[prev.mate - 1] if prev.mate else None
        if callee is not None and callee.kind == "id":
            return {"type": "call", "name": callee.text, "args": (prev.mate, i - 1), "in_fun": in_fun}
    if prev is not None and prev.text in CONDITIONALS:
        return {"type": "call", "name": prev.text, "args": None, "in_fun": in_fun}
    return {"type": "other", "name": prev.text if prev is not None else "?", "in_fun": in_fun}


def split_args(toks, lo, hi):
    """Top-level comma-separated arguments between the parentheses at token indices lo and hi."""
    args, start, k = [], lo + 1, lo + 1
    while k < hi:
        t = toks[k]
        if t.kind == "op" and t.text in OPEN:
            k = t.mate + 1
            continue
        if is_op(t, ","):
            args.append((start, k))
            start = k + 1
        k += 1
    if start < hi:
        args.append((start, hi))
    out = []
    for a, b in args:
        if b - a >= 2 and toks[a].kind == "id" and is_op(toks[a + 1], "="):
            out.append({"name": toks[a].text, "span": (a + 2, b)})
        else:
            out.append({"name": None, "span": (a, b)})
    return out


def vec_literal(toks, a, b):
    """Components of an all-literal `v3(x, y, z)` / `Vec3(x, y, z)` spanning tokens [a, b), else None."""
    if b - a < 8 or toks[a].kind != "id" or toks[a].text not in ("v3", "Vec3"):
        return None
    if not is_op(toks[a + 1], "(") or toks[a + 1].mate != b - 1:
        return None
    comps = []
    for arg in split_args(toks, a + 1, b - 1):
        s, e = arg["span"]
        if arg["name"] is not None:
            return None
        neg = e - s == 2 and is_op(toks[s], "-")
        if not (e - s == 1 or neg):
            return None
        num = toks[e - 1]
        m = PLAIN.match(num.text) if num.kind == "num" else None
        if not m or (m.group(2) is None and m.group(3) is None):
            return None
        value = Decimal(m.group(1) + ("." + m.group(2) if m.group(2) else ""))
        comps.append({"start": toks[s].start, "end": num.end, "value": -value if neg else value,
                      "decimals": len(m.group(2) or ""), "dot": m.group(2) is not None,
                      "suffix": m.group(3) or "", "digits": m.group(2) or ""})
    return comps if len(comps) == 3 else None


def snippet(text, toks, a, b, limit=60):
    s = " ".join(text[toks[a].start:toks[b - 1].end].split()) if b > a else ""
    return s if len(s) <= limit else s[:limit - 3] + "..."


def analyse(text, wanted):
    """Every call of a constructor in `wanted` with its scope chain, literal fields and refusals."""
    toks = lex(text)
    sites, blocks = [], []
    for i, t in enumerate(toks):
        if is_op(t, "{"):
            blocks.append((i, classify_block(toks, i)))
            continue
        if is_op(t, "}"):
            blocks.pop()
            continue
        if not (t.kind == "id" and t.text in wanted and i + 1 < len(toks) and is_op(toks[i + 1], "(")):
            continue
        if i and toks[i - 1].kind == "id" and toks[i - 1].text == "fun":
            continue  # a definition, not a call
        if i >= 3 and is_op(toks[i - 1], ".") and toks[i - 3].kind == "id" and toks[i - 3].text == "fun":
            continue
        ctor = t.text
        _, record, pos_fields, positional = wanted[ctor]
        site = {"ctor": ctor, "line": line_of(text, t.start), "refusals": [], "fields": {}, "origin": [Decimal(0)] * 3,
                "predictable": True, "insert": None, "call": snippet(text, toks, i, toks[i + 1].mate + 1, 72)}
        # ---- scope chain, innermost first
        inside_scene = False
        for open_index, block in reversed(blocks):
            where = f"line {line_of(text, toks[open_index].start)}"
            if block.get("in_fun") and not inside_scene:
                site["refusals"].append(f"is inside helper function `{block['in_fun']}`")
            if block["type"] == "fun":
                if not inside_scene:
                    site["refusals"].append(f"is inside helper function `{block['name']}` ({where}), not directly in "
                                            "the runScene body")
                break
            if inside_scene:
                continue
            name = block["name"]
            if block["type"] == "call" and name == "runScene":
                inside_scene = True
            elif block["type"] == "call" and name == "withMat":
                pass
            elif block["type"] == "call" and name == "at":
                lo, hi = block["args"]
                args = split_args(toks, lo, hi)
                offset = vec_literal(toks, *args[0]["span"]) if len(args) == 1 else None
                if offset is None:
                    site["refusals"].append(f"is inside at({snippet(text, toks, lo + 1, hi, 40)}) ({where}) whose offset "
                                            "is not a literal v3(..)")
                    site["predictable"] = False
                else:
                    site["origin"] = [o + c["value"] for o, c in zip(site["origin"], offset)]
            elif block["type"] == "call" and name in LOOPS:
                site["refusals"].append(f"is inside {LOOPS[name]} ({where})")
            elif block["type"] == "call" and name == "animate":
                site["refusals"].append(f"is inside animate(..) per-frame code ({where})")
            elif block["type"] == "call" and name in CONDITIONALS:
                site["refusals"].append(f"is inside a conditional `{name}` block ({where})")
            else:
                site["refusals"].append(f"is inside a `{name} {{ .. }}` block ({where}) that is not a plain scene scope")
        else:
            if not inside_scene:
                site["refusals"].append("is outside any function body")
        # ---- arguments
        lo, hi = i + 1, toks[i + 1].mate
        if record is not None:
            inner = toks[lo + 1] if lo + 1 < hi else None
            if not (inner is not None and inner.kind == "id" and inner.text == record and is_op(toks[lo + 2], "(")
                    and toks[lo + 2].mate == hi - 1):
                site["refusals"].append(f"takes `{snippet(text, toks, lo + 1, hi, 40)}`, not an inline "
                                        f"`{record}(..)` record")
                site["predictable"] = False
                sites.append(site)
                continue
            lo, hi = lo + 2, hi - 1
        args = split_args(toks, lo, hi)
        if record is not None and any(a["name"] is None for a in args):
            site["refusals"].append(f"uses positional `{record}(..)` fields")
            site["predictable"] = False
        for field, default in pos_fields.items():
            found = [a for a in args if a["name"] == field]
            if not found and positional is not None and len(args) > positional and \
                    all(a["name"] is None for a in args[:positional + 1]):
                found = [args[positional]]
            if not found:
                site["fields"][field] = {"literal": None, "default": [Decimal(d) for d in default]}
                continue
            s, e = found[0]["span"]
            literal = vec_literal(toks, s, e)
            if literal is None:
                site["refusals"].append(f"has a computed position `{field} = {snippet(text, toks, s, e, 48)}` "
                                        "(not a literal v3(..))")
                site["predictable"] = False
            else:
                site["fields"][field] = {"literal": literal}
        last = toks[hi - 1]
        site["insert"] = {"at": last.end, "lead": "" if hi - 1 == lo else (" " if is_op(last, ",") else ", ")}
        sites.append(site)
    return sites


def predicted(site, field):
    f = site["fields"].get(field)
    if f is None:
        return None
    base = [c["value"] for c in f["literal"]] if f["literal"] is not None else f["default"]
    return [float(o + b) for o, b in zip(site["origin"], base)]


# ------------------------------------------------------------------ literals

def f32(x):
    return struct.unpack("<f", struct.pack("<f", float(x)))[0]


def format_literal(value, comp=None, suffix="f32"):
    """The shortest decimal (at most 5 places) that is the same F32 as `value` rounded to 5 places,
    in the style of the literal it replaces: its suffix, at least one decimal when it had a point,
    and its padding when it was zero-padded (`2.60f32` stays two places)."""
    value = Decimal(value).quantize(Q5, rounding=ROUND_HALF_EVEN)
    if value == 0:
        value = Decimal(0).quantize(Q5)
    least = 1
    if comp is not None:
        suffix = comp["suffix"]
        least = 1 if comp["dot"] else 0
        if comp["decimals"] > 1 and comp["digits"].endswith("0"):
            least = comp["decimals"]
    want = f32(value)
    for places in range(least, 6):
        short = value.quantize(Decimal(1).scaleb(-places), rounding=ROUND_HALF_EVEN)
        if f32(short) == want:
            value = short
            break
    return f"{value:f}{suffix}"


def quantize_delta(delta):
    try:
        d = [Decimal(repr(float(x))).quantize(Q5, rounding=ROUND_HALF_EVEN) for x in delta]
    except (ArithmeticError, ValueError, TypeError):
        raise Refusal("the translation must be three finite numbers")
    if len(d) != 3:
        raise Refusal("the translation must be three numbers")
    return d


def vec_edits(literal, new_values):
    """Edits for the components of a literal vector whose value must change."""
    edits = []
    for comp, new in zip(literal, new_values):
        new = Decimal(new).quantize(Q5, rounding=ROUND_HALF_EVEN)
        if new != comp["value"].quantize(Q5, rounding=ROUND_HALF_EVEN):
            edits.append((comp["start"], comp["end"], format_literal(new, comp)))
    return edits


def new_vector(values, suffix):
    return "v3(" + ", ".join(format_literal(v, None, suffix) for v in values) + ")"


def apply_edits(text, edits):
    for start, end, replacement in sorted(edits, reverse=True):
        text = text[:start] + replacement + text[end:]
    return text


def unified(old, new, path):
    try:
        name = str(Path(path).resolve().relative_to(Path.cwd()))
    except ValueError:
        name = str(path)
    return "".join(difflib.unified_diff(old.splitlines(keepends=True), new.splitlines(keepends=True),
                                        f"a/{name}", f"b/{name}", n=2))


# ------------------------------------------------------------------ compile + IR

def source_file(scene):
    scene = Path(scene).resolve()
    path = scene / "src/main.clvr" if scene.is_dir() else scene
    if path.suffix != ".clvr":
        raise Refusal(f"{path.name} is scene IR, not CleverLang source; there is nothing to write back to")
    if not path.is_file():
        raise Refusal(f"no such scene source: {path}")
    return path


def compile_text(path, text):
    """Compile `text` as if it were the contents of `path`, without touching `path`.
    Returns (ir, stream)."""
    package = path.parent.parent
    is_main = path.name == "main.clvr" and path.parent.name == "src" and (package / "clever.toml").is_file()
    with tempfile.TemporaryDirectory(prefix="cfx-diffwriter-") as scratch:
        scratch = Path(scratch)
        if is_main:
            copy = scratch / package.name
            for src in (package / "src").rglob("*.clvr"):
                dest = copy / src.relative_to(package)
                dest.parent.mkdir(parents=True, exist_ok=True)
                if src != path:
                    shutil.copyfile(src, dest)
            # relative dependency paths must keep pointing at the same packages
            toml = (package / "clever.toml").read_text(encoding="utf-8")
            toml = re.sub(r'(\bpath\s*=\s*)"((?:[^"\\]|\\.)*)"',
                          lambda m: m.group(1) + json.dumps(str((package / m.group(2)).resolve())), toml)
            (copy / "clever.toml").write_text(toml, encoding="utf-8")
            target = copy / "src/main.clvr"
        else:
            target = scratch / path.name
        target.write_bytes(text.encode("utf-8"))
        try:
            return read_scene(target)
        except subprocess.CalledProcessError as error:
            raise Refusal("could not verify: the scene does not compile right now "
                          f"(compiler exit {error.returncode})", unverified=True)
        except (OSError, ValueError, subprocess.SubprocessError) as error:
            raise Refusal(f"could not verify: {error}", unverified=True)


BASELINES = {}  # (source fingerprint, sha1 of the text) -> (ir, stream), the newest few


def baseline_key(scene, text):
    """Identifies what `text` compiles to: every source that can change the IR, by size and mtime."""
    return fingerprint(scene), hashlib.sha1(text.encode("utf-8")).hexdigest()


def compile_baseline(scene, path, text):
    """The IR of the source as it is on disk, reused while nothing that feeds it has changed."""
    key = baseline_key(scene, text)
    if key not in BASELINES:
        result = compile_text(path, text)
        remember(key, result)
    return BASELINES[key]


def remember(key, result):
    BASELINES[key] = result
    for old in list(BASELINES)[:-4]:
        del BASELINES[old]


class Ir:
    """Compiled IR with embedded meshes split off, objects indexed as `ask` and `pick` name them."""

    def __init__(self, ir, stream, asset_dir):
        self.raw, self.stream = ir, stream
        self.text, self.assets = split_assets(ir)
        self.lines = self.text.splitlines()
        self.scene = ask_mod.Scene(ir, asset_dir)

    def fields(self, line_number):
        tokens = shlex.split(self.lines[line_number - 1], comments=True)
        return tokens[0], ir_fields(tokens[0], tokens[1:])

    def find(self, object_id):
        try:
            found = self.scene.select(object_id)
        except ValueError as error:
            raise Refusal(str(error))
        if len(found) != 1:
            raise Refusal(f"{object_id!r} names {len(found)} objects; name one object as kind#n")
        return found[0]


def close(a, b, tol):
    return len(a) == len(b) and all(abs(x - y) <= tol for x, y in zip(a, b))


def same(a, b):
    if isinstance(a, tuple) and isinstance(b, tuple):
        return close(a, b, 0.0)
    return a == b


def changed_lines(before, after):
    if len(before.lines) != len(after.lines):
        return None, f"the IR went from {len(before.lines)} to {len(after.lines)} lines"
    return [n for n, (x, y) in enumerate(zip(before.lines, after.lines), 1) if x != y], None


def verify_move(before, after, target, delta):
    """None when `after` is `before` with exactly `target` translated by `delta`; else the reason."""
    changed, problem = changed_lines(before, after)
    if problem:
        return problem
    if before.stream != after.stream:
        return "the animation stream changed"
    if before.assets != after.assets:
        return "embedded mesh geometry changed"
    if changed != [target.line]:
        others = [o.describe()["id"] for o in before.scene.objects if o.line in changed and o.line != target.line]
        if target.line not in changed:
            return "the object did not move" + (f"; {', '.join(others[:4])} changed instead" if others else "")
        return ("other IR lines changed too: " +
                (", ".join(others[:4]) if others else f"lines {[n for n in changed if n != target.line][:4]}"))
    kind, fb = before.fields(target.line)
    kind_after, fa = after.fields(target.line)
    if kind != kind_after or fb.keys() != fa.keys():
        return "the object's IR fields changed"
    for key in fb:
        if key in IR_MOVE[kind]:
            if not close([y - x for x, y in zip(fb[key], fa[key])], delta, TOL):
                return (f"`{key}` moved by {[round(y - x, 5) for x, y in zip(fb[key], fa[key])]}, "
                        f"not by {delta}")
        elif not same(fb[key], fa[key]):
            return f"`{key}` changed"
    return None


def verify_camera(before, after, pos, target):
    changed, problem = changed_lines(before, after)
    if problem:
        return problem
    if before.stream != after.stream:
        return "the animation stream changed"
    if before.assets != after.assets:
        return "embedded mesh geometry changed"
    cams = [n for n, line in enumerate(before.lines, 1) if line.split(None, 1)[:1] == ["camera"]]
    if not cams:
        return "the IR has no camera line"
    if not changed:
        return "the IR camera did not change"
    if changed != [cams[-1]]:
        return ("an earlier camera(..) call changed, which a later one overrides" if set(changed) <= set(cams)
                else "IR lines other than the camera changed")
    _, fb = before.fields(cams[-1])
    _, fa = after.fields(cams[-1])
    if fb.keys() != fa.keys():
        return "the camera's IR fields changed"
    for key in fb:
        if key == "pos" and not close(fa[key], pos, TOL):
            return f"camera pos is {list(fa[key])}, not {list(pos)}"
        if key == "target" and not close(fa[key], target, TOL):
            return f"camera target is {list(fa[key])}, not {list(target)}"
        if key == "focus":
            # an unauthored focus is emitted as the target, so it may follow it
            if not (same(fb[key], fa[key]) or (close(fb[key], fb["target"], 1e-9) and close(fa[key], fa["target"], 1e-9))):
                return "camera focus changed"
        elif key not in ("pos", "target") and not same(fb[key], fa[key]):
            return f"camera `{key}` changed"
    return None


def write_atomic(path, old_bytes, new_bytes):
    """Replace `path` only if it still holds the bytes the edit was computed from."""
    if path.read_bytes() != old_bytes:
        raise Refusal(f"{path.name} changed on disk while the edit was being verified; nothing was written",
                      unverified=True)
    fd, tmp = tempfile.mkstemp(prefix=f".{path.name}.", suffix=".tmp", dir=path.parent)
    try:
        with os.fdopen(fd, "wb") as handle:
            handle.write(new_bytes)
            handle.flush()
            os.fsync(handle.fileno())
        shutil.copymode(path, tmp)
        os.replace(tmp, path)
    except BaseException:
        if os.path.exists(tmp):
            os.unlink(tmp)
        raise


# ------------------------------------------------------------------ object -> source

def anchors(kind, f):
    """The IR positions a constructor's literal fields must reproduce, by source field name."""
    if kind == "box":
        if "lo" not in f:
            return None
        return {"c": [(a + b) * 0.5 for a, b in zip(f["lo"], f["hi"])]}
    if kind == "cyl":
        return {"a": list(f["a"]), "b": list(f["b"])}
    if kind == "mesh":
        return {"pos": list(f.get("pos", (0.0, 0.0, 0.0)))}
    return {"c": list(f["c"])}


def candidates(text, ir, target):
    """Split the constructor calls that could have built `target` into (editable, blocked) sites.
    `blocked` holds (site, reason) for calls of the right kind that this tool will not edit."""
    kind = target.kind
    oid = target.describe()["id"]
    if kind not in IR_MOVE:
        raise Refusal(f"{oid} is a `{kind}` built by {OTHER_BUILDERS.get(kind, 'a builder')}; "
                      "only box, rbox, sphere, cyl, torus, mesh and triMesh calls are edited")
    _, f = ir.fields(target.line)
    want = anchors(kind, f)
    if want is None:
        raise Refusal(f"{oid} is not written as lo/hi in the IR")
    wanted = {name: spec for name, spec in CTORS.items() if spec[0] == kind}
    sites = analyse(text, wanted)
    editable, blocked = [], []
    for site in sites:
        match = site["predictable"] and all(
            (p := predicted(site, field)) is not None and close(p, want[field], MATCH_TOL) for field in want)
        if site["refusals"]:
            blocked.append((site, match))
        elif match:
            editable.append(site)
    return editable, blocked, want


def describe_blocked(blocked):
    return [f"line {s['line']}: `{s['call']}` {'; '.join(s['refusals'])}" for s, _ in blocked]


def no_candidate(target, blocked, want, path):
    oid = target.describe()["id"]
    at = ", ".join(f"{k} = ({', '.join(f'{x:g}' for x in v)})" for k, v in want.items())
    exact = [(s, m) for s, m in blocked if m]
    if exact:
        s = exact[0][0]
        return Refusal(f"{oid} is built by `{s['call']}` at line {s['line']}, which {'; '.join(s['refusals'])}",
                       describe_blocked(exact))
    # a literal call at a different position cannot be this object; anything else might be
    possible = [(s, m) for s, m in blocked if not s["predictable"]]
    reason = f"no straight-line literal constructor in {path.name} builds {oid} ({at})"
    other = OTHER_BUILDERS.get(target.kind)
    if possible:
        reason += ". It can only come from a call that is not edited: " + "; ".join(
            f"line {s['line']} {'; '.join(s['refusals'])}" for s, _ in possible[:3])
        if len(possible) > 3:
            reason += f"; and {len(possible) - 3} more"
        if other:
            reason += f"; or from {other}"
    else:
        reason += f". It is probably built by {other or 'a helper, preset or imported module'}"
    return Refusal(reason, describe_blocked(possible))


def move_edits(text, site, delta):
    edits = []
    suffix = "f32" if re.search(r"\df32\b", text) else ""
    inserts = []
    for field, f in site["fields"].items():
        if f["literal"] is not None:
            edits += vec_edits(f["literal"], [c["value"] + d for c, d in zip(f["literal"], delta)])
        else:
            inserts.append(f"{field} = {new_vector([b + d for b, d in zip(f['default'], delta)], suffix)}")
    if inserts:
        at = site["insert"]["at"]
        edits.append((at, at, site["insert"]["lead"] + ", ".join(inserts)))
    return edits


def explain(scene, ir_text, object_id):
    """Static pre-check for a UI (no compile): would a move of `object_id` be attempted?"""
    try:
        path = source_file(scene)
        text = path.read_bytes().decode("utf-8")
        ir = Ir(ir_text, "", asset_directory(scene))
        target = ir.find(object_id)
        editable, blocked, want = candidates(text, ir, target)
        if not editable:
            raise no_candidate(target, blocked, want, path)
        return {"editable": True, "line": editable[0]["line"], "call": editable[0]["call"], "file": str(path)}
    except Refusal as refusal:
        return {"editable": False, "reason": refusal.reason, "detail": refusal.detail}
    except (OSError, ValueError, KeyError) as error:
        return {"editable": False, "reason": str(error), "detail": []}


def move_object(scene, object_id, delta, write=True):
    """Translate `object_id` (`kind#n`) by the world-space `delta` by editing its literals.

    Returns {"ok": True, "diff", "file", "lines", ...} after a verified write, or raises Refusal."""
    path = source_file(scene)
    old_bytes = path.read_bytes()
    text = old_bytes.decode("utf-8")
    delta_q = quantize_delta(delta)
    if not any(delta_q):
        raise Refusal("the translation rounds to zero at 5 decimals")
    asset_dir = asset_directory(scene)
    before = Ir(*compile_baseline(scene, path, text), asset_dir)
    target = before.find(object_id)
    editable, blocked, want = candidates(text, before, target)
    if not editable:
        raise no_candidate(target, blocked, want, path)
    failures = []
    for site in editable[:MAX_TRIALS]:
        edits = move_edits(text, site, delta_q)
        new_text = apply_edits(text, edits)
        after = Ir(*compile_text(path, new_text), asset_dir)
        problem = verify_move(before, after, target, [float(d) for d in delta_q])
        if problem:
            failures.append(f"line {site['line']}: `{site['call']}`: {problem}")
            continue
        new_bytes = new_text.encode("utf-8")
        if write:
            write_atomic(path, old_bytes, new_bytes)
            remember(baseline_key(scene, new_text), (after.raw, after.stream))
        first = line_of(text, min(e[0] for e in edits))
        return {"ok": True, "object": target.describe()["id"], "delta": [float(d) for d in delta_q],
                "file": str(path), "line": site["line"], "lines": [first, line_of(text, max(e[1] for e in edits))],
                "edits": len(edits), "diff": unified(text, new_text, path), "written": bool(write),
                "trials": len(failures) + 1, "before": old_bytes, "after": new_bytes,
                "ir": after.raw, "stream": after.stream}
    raise Refusal(f"verification failed for {target.describe()['id']}: no candidate edit moved exactly that object "
                  "by the delta; the source is untouched", failures)


def set_camera(scene, pos, target, write=True):
    """Write a view back to the literals of the scene's straight-line `camera(Cam(..))` call."""
    path = source_file(scene)
    old_bytes = path.read_bytes()
    text = old_bytes.decode("utf-8")
    new = {"pos": quantize_delta(pos), "target": quantize_delta(target)}
    if new["pos"] == new["target"]:
        raise Refusal("camera pos and target coincide")
    asset_dir = asset_directory(scene)
    before = Ir(*compile_baseline(scene, path, text), asset_dir)
    spec = {"camera": ("camera", "Cam", {"pos": (0, -6.5, 2.2), "target": (0, 0, 1)}, None)}
    sites = analyse(text, spec)
    editable = [s for s in sites if not s["refusals"]]
    if not editable:
        detail = [f"line {s['line']}: `{s['call']}` {'; '.join(s['refusals'])}" for s in sites]
        if not sites:
            raise Refusal(f"{path.name} has no camera(..) call to edit")
        best = min(sites, key=lambda s: len(s["refusals"]))
        raise Refusal(f"the camera is not a straight-line `camera(Cam(pos = v3(..), target = v3(..)))` with "
                      f"literal fields: line {best['line']} {'; '.join(best['refusals'])}", detail)
    suffix = "f32" if re.search(r"\df32\b", text) else ""
    failures = []
    for site in reversed(editable[-MAX_TRIALS:]):  # the last static camera call wins in the IR
        edits, inserts = [], []
        for field, f in site["fields"].items():
            if f["literal"] is not None:
                edits += vec_edits(f["literal"], new[field])
            else:
                inserts.append(f"{field} = {new_vector(new[field], suffix)}")
        if inserts:
            at = site["insert"]["at"]
            edits.append((at, at, site["insert"]["lead"] + ", ".join(inserts)))
        if not edits:
            return {"ok": True, "unchanged": True, "file": str(path), "line": site["line"], "diff": "",
                    "written": False, "edits": 0, "before": old_bytes, "after": old_bytes,
                    "ir": before.raw, "stream": before.stream}
        new_text = apply_edits(text, edits)
        after = Ir(*compile_text(path, new_text), asset_dir)
        problem = verify_camera(before, after, [float(x) for x in new["pos"]], [float(x) for x in new["target"]])
        if problem:
            failures.append(f"line {site['line']}: `{site['call']}`: {problem}")
            continue
        new_bytes = new_text.encode("utf-8")
        if write:
            write_atomic(path, old_bytes, new_bytes)
            remember(baseline_key(scene, new_text), (after.raw, after.stream))
        return {"ok": True, "file": str(path), "line": site["line"],
                "lines": [line_of(text, min(e[0] for e in edits)), line_of(text, max(e[1] for e in edits))],
                "pos": [float(x) for x in new["pos"]], "target": [float(x) for x in new["target"]],
                "edits": len(edits), "diff": unified(text, new_text, path), "written": bool(write),
                "before": old_bytes, "after": new_bytes, "ir": after.raw, "stream": after.stream}
    raise Refusal("verification failed for the camera edit; the source is untouched", failures)


def public(result):
    """A result without the byte and IR payloads, for JSON."""
    return {k: v for k, v in result.items() if k not in ("before", "after", "ir", "stream")}


def main(argv):
    dry = "--dry-run" in argv
    argv = [a for a in argv if a != "--dry-run"]
    try:
        if len(argv) == 6 and argv[1] == "move":
            result = move_object(argv[0], argv[2], [float(x) for x in argv[3:6]], write=not dry)
        elif len(argv) == 8 and argv[1] == "camera":
            v = [float(x) for x in argv[2:8]]
            result = set_camera(argv[0], v[:3], v[3:], write=not dry)
        else:
            print(__doc__.split("CLI:")[1].strip(), file=sys.stderr)
            return 2
    except Refusal as refusal:
        print(("could not verify: " if refusal.unverified else "refused: ") + refusal.reason, file=sys.stderr)
        for line in refusal.detail:
            print("  " + line, file=sys.stderr)
        return 1
    sys.stdout.write(result["diff"])
    print(f"# {'dry run' if dry else 'wrote'} {result['file']} ({result['edits']} literal edit(s), verified)",
          file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
