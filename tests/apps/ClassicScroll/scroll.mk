# Additional makefile for an explicitly instrumented, stage-only LSK. No public build target changes.
scroll_src := tests/apps/ClassicScroll
scroll_out := build/classic-scroll

.PHONY: classic-scroll
classic-scroll: $(scroll_out)/scroll.dylib

scroll_presenter := $(scroll_src)/private-host.c android/surface/src/common/protocol.c android/surface/src/common/touch_input.c
$(scroll_out)/private-host $(scroll_out)/private-host-android: $(scroll_presenter) tools/hostpresent/hostpresent.c
	@mkdir -p $(@D)
	$(scroll_cc) -std=c11 -O2 -Wall -Wextra -Werror -Iandroid/surface/src/common $(scroll_presenter) -o $@ $(scroll_threads)
$(scroll_out)/private-host: scroll_cc := $(CC)
$(scroll_out)/private-host: scroll_threads := -pthread
$(scroll_out)/private-host-android: scroll_cc := $(NDK_BIN)/aarch64-linux-android29-clang

$(scroll_out)/init.o: libsystem_kernel/src/init.c $(scroll_src)/scroll.mk
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -Dcadisplay_link_install_hooks=classic_scroll_install -c $< -o $@

$(scroll_out)/touch.o: $(scroll_src)/adapter.c $(scroll_src)/path.h libsystem_kernel/src/touch.c libsystem_kernel/src/touch.h $(scroll_src)/scroll.mk
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -Wall -Wextra -Werror -c $< -o $@

$(scroll_out)/revision.o: $(scroll_src)/revision.c $(scroll_src)/revision.h gpu/metal-plugin/layer_scene.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -Wall -Wextra -Werror -c $< -o $@

$(scroll_out)/revision-transport.o: $(scroll_src)/revision-transport.c $(scroll_src)/revision.h libsystem_kernel/src/ca_layer_transport.c
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -Wall -Wextra -Werror -c $< -o $@

$(scroll_out)/scroll.dylib: $(filter-out build/lsk/src/ca_layer_transport.o build/lsk/src/init.o build/lsk/src/touch.o,$(LSK_SRC_OBJS)) $(scroll_out)/init.o $(scroll_out)/touch.o $(scroll_out)/revision-transport.o $(scroll_out)/revision.o build/lsk/gen/stubs.o
	$(LD64) $(LSK_LD64_FLAGS) -o $@ $^
	@python3 -c 'import struct; f=open("$@", "r+b"); f.seek(8); f.write(struct.pack("<I", 0x80000002)); f.close()'
