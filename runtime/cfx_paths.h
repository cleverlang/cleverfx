/* Relocatable runtime asset/metallib/OIDN lookup and --sandbox realpath() asset jail. */
#pragma once
#include <mach-o/dyld.h>
#include <limits.h>
#include <stdlib.h>

static BOOL g_cfx_sandbox = NO;
static NSString *g_cfx_jail_root = nil;
static NSString *g_cfx_jail_work = nil;
static NSString *g_cfx_jail_shared = nil; // bundled read-only assets, from the launcher

static NSString *cfx_canonical_path(NSString *path) {
  if (!path || !path.length) return nil;
  char resolved[PATH_MAX];
  if (realpath(path.fileSystemRepresentation, resolved)) {
    return [NSString stringWithUTF8String:resolved];
  }
  // File may not exist yet: canonicalize parent directory + filename.
  NSString *parent = path.stringByDeletingLastPathComponent;
  NSString *name = path.lastPathComponent;
  if (parent.length && realpath(parent.fileSystemRepresentation, resolved)) {
    return [[NSString stringWithUTF8String:resolved] stringByAppendingPathComponent:name];
  }
  return path.stringByStandardizingPath.stringByResolvingSymlinksInPath;
}

static NSString *cfx_exe_dir(void) {
  static NSString *dir = nil;
  if (dir) return dir;
  uint32_t sz = 0;
  _NSGetExecutablePath(NULL, &sz);
  char *buf = malloc(sz + 1);
  if (buf && _NSGetExecutablePath(buf, &sz) == 0) {
    char resolved[PATH_MAX];
    const char *p = realpath(buf, resolved) ? resolved : buf;
    dir = [[NSString stringWithUTF8String:p] stringByDeletingLastPathComponent];
  } else {
    dir = @".";
  }
  free(buf);
  return dir;
}

static NSString *cfx_metallib_path(NSString *pathOrName) {
  NSString *base = pathOrName.lastPathComponent;
  NSFileManager *fm = NSFileManager.defaultManager;
  const char *envDir = getenv("CFX_METALLIB_DIR");
  if (envDir && *envDir) {
    NSString *p = [@(envDir) stringByAppendingPathComponent:base];
    if ([fm fileExistsAtPath:p]) return p;
  }
  NSString *exe = cfx_exe_dir();
  NSArray<NSString *> *candidates = @[
    [[exe stringByAppendingPathComponent:@"../share/cleverfx/metallib"] stringByAppendingPathComponent:base],
    [[exe stringByAppendingPathComponent:@"build"] stringByAppendingPathComponent:base],
    [@"out/build" stringByAppendingPathComponent:base],
    pathOrName,
  ];
  for (NSString *c in candidates) {
    NSString *std = c.stringByStandardizingPath;
    if ([fm fileExistsAtPath:std]) return std;
  }
  return pathOrName;
}

static NSString *cfx_core_path(void) {
  NSFileManager *fm = NSFileManager.defaultManager;
  const char *env = getenv("CFX_CORE_BIN");
  if (env && *env && [fm isExecutableFileAtPath:@(env)]) return @(env);
  NSString *exe = cfx_exe_dir();
  NSArray<NSString *> *candidates = @[
    [exe stringByAppendingPathComponent:@"cleverfx_core"],
    @"out/cleverfx_core",
  ];
  for (NSString *c in candidates) {
    NSString *std = c.stringByStandardizingPath;
    if ([fm isExecutableFileAtPath:std]) return std;
  }
  return @"out/cleverfx_core";
}

static NSString *cfx_data_path(NSString *rel) {
  NSFileManager *fm = NSFileManager.defaultManager;
  const char *envDir = getenv("CFX_SHARE_DIR");
  if (envDir && *envDir) {
    NSString *p = [@(envDir) stringByAppendingPathComponent:rel];
    if ([fm fileExistsAtPath:p]) return p;
  }
  NSString *exe = cfx_exe_dir();
  NSArray<NSString *> *candidates = @[
    [[exe stringByAppendingPathComponent:@"../share/cleverfx"] stringByAppendingPathComponent:rel],
    [[exe stringByAppendingPathComponent:@"build"] stringByAppendingPathComponent:rel.lastPathComponent],
    [@"out/build" stringByAppendingPathComponent:rel.lastPathComponent],
  ];
  for (NSString *c in candidates) {
    NSString *std = c.stringByStandardizingPath;
    if ([fm fileExistsAtPath:std]) return std;
  }
  return nil;
}

static BOOL cfx_path_within(NSString *root, NSString *target) {
  if (!root || !root.length || !target || !target.length) return NO;
  if ([target isEqualToString:root]) return YES;
  NSString *prefix = [root hasSuffix:@"/"] ? root : [root stringByAppendingString:@"/"];
  return [target hasPrefix:prefix];
}

static void cfx_sandbox_configure(BOOL enabled, NSString *assetRoot, NSString *workDir) {
  g_cfx_sandbox = enabled;
  g_cfx_jail_root = assetRoot ? cfx_canonical_path(assetRoot) : nil;
  if (!workDir) {
    const char *envWork = getenv("CFX_SANDBOX_WORK");
    if (envWork && *envWork) workDir = @(envWork);
  }
  g_cfx_jail_work = workDir ? cfx_canonical_path(workDir) : nil;
  const char *envShared = getenv("CFX_SANDBOX_SHARED");
  g_cfx_jail_shared = envShared && *envShared ? cfx_canonical_path(@(envShared)) : nil;
}

static NSString *cfx_jail_check(NSString *path, const char *what) {
  if (!g_cfx_sandbox || !path || !path.length) return path;
  NSString *canon = cfx_canonical_path(path);
  if (cfx_path_within(g_cfx_jail_root, canon) || cfx_path_within(g_cfx_jail_work, canon) ||
      cfx_path_within(g_cfx_jail_shared, canon)) {
    return canon;
  }
  fprintf(stderr, "cleverfx-rt: sandbox: refused %s read of '%s' (resolves to '%s', outside asset root '%s')\n",
          what ? what : "asset", path.UTF8String, canon.UTF8String,
          g_cfx_jail_root ? g_cfx_jail_root.UTF8String : "(none)");
  exit(1);
}
