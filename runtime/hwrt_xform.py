#!/usr/bin/env python3
"""Adapt CleverLang MSL to CleverFX’s per-primitive Metal ray-tracing instances."""
import re
import sys

mesh = "--mesh" in sys.argv
src_path, dst_path, mode, *wavefront_header = [arg for arg in sys.argv[1:] if arg != "--mesh"]
s = open(src_path).read()

# 1. Include <metal_raytracing> and define HwRtCtx right after `using namespace metal;`
hwrt_header = """using namespace metal;
#include <metal_raytracing>
using namespace metal::raytracing;

// Matches the SIMD column layout in hwrt_accel.h.
struct HwRtInstance {
  float4x3 inverse;
  float3x3 normal;
  float4x3 previous;
  float3 origin;
  uint moved;
};

struct HwRtCtx {
  instance_acceleration_structure tlas;
  device const HwRtInstance* instances;
  thread uint* lastInstance; // gbuf only: TLAS instance of the most recent closest hit
};

static float3 hwrt_read3(thread const uint* p) {
  return as_type<float3>(uint3(p[0], p[1], p[2]));
}

static void hwrt_write3(thread uint* p, float3 v) {
  uint3 u = as_type<uint3>(v);
  p[0] = u.x; p[1] = u.y; p[2] = u.z;
}

static void hwrt_shift_ray(thread uint* p, constant uint* sc) {
  float x = as_type<float>(sc[57]);
  float y = as_type<float>(sc[58]);
  if (x == 0.0f && y == 0.0f) return;
  float3 right = as_type<float3>(uint3(sc[11], sc[12], sc[13]));
  float3 up = as_type<float3>(uint3(sc[14], sc[15], sc[16]));
  hwrt_write3(p, hwrt_read3(p) + right * (x * as_type<float>(sc[22]))
                                 + up * (y * as_type<float>(sc[23])));
}

"""
if mesh:
    hwrt_header = hwrt_header.replace("""struct HwRtCtx {
  instance_acceleration_structure tlas;
  device const HwRtInstance* instances;
  thread uint* lastInstance; // gbuf only: TLAS instance of the most recent closest hit
};

""", "")
    hwrt_header += '#include "hwrt_mesh.metal"\n'
if mode == "gbuf":
    hwrt_header += """
static void hwrt_prev_hit(thread uint* p, uint pi, thread const HwRtCtx& hw) {
  // The hit word holds the shading primitive (user instance ID). Take bodies share one
  // shading primitive, so reproject with the transform of the TLAS instance that was hit.
  device const HwRtInstance& inst = hw.instances[hw.lastInstance ? *hw.lastInstance : pi];
  if (inst.moved & 2u) {
    float3 local = inst.inverse * float4(hwrt_read3(p), 1.0f);
    hwrt_write3(p, inst.previous * float4(local, 1.0f));
  }
}
"""
assert "using namespace metal;" in s
s = s.replace("using namespace metal;", hwrt_header, 1)

# 2. Find exact mangled names of intersect, intersectShadow, and all callers that need HwRtCtx
def find_fn(suffix):
    m = re.search(rf'\b(clv_f\d+_[\w_]*{suffix})\s*\(', s)
    return m.group(1) if m else None

fn_isect   = find_fn("cleverfx_rt___rt__intersect")
fn_shadow  = find_fn("cleverfx_rt___rt__intersectShadow")
fn_trace   = find_fn("cleverfx_rt___rt__tracePath")
fn_refl1   = find_fn("cleverfx_rt___rt__traceGlassRefl")
fn_refl2   = find_fn("cleverfx_rt___rt__traceGlassRefl2")
fn_entry   = find_fn("gpu_0_cleverfx_rt___rt__renderPass") if mode == "rt" else find_fn("gpu_2_cleverfx_rt___rt__renderPrimaryGbuf")
fn_normal  = find_fn("cleverfx_rt___rt__normalAt")
fn_emit    = find_fn("cleverfx_rt___rt__emission")
fn_norm    = find_fn("cleverfx_rt___math__norm")
fn_sincos  = find_fn("cleverfx_rt___math__cosSin2Pi")
_resolved = dict(isect=fn_isect, shadow=fn_shadow, trace=fn_trace, refl1=fn_refl1, refl2=fn_refl2,
                 entry=fn_entry, normal=fn_normal, emit=fn_emit, norm=fn_norm, sincos=fn_sincos)
_required = list(_resolved) if mode == "rt" else ["isect", "entry", "normal", "emit", "norm"]
_missing = [k for k in _required if _resolved[k] is None]
assert not _missing, f"Required HW-RT functions missing: {_missing}"

# Functions that receive `thread const HwRtCtx& clv_hw` as an extra last parameter
threaded_fns = [f for f in [fn_entry, fn_trace, fn_refl1, fn_refl2, fn_isect, fn_shadow] if f]

# 3. Replace bodies of `fn_isect` and `fn_shadow` with pure fixed-function M5 Max Hardware RT!
def replace_fn_body(code, fn_name, new_body):
    # Locate the function definition (not forward decl ending with ';')
    pat = re.compile(rf'(static\s+\w+\s+{re.escape(fn_name)}\s*\([^)]*\))\s*\{{')
    m = pat.search(code)
    assert m, f"Definition of {fn_name} not found"
    start = m.end() - 1  # at '{'
    depth = 0
    i = start
    while i < len(code):
        ch = code[i]
        if ch == '{': depth += 1
        elif ch == '}':
            depth -= 1
            if depth == 0:
                return code[:m.start()] + m.group(1) + " {\n" + new_body + "\n}" + code[i+1:]
        i += 1
    raise RuntimeError(f"Unclosed brace in {fn_name}")

# The bodies below are written for word pointers and a result behind l0. CleverLang 0.4.2 passes a
# vector that is only copied as `thread uchar*`, and returns a pair of words in registers.
def fn_def(code, fn_name):
    m = re.search(rf"static\s+(\w+)\s+{re.escape(fn_name)}\s*\(([^)]*)\)\s*\{{", code)
    assert m, f"Definition of {fn_name} not found"
    return m[1], [tuple(a.strip().rsplit(" ", 1)) for a in m[2].split(",")]

def adapt_body(code, fn_name, body):
    ret, params = fn_def(code, fn_name)
    for ty, name in params:
        if ty == "thread uchar*":
            assert not re.search(rf"\b{name}\[\d+\] = ", body), f"{fn_name} writes its result as bytes"
            body = re.sub(rf"\b{name}\[(\d+)\]", lambda m: f"clv_ld32({name} + {4 * int(m[1])}ul)", body)
    if ret != "void":
        assert ret == "clv_r_u32_u32" and "l0" not in [n for _, n in params], f"{fn_name} returns {ret}"
        assert not re.search(r"\breturn\b", body)
        body = "  uint l0[2];\n" + body + "\n  return {l0[0], l0[1]};"
    return body

isect_body = """  // Apple Silicon Fixed-Function Hardware Ray Tracing (triangle_data + instancing)
  ray r;
  r.origin = float3(as_type<float>(l2[0]), as_type<float>(l2[1]), as_type<float>(l2[2]));
  r.direction = float3(as_type<float>(l3[0]), as_type<float>(l3[1]), as_type<float>(l3[2]));
  r.min_distance = max(as_type<float>(l4), 1e-5f);
  r.max_distance = as_type<float>(l5);

  intersector<triangle_data, instancing> it;
  it.assume_geometry_type(geometry_type::triangle);
  it.force_opacity(forced_opacity::opaque);
  it.accept_any_intersection(l6 != 0u);

  uint mask = (l7 != 0u) ? 0xBu : 0xFu; // cam ray skips F_NOCAM (mask 0x4) in hardware; 0x8: F_NOSHADOW
  auto res = it.intersect(r, clv_hw.tlas, mask);
  if (res.type == intersection_type::triangle) {
    l0[0] = as_type<uint>(res.distance);
    l0[1] = res.user_instance_id; // shading primitive (take bodies share their template)
    if (clv_hw.lastInstance) *clv_hw.lastInstance = res.instance_id;
  } else {
    l0[0] = l5;
    l0[1] = 0xFFFFFFFFu;
  }"""

shadow_body = """  // Apple Silicon Fixed-Function Hardware RT Shadow Ray:
  // Step 1: Opaque-only any-hit (mask 0x1) -> 1 hardware instruction, instant early-out!
  // Step 2: Glass check (mask 0x2) -> tint transmittance through glass without restarting BVH.
  ray r;
  r.origin = float3(as_type<float>(l2[0]), as_type<float>(l2[1]), as_type<float>(l2[2]));
  r.direction = float3(as_type<float>(l3[0]), as_type<float>(l3[1]), as_type<float>(l3[2]));
  r.min_distance = 1e-4f;
  r.max_distance = as_type<float>(l4);

  intersector<triangle_data, instancing> it;
  it.assume_geometry_type(geometry_type::triangle);
  it.force_opacity(forced_opacity::opaque);
  it.accept_any_intersection(true);

  auto opq = it.intersect(r, clv_hw.tlas, 0x1u);
  if (opq.type == intersection_type::triangle) {
    l0[0] = 0u; l0[1] = 0u; l0[2] = 0u;
    return;
  }

  float3 tr = float3(1.0f);
  auto gls_any = it.intersect(r, clv_hw.tlas, 0x2u);
  if (gls_any.type == intersection_type::triangle) {
    // Exact multi-wall glass shadow transmittance (only ~10% of shadow rays enter this branch)
    intersector<triangle_data, instancing> itg;
    itg.assume_geometry_type(geometry_type::triangle);
    itg.force_opacity(forced_opacity::opaque);
    itg.accept_any_intersection(false);
    float tmin = 1e-4f;
    float tmax = as_type<float>(l4);
    for (int hop = 0; hop < 4 && tmin < tmax; ++hop) {
      r.min_distance = tmin;
      auto gh = itg.intersect(r, clv_hw.tlas, 0x2u);
      if (gh.type != intersection_type::triangle) break;
      uint pi = gh.user_instance_id;
      uint pb = 64u + pi * 20u;
      uint matIdx = l1[(pb & 65535u) + 1u];
      uint mb = l1[5u] + matIdx * 12u;
      float3 gcol = float3(as_type<float>(l1[mb + 1u]),
                           as_type<float>(l1[mb + 2u]),
                           as_type<float>(l1[mb + 3u]));
      tr *= gcol * 0.92f;
      tmin = gh.distance + 2e-4f;
    }
  }
  l0[0] = as_type<uint>(tr.x);
  l0[1] = as_type<uint>(tr.y);
  l0[2] = as_type<uint>(tr.z);"""

if mesh:
    isect_body = isect_body.replace(
        "    if (clv_hw.lastInstance) *clv_hw.lastInstance = res.instance_id;",
        """    if (clv_hw.lastInstance) *clv_hw.lastInstance = res.instance_id;
    mesh_write_hit(l0, mesh_surface(clv_hw, res.instance_id, res.primitive_id,
                                    res.triangle_barycentric_coord));""")
    isect_body = isect_body.replace(
        "    l0[1] = 0xFFFFFFFFu;",
        """    l0[1] = 0xFFFFFFFFu;
    mesh_write_hit(l0, {float3(0), float3(0), float3(1), -1.0f, -1.0f});""")
    shadow_body = shadow_body.replace(
        "      tr *= gcol * 0.92f;",
        """      if (clv_hw.meshInstances[gh.instance_id].flags & MESH_INSTANCE)
        gcol *= mesh_surface(clv_hw, gh.instance_id, gh.primitive_id, gh.triangle_barycentric_coord).color;
      tr *= gcol * 0.92f;""")

s = replace_fn_body(s, fn_isect, adapt_body(s, fn_isect, isect_body))
if fn_shadow:
    s = replace_fn_body(s, fn_shadow, adapt_body(s, fn_shadow, shadow_body))

# The scene's appended material copies are above the original 64K-word address space.
# All base indices in the original scene (including blue noise) are already in range.
s = re.sub(r"& 65535ul\b", "& 131071ul", s)

# Keep the original evaluator in the scene's rest coordinates. The centered BLAS
# coordinate is offset by the base pivot when looking up its original parameters.
for fn, pi, point, finish in (
    (fn_normal, "l2", "l3", "hwrt_write3(l0, normalize(inst.normal * hwrt_read3(l0)));"),
    (fn_emit, "l3", "l4", ""),
):
    definition = re.search(rf"static void {fn}\(([^)]*)\) \{{", s)
    assert definition
    args = re.findall(r"\b(?:l\d+|clv_tf)\b", definition[1])
    local_args = ["localPoint" if a == point else a for a in args]
    wrapper = f"""
static void {fn}_instance({definition[1]}, thread const HwRtCtx& clv_hw) {{
  device const HwRtInstance& inst = clv_hw.instances[{pi}];
  if ((inst.moved & 1u) == 0u) {{
    {fn}({", ".join(args)});
    return;
  }}
  uint localPoint[3];
  hwrt_write3(localPoint, inst.inverse * float4(hwrt_read3({point}), 1.0f) + inst.origin);
  {fn}({", ".join(local_args)});
  {finish}
}}
"""
    # Rewrite the generated calls only. The original evaluator is called by the wrapper.
    s, calls = re.subn(rf"(?m)^(\s*){fn}\(([^;\n]*)\);",
                       rf"\1{fn}_instance(\2, clv_hw);", s)
    assert calls
    decl = re.search(rf"static void {fn}\([^)]*\);", s)
    assert decl
    s = s[:decl.end()] + "\n" + wrapper + s[decl.end():]

# The camera is inlined by CleverLang. Adjust the unnormalized primary ray in
# both kernels, and the horizontal aperture coefficient in the trace kernel.
camera_fn = fn_trace if mode == "rt" else fn_entry
cam_def = re.search(rf"static void {camera_fn}\([^)]*constant uint\* (l\d+)[^)]*\) \{{", s)
assert cam_def
cam_scene = cam_def[1]
cam_start = cam_def.end()
cam_end = s.index("\n}", cam_start)
camera = s[cam_start:cam_end]
# Newer generated kernels may already read the shared lens header words.
def uses_scene_word(code, word):
    return re.search(rf"{cam_scene}(?:\[{word}ul\]|, {word}ul,)", code)

# The primary direction may live in its own (non-inlined) function, which already applies the shift.
fn_camdir = find_fn("cleverfx_rt___rt__cameraDirection")
def camdir_shifts(code):
    if not fn_camdir or not re.search(rf"\b{fn_camdir}\(", code):
        return False
    body = s[s.index("{", re.search(rf"static void {fn_camdir}\([^)]*\) \{{", s).start()):]
    return re.search(r"l\d+(?:\[57ul\]|, 57ul,)", body[:body.index("\n}")]) is not None

if not uses_scene_word(camera, 57) and not camdir_shifts(camera):
    primary_norm = re.search(rf"(?m)^( +){fn_norm}\(l\d+, (l\d+)\);", camera)
    assert primary_norm
    insert, indent, direction = primary_norm.start(), primary_norm[1], primary_norm[2]
    if mode == "rt":
        # Shift the direction before copying it into the normalization input,
        # so DOF focus also uses the shifted ray.
        ray_copy = re.search(
            rf"(?m)^( +)\{{ uint clv_t0 = (l\d+)\[0\]; [^\n]* {direction}\[0\] = clv_t0; [^\n]*\}}\n$",
            camera[:insert],
        )
        assert ray_copy
        insert, indent, direction = ray_copy.start(), ray_copy[1], ray_copy[2]
    camera = camera[:insert] + f"{indent}hwrt_shift_ray({direction}, {cam_scene});\n" + camera[insert:]

if mode == "rt" and not uses_scene_word(camera, 59):
    aperture = re.search(rf"{fn_sincos}\(l\d+\); (l\d+) = clv_rv\.r0; [^\n]*\}}", camera)
    assert aperture
    camera = camera[:aperture.end()] + f"""
    float hwrt_aspect = as_type<float>({cam_scene}[59]);
    if (hwrt_aspect > 0.0f && hwrt_aspect != 1.0f)
      {aperture[1]} = as_type<uint>(as_type<float>({aperture[1]}) * hwrt_aspect);""" + camera[aperture.end():]
if mode == "gbuf":
    first_hit = re.search(rf"{fn_isect}\((l\d+), {cam_scene}, [^\n]*\);", camera)
    if first_hit:
        hit_prim = f"{first_hit[1]}[1]"
    else:
        first_hit = re.search(rf"clv_rv = {fn_isect}\({cam_scene}, [^\n]*; (l\d+) = clv_rv\.r1; \}}", camera)
        assert first_hit
        hit_prim = first_hit[1]
    # The primary G-buffer writes depth and then copies the outer-hit point
    # immediately before setting hitFlag = 1. Transform that copy for reprojection.
    # Supports both legacy stack-array copies and CopySplit-scalarized 3-register copies.
    hit_point = re.search(
        r"(?m)^( +)\{ uint clv_t0 = l\d+\[0\]; [^\n]* (l\d+)\[0\] = clv_t0; [^\n]*\}\n"
        r"\1l\d+ = 1065353216u;\n\1l\d+ = l\d+;\n\1l\d+ = l\d+;",
        camera[first_hit.end():],
    )
    if hit_point:
        insert = first_hit.end() + hit_point.start() + hit_point[0].index("\n")
        camera = (camera[:insert] + f"\n{hit_point[1]}hwrt_prev_hit({hit_point[2]}, {hit_prim}, clv_hw);"
                  + camera[insert:])
    else:
        scalar_hit = re.search(
            r"(?m)^( +)(l\d+) = l\d+;\n"
            r"\1(l\d+) = l\d+;\n"
            r"\1(l\d+) = l\d+;\n"
            r"\1l\d+ = 1065353216u;\n\1l\d+ = l\d+;\n\1l\d+ = l\d+;",
            camera[first_hit.end():],
        )
        assert scalar_hit
        ind, px, py, pz = scalar_hit[1], scalar_hit[2], scalar_hit[3], scalar_hit[4]
        lines = scalar_hit[0].splitlines(keepends=True)
        insert = first_hit.end() + scalar_hit.start() + sum(len(x) for x in lines[:3])
        patch = (f"{ind}{{ uint hwrt_p[3] = {{ {px}, {py}, {pz} }}; "
                 f"hwrt_prev_hit(hwrt_p, {hit_prim}, clv_hw); "
                 f"{px} = hwrt_p[0]; {py} = hwrt_p[1]; {pz} = hwrt_p[2]; }}\n")
        camera = camera[:insert] + patch + camera[insert:]
s = s[:cam_start] + camera + s[cam_end:]

# 4. Thread `thread const HwRtCtx& clv_hw` through declarations, definitions, and call sites
def rewrite_fn_parens(code, fn_name):
    out = []
    pos = 0
    pat = re.compile(rf'\b{re.escape(fn_name)}\s*\(')
    while True:
        m = pat.search(code, pos)
        if not m:
            out.append(code[pos:])
            break
        # Check if this occurrence is on a `static ...` declaration/definition line
        line_start = code.rfind('\n', 0, m.start()) + 1
        prefix = code[line_start:m.start()]
        is_decl = 'static ' in prefix
        # Scan balanced parentheses from the '(' at m.end() - 1
        depth = 0
        i = m.end() - 1
        while i < len(code):
            c = code[i]
            if c == '(': depth += 1
            elif c == ')':
                depth -= 1
                if depth == 0:
                    break
            i += 1
        assert depth == 0, f"Unbalanced parens in call/decl of {fn_name}"
        insert = ", thread const HwRtCtx& clv_hw" if is_decl else ", clv_hw"
        out.append(code[pos:i])
        out.append(insert)
        pos = i
    return "".join(out)

for fn in threaded_fns:
    s = rewrite_fn_parens(s, fn)

# 5. Bind the TLAS (buffer 4) and per-primitive transforms (buffer 5).
# renderPass_k0 also uses the active-pixel list (7) and indirect count (8).
kernel_name = "clever_metal_cleverfx_rt___rt__renderPass_k0" if mode == "rt" else "clever_metal_cleverfx_rt___rt__renderPrimaryGbuf_k2"
if mode == "rt":
    old_k = (
        f"kernel void {kernel_name}(device uint* clv_b0 [[buffer(0)]], constant uint* clv_b1 [[buffer(1)]], "
        f"constant ulong* clv_caps [[buffer(2)]], device atomic_uint* clv_trap [[buffer(3)]], "
        f"uint clv_gid [[thread_position_in_grid]]) {{\n"
        f"  ulong clv_i = clv_caps[0] + (ulong)clv_gid;"
    )
    new_k = f"""kernel void {kernel_name}(
    device uint* clv_b0 [[buffer(0)]],
    constant uint* clv_b1 [[buffer(1)]],
    constant ulong* clv_caps [[buffer(2)]],
    device atomic_uint* clv_trap [[buffer(3)]],
    instance_acceleration_structure clv_tlas [[buffer(4)]],
    device const HwRtInstance* clv_instances [[buffer(5)]],
    device const uint* clv_activeIdx [[buffer(7)]],
    device const uint* clv_indirect [[buffer(8)]],
    uint clv_gid [[thread_position_in_grid]]) {{
  ulong clv_i = clv_caps[0] + (ulong)clv_gid;
  uint clv_nAct = clv_indirect[3];
  if (clv_nAct != 0xFFFFFFFFu) {{
    if (clv_gid >= clv_nAct) return;
    clv_i = ((ulong)clv_activeIdx[clv_gid >> 5u] << 5ul) | (ulong)(clv_gid & 31u);
  }}
  HwRtCtx clv_hw = {{ clv_tlas, clv_instances }};"""
    assert old_k in s, "Expected renderPass_k0 signature not found"
    s = s.replace(old_k, new_k, 1)
else:
    old_k = (
        f"kernel void {kernel_name}(device uint* clv_b0 [[buffer(0)]], constant uint* clv_b1 [[buffer(1)]], constant ulong* clv_caps [[buffer(2)]], device atomic_uint* clv_trap [[buffer(3)]], uint clv_gid [[thread_position_in_grid]]) {{"
    )
    new_k = f"""kernel void {kernel_name}(
    device uint* clv_b0 [[buffer(0)]],
    constant uint* clv_b1 [[buffer(1)]],
    constant ulong* clv_caps [[buffer(2)]],
    device atomic_uint* clv_trap [[buffer(3)]],
    instance_acceleration_structure clv_tlas [[buffer(4)]],
    device const HwRtInstance* clv_instances [[buffer(5)]],
    uint clv_gid [[thread_position_in_grid]]) {{
  HwRtCtx clv_hw = {{ clv_tlas, clv_instances }};"""
    assert old_k in s, "Expected renderPrimaryGbuf_k2 signature not found"
    s = s.replace(old_k, new_k, 1)

if mesh:
    s = s.replace("    uint clv_gid [[thread_position_in_grid]]) {\n",
                  "    HWRT_MESH_KERNEL_ARGS\n    uint clv_gid [[thread_position_in_grid]]) {\n", 1)
    s = s.replace("  HwRtCtx clv_hw = { clv_tlas, clv_instances };",
                  "  uint clv_lastInstance = 0xFFFFFFFFu;\n"
                  "  HwRtCtx clv_hw = {clv_tlas, clv_instances, meshVerts, meshTris, meshInstances, &meshArgs,"
                  + (" &clv_lastInstance};" if mode == "gbuf" else " nullptr};"), 1)

if not mesh:
    # In the generated waterNormal ABI, l0 is the result and l4 is the input normal.
    water_normal = find_fn("cleverfx_rt___rt__waterNormal")
    definition = rf'(static void {water_normal}\([^)]*\)\s*\{{)'
    s, count = re.subn(definition, r'\1\n#if CFX_PLAIN_GLASS\n  hwrt_write3(l0, hwrt_read3(l4));\n  return;\n#endif', s)
    assert count == 1, "Expected the generated water normal function"

open(dst_path, "w").write(s)
print(f"Wrote Hardware RT Metal shader: {dst_path} (threaded {len(threaded_fns)} functions: {threaded_fns})")

# Expose the generated shading helpers to the wavefront scheduler. Resolve names
# here so Metal source does not depend on CleverLang's function numbering.
if mode == "rt" and wavefront_header:
    wavefront_helpers = {
        "rt": ("cameraDirection", "world", "clampSum", "behindOneSided", "emission",
               "lightWeight", "lightPdf", "power2", "normalAt", "waterNormal", "glassAttenuation",
               "sampleFrostedGlass", "glassFresnel", "shadingNormal", "lightSample",
               "bsdfEval", "intersect", "intersectShadow", "bsdfSampleDir"),
        "math": ("norm", "cosSin2Pi"),
        "sampler": ("hash32", "hash2", "owenIdx", "u01"),
    }
    aliases, shims = [], []
    # CleverLang 0.4.2 passes only the fields a function reads: (parameters with whole vectors,
    # position of the vector, words read). world reads d.z, waterNormal reads p.x and p.y.
    read_words = {"world": (3, 2, (2,)), "waterNormal": (7, 3, (0, 1))}
    for module, helpers in wavefront_helpers.items():
        for helper in helpers:
            fn = find_fn(f"cleverfx_rt___{module}__{helper}")
            assert fn, f"Wavefront helper missing: {module}.{helper}"
            if helper in ("emission", "normalAt"):
                aliases.append(f"#define clv_{helper}_rest {fn}")
                fn += "_instance"
            aliases.append(f"#define clv_{helper} {fn}")
            # wavefront.metal passes words and takes a hit behind a pointer, whatever the compiler chose.
            ret, params = fn_def(s, fn)
            hit = helper == "intersect" and ret != "void"
            if helper in read_words and params[read_words[helper][1]][0] == "uint":
                _, at, words = read_words[helper]
                assert [ty for ty, _ in params[at:at + len(words)]] == ["uint"] * len(words), f"{helper}: {params}"
                takes = [f"{ty.replace('uchar*', 'uint*')} {name}" for ty, name in params]
                gives = [f"(thread uchar*){name}" if ty == "thread uchar*" else name for ty, name in params]
                takes[at:at + len(words)] = ["thread uint* v"]
                gives[at:at + len(words)] = [f"v[{w}]" for w in words]
                assert ret == "void" and len(takes) == read_words[helper][0], f"{helper}: {params}"
                shims.append(f"static void {fn}({', '.join(takes)}) {{ {fn}({', '.join(gives)}); }}")
                continue
            if hit or any(ty == "thread uchar*" for ty, _ in params):
                takes = ["thread uint* l0"] * hit + [f"{ty.replace('uchar*', 'uint*')} {name}" for ty, name in params]
                gives = [f"(thread uchar*){name}" if ty == "thread uchar*" else name for ty, name in params]
                call = f"{fn}({', '.join(gives)})"
                body = (f"{ret} h = {call}; l0[0] = h.r0; l0[1] = h.r1;" if hit
                        else f"{call};" if ret == "void" else f"return {call};")
                shims.append(f"static {'void' if hit else ret} {fn}({', '.join(takes)}) {{ {body} }}")
    # Elide the exported megakernel. The Metal compiler discards any unused
    # static functions and their dependencies when building the wavefront library.
    entry = s.index(f"kernel void {kernel_name}(")
    with open(wavefront_header[0], "w") as header:
        header.write(s[:entry] + "\n".join(shims + aliases) + "\n")
