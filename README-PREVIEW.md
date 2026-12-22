# CleverFX `0.1.0-preview` (macOS Apple Silicon)

Programmable GPU path tracing in CleverLang (`.clvr`) — Metal 4 + Hardware Ray Tracing + bundled OpenImageDenoise (OIDN) + bundled AgX color transform.

- **Nothing else to install** — no Python, Perl or Blender needed. Scenes, tools and GPU kernels are CleverLang; the thin host that drives Metal is C and Objective-C.
- **Sandboxed by default** — compiled scenes run under macOS Seatbelt (`clever --sandbox`), `Fs`/`Net` capabilities are rejected before execution, and asset reads are `realpath()`-jailed to the scene directory.
- **Agent-ready** — ships with `SKILL.md`, `SPEC.md`, `cleverfx mcp` (7 stdio MCP tools), `cleverfx ask` (zero-GPU geometry oracle), and `cleverfx --strict` (9-invariant numerical image/video verifier).

## Requirements

- macOS on Apple Silicon (`arm64`) with Metal 3+/4 GPU
- Xcode Command Line Tools (`clang`) for compiling `.clvr` scenes (`xcode-select --install`)
- Optional: `ffmpeg` (only needed for audio muxing into `.mp4` or multi-frame `.mp4` oracle decoding; still renders, `.mp4` video encoding via VideoToolbox, and PNG/PPM `--strict` oracle all work without `ffmpeg`)

## Quick Start

```bash
# 1. Install into ~/.local/cleverfx (and symlink ~/.local/bin/cleverfx)
./install.sh

# 2. Verify installation (compiler, Metal libs, OIDN, AgX LUT, sandbox)
cleverfx doctor

# 3. Install SKILL.md for coding agents (~/.agents/skills/cleverfx and ~/.claude/skills/cleverfx)
cleverfx install-skill

# 4. Scaffold, lint, query, preview and render your first shot
cleverfx init my-shot --template studio
cleverfx lint my-shot --strict
cleverfx ask my-shot "objects" "screen all"
cleverfx preview my-shot --frames 1 --strict --out my-shot/preview.png
cleverfx render my-shot --frames 1 --spp 48 --grade agx --strict --out my-shot/final.png
```

## Templates & Interactive Tools

```bash
cleverfx init prism --template optics        # dispersive glass + caustics
cleverfx init spin  --template anim          # 24-frame turntable animation
cleverfx viewport my-shot --port 8765        # browser viewport on 127.0.0.1 (experimental: no timeline yet)
cleverfx mcp                                 # stdio MCP server for agents
cleverfx plugin init my-geo --kind geometry  # sandboxed plugin scaffold (caps = [])
```

## Sandboxing Model

By default (`--sandbox`, enabled automatically):
1. Scene `.clvr` programs compile with CleverLang's `--sandbox` flag (embedding a macOS Seatbelt `(deny default)` profile installed before `main`).
2. Before running a compiled scene binary, `cleverfx` checks its symbol table and rejects any scene linking `Fs` or `Net` capabilities (`_clever_fs_*` / `_clever_net_*`), and verifies `_sandbox_init` is present.
3. `cleverfx-cli prepare --sandbox` validates all external IR asset paths stay within the scene's `--asset-dir`.
4. `cleverfx-rt --sandbox` enforces `realpath()` prefix jailing on every mesh, texture map, HDRI, volume, and take file open.

Pass `--no-sandbox` explicitly if a trusted local scene needs external host assets.
