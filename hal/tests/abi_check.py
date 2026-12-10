"""abi_check.py: compares the prototypes `clever c --caps=host` emits for the externs of
src/hal/gpu_hal.clvr with hal/include/cfx_hal.h. Handle typedefs map to uint64_t; const and
pointee type are ignored (every pointer here is a byte pointer at the ABI).
Usage: abi_check.py <generated.c> <cfx_hal.h>"""
import re, sys
HANDLE = r"\bcfx_(dev|buf|tex|blas|tlas|pipe|cmd|video)\b"
def norm(decl):  # "const uint8_t *src" -> "ptr"; "cfx_buf buf" -> "uint64_t"
    d = re.sub(HANDLE, "uint64_t", re.sub(r"\bconst\b", "", decl)).strip()
    return "ptr" if "*" in d else d.split()[0]
def protos(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"^\s*#.*$", "", text, flags=re.M)  # preprocessor lines end without ';'
    out = {}
    for stmt in re.split(r"[;{}]", " ".join(text.split())):
        m = re.match(r"^(?:extern )?([\w ]+?\**) ?\*?(cfx_hal_\w+)\((.*)\)$", stmt.strip())
        if m:
            args = m.group(3).strip()
            out[m.group(2)] = (norm(m.group(1) + ("*" if stmt.strip().split("cfx_hal_")[0].endswith("*") else "")),
                               [] if args in ("", "void") else [norm(a) for a in args.split(",")])
    return out
g, h = protos(open(sys.argv[1]).read()), protos(open(sys.argv[2]).read())
bad = 0
for name, sig in sorted(g.items()):
    if name not in h: print("missing in cfx_hal.h:", name); bad += 1
    elif h[name] != sig: print("MISMATCH", name, "\n  clvr:", sig, "\n  hal: ", h[name]); bad += 1
print(f"{len(g)} CleverLang extern prototypes match cfx_hal.h ({len(h)} functions declared there): {bad} mismatch(es)")
sys.exit(1 if bad or not g else 0)
