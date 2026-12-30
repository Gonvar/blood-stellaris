CC      := clang
CFLAGS  := -arch arm64 -mmacosx-version-min=14.0 -O2 -g0 -std=gnu11 -Wall -Wextra -Werror
BUILD   := ../build
DYLIB   := $(BUILD)/libstellaris_hook.dylib
TESTS   := test_hook test_perf test_play test_mesh test_inst test_gl test_gfx test_target libblood_stub.dylib
PLAY    := play.c fps_meter.c gl_opt.c mtl_prof.m
MESH    := mesh_opt.c mesh_inst.c
GUI     := gui_batch.c gui_thunks.S
GFX     := gfx_opt.c gfx_thunks.S
LIBS    := -lobjc
PERF    := perf_kernels.c battle_opt.c perf_thunks.S

all: $(DYLIB)

$(DYLIB): arm64_hook.c hook_shim.c thunk.S $(PERF) $(PLAY) $(MESH) $(GUI) $(GFX) gui_batch.h gfx_opt.h arm64_hook.h perf.h play.h fps_meter.h gl_opt.h mtl_prof.h mesh_opt.h mesh_batch_impl.h mesh_inst.h mesh_inst_impl.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -dynamiclib -install_name @rpath/$(notdir $@) \
	    -o $@ arm64_hook.c hook_shim.c thunk.S $(PERF) $(PLAY) $(MESH) $(GUI) $(GFX) $(LIBS)

test_hook: test_hook.c test_funcs.S arm64_hook.c arm64_hook.h
	$(CC) $(CFLAGS) -o $@ test_hook.c test_funcs.S arm64_hook.c

test_perf: test_perf.c $(PERF) arm64_hook.c arm64_hook.h perf.h
	$(CC) $(CFLAGS) -o $@ test_perf.c $(PERF) arm64_hook.c

test_play: test_play.c $(PLAY) $(PERF) arm64_hook.c arm64_hook.h perf.h play.h fps_meter.h gl_opt.h mtl_prof.h
	$(CC) $(CFLAGS) -o $@ test_play.c $(PLAY) $(PERF) arm64_hook.c $(LIBS)

test_mesh: test_mesh.c $(MESH) arm64_hook.c arm64_hook.h mesh_opt.h mesh_batch_impl.h mesh_inst.h mesh_inst_impl.h
	$(CC) $(CFLAGS) -o $@ test_mesh.c $(MESH) arm64_hook.c

test_inst: test_inst.c mesh_inst.c arm64_hook.c arm64_hook.h mesh_opt.h mesh_inst.h
	$(CC) $(CFLAGS) -Wno-deprecated-declarations -o $@ test_inst.c mesh_inst.c arm64_hook.c -framework OpenGL

test_gl: test_gl.c $(GUI) gui_batch.h gl_opt.c fps_meter.c mtl_prof.m arm64_hook.c arm64_hook.h gl_opt.h mtl_prof.h fps_meter.h
	$(CC) $(CFLAGS) -Wno-deprecated-declarations -o $@ test_gl.c $(GUI) gl_opt.c fps_meter.c \
	    mtl_prof.m arm64_hook.c -framework OpenGL $(LIBS)

test_gfx: test_gfx.c $(GFX) arm64_hook.c arm64_hook.h gfx_opt.h mesh_opt.h
	$(CC) $(CFLAGS) -o $@ test_gfx.c $(GFX) arm64_hook.c

test_target: test_target.c test_funcs.S
	$(CC) $(CFLAGS) -o $@ test_target.c test_funcs.S

libblood_stub.dylib: test_blood_stub.c
	$(CC) $(CFLAGS) -dynamiclib -o $@ $<

test: $(DYLIB) $(TESTS)
	./run_tests.sh

clean:
	rm -f $(DYLIB) $(TESTS)

.PHONY: all test clean
