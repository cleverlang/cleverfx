// nedo_sim: NeDO (Neural Deformable Optimizer) solver host for CleverFX.
//
//   nedo_sim sim SPEC.json OUTDIR          bake a simulation into CFXD0001 deform caches + stats.json
//   nedo_sim net-test WEIGHTS IN OUT        one network forward pass (tests/test_network_parity.py)
//   nedo_sim energy-test SPEC.json IN OUT   energy + gradient of given positions (tests)
//
// All per-iteration numerics run in the CleverLang kernels of src/gpu (compiled to
// out/nedo_step.metallib). The host owns topology, broad-phase contact detection, scheduling
// and file I/O.
#include "nedo_scene.h"

static NSArray<NSString *> *nedo_modules(void) { return @[@"network", @"energy", @"collision"]; }

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "usage: nedo_sim sim SPEC.json OUTDIR | net-test WEIGHTS IN OUT\n");
            return 2;
        }
        NSString *exe = [[NSString stringWithUTF8String:argv[0]] stringByResolvingSymlinksInPath];
        NSString *libDir = getenv("NEDO_LIB_DIR") ? @(getenv("NEDO_LIB_DIR")) : [exe stringByDeletingLastPathComponent];
        if (!strcmp(argv[1], "sim") && argc == 4) return nedo_run_sim(libDir, argv[2], argv[3]);
        NedoGpu *g = nedo_gpu_open(libDir, nedo_modules());
        if (!strcmp(argv[1], "net-test") && argc == 5) return nedo_net_test(g, argv[2], argv[3], argv[4]);
        fprintf(stderr, "nedo_sim: unknown command %s\n", argv[1]);
        return 2;
    }
}
