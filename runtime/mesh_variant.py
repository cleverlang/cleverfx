#!/usr/bin/env python3
"""Specialize the CleverLang integrator for hardware mesh hits before emitting Metal."""
from pathlib import Path
import shutil
import sys

engine, target = map(Path, sys.argv[1:])
shutil.copytree(engine / "src", target / "src", dirs_exist_ok=True)
shutil.copyfile(engine / "clever.toml", target / "clever.toml")
rt = target / "src/rt/rt.clvr"
source = rt.read_text()


def change(old, new, count=1):
    global source
    actual = source.count(old)
    if actual != count:
        raise ValueError(f"Expected {count} occurrences of {old!r}, found {actual}")
    source = source.replace(old, new)


# These payload words are written by hwrt_xform.py and match mesh_write_hit.
change("data Hit(val t: FastF32, val prim: U32)", """data Hit(val t: FastF32, val prim: U32,
    val geom: V3, val shading: V3, val tint: V3, val meshRough: FastF32, val meshMetal: FastF32,
    val leaf: FastF32)""")
change("Hit(best, bi)", "Hit(best, bi, vzero(), vzero(), vzero(), -1.0, -1.0, -1.0)", 2)

change("fun lerpFast(", """const M_MESH_PBR: U32 = 7u32

fun meshMat(m: &Mat, hit: &Hit): Mat {
  if (hit.meshRough < 0.0) {
    return Mat(m.ty, m.col, m.rough, m.a, m.aux, m.ior, m.strength, m.coatA, m.bumpAmp, m.bumpScale,
      m.aniso, m.sheen, m.sheenRough, m.sheenCol, m.sss)
  }
  val r = clamp01(m.rough * hit.meshRough)
  val canMix = hit.meshMetal >= 0.0 && (m.ty == M_PLASTIC || m.ty == M_METAL || m.ty == M_LAMBERT)
  val ty = if (!canMix) m.ty
    else if (hit.meshMetal <= 0.0) M_PLASTIC
    else if (hit.meshMetal >= 1.0) M_METAL
    else M_MESH_PBR
  // Clay's subsurface tint (aux) follows the glTF base colour too, so one clay material can
  // shade a whole character (skin, cloth, hair) from its per-primitive colours.
  leafVary(Mat(ty, mul(m.col, hit.tint), r, fmax(r * r, if (ty == M_GLASS) 0.000001 else 0.001),
    if (ty == M_CLAY) mul(m.aux, hit.tint) else m.aux, m.ior, m.strength, m.coatA, m.bumpAmp, if (ty == M_MESH_PBR) hit.meshMetal else m.bumpScale,
    m.aniso, m.sheen, m.sheenRough, m.sheenCol, m.sss), hit.leaf)
}

fun meshFace(hit: &Hit, geom: V3, ray: V3): V3 {
  val n = if (dot(geom, hit.geom) < 0.0) neg(hit.shading) else hit.shading
  if (dot(n, ray) < 0.0 && dot(n, geom) > 0.0) n else geom
}

fun lerpFast(""")
change("val m = loadMat(sc, ldu(sc, pb, 1u64))",
       "val m = meshMat(loadMat(sc, ldu(sc, pb, 1u64)), hit)", 4)
change("val ng0 = normalAt(sc, hit.prim, p)",
       "val ng0 = if (hit.meshRough >= 0.0) hit.geom else normalAt(sc, hit.prim, p)", 4)
change("wNrm = normalAt(sc, hit.prim, p)",
       "wNrm = if (hit.meshRough >= 0.0) hit.shading else normalAt(sc, hit.prim, p)")
change("val nn = waterNormal(sc, matBase(sc, ldu(sc, pb, 1u64)), p, ng0, d)",
       """val nn = if (hit.meshRough >= 0.0) {
        val face = meshFace(hit, geom, d)
        if (entering) face else neg(face)
      } else { waterNormal(sc, matBase(sc, ldu(sc, pb, 1u64)), p, ng0, d) }""", 4)
change("shadingNormal(m, geomN, p, d)",
       "shadingNormal(m, if (hit.meshRough >= 0.0) meshFace(hit, geomN, d) else geomN, p, d)", 2)
change("shadingNormal(m, n, p, d)",
       "shadingNormal(m, if (hit.meshRough >= 0.0) meshFace(hit, n, d) else n, p, d)")
change("(m.ty != M_CLAY || dot(ls.dir, geomN) > 0.0)",
       "((m.ty != M_CLAY && hit.meshRough < 0.0) || dot(ls.dir, geomN) > 0.0)", 2)
# Thin-sheet leaves scatter into both hemispheres of a mesh face: only reflection-side samples
# that dip below the face (shading-normal leaks) are terminated.
change("if (m.ty == M_CLAY && dot(d, geomN) <= 0.0)",
       "if ((m.ty == M_CLAY || hit.meshRough >= 0.0) && dot(d, geomN) <= 0.0)", 2)
change("if ((m.ty == M_CLAY || hit.meshRough >= 0.0) && dot(d, geomN) <= 0.0) { break }\n      // A leaf's transmitted",
       "if ((m.ty == M_CLAY || hit.meshRough >= 0.0) && dot(d, geomN) <= 0.0 && !(m.ty == M_LEAF && wo.z < 0.0)) { break }\n      // A leaf's transmitted")
change("m.ty == M_METAL && m.a < 0.005", "m.ty == M_METAL && m.a < 0.005 && hit.meshRough < 0.0")
change("if (m.ty == M_METAL) {\n              diffAlb", """if (m.ty == M_MESH_PBR) {
              diffAlb = scale(mul(tint, clamp3(m.col)), 1.0 - m.bumpScale)
              specAlb = add(scale(vs(0.04), 1.0 - m.bumpScale), scale(mul(tint, clamp3(m.col)), m.bumpScale))
            } else if (m.ty == M_METAL) {
              diffAlb""")
change("fun bsdfEval(m:", "fun baseBsdfEval(m:")
change("fun bsdfSampleDir(m:", "fun baseBsdfSampleDir(m:")
change("fun brandColor(", """fun pbrLobe(m: &Mat, ty: U32): Mat {
  Mat(ty, m.col, m.rough, m.a, m.aux, m.ior, m.strength, m.coatA, m.bumpAmp, m.bumpScale,
    m.aniso, m.sheen, m.sheenRough, m.sheenCol, m.sss)
}

fun bsdfEval(m: &Mat, wi: V3, wo: V3): (V3, FastF32) {
  if (m.ty != M_MESH_PBR) { return baseBsdfEval(m, wi, wo) }
  val (d, pd) = baseBsdfEval(pbrLobe(m, M_PLASTIC), wi, wo)
  val (s, ps) = baseBsdfEval(pbrLobe(m, M_METAL), wi, wo)
  val metal = m.bumpScale
  (add(scale(d, 1.0 - metal), scale(s, metal)), (1.0 - metal) * pd + metal * ps)
}

fun bsdfSampleDir(m: &Mat, wi: V3, u0: FastF32, u1: FastF32, u2: FastF32): V3 {
  if (m.ty != M_MESH_PBR) { return baseBsdfSampleDir(m, wi, u0, u1, u2) }
  val metal = m.bumpScale
  if (u0 < metal) { return specSample(m, wi, u1, u2) }
  baseBsdfSampleDir(pbrLobe(m, M_PLASTIC), wi, (u0 - metal) / (1.0 - metal), u1, u2)
}

fun brandColor(""")
rt.write_text(source)
