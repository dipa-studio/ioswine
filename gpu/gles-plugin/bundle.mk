# No iOS SDK, Apple binary, translator or Android library in the guest link.
gles_src := gpu/gles-plugin
gles_out := build/gles-plugin
gles_bundle := $(gles_out)/IOSwineGLEngine.bundle
gles_wire_inc := -Igpu/gles-helper

.PHONY: gles-plugin
gles-plugin: $(gles_bundle)/Info.plist $(gles_bundle)/IOSwineGLEngine

$(gles_bundle)/Info.plist: $(gles_src)/Info.plist
	@mkdir -p $(@D)
	cp $< $@

$(gles_out)/engine.o: $(gles_src)/IOSwineGLEngine.c $(gles_src)/gles_abi.h $(gles_src)/dispatch_slots.h \
                      $(gles_src)/gles_client.h gpu/gles-helper/gles_wire.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) $(gles_wire_inc) -Wall -Wextra -Werror -c $< -o $@

$(gles_out)/dispatch.o: $(gles_src)/gles_dispatch.c $(gles_src)/gles_abi.h $(gles_src)/dispatch_slots.h \
                        $(gles_src)/gles_client.h gpu/gles-helper/gles_wire.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) $(gles_wire_inc) -Wall -Wextra -Werror -c $< -o $@

$(gles_out)/client.o: $(gles_src)/gles_client.c $(gles_src)/gles_abi.h $(gles_src)/dispatch_slots.h \
                      $(gles_src)/gles_client.h gpu/gles-helper/gles_wire.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) $(gles_wire_inc) -Wall -Wextra -Werror -c $< -o $@

$(gles_bundle)/IOSwineGLEngine: $(gles_out)/engine.o $(gles_out)/dispatch.o $(gles_out)/client.o \
                                $(wildcard $(gles_src)/stubs/*.tbd)
	@mkdir -p $(@D)
	$(LD64) -arch arm64 -dylib -install_name /System/Library/Extensions/IOSwineGLEngine.bundle/IOSwineGLEngine \
		-platform_version ios 17.0 17.0 -fixup_chains -o $@ $^

build/gles-helper/gles-helper-host: gpu/gles-helper/gles_helper.c gpu/gles-helper/gles_wire.h gpu/gles-helper/build.sh
	bash gpu/gles-helper/build.sh --host

.PHONY: gles-dispatch-test
gles-dispatch-test: build/gles-helper/gles-helper-host \
                    build/tests/host/gles_dispatch_test-plain \
                    build/tests/host/gles_dispatch_test-asan
	build/tests/host/gles_dispatch_test-plain build/gles-helper/gles-helper-host build/tests/host
	build/tests/host/gles_dispatch_test-asan build/gles-helper/gles-helper-host build/tests/host

build/tests/host/gles_dispatch_test-plain: tests/host/gles_dispatch_test.c $(gles_src)/test_video_present.c \
        $(gles_src)/IOSwineGLEngine.c $(gles_src)/gles_dispatch.c $(gles_src)/gles_client.c \
        $(gles_src)/gles_abi.h $(gles_src)/dispatch_slots.h $(gles_src)/gles_client.h \
        gpu/gles-helper/gles_wire.h
	@mkdir -p $(@D)
	$(HOST_CLANG) -std=gnu11 -Wall -Wextra -Werror -O1 -g -DIOSWINE_GLES_HOST_TEST=1 \
		-I$(gles_src) $(gles_wire_inc) tests/host/gles_dispatch_test.c $(gles_src)/test_video_present.c \
		$(gles_src)/IOSwineGLEngine.c $(gles_src)/gles_dispatch.c \
		$(gles_src)/gles_client.c -lpthread -lm -o $@

build/tests/host/gles_dispatch_test-asan: tests/host/gles_dispatch_test.c $(gles_src)/test_video_present.c \
        $(gles_src)/IOSwineGLEngine.c $(gles_src)/gles_dispatch.c $(gles_src)/gles_client.c \
        $(gles_src)/gles_abi.h $(gles_src)/dispatch_slots.h $(gles_src)/gles_client.h \
        gpu/gles-helper/gles_wire.h
	@mkdir -p $(@D)
	$(HOST_CLANG) -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
		-fno-sanitize=function -fno-sanitize-recover=all -DIOSWINE_GLES_HOST_TEST=1 \
		-I$(gles_src) $(gles_wire_inc) tests/host/gles_dispatch_test.c $(gles_src)/test_video_present.c \
		$(gles_src)/IOSwineGLEngine.c $(gles_src)/gles_dispatch.c \
		$(gles_src)/gles_client.c -lpthread -lm -o $@
