"""Unpack OBJ assets emitted by CleverLang procedural scenes."""

from pathlib import Path
import re


HEADER = "#@cleverfx-obj "
END = "#@cleverfx-end"
REFERENCE = re.compile(r'(^[ \t]*mesh[ \t]+path[ \t]+)"@cleverfx-obj/([0-9]+)\.obj"', re.M)


def split_assets(ir):
    """Return ordinary scene IR and the embedded OBJ lines indexed by asset ID."""
    if HEADER not in ir:
        return ir, {}
    scene = []
    assets = {}
    current = None
    for line in ir.splitlines(keepends=True):
        if current is None:
            if line.startswith(HEADER):
                current = line[len(HEADER):].strip()
                if not re.fullmatch(r"[0-9]+", current) or current in assets:
                    raise ValueError(f"invalid embedded OBJ ID {current!r}")
                assets[current] = []
            else:
                scene.append(line)
        elif line.rstrip("\r\n") == END:
            current = None
        elif line.startswith("#|"):
            assets[current].append(line[2:])
        else:
            raise ValueError(f"invalid embedded OBJ data for asset {current}")
    if current is not None:
        raise ValueError(f"embedded OBJ {current} is missing its closing marker")
    return "".join(scene), assets


def materialize_assets(ir, directory):
    """Write embedded meshes next to the evaluated IR and resolve their paths."""
    scene, assets = split_assets(ir)
    if not assets and not REFERENCE.search(scene):
        return scene
    directory = Path(directory).resolve() / "geometry"
    directory.mkdir(exist_ok=True)
    paths = {}
    for key, lines in assets.items():
        path = directory / f"{key}.obj"
        with path.open("w", encoding="utf-8") as dest:
            dest.writelines(lines)
        paths[key] = str(path).replace("\\", "\\\\").replace('"', '\\"')

    def resolve(match):
        prefix, key = match.groups()
        if key not in paths:
            raise ValueError(f"missing embedded OBJ asset {key}")
        return f'{prefix}"{paths[key]}"'

    return REFERENCE.sub(resolve, scene)
