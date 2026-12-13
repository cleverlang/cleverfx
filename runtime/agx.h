/* AgX view transform (`--grade agx` / `--grade film-agx`): Blender's own "AgX Base sRGB" formation.
 *
 * Blender 4.x/5.x (EaryChow's AgX, after Troy Sobotka) forms the image as
 *   linear Rec.709 -> linear FilmLight E-Gamut -> lg2 allocation [-12.47393, 12.5260688117]
 *   -> AgX_Base_sRGB.cube (57^3, tetrahedral) -> Rec.1886 (2.4 power) -> sRGB display encoding.
 * The 3D LUT is read from the installed Blender (it is not vendored here); CFX_AGX_LUT overrides
 * the path. tools/test_agx.py checks the GPU output against Blender's OCIO transform. */
#pragma once

static NSString *agx_lut_path(void) {
  const char *env = getenv("CFX_AGX_LUT");
  if (env && *env && [NSFileManager.defaultManager fileExistsAtPath:@(env)]) return @(env);
  NSString *bundled = cfx_data_path(@"luts/AgX_Base_sRGB.cube");
  if (bundled) return bundled;
  NSArray<NSString *> *roots = @[@"/Applications/Blender.app/Contents/Resources"];
  for (NSString *root in roots) {
    NSArray<NSString *> *versions = [[NSFileManager.defaultManager contentsOfDirectoryAtPath:root error:NULL]
                                     sortedArrayUsingSelector:@selector(compare:)];
    for (NSString *v in versions.reverseObjectEnumerator) {
      NSString *p = [root stringByAppendingFormat:@"/%@/datafiles/colormanagement/luts/AgX_Base_sRGB.cube", v];
      if ([NSFileManager.defaultManager fileExistsAtPath:p]) return p;
    }
  }
  return nil;
}

// A .cube 3D LUT as float4 texels, red fastest; *size receives the edge length.
static id<MTLBuffer> agx_load_lut(id<MTLDevice> dev, uint32_t *size) {
  NSString *path = agx_lut_path();
  if (!path) die("--grade agx needs Blender's AgX_Base_sRGB.cube (install Blender or set CFX_AGX_LUT)");
  FILE *f = fopen(path.fileSystemRepresentation, "r");
  if (!f) die("could not open the AgX LUT");
  char line[256];
  uint32_t n = 0, count = 0;
  float *texels = NULL;
  while (fgets(line, sizeof(line), f)) {
    if (!strncmp(line, "LUT_3D_SIZE", 11)) {
      n = (uint32_t)atoi(line + 11);
      if (n < 2 || n > 128) die("bad AgX LUT size");
      texels = calloc((size_t)n * n * n * 4, sizeof(float));
      if (!texels) die("could not allocate the AgX LUT");
      continue;
    }
    float r, g, b;
    if (!texels || (line[0] != '-' && line[0] != '.' && (line[0] < '0' || line[0] > '9'))) continue;
    if (sscanf(line, "%f %f %f", &r, &g, &b) != 3) continue;
    if (count >= n * n * n) die("AgX LUT has too many entries");
    float *t = texels + (size_t)count++ * 4;
    t[0] = r; t[1] = g; t[2] = b; t[3] = 1.0f;
  }
  fclose(f);
  if (!n || count != n * n * n) die("AgX LUT is incomplete");
  id<MTLBuffer> buf = [dev newBufferWithBytes:texels length:(size_t)count * 4 * sizeof(float)
                                      options:MTLResourceStorageModeShared];
  free(texels);
  if (!buf) die("could not upload the AgX LUT");
  *size = n;
  return buf;
}
