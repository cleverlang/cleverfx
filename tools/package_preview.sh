#!/usr/bin/env bash
# Package CleverFX 0.1.0-preview into a self-contained, relocatable macOS arm64 bundle.
# Zero Python required at package time or runtime.
#
# Usage:
#   CLEVER_BIN=/path/to/clever [CLEVER_TOOLCHAIN=/path/to/clever-root] ./tools/package_preview.sh
set -euo pipefail

VERSION="${CFX_VERSION:-0.1.0-preview}"
ARCH="$(uname -m)"
OS="$(uname -s | tr '[:upper:]' '[:lower:]')"
[[ "$OS" == "darwin" ]] && OS="macos"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

die() { echo "package_preview: $*" >&2; exit 1; }

CLEVER="${CLEVER_BIN:-$(command -v clever || true)}"
[[ -n "$CLEVER" && -x "$CLEVER" ]] || die "clever compiler not found (set CLEVER_BIN)"

# Resolve CleverLang toolchain root (contains lib/std and runtime/)
TC_ROOT="${CLEVER_TOOLCHAIN:-}"
if [[ -z "$TC_ROOT" ]]; then
  cdir="$(cd -P "$(dirname "$CLEVER")" && pwd)"
  for cand in "$cdir/.." "$cdir/../../.."; do
    if [[ -d "$cand/lib/std" ]]; then
      TC_ROOT="$(cd -P "$cand" && pwd)"
      break
    fi
  done
fi
[[ -n "$TC_ROOT" && -d "$TC_ROOT/lib/std" ]] || die "CleverLang stdlib not found (set CLEVER_TOOLCHAIN to dir containing lib/std)"

# Ensure runtime binaries and metallibs are built and up-to-date
[[ -x out/cleverfx_core && -x out/cleverfx-rt && -x out/cleverfx-cli && -x out/cleverfx-live ]] || die "missing out/ binaries; run CLEVER_BIN=... ./cleverfx build first"
mcount=$(find out/build -maxdepth 1 -name '*.metallib' | wc -l | tr -d ' ')
(( mcount >= 17 )) || die "expected 17 metallibs in out/build, found $mcount"

# Relink cleverfx-rt with @executable_path/../lib rpath for bundled OIDN
echo "[1/5] Linking relocatable cleverfx-rt..."
clang -O2 -fobjc-arc -Wall -Wno-deprecated-declarations -Iruntime runtime/cleverfx_rt.m \
  -Wl,-rpath,@executable_path/../lib -Wl,-rpath,@executable_path/lib \
  -framework Metal -framework MetalFX -framework CoreVideo -framework VideoToolbox \
  -framework AVFoundation -framework CoreMedia -framework Foundation -framework CoreGraphics -framework CoreText -framework ImageIO -lz \
  -o out/cleverfx-rt

# Rebuild release cleverfx-cli
echo "[2/5] Building release cleverfx-cli..."
mkdir -p out/build/cli
"$CLEVER" build cli --target exe --release --no-lock -o out/build/cli >/dev/null
cp out/build/cli/cleverfx_cli out/cleverfx-cli

# Locate OIDN Metal dylibs
OIDN_DIR="${OIDN_DIR:-}"
if [[ -z "$OIDN_DIR" ]]; then
  for cand in \
    "/Applications/Blender.app/Contents/Resources/lib" \
    "/opt/homebrew/lib" \
    "/usr/local/lib"; do
    if [[ -f "$cand/libOpenImageDenoise.dylib" && -f "$cand/libOpenImageDenoise_core.dylib" ]]; then
      OIDN_DIR="$cand"
      break
    fi
  done
fi
[[ -n "$OIDN_DIR" ]] || die "OIDN dylibs not found (set OIDN_DIR)"

# Locate AgX 3D LUT
AGX_LUT="${CFX_AGX_LUT:-}"
if [[ -z "$AGX_LUT" ]]; then
  for cand in /Applications/Blender.app/Contents/Resources/*/datafiles/colormanagement/luts/AgX_Base_sRGB.cube; do
    [[ -f "$cand" ]] && AGX_LUT="$cand"
  done
fi
[[ -n "$AGX_LUT" && -f "$AGX_LUT" ]] || die "AgX_Base_sRGB.cube not found (set CFX_AGX_LUT)"

STAGE_NAME="cleverfx-${VERSION}-${OS}-${ARCH}"
STAGE="$ROOT/dist/$STAGE_NAME"
rm -rf "$STAGE"
mkdir -p \
  "$STAGE/bin" \
  "$STAGE/lib" \
  "$STAGE/share/cleverfx/metallib" \
  "$STAGE/share/cleverfx/luts" \
  "$STAGE/share/cleverfx/viewport" \
  "$STAGE/share/cleverfx/vendor/clever-gpu/src"

echo "[3/5] Staging binaries, CleverLang toolchain, metallibs, OIDN and AgX LUT..."
cp "$ROOT/cleverfx" "$STAGE/bin/cleverfx"
chmod +x "$STAGE/bin/cleverfx"
cp "$ROOT/out/cleverfx-cli" "$STAGE/bin/cleverfx-cli"
cp "$ROOT/out/cleverfx-rt" "$STAGE/bin/cleverfx-rt"
cp "$ROOT/out/cleverfx-live" "$STAGE/bin/cleverfx-live"
cp "$ROOT/out/cleverfx_core" "$STAGE/bin/cleverfx_core"
cp "$CLEVER" "$STAGE/bin/clever"
chmod +x "$STAGE/bin/cleverfx-cli" "$STAGE/bin/cleverfx-rt" "$STAGE/bin/cleverfx_core" "$STAGE/bin/clever"

# CleverLang stdlib + runtime headers/sources + toolchain.toml marker
cp -R "$TC_ROOT/lib/std" "$STAGE/lib/std"
if [[ -d "$TC_ROOT/runtime" ]]; then
  cp -R "$TC_ROOT/runtime" "$STAGE/lib/runtime"
elif [[ -d "$TC_ROOT/lib/runtime" ]]; then
  cp -R "$TC_ROOT/lib/runtime" "$STAGE/lib/runtime"
fi
printf 'version = "0.3.0"\n' > "$STAGE/toolchain.toml"

# Bundled OIDN Metal libraries (zero TBB / zero Blender dependency)
for lib in libOpenImageDenoise.dylib libOpenImageDenoise_core.dylib libOpenImageDenoise_device_metal.dylib; do
  [[ -f "$OIDN_DIR/$lib" ]] || die "missing $OIDN_DIR/$lib"
  cp -L "$OIDN_DIR/$lib" "$STAGE/lib/$lib"
done

# Prebuilt Metal libraries, Canvas2D font atlas, and AgX LUT
cp "$ROOT/out/build"/*.metallib "$STAGE/share/cleverfx/metallib/"
mkdir -p "$STAGE/share/cleverfx/metallib/live"
cp "$ROOT/out/build/live"/{*.metallib,*.json,canvas2d_atlas.bin} "$STAGE/share/cleverfx/metallib/live/"
cp "$ROOT/out/build/canvas2d_atlas.bin" "$STAGE/share/cleverfx/canvas2d_atlas.bin"
cp "$AGX_LUT" "$STAGE/share/cleverfx/luts/AgX_Base_sRGB.cube"

# CleverFX DSL package (pure .clvr sources + vendored clever-gpu)
cp "$ROOT/clever.toml" "$STAGE/share/cleverfx/clever.toml"
cp -R "$ROOT/src" "$STAGE/share/cleverfx/src"
cp "$ROOT/vendor/clever-gpu/clever.toml" "$STAGE/share/cleverfx/vendor/clever-gpu/clever.toml"
cp "$ROOT/vendor/clever-gpu/src"/*.clvr "$STAGE/share/cleverfx/vendor/clever-gpu/src/"

# Agent docs + live viewport HTML
mkdir -p "$STAGE/share/cleverfx/examples" # the two that SKILL.md points at; they need no other files
for ex in poly_workshop fur_creature; do
  mkdir -p "$STAGE/share/cleverfx/examples/$ex/src"
  cp "$ROOT/examples/$ex/clever.toml" "$STAGE/share/cleverfx/examples/$ex/"
  cp "$ROOT/examples/$ex/src/main.clvr" "$STAGE/share/cleverfx/examples/$ex/src/"
done
mkdir -p "$STAGE/share/cleverfx/tools"
cp "$ROOT/tools/blend_import.py" "$STAGE/share/cleverfx/tools/"
cp "$ROOT/SPEC.md" "$STAGE/share/cleverfx/SPEC.md"
cp "$ROOT/SKILL.md" "$STAGE/share/cleverfx/SKILL.md"
cp "$ROOT/viewport/index.html" "$STAGE/share/cleverfx/viewport/index.html"
cp "$ROOT/README-PREVIEW.md" "$STAGE/README-PREVIEW.md"
cp "$ROOT/THIRD_PARTY_NOTICES.md" "$STAGE/THIRD_PARTY_NOTICES.md"

echo "[4/5] Writing relocatable install.sh..."
cat > "$STAGE/install.sh" << 'EOF'
#!/usr/bin/env bash
set -euo pipefail
SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PREFIX="${1:-${CLEVERFX_PREFIX:-$HOME/.local/cleverfx}}"
BIN_LINK_DIR="${CLEVERFX_BIN_DIR:-$HOME/.local/bin}"

echo "Installing CleverFX into $PREFIX ..."
rm -rf "$PREFIX"
mkdir -p "$PREFIX" "$BIN_LINK_DIR"
cp -R "$SRC/bin" "$SRC/lib" "$SRC/share" "$SRC/toolchain.toml" "$SRC/README-PREVIEW.md" "$SRC/THIRD_PARTY_NOTICES.md" "$PREFIX/"
ln -sf "$PREFIX/bin/cleverfx" "$BIN_LINK_DIR/cleverfx"

echo ""
"$PREFIX/bin/cleverfx" doctor
echo ""
echo "Installed cleverfx -> $BIN_LINK_DIR/cleverfx"
case ":$PATH:" in
  *":$BIN_LINK_DIR:"*) ;;
  *) echo "Add to your PATH:  export PATH=\"$BIN_LINK_DIR:\$PATH\"" ;;
esac
echo "Install agent skill:  cleverfx install-skill"
echo "Create your first shot:  cleverfx init my-shot && cleverfx preview my-shot --strict --out my-shot/preview.png"
# Optional, and last: CleverFX is installed whatever happens here, Ctrl-C included.
if [[ -z "${CLEVERFX_NO_WARM:-}" ]]; then
  trap : INT
  "$PREFIX/bin/cleverfx" warm || echo "Kernels were not compiled ahead, so each kind of scene starts slower the first time. Try again with: cleverfx warm"
fi
exit 0
EOF
chmod +x "$STAGE/install.sh"

echo "[5/5] Creating release archive and SHA256SUMS..."
TARBALL="$ROOT/dist/${STAGE_NAME}.tar.gz"
rm -f "$TARBALL"
tar -C "$ROOT/dist" -czf "$TARBALL" "$STAGE_NAME"
(cd "$ROOT/dist" && shasum -a 256 "${STAGE_NAME}.tar.gz" > SHA256SUMS)

echo ""
echo "Packaged CleverFX ${VERSION}:"
du -sh "$STAGE" "$TARBALL"
cat "$ROOT/dist/SHA256SUMS"
