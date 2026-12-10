scene_probe_src := tests/apps/SceneLifecycleProbe
scene_probe_app := build/tests/apps/SceneLifecycleProbe.app

.PHONY: scenelifecycleprobe-app
scenelifecycleprobe-app: $(scene_probe_app)/SceneLifecycleProbe $(scene_probe_app)/Info.plist

$(scene_probe_app)/Info.plist: $(scene_probe_src)/Info.plist
	mkdir -p $(@D)
	cp $< $@

$(scene_probe_app)/SceneLifecycleProbe: $(scene_probe_src)/main.m $(scene_probe_src)/SceneAPI.h \
        tests/apps/TapLamp/UIKitAPI.h $(scene_probe_src)/Foundation.tbd tests/apps/TapLamp/UIKit.tbd \
        tests/apps/TapLamp/CoreFoundation.tbd tests/apps/TapLamp/libobjc.tbd tests/libsys/libSystem.tbd
	mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o build/tests/apps/SceneLifecycleProbe.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/SceneLifecycleProbe.o $(filter %.tbd,$^)
