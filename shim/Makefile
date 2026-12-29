CC      := clang
CFLAGS  := -arch arm64 -mmacosx-version-min=14.0 -O2 -g0 -std=gnu11 -Wall -Wextra -Werror
BUILD   := ../build
DYLIB   := $(BUILD)/libstellaris_hook.dylib
TESTS   := test_hook test_perf test_play test_target libblood_stub.dylib
PLAY    := play.c fps_meter.c
PERF    := perf_kernels.c perf_thunks.S

all: $(DYLIB)

$(DYLIB): arm64_hook.c hook_shim.c thunk.S $(PERF) $(PLAY) arm64_hook.h perf.h play.h fps_meter.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -dynamiclib -install_name @rpath/$(notdir $@) \
	    -o $@ arm64_hook.c hook_shim.c thunk.S $(PERF) $(PLAY)

test_hook: test_hook.c test_funcs.S arm64_hook.c arm64_hook.h
	$(CC) $(CFLAGS) -o $@ test_hook.c test_funcs.S arm64_hook.c

test_perf: test_perf.c $(PERF) arm64_hook.c arm64_hook.h perf.h
	$(CC) $(CFLAGS) -o $@ test_perf.c $(PERF) arm64_hook.c

test_play: test_play.c $(PLAY) $(PERF) arm64_hook.c arm64_hook.h perf.h play.h fps_meter.h
	$(CC) $(CFLAGS) -o $@ test_play.c $(PLAY) $(PERF) arm64_hook.c

test_target: test_target.c test_funcs.S
	$(CC) $(CFLAGS) -o $@ test_target.c test_funcs.S

libblood_stub.dylib: test_blood_stub.c
	$(CC) $(CFLAGS) -dynamiclib -o $@ $<

test: $(DYLIB) $(TESTS)
	./run_tests.sh

clean:
	rm -f $(DYLIB) $(TESTS)

.PHONY: all test clean
