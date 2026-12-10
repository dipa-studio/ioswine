# Top-level Makefile for ioswine

ANDROID_NDK_HOME ?= $(shell ls -d $(HOME)/Android/ndk/* 2>/dev/null | sort -V | tail -n 1)
NDK_BIN          := $(ANDROID_NDK_HOME)/toolchains/llvm/prebuilt/linux-x86_64/bin
NDK_CLANG        := $(NDK_BIN)/clang
LD64             := $(NDK_BIN)/ld64.lld
HOST_CLANG       ?= clang
DSC              ?= $(if $(IOSWINE_DSC),$(IOSWINE_DSC),vendor-local/23G90__iPhone17,3/dyld_shared_cache_arm64e)

LOADER_CFLAGS := --target=aarch64-linux-android29 -ffreestanding -nostdlib -static -fno-pie -no-pie \
                 -fno-stack-protector -fno-builtin -fno-exceptions -fno-asynchronous-unwind-tables \
                 -O2 -g -Wall -Wextra -mno-outline-atomics -Wl,--image-base=0x7000000000 -Wl,--build-id=none -I. -Iloader

MACHO_CFLAGS := -target arm64-apple-ios17.0 -ffreestanding -nostdlib -fno-stack-protector -fblocks -O2 -Itests
LD64_FLAGS   := -arch arm64 -platform_version ios 17.0 17.0 -fixup_chains -e _main

LSK_CFLAGS   := -target arm64e-apple-ios17.0 -ffreestanding -nostdlib \
                -fno-stack-protector -fno-builtin -O2 -fptrauth-calls -fptrauth-returns \
                -Ilibsystem_kernel/src -Iandroid/surface/src/common -Iloader
LSK_LD64_FLAGS := -arch arm64e -platform_version ios 17.0 17.0 -dylib \
                  -install_name /usr/lib/system/libsystem_kernel.dylib

LOADER_SRCS   := loader/start.S loader/rt.c $(filter-out loader/rt.c, $(wildcard loader/*.c))
SELFTEST_SRCS := loader/start.S loader/rt.c tests/host/rt_selftest.c
LSK_SRCS      := $(wildcard libsystem_kernel/src/*.c)
LSK_SRC_OBJS  := $(patsubst libsystem_kernel/src/%.c,build/lsk/src/%.o,$(LSK_SRCS))

LIBSYS_NAMES  := write_hello printf_hello malloc_test pthread_test cg_hello cg_present mach_test dispatch_test xpc_ping sqlite_test socket_options_test iokit_metal_test iosurface_limits_test thread_suspend_test dsc_path_test
LIBSYS_TESTS  := $(patsubst %,build/tests/libsys/%,$(LIBSYS_NAMES))

.PHONY: all loader selftest tests check clean loader_skip lsk tls-sites libsys-tests surface-test surface-apk xpcwire-test snapshot-test hostpresent host-tests

all: selftest tests loader lsk libsys-tests

xpcwire-test: build/tests/host/xpcwire_test
	build/tests/host/xpcwire_test

build/tests/host/xpcwire_test: tests/host/xpcwire_test.c libsystem_kernel/src/xpcwire.c
	@mkdir -p build/tests/host
	$(HOST_CLANG) -std=c99 -Wall -Wextra -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
		-Ilibsystem_kernel/src -o $@ $^

SNAPSHOT_TEST_SANITIZERS ?= -fsanitize=address,undefined -fno-sanitize=function -fno-sanitize-recover=all

snapshot-test: build/tests/host/snapshot_test build/tests/host/document_picker_placeholder_test build/tests/host/document_picker_delivery_test
	build/tests/host/snapshot_test
	build/tests/host/document_picker_placeholder_test
	build/tests/host/document_picker_delivery_test

build/tests/host/snapshot_test build/tests/host/safari_placeholder_test build/tests/host/document_picker_placeholder_test \
        build/tests/host/document_picker_delivery_test \
        build/lsk/src/snapshot.o: libsystem_kernel/src/document_picker_placeholder.h libsystem_kernel/src/document_picker_delivery.h libsystem_kernel/src/safari_placeholder.h \
        libsystem_kernel/src/export_share_wiring.h libsystem_kernel/src/export_share_bridge.h \
        libsystem_kernel/src/photos_wiring.h libsystem_kernel/src/photos_bridge.h

build/tests/host/snapshot_test: tests/host/snapshot_test.c libsystem_kernel/src/snapshot.c libsystem_kernel/src/snapshot.h libsystem_kernel/src/cadisplay.h android/surface/src/common/protocol.h
	@mkdir -p build/tests/host
	$(HOST_CLANG) -std=c11 -Wall -Wextra -O1 -g $(SNAPSHOT_TEST_SANITIZERS) \
		-DSNAPSHOT_HOST_TEST=1 -Ilibsystem_kernel/src -Iandroid/surface/src/common -o $@ tests/host/snapshot_test.c libsystem_kernel/src/snapshot.c

build/tests/host/document_picker_placeholder_test: tests/apps/DocumentPickerProbe/placeholder_test.c libsystem_kernel/src/snapshot.c \
        libsystem_kernel/src/snapshot.h libsystem_kernel/src/cadisplay.h android/surface/src/common/protocol.h
	@mkdir -p $(@D)
	$(HOST_CLANG) -std=c11 -Wall -Wextra -O1 -g $(SNAPSHOT_TEST_SANITIZERS) \
		-Ilibsystem_kernel/src -Iandroid/surface/src/common $< -o $@

build/tests/host/document_picker_delivery_test: tests/host/document_picker_delivery_test.c \
        libsystem_kernel/src/snapshot.c libsystem_kernel/src/snapshot.h libsystem_kernel/src/cadisplay.h \
        libsystem_kernel/src/document_picker_delivery.c libsystem_kernel/src/document_picker_delivery.h \
        libsystem_kernel/src/container.c libsystem_kernel/src/container.h \
        libsystem_kernel/src/present.c libsystem_kernel/src/present.h \
        android/surface/src/common/protocol.c android/surface/src/common/protocol.h \
        android/surface/src/common/touch_input.c android/surface/src/common/touch_input.h \
        tools/hostpresent/hostpresent.c tools/hostpresent/hostpresent.h \
        tests/host/host-shim-present/linux.h
	@mkdir -p $(@D)/docpick-present
	rm -f $(@D)/docpick-present/present.h
	cp libsystem_kernel/src/present.c $(@D)/docpick-present/
	cp tests/host/host-shim-present/linux.h $(@D)/docpick-present/linux.h
	$(HOST_CLANG) -std=c11 -Wall -Wextra -O1 -g $(SNAPSHOT_TEST_SANITIZERS) \
		-DPRESENT_TEST -DHOSTPRESENT_LIB -DDOCPICK_HOST_TEST=1 \
		-iquote $(@D)/docpick-present -iquote libsystem_kernel/src \
		-Iandroid/surface/src/common -Itools/hostpresent \
		tests/host/document_picker_delivery_test.c \
		tools/hostpresent/hostpresent.c \
		libsystem_kernel/src/document_picker_delivery.c \
		libsystem_kernel/src/container.c \
		$(@D)/docpick-present/present.c \
		android/surface/src/common/protocol.c \
		android/surface/src/common/touch_input.c \
		-o $@ -lpthread

# 082: file export / share bridge (guest state machine, staging, wire codecs).
ESB_TEST_SRCS  := tests/host/export_share_bridge_test.c libsystem_kernel/src/export_share_bridge.c \
                  libsystem_kernel/src/container.c android/surface/src/common/protocol.c
ESB_TEST_DEPS  := $(ESB_TEST_SRCS) libsystem_kernel/src/export_share_bridge.h libsystem_kernel/src/container.h \
                  android/surface/src/common/protocol.h
ESB_TEST_FLAGS := -std=c11 -Wall -Wextra -O1 -g -DESB_HOST_TEST=1 -iquote tests/host/host-shim-present \
                  -iquote libsystem_kernel/src -iquote android/surface/src/common

.PHONY: export-share-test
export-share-test: build/tests/host/export_share_bridge_test build/tests/host/export_share_bridge_test_san \
                   build/tests/host/export_share_codec_only.o
	build/tests/host/export_share_bridge_test
	build/tests/host/export_share_bridge_test_san

build/tests/host/export_share_bridge_test: $(ESB_TEST_DEPS)
	@mkdir -p $(@D)
	$(HOST_CLANG) $(ESB_TEST_FLAGS) $(ESB_TEST_SRCS) -o $@

build/tests/host/export_share_bridge_test_san: $(ESB_TEST_DEPS)
	@mkdir -p $(@D)
	$(HOST_CLANG) $(ESB_TEST_FLAGS) $(SNAPSHOT_TEST_SANITIZERS) $(ESB_TEST_SRCS) -o $@

# Presenter-side build of the codecs only (no container or syscalls).
build/tests/host/export_share_codec_only.o: libsystem_kernel/src/export_share_bridge.c libsystem_kernel/src/export_share_bridge.h
	@mkdir -p $(@D)
	$(HOST_CLANG) -std=c11 -Wall -Wextra -Werror -O2 -DESB_CODEC_ONLY=1 -Ilibsystem_kernel/src \
		-Iandroid/surface/src/common -c $< -o $@

# 083: export/share wiring in snapshot.c and the 082 bridge transport in present.c.
ESW_TEST_DEPS := tests/host/export_share_wiring_test.c libsystem_kernel/src/snapshot.c libsystem_kernel/src/snapshot.h \
                 libsystem_kernel/src/export_share_wiring.h libsystem_kernel/src/photos_wiring.h \
                 libsystem_kernel/src/document_picker_placeholder.h libsystem_kernel/src/export_share_bridge.c \
                 libsystem_kernel/src/export_share_bridge.h libsystem_kernel/src/container.c \
                 libsystem_kernel/src/present.c libsystem_kernel/src/present.h \
                 android/surface/src/common/protocol.c android/surface/src/common/protocol.h \
                 tests/host/host-shim-present/linux.h
ESW_TEST_FLAGS := -std=c11 -Wall -Wextra -O1 -g -DPRESENT_TEST -DESB_HOST_TEST=1 \
                  -iquote libsystem_kernel/src -Iandroid/surface/src/common

.PHONY: export-share-wiring-test
export-share-wiring-test: build/tests/host/export_share_wiring_test build/tests/host/export_share_wiring_test_san
	build/tests/host/export_share_wiring_test
	build/tests/host/export_share_wiring_test_san

build/tests/host/export_share_wiring_test build/tests/host/export_share_wiring_test_san: $(ESW_TEST_DEPS)
	@mkdir -p $(@D)/esw-present
	rm -f $(@D)/esw-present/present.h
	cp libsystem_kernel/src/present.c $(@D)/esw-present/
	cp tests/host/host-shim-present/linux.h $(@D)/esw-present/linux.h
	$(HOST_CLANG) $(ESW_TEST_FLAGS) $(if $(findstring _san,$@),$(SNAPSHOT_TEST_SANITIZERS)) \
		tests/host/export_share_wiring_test.c libsystem_kernel/src/export_share_bridge.c \
		libsystem_kernel/src/container.c $(@D)/esw-present/present.c \
		android/surface/src/common/protocol.c -o $@ -lpthread

# 082 photos bridge (host doubles; -iquote so the guest errno.h cannot shadow libc).
PHOTOS_TEST_FLAGS := -std=c11 -O1 -g -fblocks -Wall -Wextra -Werror -DPHOTOS_HOST_TEST=1 -iquote libsystem_kernel/src
PHOTOS_SAN_FLAGS  := -fsanitize=address,undefined -fno-sanitize-recover=all

.PHONY: photos-bridge-test
photos-bridge-test: build/tests/host/photos_bridge_test build/tests/host/photos_bridge_test_san
	build/tests/host/photos_bridge_test
	build/tests/host/photos_bridge_test_san

build/tests/host/photos_bridge_test build/tests/host/photos_bridge_test_san: tests/host/photos_bridge_test.c \
        libsystem_kernel/src/photos_bridge.c libsystem_kernel/src/photos_bridge.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(PHOTOS_TEST_FLAGS) $(if $(findstring _san,$@),$(PHOTOS_SAN_FLAGS)) \
		tests/host/photos_bridge_test.c libsystem_kernel/src/photos_bridge.c -o $@

surface-test: build/surface/test_protocol build/surface/test_launcher_ui build/surface/test_server_resize \
              build/surface/test_media_export_bridge build/surface/test_media_export_bridge_san
	build/surface/test_protocol
	build/surface/test_launcher_ui
	build/surface/test_server_resize
	build/surface/test_media_export_bridge
	build/surface/test_media_export_bridge_san
	CC="$(CC)" python3 android/surface/tests/host/test_app_storage.py
	android/surface/tests/host/test_surface_model.sh
	android/surface/tests/host/test_app_icons.sh

.PHONY: document-copy-test surface-ui-test
document-copy-test:
	android/surface/tests/host/test_document_copy.sh

# Robolectric (optional): PresenterPickerTest, PresenterUiTest and
# MediaExportBridgeTest against the real Activity/bridge, classpath from the
# offline Gradle cache. SURFACE_SCREENS=<dir> also renders the launcher,
# viewer and sheets to PNG.
surface-ui-test:
	ROBOLECTRIC_CP="$$(android/surface/tests/host/robolectric_cp.sh)" android/surface/tests/host/test_document_copy.sh
	ROBOLECTRIC_CP="$$(android/surface/tests/host/robolectric_cp.sh)" android/surface/tests/host/test_presenter_ui.sh
	ROBOLECTRIC_CP="$$(android/surface/tests/host/robolectric_cp.sh)" android/surface/tests/host/test_media_export_bridge.sh

.PHONY: media-export-ui-test
media-export-ui-test:
	ROBOLECTRIC_CP="$$(android/surface/tests/host/robolectric_cp.sh)" android/surface/tests/host/test_media_export_bridge.sh

# 083: presenter side of file export / share / gallery import / gallery save.
MEB_TEST_SRCS  := android/surface/tests/host/test_media_export_bridge.c \
                  android/surface/src/server/media_export_bridge.c \
                  libsystem_kernel/src/export_share_bridge.c libsystem_kernel/src/photos_bridge.c \
                  android/surface/src/common/protocol.c
MEB_TEST_DEPS  := $(MEB_TEST_SRCS) android/surface/src/server/media_export_bridge.h \
                  libsystem_kernel/src/export_share_bridge.h libsystem_kernel/src/photos_bridge.h \
                  android/surface/src/common/protocol.h
MEB_TEST_FLAGS := -std=c11 -Wall -Wextra -Werror -O1 -g -DMEB_NO_JNI=1 -DESB_CODEC_ONLY=1 -DPHOTOS_WIRE_ONLY=1 \
                  -Iandroid/surface/tests/host/stubs -Iandroid/surface/src/server -Iandroid/surface/src/common \
                  -iquote libsystem_kernel/src

build/surface/test_media_export_bridge: $(MEB_TEST_DEPS)
	@mkdir -p build/surface
	$(CC) $(MEB_TEST_FLAGS) $(MEB_TEST_SRCS) -o $@ -lpthread

build/surface/test_media_export_bridge_san: $(MEB_TEST_DEPS)
	@mkdir -p build/surface
	$(CC) $(MEB_TEST_FLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all $(MEB_TEST_SRCS) -o $@ -lpthread

build/surface/test_protocol: android/surface/tests/host/test_protocol.c android/surface/src/common/protocol.c
	@mkdir -p build/surface
	$(CC) -std=c11 -Wall -Wextra -Iandroid/surface/src/common $^ -o $@ -lm

build/surface/test_launcher_ui: android/surface/tests/host/test_launcher_ui.c \
                                 android/surface/src/server/ui.c \
                                 android/surface/src/server/sysinfo.c
	@mkdir -p build/surface
	$(CC) -std=c11 -Wall -Wextra -Iandroid/surface/src/server $^ -o $@

# 021 lane 09: server.c resize wiring. The test #includes server.c
# (white-box access to static on_cmd/g_s), so server.c is a build
# dependency but NOT a link source; the Android APIs server.c calls
# are stubbed by tests/host/stubs (test-only, never in the APK).
build/surface/test_server_resize: android/surface/tests/host/test_server_resize.c \
                                 android/surface/src/server/server.c \
                                 android/surface/src/server/abstract_listener.h \
                                 android/surface/src/server/presenter.h \
                                 android/surface/src/server/presenter_host.h \
                                 android/surface/src/server/document_picker.h \
                                 android/surface/src/server/safari_bridge.h \
                                 android/surface/src/server/media_export_bridge.c \
                                 android/surface/src/server/media_export_bridge.h \
                                 libsystem_kernel/src/export_share_bridge.c \
                                 libsystem_kernel/src/export_share_bridge.h \
                                 libsystem_kernel/src/photos_bridge.c \
                                 libsystem_kernel/src/photos_bridge.h \
                                 android/surface/src/server/scanout.h \
                                 android/surface/src/common/protocol.h \
                                 android/surface/src/server/sysinfo.c \
                                 android/surface/src/server/sysinfo.h \
                                 android/surface/src/common/protocol.c \
                                 android/surface/src/common/touch_input.c \
                                 android/surface/tests/host/stubs/test_server_stubs.c \
                                 android/surface/tests/host/stubs/android/log.h \
                                 android/surface/tests/host/stubs/android/native_window.h \
                                 android/surface/tests/host/stubs/android/configuration.h \
                                 android/surface/tests/host/stubs/android/native_activity.h \
                                 android/surface/tests/host/stubs/android/input.h \
                                 android/surface/tests/host/stubs/android/keycodes.h \
                                 android/surface/tests/host/stubs/android/choreographer.h
	@mkdir -p build/surface
	$(CC) -std=c11 -Wall -Wextra -DMEB_NO_JNI=1 -DESB_CODEC_ONLY=1 -DPHOTOS_WIRE_ONLY=1 -Iandroid/surface/tests/host/stubs -Iandroid/surface/src/common -Iandroid/surface/src/server -iquote libsystem_kernel/src android/surface/tests/host/test_server_resize.c android/surface/src/server/sysinfo.c android/surface/src/server/media_export_bridge.c libsystem_kernel/src/export_share_bridge.c libsystem_kernel/src/photos_bridge.c android/surface/src/common/protocol.c android/surface/src/common/touch_input.c android/surface/tests/host/stubs/test_server_stubs.c -o $@ -lpthread

surface-apk: build/surface/ioswine-surface.apk

build/surface/ioswine-surface.apk: android/surface/src/server/server.c \
                                   android/surface/src/server/abstract_listener.h \
                                   android/surface/src/server/presenter.h \
                                   android/surface/src/server/presenter_host.h \
                                   android/surface/src/server/presenter_jni.c \
                                   android/surface/src/server/document_copy.c \
                                   android/surface/src/server/document_picker.c \
                                   android/surface/src/server/document_picker.h \
                                   android/surface/src/server/safari_bridge.c \
                                   android/surface/src/server/safari_bridge.h \
                                   android/surface/src/server/scanout.h \
                                   android/surface/src/server/session_process.c \
                                   android/surface/src/server/session_process.h \
                                   android/surface/src/server/media_export_bridge.c \
                                   android/surface/src/server/media_export_bridge.h \
                                   libsystem_kernel/src/bplist.c libsystem_kernel/src/bplist.h \
                                   libsystem_kernel/src/csops.c libsystem_kernel/src/csops.h \
                                   libsystem_kernel/src/csops_names.h libsystem_kernel/src/xpcwire.h \
                                   libsystem_kernel/src/export_share_bridge.c \
                                   libsystem_kernel/src/export_share_bridge.h \
                                   libsystem_kernel/src/photos_bridge.c \
                                   libsystem_kernel/src/photos_bridge.h \
                                   $(wildcard android/surface/src/server/*.java) \
                                   $(wildcard android/surface/src/server/res/*/*.xml) \
                                   android/surface/src/server/sysinfo.c \
                                   android/surface/src/server/sysinfo.h \
                                   android/surface/src/server/server_egl.c \
                                   android/surface/src/server/AndroidManifest.xml \
                                   android/surface/src/server/CMakeLists.txt \
                                   android/surface/src/server/package.sh \
                                   android/surface/src/common/protocol.c \
                                   android/surface/src/common/protocol.h \
                                   android/surface/src/common/visibility_socket.h \
                                   android/surface/src/common/touch_input.c \
                                   android/surface/src/common/touch_input.h \
                                   $(wildcard build/surface/debug.keystore)
	@mkdir -p build/surface
	SURFACE_OUT_DIR="$(CURDIR)/build/surface" \
	SURFACE_KEYSTORE="$(CURDIR)/build/surface/debug.keystore" \
	ANDROID_NDK_HOME="$(ANDROID_NDK_HOME)" \
	android/surface/src/server/package.sh apk

selftest: build/rt-selftest

tests: build/tests/hello build/tests/fixups

ifeq ($(wildcard loader/main.c),)
LOADER_TARGET := loader_skip
else
LOADER_TARGET := build/ioswine-loader
endif

loader: $(LOADER_TARGET)

.PHONY: loader-plugin-test
ifneq ($(wildcard $(DSC)),)
loader-plugin-test: lsk
endif
loader-plugin-test:
	HOST_CLANG="$(HOST_CLANG)" LD64="$(LD64)" DSC="$(DSC)" sh tests/host/loader-plugin/test.sh

loader_skip:
	@echo "loader/main.c not found; skipping build/ioswine-loader"

build/rt-selftest: $(SELFTEST_SRCS)
	@mkdir -p build
	$(NDK_CLANG) $(LOADER_CFLAGS) -o $@ $^

# Per-file objects with -MMD dependency files: an incremental build only
# recompiles the loader sources whose sources or included headers changed.
LOADER_OBJS := $(patsubst loader/%,build/loader/%.o,$(LOADER_SRCS))
LOADER_CC   := $(if $(CCACHE),$(CCACHE) )$(NDK_CLANG)
LOADER_COMPILE_FLAGS := $(filter-out -static -no-pie -Wl%,$(LOADER_CFLAGS))

build/loader/%.o: loader/% Makefile
	@mkdir -p $(dir $@)
	$(LOADER_CC) $(LOADER_COMPILE_FLAGS) -MMD -MP -MF $@.d -c -o $@ $<

-include $(LOADER_OBJS:.o=.o.d)

build/ioswine-loader: $(LOADER_OBJS)
	@mkdir -p build
	$(NDK_CLANG) $(LOADER_CFLAGS) -o $@ $(LOADER_OBJS)

build/tests/%: tests/%.c
	@mkdir -p build/tests
	$(HOST_CLANG) $(MACHO_CFLAGS) -c $< -o build/tests/$*.o
	@if [ -f tests/$*.S ]; then \
		$(HOST_CLANG) $(MACHO_CFLAGS) -c tests/$*.S -o build/tests/$*_s.o && \
		$(LD64) $(LD64_FLAGS) -o $@ build/tests/$*.o build/tests/$*_s.o; \
	else \
		$(LD64) $(LD64_FLAGS) -o $@ build/tests/$*.o; \
	fi

libsys-tests: $(LIBSYS_TESTS)

.PHONY: taplamp-app
taplamp-app: build/tests/apps/TapLamp.app/TapLamp

build/tests/apps/TapLamp.app/Info.plist: tests/apps/TapLamp/Info.plist
	@mkdir -p $(@D)
	cp $< $@

build/tests/apps/TapLamp.app/TapLamp: tests/apps/TapLamp/main.m tests/apps/TapLamp/UIKitAPI.h \
                                    tests/apps/TapLamp/UIKit.tbd tests/apps/TapLamp/libobjc.tbd \
                                    tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd \
                                    | build/tests/apps/TapLamp.app/Info.plist
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -c $< -o build/tests/apps/TapLamp.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/TapLamp.o $(filter %.tbd,$^)

.PHONY: dialogprobe-app
dialogprobe-app: build/tests/apps/DialogProbe.app/DialogProbe

build/tests/apps/DialogProbe.app/Info.plist: tests/apps/DialogProbe/Info.plist
	@mkdir -p $(@D)
	cp $< $@

build/tests/apps/DialogProbe.app/DialogProbe: tests/apps/DialogProbe/main.m tests/apps/TapLamp/UIKitAPI.h \
                                            tests/apps/TapLamp/UIKit.tbd tests/apps/TapLamp/libobjc.tbd \
                                            tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd \
                                            | build/tests/apps/DialogProbe.app/Info.plist
	$(HOST_CLANG) $(MACHO_CFLAGS) -Itests/apps/TapLamp -fobjc-arc -c $< -o build/tests/apps/DialogProbe.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/DialogProbe.o $(filter %.tbd,$^)

.PHONY: modalprobe-app
modalprobe-app: build/tests/apps/ModalProbe.app/ModalProbe

build/tests/apps/ModalProbe.app/Info.plist: tests/apps/ModalProbe/Info.plist
	@mkdir -p $(@D)
	cp $< $@

build/tests/apps/ModalProbe.app/ModalProbe: tests/apps/ModalProbe/main.m tests/apps/TapLamp/UIKitAPI.h \
                                          tests/apps/TapLamp/UIKit.tbd tests/apps/TapLamp/libobjc.tbd \
                                          tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd \
                                          | build/tests/apps/ModalProbe.app/Info.plist
	$(HOST_CLANG) $(MACHO_CFLAGS) -Itests/apps/TapLamp -fobjc-arc -c $< -o build/tests/apps/ModalProbe.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/ModalProbe.o $(filter %.tbd,$^)

.PHONY: safariviewprobe-app safariviewprobe-test webkit-launch-test
safariviewprobe-app: build/tests/apps/SafariViewProbe.app/SafariViewProbe

.PHONY: authsessionprobe-app
authsessionprobe-app: build/tests/apps/AuthSessionProbe.app/AuthSessionProbe

build/tests/apps/AuthSessionProbe.app/Info.plist: tests/apps/AuthSessionProbe/Info.plist
	@mkdir -p $(@D)
	cp $< $@

build/tests/apps/AuthSessionProbe.app/AuthSessionProbe: tests/apps/AuthSessionProbe/main.m tests/apps/TapLamp/UIKitAPI.h \
        tests/apps/AuthSessionProbe/AuthenticationServices.tbd tests/apps/NetProbe/Foundation.tbd tests/apps/TapLamp/UIKit.tbd \
        tests/apps/TapLamp/libobjc.tbd tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd \
        | build/tests/apps/AuthSessionProbe.app/Info.plist
	$(HOST_CLANG) $(MACHO_CFLAGS) -Itests/apps/TapLamp -fobjc-arc -c $< -o build/tests/apps/AuthSessionProbe.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/AuthSessionProbe.o $(filter %.tbd,$^)

# 082: opt-in WebKit helper discovery (lsd) and launch (fakerb). Sources that
# include "linux.h" build from a private copy with the host shim, as in
# tools/host_tests.sh.
WEBKIT_LAUNCH_SRCS := xpcwire.c bsxpc.c svchost.c fakerb.c lsd.c csops.c bplist.c container.c
webkit-launch-test: build/tests/host/webkit_launch_test
	build/tests/host/webkit_launch_test

build/tests/host/webkit_launch_test: tests/host/webkit_launch_test.c tests/host/host-shim/linux.h \
        $(addprefix libsystem_kernel/src/,$(WEBKIT_LAUNCH_SRCS)) $(wildcard libsystem_kernel/src/*.h)
	@mkdir -p $(@D)/webkit-launch-src
	rm -f $(@D)/webkit-launch-src/*
	cp libsystem_kernel/src/*.[ch] $(@D)/webkit-launch-src/
	cp tests/host/host-shim/linux.h $(@D)/webkit-launch-src/linux.h
	$(HOST_CLANG) -std=gnu11 -Wall -Wextra -O1 -g $(SNAPSHOT_TEST_SANITIZERS) \
		-iquote $(@D)/webkit-launch-src -iquote tests/host \
		tests/host/webkit_launch_test.c $(addprefix $(@D)/webkit-launch-src/,$(WEBKIT_LAUNCH_SRCS)) \
		-o $@ -lpthread

safariviewprobe-test: build/tests/host/safari_placeholder_test build/tests/host/safari_bridge_test
	build/tests/host/safari_placeholder_test
	build/tests/host/safari_bridge_test

build/tests/host/safari_placeholder_test: tests/apps/SafariViewProbe/placeholder_test.c libsystem_kernel/src/snapshot.c \
        libsystem_kernel/src/safari_placeholder.h libsystem_kernel/src/snapshot.h libsystem_kernel/src/cadisplay.h android/surface/src/common/protocol.h
	@mkdir -p $(@D)
	$(HOST_CLANG) -std=c11 -Wall -Wextra -O1 -g $(SNAPSHOT_TEST_SANITIZERS) \
		-Ilibsystem_kernel/src -Iandroid/surface/src/common $< -o $@

build/tests/host/safari_bridge_test: tests/host/safari_bridge_test.c \
        libsystem_kernel/src/snapshot.c libsystem_kernel/src/safari_placeholder.h \
        libsystem_kernel/src/snapshot.h libsystem_kernel/src/cadisplay.h \
        libsystem_kernel/src/present.c libsystem_kernel/src/present.h \
        android/surface/src/common/protocol.c android/surface/src/common/protocol.h \
        android/surface/src/common/touch_input.c android/surface/src/common/touch_input.h \
        tools/hostpresent/hostpresent.c tools/hostpresent/hostpresent.h \
        tests/host/host-shim-present/linux.h
	@mkdir -p $(@D)/safari-present
	rm -f $(@D)/safari-present/present.h
	cp libsystem_kernel/src/present.c $(@D)/safari-present/
	cp tests/host/host-shim-present/linux.h $(@D)/safari-present/linux.h
	$(HOST_CLANG) -std=c11 -Wall -Wextra -O1 -g $(SNAPSHOT_TEST_SANITIZERS) \
		-DPRESENT_TEST -DHOSTPRESENT_LIB \
		-iquote $(@D)/safari-present -iquote libsystem_kernel/src \
		-Iandroid/surface/src/common -Itools/hostpresent \
		tests/host/safari_bridge_test.c \
		tools/hostpresent/hostpresent.c \
		$(@D)/safari-present/present.c \
		android/surface/src/common/protocol.c \
		android/surface/src/common/touch_input.c \
		-o $@ -lpthread

build/tests/apps/SafariViewProbe.app/Info.plist: tests/apps/SafariViewProbe/Info.plist
	@mkdir -p $(@D)
	cp $< $@

build/tests/apps/SafariViewProbe.app/SafariViewProbe: tests/apps/SafariViewProbe/main.m tests/apps/TapLamp/UIKitAPI.h \
        tests/apps/SafariViewProbe/SafariServices.tbd tests/apps/NetProbe/Foundation.tbd tests/apps/TapLamp/UIKit.tbd \
        tests/apps/TapLamp/libobjc.tbd tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd \
        | build/tests/apps/SafariViewProbe.app/Info.plist
	$(HOST_CLANG) $(MACHO_CFLAGS) -Itests/apps/TapLamp -fobjc-arc -c $< -o build/tests/apps/SafariViewProbe.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/SafariViewProbe.o $(filter %.tbd,$^)

.PHONY: webviewprobe-app webkit-helper
webviewprobe-app: build/tests/apps/WebViewProbe.app/WebViewProbe
webkit-helper: build/tools/WebKitHelper

.PHONY: ipc-crossproc-test
ipc-crossproc-test:
	CC="$(HOST_CLANG)" HOSTTEST_ONLY=ipc_crossproc_test bash tools/host_tests.sh

build/lsk/src/ipc.o: libsystem_kernel/src/ipc_relay.h libsystem_kernel/src/ipc_relay_io.h libsystem_kernel/src/ipc.h libsystem_kernel/src/iosurface.h
build/lsk/src/iosurface.o: libsystem_kernel/src/ipc.h libsystem_kernel/src/ipc_relay_io.h libsystem_kernel/src/iosurface.h
build/lsk/src/ipc_relay_io.o: libsystem_kernel/src/ipc_relay_io.h

build/tests/apps/WebViewProbe.app/Info.plist: tests/apps/WebViewProbe/Info.plist
	@mkdir -p $(@D)
	cp $< $@

build/tests/apps/WebViewProbe.app/WebViewProbe: tests/apps/WebViewProbe/main.m tests/apps/TapLamp/UIKitAPI.h \
        tests/apps/WebViewProbe/WebKit.tbd tests/apps/NetProbe/Foundation.tbd tests/apps/TapLamp/UIKit.tbd \
        tests/apps/TapLamp/libobjc.tbd tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd \
        | build/tests/apps/WebViewProbe.app/Info.plist
	$(HOST_CLANG) $(MACHO_CFLAGS) -Itests/apps/TapLamp -fobjc-arc -fno-objc-constant-literals -c $< -o build/tests/apps/WebViewProbe.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/WebViewProbe.o $(filter %.tbd,$^)

build/tools/WebKitHelper: tools/webkit-helper/main.c tests/apps/WebViewProbe/WebKit.tbd tests/libsys/libSystem.tbd
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -c $< -o $@.o
	$(LD64) $(LD64_FLAGS) -o $@ $@.o $(filter %.tbd,$^)

.PHONY: editprobe-app
editprobe-app: build/tests/apps/EditProbe.app/EditProbe

build/tests/apps/EditProbe.app/Info.plist: tests/apps/EditProbe/Info.plist
	@mkdir -p $(@D)
	cp $< $@

build/tests/apps/EditProbe.app/EditProbe: tests/apps/EditProbe/main.m tests/apps/EditProbe/EditAPI.h \
        tests/apps/TapLamp/UIKitAPI.h tests/apps/EditProbe/UIKit.tbd tests/apps/NetProbe/Foundation.tbd \
        tests/apps/TapLamp/libobjc.tbd tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd \
        | build/tests/apps/EditProbe.app/Info.plist
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -c $< -o build/tests/apps/EditProbe.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/EditProbe.o $(filter %.tbd,$^)

include tests/apps/PasteboardProbe/probe.mk
include tests/apps/KeychainProbe/probe.mk
include tests/apps/PlatformCTS/probe.mk
include tests/apps/UIKitCTS/probe.mk
include guest/pasteboard/runtime.mk
include tests/apps/SceneLifecycleProbe/probe.mk
include tests/apps/MetalDrawableProbe/probe.mk
include gpu/metal-plugin/bundle.mk
include gpu/gles-plugin/bundle.mk
include tests/apps/GLESProbe/probe.mk
.PHONY: metal-helper gles-helper
metal-helper:
	bash gpu/metal-helper/build.sh --host

gles-helper:
	bash gpu/gles-helper/build.sh --host

.PHONY: netprobe-app
netprobe-app: build/tests/apps/NetProbe.app/NetProbe

build/tests/apps/NetProbe.app/Info.plist: tests/apps/NetProbe/Info.plist
	@mkdir -p $(@D)
	cp $< $@

build/tests/apps/NetProbe.app/NetProbe: tests/apps/NetProbe/main.m tests/apps/NetProbe/FixtureAPI.h \
                                       tests/apps/NetProbe/Foundation.tbd tests/apps/TapLamp/libobjc.tbd \
                                       tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd \
                                       | build/tests/apps/NetProbe.app/Info.plist
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -c $< -o build/tests/apps/NetProbe.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/NetProbe.o $(filter %.tbd,$^)

build/tests/apps/CatalogProbe: tests/apps/AidokuLocal/catalog_probe.m tests/apps/NetProbe/FixtureAPI.h \
        tests/apps/AidokuLocal/Foundation.tbd tests/apps/AidokuLocal/CoreFoundation.tbd \
        tests/apps/TapLamp/libobjc.tbd tests/libsys/libSystem.tbd
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -c $< -o $@.o
	$(LD64) $(LD64_FLAGS) -o $@ $@.o $(filter %.tbd,$^)

.PHONY: namedlistenerprobe-app
namedlistenerprobe-app: build/tests/apps/NamedListenerProbe.app/NamedListenerProbe

build/tests/apps/NamedListenerProbe.app/Info.plist: tests/apps/NamedListenerProbe/Info.plist
	@mkdir -p $(@D)
	cp $< $@

build/tests/apps/NamedListenerProbe.app/NamedListenerProbe: tests/apps/NamedListenerProbe/main.m tests/apps/NetProbe/FixtureAPI.h \
        tests/apps/NamedListenerProbe/Foundation.tbd tests/apps/TapLamp/libobjc.tbd \
        tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd | build/tests/apps/NamedListenerProbe.app/Info.plist
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -c $< -o build/tests/apps/NamedListenerProbe.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/NamedListenerProbe.o $(filter %.tbd,$^)

.PHONY: audio-probes audio-helper vdec-helper
audio-probes: build/tests/apps/AudioProbe build/tests/apps/AudioQueueProbe build/tests/apps/AudioRemoteIOProbe
audio-helper: build/android/audio_helper
vdec-helper: build/vdec-helper-android build/android/vdec_helper

build/android/audio_helper: android/audio/audio_helper.c libsystem_kernel/src/audio_bridge.c libsystem_kernel/src/audio_bridge.h
	@mkdir -p $(@D)
	$(NDK_BIN)/aarch64-linux-android29-clang -std=c11 -Wall -Wextra -O2 -Wl,-z,max-page-size=16384 -iquote libsystem_kernel/src $(filter %.c,$^) -laaudio -lm -o $@

build/vdec-helper-android: android/vdec/vdec_helper.c libsystem_kernel/src/vdec_bridge.c libsystem_kernel/src/vdec_bridge.h
	@mkdir -p $(@D)
	$(NDK_BIN)/aarch64-linux-android29-clang -std=c11 -Wall -Wextra -Werror -O2 -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384 -iquote libsystem_kernel/src $(filter %.c,$^) -lmediandk -lm -o $@

build/android/vdec_helper: build/vdec-helper-android
	@mkdir -p $(@D)
	cp $< $@

build/tests/apps/AudioProbe: tests/apps/AudioProbe/main.c libsystem_kernel/src/audio_bridge.c libsystem_kernel/src/audio_bridge.h tests/libsys/libSystem.tbd
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fno-builtin -iquote libsystem_kernel/src -c $< -o $@_main.o
	$(HOST_CLANG) $(MACHO_CFLAGS) -fno-builtin -DAUDIO_BRIDGE_GUEST_DARWIN -c libsystem_kernel/src/audio_bridge.c -o $@_bridge.o
	$(LD64) $(LD64_FLAGS) -o $@ $@_main.o $@_bridge.o $(filter %.tbd,$^)

build/tests/apps/AudioQueueProbe: tests/apps/AudioProbe/aq_probe.c tests/apps/AudioProbe/AudioToolbox.tbd tests/libsys/libSystem.tbd
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fno-builtin -c $< -o $@.o
	$(LD64) $(LD64_FLAGS) -o $@ $@.o $(filter %.tbd,$^)

build/tests/apps/AudioRemoteIOProbe: tests/apps/AudioProbe/remoteio/main.c tests/apps/AudioProbe/remoteio/AudioToolbox.tbd tests/libsys/libSystem.tbd
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fno-builtin -Wall -Wextra -Werror -c $< -o $@.o
	$(LD64) $(LD64_FLAGS) -o $@ $@.o $(filter %.tbd,$^)

build/tests/libsys/cg_hello: tests/libsys/cg_hello.c tests/libsys/libSystem.tbd \
                             tests/libsys/CoreGraphics.tbd tests/libsys/ImageIO.tbd \
                             tests/libsys/CoreFoundation.tbd
	@mkdir -p build/tests/libsys
	$(HOST_CLANG) $(MACHO_CFLAGS) -Itests/libsys -c $< -o build/tests/libsys/cg_hello.o
	$(LD64) -arch arm64 -platform_version ios 17.0 17.0 -fixup_chains -o $@ build/tests/libsys/cg_hello.o \
		tests/libsys/CoreGraphics.tbd tests/libsys/ImageIO.tbd tests/libsys/CoreFoundation.tbd tests/libsys/libSystem.tbd

build/tests/libsys/cg_present: tests/libsys/cg_present.c tests/libsys/libSystem.tbd \
                               tests/libsys/CoreGraphics.tbd
	@mkdir -p build/tests/libsys
	$(HOST_CLANG) $(MACHO_CFLAGS) -Itests/libsys -c $< -o build/tests/libsys/cg_present.o
	$(LD64) -arch arm64 -platform_version ios 17.0 17.0 -fixup_chains -o $@ build/tests/libsys/cg_present.o \
		tests/libsys/CoreGraphics.tbd tests/libsys/libSystem.tbd

build/tests/libsys/dispatch_test: tests/libsys/dispatch_test.c tests/libsys/libSystem.tbd tests/libsys/CoreFoundation.tbd
	@mkdir -p build/tests/libsys
	$(HOST_CLANG) $(MACHO_CFLAGS) -Itests/libsys -c $< -o build/tests/libsys/dispatch_test.o
	$(LD64) -arch arm64 -platform_version ios 17.0 17.0 -fixup_chains -o $@ build/tests/libsys/dispatch_test.o \
		tests/libsys/CoreFoundation.tbd tests/libsys/libSystem.tbd

build/tests/libsys/sqlite_test: tests/libsys/sqlite_test.c tests/libsys/libSystem.tbd tests/libsys/libsqlite3.tbd
	@mkdir -p build/tests/libsys
	$(HOST_CLANG) $(MACHO_CFLAGS) -Itests/libsys -c $< -o build/tests/libsys/sqlite_test.o
	$(LD64) -arch arm64 -platform_version ios 17.0 17.0 -fixup_chains -o $@ build/tests/libsys/sqlite_test.o \
		tests/libsys/libsqlite3.tbd tests/libsys/libSystem.tbd

build/tests/libsys/iokit_metal_test: tests/libsys/iokit_metal_test.c tests/libsys/IOKit.tbd tests/libsys/CoreFoundation.tbd tests/libsys/libSystem.tbd
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -c $< -o $@.o
	$(LD64) $(LD64_FLAGS) -o $@ $@.o $(filter %.tbd,$^)

build/tests/libsys/iosurface_limits_test: tests/libsys/iosurface_limits_test.c tests/libsys/IOSurface.tbd tests/libsys/libSystem.tbd
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -c $< -o $@.o
	$(LD64) $(LD64_FLAGS) -o $@ $@.o $(filter %.tbd,$^)

build/tests/libsys/dsc_path_test: tests/libsys/dsc_path_test.c tests/libsys/Network.tbd tests/libsys/libSystem.tbd
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -c $< -o $@.o
	$(LD64) $(LD64_FLAGS) -o $@ $@.o $(filter %.tbd,$^)

build/tests/libsys/%: tests/libsys/%.c tests/libsys/libSystem.tbd
	@mkdir -p build/tests/libsys
	$(HOST_CLANG) $(MACHO_CFLAGS) -Itests/libsys -c $< -o build/tests/libsys/$*.o
	$(LD64) -arch arm64 -platform_version ios 17.0 17.0 -fixup_chains -o $@ build/tests/libsys/$*.o tests/libsys/libSystem.tbd

lsk: build/libsystem_kernel.dylib

build/lsk/src/bks.o build/lsk/src/cadisplay.o build/lsk/src/fakeboard.o: libsystem_kernel/src/screen_geometry.h libsystem_kernel/src/fakeboard_names.h

build/lsk/src/%.o: libsystem_kernel/src/%.c
	@mkdir -p build/lsk/src
	$(HOST_CLANG) $(LSK_CFLAGS) -MMD -MP -MF $@.d -c $< -o $@

# Header changes must rebuild the objects that include them (a stale object
# once shipped a weak self-bind the loader cannot resolve).
-include $(LSK_SRC_OBJS:.o=.o.d)

build/lsk/gen/stubs.S: gen/data/libsystem_kernel.exports.tsv gen/stubgen.py $(LSK_SRC_OBJS)
	@mkdir -p build/lsk/gen
	python3 gen/stubgen.py --tsv $< --out $@ --nm $(NDK_BIN)/llvm-nm $(LSK_SRC_OBJS)

build/lsk/gen/stubs.o: build/lsk/gen/stubs.S
	$(HOST_CLANG) -target arm64e-apple-ios17.0 -c $< -o $@

build/libsystem_kernel.dylib: $(LSK_SRC_OBJS) build/lsk/gen/stubs.o
	@mkdir -p build
	$(LD64) $(LSK_LD64_FLAGS) -o $@ $^
	@python3 -c 'import struct; f=open("$@", "r+b"); f.seek(8); f.write(struct.pack("<I", 0x80000002)); f.close()'

tls-sites: build/dsc/tls_sites.bin

# Install-time tool. Neither the source cache nor a prepared cache is part of a release.
build/prepare-dsc-android: tools/prepare-dsc.c
	@mkdir -p $(@D)
	$(NDK_CLANG) --target=aarch64-linux-android29 -O2 -Wall -Wextra -Werror $< -o $@

build/dsc/tls_sites.bin: gen/tls_sites.py $(DSC)
	@mkdir -p build/dsc
	python3 gen/tls_sites.py $(DSC) $@

check: all
	@tools/check.sh

clean:
	rm -rf build/ioswine-loader build/loader build/rt-selftest build/tests build/lsk build/libsystem_kernel.dylib build/hostpresent
	@mkdir -p build/tmp

hostpresent: build/hostpresent

.PHONY: trust-broker
trust-broker: build/ioswine-trust-broker build/ioswine-trust-broker-android

trust_broker_src := tools/trust-broker/main.c tools/trust-broker/relay.c tools/trust-broker/guest.c
trust_broker_flags := -std=c11 -O2 -Wall -Wextra -Werror -fPIE -pie
build/ioswine-trust-broker: $(trust_broker_src) tools/trust-broker/relay.h tools/trust-broker/guest.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(trust_broker_flags) $(trust_broker_src) -o $@

build/ioswine-trust-broker-android: $(trust_broker_src) tools/trust-broker/relay.h tools/trust-broker/guest.h
	@mkdir -p $(@D)
	$(NDK_BIN)/aarch64-linux-android29-clang $(trust_broker_flags) -Wl,-z,max-page-size=16384 $(trust_broker_src) -o $@

build/trust-broker-preflight-android: tools/trust-broker/preflight.c tools/trust-broker/guest.h
	@mkdir -p $(@D)
	$(NDK_BIN)/aarch64-linux-android29-clang -std=c11 -Os -Wall -Wextra -Werror -static -s -Wl,-z,max-page-size=16384 $< -o $@

build/hostpresent: tools/hostpresent/hostpresent.c \
                   tools/hostpresent/hostpresent.h \
                   android/surface/src/common/protocol.c \
                   android/surface/src/common/protocol.h \
                   android/surface/src/common/visibility_socket.h \
                   android/surface/src/common/touch_input.c \
                   android/surface/src/common/touch_input.h
	@mkdir -p build
	$(CC) -std=c11 -Wall -Wextra -O2 -g -Iandroid/surface/src/common \
		tools/hostpresent/hostpresent.c \
		android/surface/src/common/protocol.c \
		android/surface/src/common/touch_input.c \
		-o $@ -lpthread

build/lsk/src/snapshot.o: libsystem_kernel/src/snapshot.c libsystem_kernel/src/snapshot.h libsystem_kernel/src/cadisplay.h libsystem_kernel/src/linux.h
build/lsk/src/snapshot.o build/lsk/src/ca_layer_capture.o: libsystem_kernel/src/ca_layer_capture.h
build/lsk/src/snapshot.o build/lsk/src/ca_layer_capture.o build/lsk/src/ca_layer_transport.o build/lsk/src/ca_prof.o: libsystem_kernel/src/ca_prof.h
build/lsk/src/ca_layer_capture.o build/lsk/src/ca_layer_scene.o: libsystem_kernel/src/ca_layer_scene.h
build/lsk/src/ca_layer_capture.o build/lsk/src/ca_layer_transport.o: libsystem_kernel/src/ca_layer_transport.h libsystem_kernel/src/linux.h
build/lsk/src/ca_layer_capture.o build/lsk/src/ca_layer_scene.o build/lsk/src/ca_layer_transport.o: gpu/metal-plugin/layer_scene.h
build/lsk/src/ca_layer_transport.o: gpu/metal-plugin/wire.h gpu/metal-plugin/pixels.h
build/lsk/src/init.o: libsystem_kernel/src/init.c libsystem_kernel/src/lsk_env.h libsystem_kernel/src/snapshot.h libsystem_kernel/src/linux.h libsystem_kernel/src/libkernel_funcs.h libsystem_kernel/src/crash_report.h loader/image_infos.h
build/lsk/src/crash_report.o: libsystem_kernel/src/crash_report.c libsystem_kernel/src/crash_report.h libsystem_kernel/src/linux.h loader/image_infos.h
build/lsk/src/pathmap.o: libsystem_kernel/src/pathmap.c libsystem_kernel/src/pathmap.h libsystem_kernel/src/linux.h
build/lsk/src/bsd.o: libsystem_kernel/src/bsd.c libsystem_kernel/src/pathmap.h libsystem_kernel/src/linux.h libsystem_kernel/src/errno.h libsystem_kernel/src/iflist.h libsystem_kernel/src/bsd_io.h
build/lsk/src/bsd_io.o: libsystem_kernel/src/bsd_io.c libsystem_kernel/src/bsd_io.h libsystem_kernel/src/linux.h libsystem_kernel/src/errno.h
build/lsk/src/select.o: libsystem_kernel/src/select.c libsystem_kernel/src/bsd_io.h libsystem_kernel/src/linux.h libsystem_kernel/src/errno.h libsystem_kernel/src/libkernel_funcs.h
# Linux netlink wire types only; the arm64e object still calls raw syscalls.
NDK_INCLUDE := $(NDK_BIN)/../sysroot/usr/include
build/lsk/src/secitem_store.o: LSK_CFLAGS += -idirafter $(NDK_INCLUDE)/aarch64-linux-android -idirafter $(NDK_INCLUDE)
build/lsk/src/secitem_store.o: libsystem_kernel/src/secitem_store.h libsystem_kernel/src/container.h libsystem_kernel/src/linux.h
build/lsk/src/secitem.o: libsystem_kernel/src/secitem.h libsystem_kernel/src/secitem_store.h libsystem_kernel/src/svchost.h libsystem_kernel/src/xpcwire.h libsystem_kernel/src/pasteboard_bridge.h libsystem_kernel/src/linux.h
build/lsk/src/daemons.o: libsystem_kernel/src/secitem.h
build/lsk/src/iflist.o: LSK_CFLAGS += -idirafter $(NDK_INCLUDE)/aarch64-linux-android -idirafter $(NDK_INCLUDE)
build/lsk/src/iflist.o: libsystem_kernel/src/iflist.h libsystem_kernel/src/linux.h
build/lsk/src/necp.o: libsystem_kernel/src/necp.c libsystem_kernel/src/necp.h libsystem_kernel/src/linux.h libsystem_kernel/src/errno.h
build/lsk/src/audio_bridge.o: libsystem_kernel/src/audio_bridge.h libsystem_kernel/src/linux.h
build/lsk/src/audio_remoteio.o: libsystem_kernel/src/audio_remoteio.h libsystem_kernel/src/audio_bridge.h libsystem_kernel/src/ipc.h libsystem_kernel/src/launchd.h libsystem_kernel/src/svchost.h libsystem_kernel/src/xpcwire.h libsystem_kernel/src/linux.h
build/lsk/src/vdec_bridge.o: libsystem_kernel/src/vdec_bridge.h libsystem_kernel/src/linux.h
build/lsk/src/vt_vdec_shim.o: libsystem_kernel/src/vt_vdec_shim.h libsystem_kernel/src/vdec_bridge.h libsystem_kernel/src/linux.h
build/lsk/src/daemons.o: libsystem_kernel/src/daemons.h libsystem_kernel/src/dnssd.h libsystem_kernel/src/trust_bridge.h libsystem_kernel/src/audio_remoteio.h
build/lsk/src/audiosession.o: LSK_CFLAGS += -Wall -Wextra -Werror
build/lsk/src/audiosession.o: libsystem_kernel/src/audiosession.h libsystem_kernel/src/svchost.h libsystem_kernel/src/xpcwire.h libsystem_kernel/src/ipc.h libsystem_kernel/src/linux.h
build/lsk/src/daemons.o: libsystem_kernel/src/audiosession.h
build/lsk/src/haptics.o: libsystem_kernel/src/haptics.h libsystem_kernel/src/linux.h
build/lsk/src/cfprefsd.o: libsystem_kernel/src/container.h
build/lsk/src/isws_protocol.o: android/surface/src/common/protocol.c android/surface/src/common/protocol.h
build/lsk/src/hidsys.o: libsystem_kernel/src/hidsys.c libsystem_kernel/src/hidsys.h libsystem_kernel/src/ipc.h libsystem_kernel/src/linux.h
build/lsk/src/bkshid.o: libsystem_kernel/src/bkshid.c libsystem_kernel/src/bkshid.h libsystem_kernel/src/svchost.h libsystem_kernel/src/bsxpc.h libsystem_kernel/src/xpcwire.h libsystem_kernel/src/ipc.h libsystem_kernel/src/linux.h
build/lsk/src/keyboard.o: libsystem_kernel/src/keyboard.c libsystem_kernel/src/keyboard.h libsystem_kernel/src/present.h android/surface/src/common/protocol.h libsystem_kernel/src/linux.h
build/lsk/src/carender.o: libsystem_kernel/src/carender.c libsystem_kernel/src/carender.h libsystem_kernel/src/cadamage.h libsystem_kernel/src/present.h libsystem_kernel/src/cadisplay.h libsystem_kernel/src/snapshot.h libsystem_kernel/src/linux.h
build/lsk/src/cadamage.o: libsystem_kernel/src/cadamage.c libsystem_kernel/src/cadamage.h
build/lsk/src/touch.o: libsystem_kernel/src/touch.c libsystem_kernel/src/touch.h libsystem_kernel/src/present.h libsystem_kernel/src/keyboard.h libsystem_kernel/src/linux.h
build/lsk/src/present.o: libsystem_kernel/src/present.c libsystem_kernel/src/present.h android/surface/src/common/protocol.h libsystem_kernel/src/linux.h
build/lsk/src/document_picker_delivery.o: libsystem_kernel/src/document_picker_delivery.c libsystem_kernel/src/document_picker_delivery.h libsystem_kernel/src/container.h android/surface/src/common/protocol.h libsystem_kernel/src/linux.h
build/lsk/src/export_share_bridge.o: libsystem_kernel/src/export_share_bridge.c libsystem_kernel/src/export_share_bridge.h libsystem_kernel/src/container.h android/surface/src/common/protocol.h libsystem_kernel/src/linux.h
build/lsk/src/present_api.o: libsystem_kernel/src/present_api.c libsystem_kernel/src/present.h android/surface/src/common/protocol.h
build/lsk/src/cadisplay.o: libsystem_kernel/src/cadisplay.c libsystem_kernel/src/cadisplay.h libsystem_kernel/src/present.h libsystem_kernel/src/iosurface.h libsystem_kernel/src/iokit.h
build/lsk/src/ipc.o: libsystem_kernel/src/ipc.c libsystem_kernel/src/ipc.h libsystem_kernel/src/hidsys.h libsystem_kernel/src/bks.h libsystem_kernel/src/launchd.h libsystem_kernel/src/trust_bridge.h libsystem_kernel/src/trust_bridge_ipc.h libsystem_kernel/src/xpcwire.h
build/lsk/src/trust_bridge.o: libsystem_kernel/src/trust_bridge.c libsystem_kernel/src/trust_bridge.h libsystem_kernel/src/svchost.h libsystem_kernel/src/xpcwire.h libsystem_kernel/src/ipc.h libsystem_kernel/src/linux.h
build/lsk/src/daemons.o: libsystem_kernel/src/daemons.c libsystem_kernel/src/daemons.h libsystem_kernel/src/containermanager.h libsystem_kernel/src/dnssd.h libsystem_kernel/src/trust_bridge.h
build/lsk/src/notifyd.o: libsystem_kernel/src/notifyd.c libsystem_kernel/src/notifyd.h
build/lsk/src/xpcwire.o: libsystem_kernel/src/xpcwire.c libsystem_kernel/src/xpcwire.h
build/lsk/src/bks.o: libsystem_kernel/src/bks.c libsystem_kernel/src/bks.h libsystem_kernel/src/ipc.h libsystem_kernel/src/linux.h
build/lsk/src/mach.o: libsystem_kernel/src/mach.c libsystem_kernel/src/ipc.h libsystem_kernel/src/linux.h libsystem_kernel/src/errno.h loader/image_infos.h
build/lsk/src/vm.o: libsystem_kernel/src/vm.c libsystem_kernel/src/ipc.h libsystem_kernel/src/linux.h libsystem_kernel/src/errno.h
build/lsk/src/sem.o: libsystem_kernel/src/sem.c libsystem_kernel/src/linux.h libsystem_kernel/src/errno.h
build/lsk/src/init.o build/lsk/src/thread.o build/lsk/src/workq.o build/lsk/src/ipc.o: libsystem_kernel/src/thread_suspend.h
build/lsk/src/init.o build/lsk/src/thread.o: libsystem_kernel/src/thread_debug.h
build/lsk/src/thread.o: libsystem_kernel/src/ipc.h

host-tests: build/tests/host/snapshot_test build/tests/host/safari_placeholder_test loader-plugin-test
	python3 tests/host/phone_launch_test.py
	tools/host_tests.sh
	build/tests/host/snapshot_test
	build/tests/host/safari_placeholder_test
