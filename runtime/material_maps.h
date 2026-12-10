/* Material-level PBR texture maps.
 *
 *   material NAME plastic|metal|clay ... [albedomap "a.png"] [normalmap "n.png"] [roughmap "r.png"]
 *                                        [texscale S] [triplanar 1]
 *
 * The maps shade every mesh instance and .cfxtake body that uses the material and has no maps of
 * its own (a mesh's own `tex`/`norm`/`rough` win). `triplanar` projects them along the three
 * axes (world space for scene meshes, object space for take bodies), and `texscale` repeats
 * them per UV unit or, with triplanar, per metre. PNG and JPEG are accepted.
 *
 * Materials are numbered like the scene core numbers them (and like optics.h counts them): one
 * implicit material for every `arealight` and every `mesh` without `mat`, plus each `material`
 * statement, in file order. A primitive's material index is scene word 64 + 20 * prim + 1.
 */
#pragma once

typedef struct {
  int32_t albedoTex, normalTex, roughTex;
  uint32_t flags;   // MESH_TRIPLANAR | MESH_ROUGH_RED
  float scale;
  BOOL any;
} MaterialMaps;

static NSMutableData *g_material_maps;      // MaterialMaps per scene material index
static NSArray<NSDictionary *> *g_material_paths; // parsed map paths, same indexing

static NSArray<NSString *> *mm_tokens(NSString *line) {
  NSMutableArray<NSString *> *tokens = [NSMutableArray array];
  NSUInteger i = 0, n = line.length;
  while (i < n) {
    unichar c = [line characterAtIndex:i];
    if (c == '#') break;
    if (c == ' ' || c == '\t' || c == '\r') { ++i; continue; }
    NSMutableString *token = [NSMutableString string];
    if (c == '"') {
      while (++i < n) {
        c = [line characterAtIndex:i];
        if (c == '"') { ++i; break; }
        if (c == '\\' && i + 1 < n) c = [line characterAtIndex:++i];
        [token appendFormat:@"%C", c];
      }
    } else {
      NSUInteger start = i;
      while (i < n && (c = [line characterAtIndex:i]) != ' ' && c != '\t' && c != '\r' && c != '#') ++i;
      [token appendString:[line substringWithRange:NSMakeRange(start, i - start)]];
    }
    [tokens addObject:token];
  }
  return tokens;
}

static int32_t material_texture(MeshUpload *upload, NSString *path, BOOL srgb) {
  NSArray *key = @[@(srgb), path];
  NSNumber *cached = upload->textureIndices[key];
  if (cached) return cached.intValue;
  NSUInteger index = upload->textures.count;
  if (index == MESH_TEXTURE_CAPACITY) die("mesh texture limit exceeded");
  CGImageSourceRef source = CGImageSourceCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path], NULL);
  id<MTLTexture> texture = pen_load_texture_source(upload->device, source, srgb, NO);
  if (!texture) mesh_error(path, @"could not load material texture map (PNG or JPEG)");
  upload->textureIndices[key] = @(index);
  [upload->textures addObject:texture];
  return (int32_t)index;
}

// Parse the maps of every material; textures load lazily (material_maps_resolve) the first
// time a mesh or take body uses the material. Paths resolve like mesh paths.
static void material_maps_parse(const char *scenePath, NSString *assetBase) {
  g_material_maps = [NSMutableData data];
  g_material_paths = @[];
  NSString *source = [NSString stringWithContentsOfFile:@(scenePath) encoding:NSUTF8StringEncoding error:NULL];
  if (!source) return;
  NSMutableArray *pending = [NSMutableArray array];
  for (NSString *statement in [source componentsSeparatedByString:@"\n"]) {
    NSArray<NSString *> *t = mm_tokens(statement);
    NSString *kind = t.firstObject;
    if (!kind) continue;
    BOOL counts = [kind isEqualToString:@"arealight"] || [kind isEqualToString:@"material"];
    if ([kind isEqualToString:@"mesh"]) {
      counts = YES;
      for (NSUInteger k = 1; k < t.count; ++k) {
        NSString *key = t[k];
        if ([key isEqualToString:@"mat"]) { counts = NO; break; }
        if ([@[@"pos", @"rot", @"scale"] containsObject:key]) k += 3;
        else if (![key isEqualToString:@"nosmooth"]) ++k;
      }
    }
    if (!counts) continue;
    NSMutableDictionary *maps = [NSMutableDictionary dictionary];
    if ([kind isEqualToString:@"material"]) {
      for (NSUInteger k = 3; k + 1 < t.count; ++k) {
        NSString *key = t[k];
        if ([@[@"albedomap", @"normalmap", @"roughmap"] containsObject:key]) maps[key] = mesh_path(assetBase, t[++k]);
        else if ([key isEqualToString:@"texscale"]) maps[key] = @(t[++k].floatValue);
        else if ([key isEqualToString:@"triplanar"]) maps[key] = @(t[++k].intValue != 0);
      }
    }
    [pending addObject:maps];
  }
  g_material_maps.length = pending.count * sizeof(MaterialMaps);
  MaterialMaps *table = g_material_maps.mutableBytes;
  g_material_paths = pending;
  for (NSUInteger i = 0; i < pending.count; ++i) table[i] = (MaterialMaps){-2, -2, -2, 0, 1, NO};
}

// The maps of scene material `mi`, loading its textures on first use.
static MaterialMaps material_maps_resolve(MeshUpload *upload, uint32_t mi) {
  MaterialMaps none = {-1, -1, -1, 0, 1, NO};
  if (!g_material_maps || mi >= g_material_maps.length / sizeof(MaterialMaps)) return none;
  MaterialMaps *m = (MaterialMaps *)g_material_maps.mutableBytes + mi;
  if (m->albedoTex != -2) return *m;
  NSDictionary *maps = g_material_paths[mi];
  NSString *a = maps[@"albedomap"], *n = maps[@"normalmap"], *r = maps[@"roughmap"];
  *m = none;
  if (a) m->albedoTex = material_texture(upload, a, YES);
  if (n) m->normalTex = material_texture(upload, n, NO);
  if (r) { m->roughTex = material_texture(upload, r, NO); m->flags |= MESH_ROUGH_RED; }
  if ([maps[@"triplanar"] boolValue]) m->flags |= MESH_TRIPLANAR;
  float scale = maps[@"texscale"] ? [maps[@"texscale"] floatValue] : 1.0f;
  if (!(scale > 0) || !isfinite(scale)) mesh_error(@"material", @"texscale must be positive");
  m->scale = scale;
  m->any = a || n || r;
  return *m;
}

// Give a mesh instance (or a take body, objectSpace) the maps of primitive pi's material.
static void mesh_apply_material_maps(MeshUpload *upload, MeshInfo *info, const uint32_t *sc, uint32_t pi,
                                     BOOL objectSpace) {
  if (pi >= sc[0]) return;
  MaterialMaps m = material_maps_resolve(upload, sc[64u + pi * 20u + 1u]);
  if (!m.any) return;
  BOOL own = info->albedoTex >= 0 || info->normalTex >= 0 || info->roughTex >= 0;
  if (!own) {
    info->albedoTex = m.albedoTex;
    info->normalTex = m.normalTex;
    info->roughTex = m.roughTex;
    info->flags = (info->flags & ~MESH_ROUGH_RED) | (m.flags & MESH_ROUGH_RED);
  }
  info->flags |= (m.flags & MESH_TRIPLANAR) | (objectSpace ? MESH_OBJECT_SPACE : 0);
  float scale = m.scale;
  memcpy(&info->reserved, &scale, sizeof(scale));
}
