// HAL probe kernel (hand-written: the CleverLang compiler has no 3D texture or motion types yet).
// Orthographic rays along +z over world x,y in [-4,4]. Each ray marches the 3D f16 density
// volume occupying z in [0,3], then queries the two-key motion TLAS at params.time.
// image[i] = (shaded rgb, volume transmittance), ids[i] = user instance id or 0xffffffff.
#include <metal_stdlib>
#include <metal_raytracing>
using namespace metal;
using namespace metal::raytracing;

struct Params { uint w, h; float time; uint steps; };

kernel void hal_probe(uint2 gid [[thread_position_in_grid]],
                      acceleration_structure<instancing, instance_motion> scene [[buffer(0)]],
                      texture3d<half> volume [[texture(1)]], sampler smp [[sampler(2)]],
                      device const Params *params [[buffer(3)]], device float4 *image [[buffer(4)]],
                      device uint *ids [[buffer(5)]]) {
  Params p = *params;
  if (gid.x >= p.w || gid.y >= p.h) return;
  float2 xy = (float2(gid) + 0.5f) / float2(p.w, p.h) * 8.0f - 4.0f;
  float optical = 0.0f, dz = 3.0f / float(p.steps);
  for (uint s = 0; s < p.steps; s++) {
    float3 uvw = float3((xy + 4.0f) / 8.0f, (float(s) + 0.5f) / float(p.steps));
    optical += float(volume.sample(smp, uvw).r) * dz;
  }
  float transmittance = exp(-optical);
  intersector<triangle_data, instancing, instance_motion> it;
  it.assume_geometry_type(geometry_type::triangle);
  it.force_opacity(forced_opacity::opaque);
  ray r(float3(xy, -1.0f), float3(0.0f, 0.0f, 1.0f), 0.0f, 100.0f);
  auto hit = it.intersect(r, scene, 0xffu, p.time);
  float3 sky = mix(float3(0.10f, 0.12f, 0.16f), float3(0.35f, 0.42f, 0.55f), (xy.y + 4.0f) / 8.0f);
  float3 color = sky;
  uint id = 0xffffffffu;
  if (hit.type == intersection_type::triangle) {
    id = hit.user_instance_id;
    const float3 palette[4] = {float3(0.95f, 0.45f, 0.20f), float3(0.25f, 0.75f, 0.45f),
                               float3(0.30f, 0.50f, 0.95f), float3(0.90f, 0.85f, 0.30f)};
    float2 b = hit.triangle_barycentric_coord;
    color = palette[id & 3u] * (0.55f + 0.45f * (1.0f - b.x - b.y));
  }
  float3 fog = float3(0.85f, 0.70f, 0.50f);
  image[gid.y * p.w + gid.x] = float4(color * transmittance + fog * (1.0f - transmittance), transmittance);
  ids[gid.y * p.w + gid.x] = id;
}
