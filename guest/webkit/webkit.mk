# Standalone from repository root: make -j1 -f guest/webkit/webkit.mk webkit-stage2a
include Makefile
.DEFAULT_GOAL := webkit-stage2a
.PHONY: webkit-stage2a webkit-stage2b webkit-stage2b-test webkit-beprocess-test
webkit-stage2a: build/guest/webkit/webkit_bridge.dylib webkit-helper webviewprobe-app
webkit-stage2b: webkit-stage2a
webkit-stage2b-test: webkit-beprocess-test
	python3 -B tests/apps/WebViewProbe/gates_test.py
webkit-beprocess-test: build/tests/host/webkit_bundle_test
	$<
	CC="$(HOST_CLANG)" HOSTTEST_ONLY=webkit_beprocess_test bash tools/host_tests.sh

build/tests/host/webkit_bundle_test: tests/host/webkit_bundle_test.c tools/webkit-helper/main.c guest/webkit/relay.h libsystem_kernel/src/webkit_relay_api.h
	@mkdir -p $(@D)
	$(HOST_CLANG) -std=gnu11 -Wall -Wextra -Werror -fblocks -ffunction-sections -fdata-sections -Wl,--gc-sections $< -o $@

build/tools/WebKitHelper: guest/webkit/relay.h libsystem_kernel/src/webkit_relay_api.h
build/guest/webkit/webkit_bridge.o: guest/webkit/webkit_bridge.m guest/webkit/relay.h libsystem_kernel/src/webkit_relay_api.h tests/apps/TapLamp/UIKitAPI.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -Wall -Wextra -Werror -Itests/apps/TapLamp -fobjc-arc -fno-objc-constant-literals -c $< -o $@

build/guest/webkit/webkit_bridge.dylib: build/guest/webkit/webkit_bridge.o guest/webkit/libobjc.tbd \
        tests/apps/NetProbe/Foundation.tbd tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd
	$(LD64) -arch arm64 -platform_version ios 17.0 17.0 -fixup_chains -dylib \
	    -install_name /usr/lib/ioswine/webkit_bridge.dylib -exported_symbol _ioswine_start_webkit -o $@ $^
