cts_src := tests/apps/PlatformCTS
cts_app := build/tests/apps/PlatformCTS.app
cts_stubs := $(wildcard $(cts_src)/*.tbd) tests/libsys/CoreFoundation.tbd \
             tests/apps/MetalDrawableProbe/Metal.tbd tests/apps/MetalDrawableProbe/timing/QuartzCore.tbd

.PHONY: platformcts-app
platformcts-app: $(cts_app)/PlatformCTS $(cts_app)/Info.plist

$(cts_app)/Info.plist: $(cts_src)/Info.plist
	@mkdir -p $(@D)
	cp $< $@

$(cts_app)/PlatformCTS: $(cts_src)/main.m $(wildcard $(cts_src)/*.h $(cts_src)/*.inc) tests/apps/TapLamp/UIKitAPI.h $(cts_stubs)
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -fno-objc-constant-literals -Wall -Wextra -Werror -c $< -o build/tests/apps/PlatformCTS.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/PlatformCTS.o $(cts_stubs)
