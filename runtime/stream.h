/* NDJSON frame state and the mapping from .cfx order to packed scene order. */
#pragma once

typedef struct {
  PenCam base;
  float shift[2], bokeh, roll, shutter;
  BOOL shutterAuthored;
} PenStreamCam;

typedef struct {
  HwRtPose pose;
  simd_float3 color, aux; // aux: material words 5..7 (emission, glass absorption or clay SSS tint)
  float rough;
  BOOL hasColor, hasAux, hasRough;
  simd_float4x3 previous;
} PenStreamObject;

typedef struct {
  FILE *file;
  char *line;
  size_t capacity, lineNumber;
  NSData *order;
  PenStreamObject *objects;
  BOOL resetHistory;
  BOOL hasTime;
  float time;
  float exposure; // per-frame exposure multiplier ("exposure" key); 0 = the --exposure flag
  NSArray *overlay; // this frame's 2D overlay items ("overlay" key)
} PenStream;

enum { PEN_SCENE_WORDS = 65568, PEN_PRIM_WORDS = 20, PEN_MAT_WORDS = 12 };

// The child inherits no stream input. Read its stdout before waiting so binary
// scene data larger than the pipe buffer can drain.
static NSData *export_scene(const char *path, uint32_t w, uint32_t h, uint32_t ris, BOOL raw) {
  NSTask *task = [NSTask new];
  task.executableURL = [NSURL fileURLWithPath:cfx_core_path()];
  NSURL *sceneURL = [NSURL fileURLWithPath:@(path)];
  task.currentDirectoryURL = sceneURL.URLByDeletingLastPathComponent;
  task.arguments = @[@"--scene", sceneURL.lastPathComponent, @"--w", @(w).stringValue, @"--h", @(h).stringValue,
                     @"--ris", @(ris).stringValue, raw ? @"--dump-scene" : @"--dump-gpu-scene"];
  NSPipe *pipe = [NSPipe pipe];
  task.standardOutput = pipe;
  task.standardInput = NSFileHandle.fileHandleWithNullDevice;
  NSError *error = nil;
  if (![task launchAndReturnError:&error]) die(error.localizedDescription.UTF8String);
  NSData *result = [pipe.fileHandleForReading readDataToEndOfFile];
  [task waitUntilExit];
  return task.terminationStatus == 0 ? result : nil;
}

static NSData *stream_primitive_order(const char *path, const uint32_t *scene,
                                      uint32_t w, uint32_t h, uint32_t ris) {
  NSError *error = nil;
  NSString *source = [NSString stringWithContentsOfFile:@(path) encoding:NSUTF8StringEncoding error:&error];
  if (!source) die(error.localizedDescription.UTF8String);
  // Stamp each primitive with a material ID equal to its source ordinal, then
  // use the same exporter/BVH builder. Material choice doesn't affect bounds.
  // This handles coincident and repeated primitives, groups and implicit lights.
  NSSet *primitives = [NSSet setWithArray:@[@"sphere", @"box", @"rbox", @"cyl", @"torus", @"rect", @"plane"]];
  NSCharacterSet *spaces = [NSCharacterSet characterSetWithCharactersInString:@" \t\r"];
  NSMutableString *marked = [NSMutableString string];
  uint32_t count = 0;
  for (NSString *line in [source componentsSeparatedByString:@"\n"]) {
    NSString *statement = [line componentsSeparatedByString:@"#"].firstObject;
    NSMutableArray<NSString *> *tokens = [NSMutableArray array];
    for (NSString *token in [statement componentsSeparatedByCharactersInSet:spaces])
      if (token.length) [tokens addObject:token];
    NSString *kind = tokens.firstObject;
    if (!kind || [kind isEqualToString:@"material"]) continue;
    if ([primitives containsObject:kind]) {
      NSUInteger mat = [tokens indexOfObject:@"mat" inRange:NSMakeRange(1, tokens.count - 1)];
      if (mat == NSNotFound || mat + 1 >= tokens.count) die("could not mark a .cfx primitive");
      NSString *name = [NSString stringWithFormat:@"__stream_%u", count++];
      [marked appendFormat:@"material %@ lambert\n", name];
      tokens[mat + 1] = name;
    } else if ([kind isEqualToString:@"arealight"]) {
      count++; // the parser allocates one material for the light
    }
    [marked appendFormat:@"%@\n", [tokens componentsJoinedByString:@" "]];
  }
  if (count != scene[0]) die("stream primitive count differs from the scene export");
  NSString *tmpPat = [NSTemporaryDirectory() stringByAppendingPathComponent:@"cleverfx-order.XXXXXX"];
  char temp[PATH_MAX];
  strlcpy(temp, tmpPat.fileSystemRepresentation, sizeof(temp));
  int fd = mkstemp(temp);
  if (fd < 0) die("could not create temporary scene for primitive mapping");
  NSFileHandle *file = [[NSFileHandle alloc] initWithFileDescriptor:fd closeOnDealloc:YES];
  [file writeData:[marked dataUsingEncoding:NSUTF8StringEncoding]];
  [file closeFile];
  NSData *tagged = export_scene(temp, w, h, ris, YES);
  unlink(temp);
  const float *words = tagged.bytes;
  if (tagged.length < (64u + count * PEN_PRIM_WORDS) * sizeof(float) || words[0] != count)
    die("could not export .cfx primitive order");
  NSMutableData *order = [NSMutableData dataWithLength:count * sizeof(uint32_t)];
  uint32_t *indices = order.mutableBytes;
  if (count) memset(indices, 0xff, order.length);
  for (uint32_t pi = 0; pi < count; pi++) {
    uint32_t pb = 64u + pi * PEN_PRIM_WORDS;
    float tag = words[pb + 1u];
    if (!(tag >= 0 && tag < count && truncf(tag) == tag) || indices[(uint32_t)tag] != UINT32_MAX ||
        words[pb] != scene[pb] || words[pb + 2u] != scene[pb + 2u])
      die("invalid .cfx primitive mapping");
    for (uint32_t k = 4; k < PEN_PRIM_WORDS; k++) {
      // Torus axis is the one integer inside the geometry payload.
      float base = scene[pb] == 4u && k == 7u ? (float)scene[pb + k] : bits_f32(scene[pb + k]);
      if (words[pb + k] != base) die("marked scene changed .cfx primitive geometry");
    }
    indices[(uint32_t)tag] = pi;
  }
  return order;
}

static NSData *stream_source_order(uint32_t count) {
  NSMutableData *order = [NSMutableData dataWithLength:count * sizeof(uint32_t)];
  uint32_t *indices = order.mutableBytes;
  for (uint32_t i = 0; i < count; ++i) indices[i] = i;
  return order;
}

static void stream_error(const PenStream *stream, NSString *message) {
  fprintf(stderr, "cleverfx-rt: stream line %zu: %s\n", stream->lineNumber, message.UTF8String);
  exit(1);
}

static double stream_number(const PenStream *stream, id value, NSString *key) {
  if (![value isKindOfClass:NSNumber.class] || CFGetTypeID((__bridge CFTypeRef)value) == CFBooleanGetTypeID())
    stream_error(stream, [key stringByAppendingString:@" must be a number"]);
  double n = [value doubleValue];
  if (!isfinite(n) || !isfinite((float)n))
    stream_error(stream, [key stringByAppendingString:@" is outside the finite float range"]);
  return n;
}

static void stream_vector(const PenStream *stream, id value, NSString *key, float *out, NSUInteger size) {
  if (![value isKindOfClass:NSArray.class] || [value count] != size)
    stream_error(stream, [NSString stringWithFormat:@"%@ must be an array of %lu numbers", key, (unsigned long)size]);
  for (NSUInteger j = 0; j < size; j++) out[j] = (float)stream_number(stream, value[j], key);
}

static simd_float3 stream_vec3(const PenStream *stream, id value, NSString *key) {
  float v[3];
  stream_vector(stream, value, key, v, 3);
  return simd_make_float3(v[0], v[1], v[2]);
}

// Records are consumed in line order. Omitted values retain their current
// state, initialized by the base scene. pos is a world-space offset from its pivot.
static BOOL stream_next(PenStream *stream, PenStreamCam *camera) {
  ssize_t length;
  do {
    length = getline(&stream->line, &stream->capacity, stream->file);
    if (length < 0) {
      if (ferror(stream->file)) stream_error(stream, @"could not read the input");
      return NO;
    }
    stream->lineNumber++;
  } while (strspn(stream->line, " \t\r\n") == (size_t)length);
  @autoreleasepool {
    NSData *data = [NSData dataWithBytesNoCopy:stream->line length:(NSUInteger)length freeWhenDone:NO];
    NSError *error = nil;
    id record = [NSJSONSerialization JSONObjectWithData:data options:0 error:&error];
    if (![record isKindOfClass:NSDictionary.class]) stream_error(stream, error.localizedDescription ?: @"expected a JSON object");

    id cam = record[@"cam"];
    if (cam) {
      if (![cam isKindOfClass:NSDictionary.class]) stream_error(stream, @"cam must be an object");
      PenCam *c = &camera->base;
      if (cam[@"pos"]) {
        simd_float3 v = stream_vec3(stream, cam[@"pos"], @"cam.pos");
        c->px = v.x; c->py = v.y; c->pz = v.z;
      }
      if (cam[@"target"]) {
        simd_float3 v = stream_vec3(stream, cam[@"target"], @"cam.target");
        c->tx = v.x; c->ty = v.y; c->tz = v.z;
      }
      if (cam[@"focus"]) {
        simd_float3 v = stream_vec3(stream, cam[@"focus"], @"cam.focus");
        c->fx = v.x; c->fy = v.y; c->fz = v.z;
      }
      if (cam[@"lens"]) c->lensMm = stream_number(stream, cam[@"lens"], @"cam.lens");
      if (cam[@"fstop"]) c->fstop = stream_number(stream, cam[@"fstop"], @"cam.fstop");
      if (cam[@"shift"]) stream_vector(stream, cam[@"shift"], @"cam.shift", camera->shift, 2);
      if (cam[@"bokeh"]) camera->bokeh = stream_number(stream, cam[@"bokeh"], @"cam.bokeh");
      if (cam[@"shutter"]) {
        camera->shutter = stream_number(stream, cam[@"shutter"], @"cam.shutter");
        if (camera->shutter < 0.0f || camera->shutter > 1.0f)
          stream_error(stream, @"cam.shutter must be between 0 and 1");
        camera->shutterAuthored = YES;
      }
      if (cam[@"roll"]) camera->roll = stream_number(stream, cam[@"roll"], @"cam.roll");
      if (!(c->lensMm > 0.0f) || c->fstop < 0.0f)
        stream_error(stream, @"cam requires lens > 0 and fstop >= 0");
      simd_float3 view = simd_make_float3(c->tx - c->px, c->ty - c->py, c->tz - c->pz);
      if (!isfinite(simd_length_squared(view)) || simd_length_squared(view) == 0.0f)
        stream_error(stream, @"cam.pos and cam.target must define a finite view direction");
    }

    id overlay = record[@"overlay"];
    if (overlay && ![overlay isKindOfClass:NSArray.class]) stream_error(stream, @"overlay must be an array");
    stream->overlay = overlay;

    id time = record[@"time"];
    stream->hasTime = time != nil;
    if (time) stream->time = stream_number(stream, time, @"time");

    id exposure = record[@"exposure"];
    if (exposure) {
      double e = stream_number(stream, exposure, @"exposure");
      if (!(e > 0)) stream_error(stream, @"exposure must be > 0");
      stream->exposure = (float)e;
    }

    id objs = record[@"objs"];
    if (objs && ![objs isKindOfClass:NSArray.class]) stream_error(stream, @"objs must be an array");
    const uint32_t *order = stream->order.bytes;
    for (id obj in objs) {
      if (![obj isKindOfClass:NSDictionary.class]) stream_error(stream, @"each objs entry must be an object");
      double i = stream_number(stream, obj[@"i"], @"objs.i");
      if (i < 0 || i >= stream->order.length / sizeof(uint32_t) || trunc(i) != i)
        stream_error(stream, @"objs.i must be a valid .cfx primitive index");
      PenStreamObject *o = &stream->objects[order[(uint32_t)i]];
      if (obj[@"pos"]) o->pose.pos = stream_vec3(stream, obj[@"pos"], @"objs.pos");
      if (obj[@"rot"]) o->pose.rot = stream_vec3(stream, obj[@"rot"], @"objs.rot");
      if (obj[@"scale"]) {
        simd_float3 scale = stream_vec3(stream, obj[@"scale"], @"objs.scale");
        simd_float3 inv = 1.0f / scale;
        if (!isfinite(inv.x) || !isfinite(inv.y) || !isfinite(inv.z))
          stream_error(stream, @"objs.scale must be invertible");
        o->pose.scale = scale;
      }
      if (obj[@"vis"]) {
        id vis = obj[@"vis"];
        double value = CFGetTypeID((__bridge CFTypeRef)vis) == CFBooleanGetTypeID()
          ? [vis boolValue] : stream_number(stream, vis, @"objs.vis");
        if (value != 0 && value != 1) stream_error(stream, @"objs.vis must be 0 or 1");
        stream->resetHistory |= o->pose.visible != (value != 0);
        o->pose.visible = value != 0;
      }
      if (obj[@"col"]) {
        simd_float3 color = stream_vec3(stream, obj[@"col"], @"objs.col");
        stream->resetHistory |= !o->hasColor || simd_any(o->color != color);
        o->color = color;
        o->hasColor = YES;
      }
      // Emission and roughness animate without resetting temporal history (lamps flicker every frame).
      id aux = obj[@"em"] ?: obj[@"aux"];
      if (aux) {
        o->aux = stream_vec3(stream, aux, obj[@"em"] ? @"objs.em" : @"objs.aux");
        o->hasAux = YES;
      }
      if (obj[@"rough"]) {
        o->rough = (float)stream_number(stream, obj[@"rough"], @"objs.rough");
        o->hasRough = YES;
      }
    }
  }
  return YES;
}

static void stream_write_vec3(uint32_t *words, simd_float3 v) {
  words[0] = f32_bits(v.x); words[1] = f32_bits(v.y); words[2] = f32_bits(v.z);
}

static uint32_t stream_material_first(const uint32_t *base) {
  return (PEN_SCENE_WORDS - base[5] + PEN_MAT_WORDS - 1) / PEN_MAT_WORDS;
}

static void stream_update_light(uint32_t *light, uint32_t *primitive, const uint32_t *baseLight,
                                HwRtPose pose, simd_float4x3 world, simd_float3 origin) {
  if (!pose.visible) {
    memset(light + 2, 0, 3 * sizeof(uint32_t));
    light[14] = 0;
    return;
  }
  simd_float3x3 linear = {{world.columns[0], world.columns[1], world.columns[2]}};
  stream_write_vec3(light + 5, world.columns[3] + simd_mul(linear, sc_v3(baseLight, 5) - origin));
  if (light[0] == 0u) {
    simd_float3 s = simd_abs(pose.scale);
    if (s.x != s.y || s.x != s.z) {
      // The direct sampler models spheres. Let BSDF hits sample this ellipsoid.
      light[14] = 0;
      primitive[3] = 0xFFFFFFu;
      return;
    }
    light[8] = light[19] = f32_bits(bits_f32(baseLight[8]) * s.x);
    light[14] = f32_bits(bits_f32(baseLight[14]) * s.x * s.x);
  } else {
    simd_float3 u = simd_mul(linear, sc_v3(baseLight, 8));
    simd_float3 v = simd_mul(linear, sc_v3(baseLight, 11));
    simd_float3 cross = simd_cross(u, v);
    float area = 4.0f * simd_length(cross);
    stream_write_vec3(light + 8, u);
    stream_write_vec3(light + 11, v);
    if (area > 0.0f) stream_write_vec3(light + 15, cross * (4.0f / area));
    light[14] = f32_bits(bits_f32(baseLight[14]) * bits_f32(baseLight[18]) * area);
    light[18] = f32_bits(area > 0.0f ? 1.0f / area : 0.0f);
    light[19] = f32_bits(simd_length(u) + simd_length(v));
  }
}

static void stream_apply(PenStream *stream, const HwRtAccel *hwrt, int slot,
                         const uint32_t *base, uint32_t *scene, BOOL first) {
  memcpy(scene, base, PEN_SCENE_WORDS * sizeof(*scene));
  for (uint32_t pi = 0; pi < base[0]; pi++) {
    PenStreamObject *object = &stream->objects[pi];
    uint32_t pb = 64u + pi * PEN_PRIM_WORDS;
    simd_float3 origin = primitive_origin(base, pb + 4u, base[pb]);
    simd_float4x3 world = pose_matrix(origin, object->pose, pose_rotation(object->pose));
    hwrt_set_instance(hwrt, slot, pi, origin, primitive_mask(base, pb), object->pose,
                      first ? world : object->previous);
    object->previous = world;
    if (object->hasColor || object->hasAux || object->hasRough) {
      uint32_t material = stream_material_first(base) + pi;
      uint32_t *copy = scene + base[5] + material * PEN_MAT_WORDS;
      memcpy(copy, base + base[5] + base[pb + 1u] * PEN_MAT_WORDS, PEN_MAT_WORDS * sizeof(*copy));
      if (object->hasColor) stream_write_vec3(copy + 1, object->color);
      if (object->hasAux) stream_write_vec3(copy + 5, object->aux);
      if (object->hasRough) copy[4] = f32_bits(object->rough);
      scene[pb + 1u] = material;
    }
    uint32_t light = base[pb + 3u];
    if (light < base[1] && (!object->pose.visible || simd_any(object->pose.pos != 0.0f) ||
                           simd_any(object->pose.rot != 0.0f) || simd_any(object->pose.scale != 1.0f))) {
      uint32_t lb = base[4] + light * 20u;
      stream_update_light(scene + lb, scene + pb, base + lb, object->pose, world, origin);
    }
  }
}
