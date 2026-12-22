#!/usr/bin/env python3
"""The polygon modeller: closed results, and the same points as Blender's modifiers when Blender is here."""
import os, re, shutil, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CLEVER = os.environ.get("CLEVER_BIN") or shutil.which("clever")
BLENDER = shutil.which("blender") or "/Applications/Blender.app/Contents/MacOS/Blender"
if not CLEVER:
    sys.exit("set CLEVER_BIN to the CleverLang compiler")
with tempfile.TemporaryDirectory() as work:
    built = subprocess.run([CLEVER, "build", ROOT / "tools/poly_cages", "--target", "exe", "--dev", "--no-lock", "-o", work], capture_output=True, text=True)
    if built.returncode:
        sys.exit(built.stdout + built.stderr)
    text = subprocess.run([Path(work) / "poly_cages"], capture_output=True, text=True, check=True).stdout
    failed = "closed true" not in text
    print("FAIL" if failed else "PASS", "extruded, inset, mirrored and subdivided cages are closed")
    if not Path(BLENDER).exists():
        print("SKIP the comparison with Blender: it is not installed")
    else:
        cages = Path(work) / "cages.txt"
        cages.write_text(text)
        run = subprocess.run([BLENDER, "-b", "--factory-startup", "--python-exit-code", "1", "-P", ROOT / "tools/check_poly.py", "--", cages], capture_output=True, text=True)
        print("\n".join(x for x in run.stdout.splitlines() if re.match("PASS|FAIL|Blender [0-9.]+$", x)))
        if run.returncode:
            print(run.stderr[-1500:])
        failed = failed or run.returncode != 0
sys.exit(1 if failed else 0)
