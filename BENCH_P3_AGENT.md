# P3 agent tooling verification

Measured on Apple M5 Max with Python 3.15.2, FFmpeg 9.0.2, the supplied Clever compiler and Blender's OIDN library. Times are wall-clock measurements on the overnight workstation.

## Token counts

| Payload | `o200k_base` | `cl100k_base` |
|---|---:|---:|
| Complete `tools/list` result | 212 | 199 |
| `./cleverfx spec` | 567 | 570 |
| Passing Kinetic Vault oracle verdict | 49 | 49 |

The four MCP schemas occupy 864 bytes in compact wire JSON. The stdlib smoke test uses the byte count as a conservative upper bound for byte-level BPE tokenizers. Exact measurements used tiktoken separately. The server uses newline-delimited JSON-RPC over stdio. [MCP stdio transport](https://modelcontextprotocol.io/specification/2025-11-25/basic/transports)

## Latency

| Operation | Median of 5 |
|---|---:|
| Kinetic Vault source inspection, warm compiler cache, 72 frames | 145 ms |
| Kinetic Vault .cfx + NDJSON inspection, 72 frames | 52 ms |
| Waterpark POV source lint, warm compiler cache, 120 frames | 329 ms |
| Waterpark POV .cfx + NDJSON lint, 120 frames | 202 ms |
| Oracle on the encoded 720p single-frame preview | 90 ms |

The compiler's package cache reuses the executable build. Each invocation evaluates the scene again. The first measured Kinetic Vault package build took 0.94 s before inspection. Package and interpreter emitted byte-identical IR and streams for both showcases in the comparison runs.

## Test results

| Command or case | Observed result |
|---|---|
| `./cleverfx build` and `./cleverfx check` | Passed |
| `./cleverfx spec` | Byte-identical to `SPEC.md`. The example compiled and passed strict lint. |
| `./cleverfx lint examples/waterpark_pov` | Exit 0. Checked all 120 frames. Reported 19 contacts, 185 overlap candidates and two camera warnings at frames 117 and 118 near IR line 1354 (0.043 m and 0.010 m). |
| `./cleverfx inspect examples/kinetic_vault` | Exit 0. 25 primitives, 14 materials, 4 sampled lights, 72 frames, zero camera or lint warnings. |
| `./cleverfx preview examples/kinetic_vault --strict --frames 1` | Exit 0 in 1.27 s. Mean luma 0.294, p05 0.017, p95 0.946, Sobel edge energy 0.085. |
| `python3 tools/test_mcp.py` | Passed initialize, list and byte budget, spec, inspect by path and source, invalid argument handling, and 720p preview. Recorded 155 ms for path inspection and 1.20 s for preview in the measured run. |
| Strict multi-frame preview and MCP production still | Three-frame preview passed in 1.49 s. MCP wavefront render passed in 2.54 s and produced a 1920×1080 PNG. A .cfx preview with NDJSON on stdin also passed with its one-frame limit. |
| Synthetic camera and lint cases | Passed carried-forward poses, visibility, raw camera interpolation, hollow-box clearance, degenerate geometry, extreme bounds, unused material, dark scene and >16-light cases. Strict lint returned 1 for violations. |
| Synthetic oracle and dark GPU render | Detected empty and truncated PPM, black, white, channel blowout and a frame-to-frame exposure jump. Dark strict GPU render returned 1. |

## Checks and limits

- Lint estimates a worst-case SAH BVH budget and includes the 2,080-word blue-noise and padding reservation in the 65,568-word buffer. Camera checks follow each rendered frame. For nonuniform scale, the solid clearance estimate is conservative. Assembly checks use frame zero and report likely overlaps with a representative IR line pair.
- The oracle decodes every output video frame and samples up to 160×90 pixels per frame. It checks nonempty output and decoded-pixel integrity, below 95% near-black and near-white coverage, p95−p05 ≥0.08, mean luma 0.04–0.85, mean normalized Sobel energy ≥0.008, below 70% single-channel blowout, and frame-to-frame mean luma jumps ≤0.20. Values refer to finished pixels. Raw GPU NaNs lost during tonemapping or encoding cannot be recovered from the file.
- The spec and IR grammar reflect the scene APIs available on `feat/p3-agent`. Extend the documented API and lint grammar alongside the mesh and optics IR additions during integration.
