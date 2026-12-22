#!/usr/bin/env python3
"""An example's own helper may not have the name of one in the library.

CleverLang keeps one function for each type and name, so `fun Scene.slab` in a scene takes the place of the library's
slab inside the library too: the library no longer compiles or, with the same arguments, builds something else."""
import re
from pathlib import Path
from common import ROOT, main

MEMBER = re.compile(r"^\s*(?:partial )?fun (\w+)\.(\w+)[(<]", re.M)


def members(top):
    return [((m[1], m[2]), f) for f in Path(top).rglob("*.clvr") for m in MEMBER.finditer(f.read_text())]


def test_no_name_of_the_library_is_taken():
    library = {k: f for k, f in members(ROOT / "src") if "importer" not in f.parts}
    assert len(library) > 100, len(library)
    taken = [f"{f.relative_to(ROOT)}: {k[0]}.{k[1]} is also in {library[k].relative_to(ROOT)}" for k, f in members(ROOT / "examples") if k in library]
    assert not taken, "\n        ".join(["", *sorted(taken)])


main(globals())
