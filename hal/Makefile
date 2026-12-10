# CleverFX v3 thin GPU HAL.
#   make metal        build/libcfx_hal_metal.a + tests/test_hal_metal (macOS)
#   make test-metal   run the hardware test, writes out/hal_metal.png
#   make vulkan       build/libcfx_hal_vulkan.a + tests/test_hal_vulkan
#   make test-vulkan  run it (VK_ICD=<icd.json>; macOS default: the emulator Lavapipe)
#   make test-clever  src/hal/gpu_hal.clvr -> `clever c --caps=host`, ABI-checked against
#                     cfx_hal.h, linked with each archive and run (gpuHalSmoke)
#   make loc          line counts of the HAL sources
CLEVER ?= /Users/betterclever/projects/clever/worktrees/gpu-reg-lean/.lake/build/bin/clever
CLEVER_STAGES ?= /Users/betterclever/projects/clever/worktrees/gpu-graphics-stages/.lake/build/bin/clever
SHADOW ?= /Users/betterclever/projects/clever/worktrees/gpu-graphics-stages/tests/gpu/hwrt_shadow_query.clvr
ifeq ($(shell uname -s),Darwin)
  # The Android emulator ships glslangValidator without the executable bit; use a copy.
  GLSLANG ?= build/glslangValidator
else
  GLSLANG ?= glslangValidator
endif
VK_SDK ?= /Users/betterclever/projects/clever/clever-world/packages/clever-vulkan-rt/build/sdk/include
VK_LOADER ?= $(HOME)/Library/Android/sdk/emulator/lib64/vulkan/libvulkan.dylib
PKG_CONFIG ?= pkg-config
JSON_CFLAGS := $(shell $(PKG_CONFIG) --cflags json-c)
JSON_LIBS := $(shell $(PKG_CONFIG) --libs json-c)
CC ?= cc
WARN := -Wall -Wextra -Werror -Wno-missing-field-initializers
CFLAGS ?= -O2 -g
CPPFLAGS += -Iinclude -Icommon $(JSON_CFLAGS)
UNAME := $(shell uname -s)
ifeq ($(UNAME),Darwin)
  VK_ICD ?= $(dir $(VK_LOADER))lvp_icd.json
  VK_CFLAGS ?= -I$(VK_SDK)
  # The emulator loader's install name is @rpath/libvulkan.1.dylib: link a same-named symlink.
  VK_LIBS ?= -Lbuild -lvulkan.1 -Wl,-rpath,@loader_path/../build
  VK_DEPS := build/libvulkan.1.dylib
else
  VK_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags vulkan 2>/dev/null)
  VK_LIBS ?= -lvulkan -ldl
endif
METAL_FRAMEWORKS := -framework Metal -framework MetalFX -framework AVFoundation -framework CoreMedia \
  -framework CoreVideo -framework Accelerate -framework Foundation

.PHONY: metal vulkan test-metal test-vulkan test-clever loc clean
METAL_SHADERS := build/shadow.metallib build/hal_probe.metallib build/hal_raster.metallib
SPIRV_SHADERS := build/shadow.spv build/hal_probe.spv build/hal_raster.spv
metal: build/libcfx_hal_metal.a tests/test_hal_metal $(METAL_SHADERS)
vulkan: build/libcfx_hal_vulkan.a tests/test_hal_vulkan $(SPIRV_SHADERS)

build out:
	mkdir -p $@
build/hal_common.o: common/hal_common.c common/hal_internal.h include/cfx_hal.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 $(WARN) -fPIC -c $< -o $@
build/hal_metal.o: metal4/hal_metal.m common/hal_internal.h include/cfx_hal.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -fobjc-arc $(WARN) -fPIC -c $< -o $@
build/hal_vulkan.o: vulkan13/hal_vulkan.c common/hal_internal.h include/cfx_hal.h | build
	$(CC) $(CPPFLAGS) $(VK_CFLAGS) $(CFLAGS) -std=gnu11 $(WARN) -fPIC -c $< -o $@
build/libcfx_hal_metal.a: build/hal_common.o build/hal_metal.o
	$(AR) rcs $@ $^
build/libcfx_hal_vulkan.a: build/hal_common.o build/hal_vulkan.o
	$(AR) rcs $@ $^

# One test source for both drivers; it uses cfx_hal.h only.
tests/test_hal_metal: tests/test_hal.c build/libcfx_hal_metal.a
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 $(WARN) -DSHADER_EXT='"metallib"' $< build/libcfx_hal_metal.a \
	  $(JSON_LIBS) $(METAL_FRAMEWORKS) -lz -o $@
build/libvulkan.1.dylib: | build
	ln -sf $(VK_LOADER) $@
tests/test_hal_vulkan: tests/test_hal.c build/libcfx_hal_vulkan.a $(VK_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 $(WARN) -DSHADER_EXT='"spv"' $< build/libcfx_hal_vulkan.a \
	  $(JSON_LIBS) $(VK_LIBS) -lz -lm -o $@

# The ray-query kernel is CleverLang compiled by the gpu-graphics-stages compiler, with its reflection.
build/shadow.metal build/shadow.metallib.json: $(SHADOW) | build
	$(CLEVER_STAGES) metal $< --msl -o build/shadow.metal --emit-reflection build/shadow.metallib.json
# The compiler at this revision decorates function-local struct copies with Offset
# (VUID-StandaloneSpirv-None-10684); clever-vulkan-rt's offline spirv-layout pass gives them an
# undecorated type, keeping the descriptor ABI. Without the tool the raw module is used.
SPIRV_LAYOUT ?= /Users/betterclever/projects/clever/clever-world/packages/clever-vulkan-rt/build/spirv-layout
fix_layout = if [ -x "$(SPIRV_LAYOUT)" ]; then "$(SPIRV_LAYOUT)" $(1) $(2); else cp $(1) $(2); fi
build/shadow.spv build/shadow.spv.json: $(SHADOW) | build
	$(CLEVER_STAGES) spirv $< -o build/shadow.raw.spv --emit-reflection build/shadow.spv.json
	$(call fix_layout,build/shadow.raw.spv,build/shadow.spv)
build/%.metallib: build/%.metal
	xcrun -sdk macosx metal -std=metal4.0 -Werror -c $< -o build/$*.air
	xcrun -sdk macosx metallib build/$*.air -o $@
build/hal_probe.metal: shaders/hal_probe.metal | build
	cp $< $@
build/hal_probe.metallib.json: shaders/hal_probe.msl.json | build
	cp $< $@
build/hal_probe.metallib: build/hal_probe.metallib.json
build/glslangValidator: | build
	cp $(dir $(VK_LOADER))glslangValidator $@ && chmod +x $@
build/hal_probe.spv: shaders/hal_probe.comp shaders/hal_probe.spv.json $(filter build/%,$(GLSLANG)) | build
	$(GLSLANG) --target-env vulkan1.2 -V $< -o $@
	cp shaders/hal_probe.spv.json build/hal_probe.spv.json
build/shadow.metallib: build/shadow.metallib.json
build/hal_raster.metal build/hal_raster.metallib.json: shaders/hal_raster.clvr | build
	$(CLEVER_STAGES) metal $< --msl -o build/hal_raster.metal --emit-reflection build/hal_raster.metallib.json
build/hal_raster.spv build/hal_raster.spv.json: shaders/hal_raster.clvr | build
	$(CLEVER_STAGES) spirv $< -o build/hal_raster.raw.spv --emit-reflection build/hal_raster.spv.json
	$(call fix_layout,build/hal_raster.raw.spv,build/hal_raster.spv)
build/hal_raster.metallib: build/hal_raster.metallib.json

test-metal: metal | out
	./tests/test_hal_metal build out/hal_metal.png
test-vulkan: vulkan | out
	$(if $(VK_ICD),VK_DRIVER_FILES=$(VK_ICD)) ./tests/test_hal_vulkan build out/hal_vulkan.png

# The CleverLang wrapper, compiled for a C host and linked against the real archives.
build/clvr/gpu_hal.c: ../src/hal/gpu_hal.clvr ../clever.toml
	@mkdir -p build/clvr
	cd .. && $(CLEVER) c src/hal/gpu_hal.clvr --caps=host -o hal/build/clvr/gpu_hal.c
	python3 tests/abi_check.py $@ include/cfx_hal.h
build/clvr/gpu_hal.o: build/clvr/gpu_hal.c
	$(CC) $(CFLAGS) -std=gnu11 -w -c $< -o $@
build/clever_link_metal: tests/clever_link.c build/clvr/gpu_hal.o build/libcfx_hal_metal.a
	$(CC) $(CFLAGS) -std=gnu11 $(WARN) $^ $(JSON_LIBS) $(METAL_FRAMEWORKS) -lz -lm -o $@
build/clever_link_vulkan: tests/clever_link.c build/clvr/gpu_hal.o build/libcfx_hal_vulkan.a $(VK_DEPS)
	$(CC) $(CFLAGS) -std=gnu11 $(WARN) tests/clever_link.c build/clvr/gpu_hal.o build/libcfx_hal_vulkan.a \
	  $(JSON_LIBS) $(subst ../build,,$(VK_LIBS)) -lz -lm -o $@
test-clever: build/clever_link_metal build/clever_link_vulkan
	./build/clever_link_metal metal
	$(if $(VK_ICD),VK_DRIVER_FILES=$(VK_ICD)) ./build/clever_link_vulkan vulkan

loc:
	wc -l include/cfx_hal.h common/hal_internal.h common/hal_common.c metal4/hal_metal.m \
	  vulkan13/hal_vulkan.c ../src/hal/gpu_hal.clvr
clean:
	rm -rf build out tests/test_hal_metal tests/test_hal_vulkan tests/*.dSYM
