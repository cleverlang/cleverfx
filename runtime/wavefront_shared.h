#ifndef CLEVERFX_WAVEFRONT_SHARED_H
#define CLEVERFX_WAVEFRONT_SHARED_H

// Each nonempty output queue requires a single reservation per threadgroup.
// The CleverLang Mat ABI in words (engine/src/rt/rt.clvr `data Mat`): 14 v2 words + 7 OpenPBR words.
enum { MAT_WORDS = 21 };

enum { WF_SIMD = 32, WF_GROUP = 128, WF_CAPACITY = 512 * 1024, WF_BRANCHES = 1 + 4 * 3 };

enum WfDispatch {
  WF_GENERATE, WF_ACTIVE, WF_EMIT, WF_GLASS, WF_OPAQUE, WF_SHADOW, WF_RESOLVE,
  WF_DISPATCH_COUNT
};

typedef struct {
  unsigned width, height, first, samples, seed;
  unsigned firstTile, tilesPerWave, stride, reset;
} WfParams;

// Structure-of-arrays columns. Float3 columns use Metal packed_float3.
enum {
  WF_PATH_WORDS = 3 + 3 + 3 + 1 + 3 + 2, // o, d, throughput, flags, radiance, hit
  WF_MESH_HIT_WORDS = 3,                 // triangle ID and two barycentric coordinates
  WF_MESH_SHADOW_SLOT = 18,
  WF_MESH_ACCUM_SLOT = 19,
  WF_ROOT_WORDS = 1 + 3 + 3 + 1 + 1,     // pixel, previous P/N, PDF, light weight sum
  WF_QUEUE_WORDS = 4,                   // continuation, emit, glass, opaque
  WF_SHADOW_WORDS = 3 + 3 + 1 + 3 + 1,  // o, d, tMax, contribution, path
  WF_DISPATCH_WORDS = 4,                 // Metal uint3 argument followed by item count
  WF_CONTROL_WORDS = WF_DISPATCH_COUNT * WF_DISPATCH_WORDS + 6
};

#endif
