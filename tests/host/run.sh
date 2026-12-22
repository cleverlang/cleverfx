#!/usr/bin/env bash
# Every host-tool test. Run from anywhere after ./cleverfx build (or with only the CLI built:
# the GPU parts of the session and MCP tests are skipped when out/cleverfx-rt is missing).
#
#   tests/host/run.sh            loaders, lint, launcher, session + MCP, ask on four scenes and GLB
#   tests/host/run.sh --full     ask on every scene (the Python oracle is slow; scenes with more
#                                than 8 MB of IR are answered by the CLI alone) and the image
#                                and GLB loader suites (Blender, ffmpeg when present)
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)"
cd "$ROOT"
CLEVER=${CLEVER_BIN:-$(command -v clever || true)}
[[ -n "$CLEVER" && -x "$CLEVER" ]] || { echo "tests/host/run.sh: clever not found (set CLEVER_BIN or install clever on PATH)" >&2; exit 1; }
mkdir -p out/build/cli
CLEVER_TV=off "$CLEVER" build cli --target exe --release --no-lock -o out/build/cli
cp out/build/cli/cleverfx_cli out/cleverfx-cli
FIX="$ROOT/out/host-fixtures"
python3 tests/host/make_fixtures.py "$FIX" 2>/dev/null
python3 tests/host/test_loaders.py --bench
python3 tests/host/test_lint.py "$FIX"
python3 tests/host/test_launcher.py
python3 tests/host/test_session_mcp.py
if [[ "${1:-}" == "--full" ]]; then
  python3 tests/host/test_ask.py "$FIX"
  python3 tests/host/test_image_io.py --bench
  python3 tests/host/test_obj_glb.py
else
  for scene in studio_cfx kinetic_vault mesh_showcase take_bench_rocks1000 glb; do
    python3 tests/host/test_ask.py "$FIX" --only "$scene"
  done
fi
echo "host tests: PASS"
