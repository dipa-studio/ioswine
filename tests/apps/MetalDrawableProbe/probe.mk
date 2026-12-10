# Included by the root Makefile.
mdp_src := tests/apps/MetalDrawableProbe
mdp_app := build/tests/apps/MetalDrawableProbe.app

.PHONY: metal-drawable-probe
metal-drawable-probe: $(mdp_app)/MetalDrawableProbe $(mdp_app)/Info.plist

$(mdp_app)/Info.plist: $(mdp_src)/Info.plist
	mkdir -p $(@D)
	cp $< $@

$(mdp_app)/MetalDrawableProbe: $(mdp_src)/main.m $(mdp_src)/ProbeAPI.h tests/apps/TapLamp/UIKitAPI.h \
        $(mdp_src)/paced/PacedRun.h $(mdp_src)/paced/PacedRun.m \
        tests/apps/MetalTriangle/TriangleShaders.h $(mdp_src)/Metal.tbd $(mdp_src)/QuartzCore.tbd \
        tests/apps/EditProbe/UIKit.tbd tests/apps/NetProbe/Foundation.tbd tests/apps/ControlProbe/libobjc.tbd \
        tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd
	mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o build/tests/apps/MetalDrawableProbe.o
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $(mdp_src)/paced/PacedRun.m -o build/tests/apps/MetalDrawablePaced.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/MetalDrawableProbe.o build/tests/apps/MetalDrawablePaced.o $(filter %.tbd,$^)

classic_app := build/tests/apps/ClassicToolbarProbe.app
.PHONY: classic-toolbar-probe
classic-toolbar-probe: $(classic_app)/ClassicToolbarProbe $(classic_app)/Info.plist

$(classic_app)/Info.plist: $(mdp_src)/Info.plist
	mkdir -p $(@D)
	sed -e 's/MetalDrawableProbe/ClassicToolbarProbe/g' -e 's/metaldrawableprobe/classictoolbarprobe/g' -e 's/DrawableSceneDelegate/ClassicSceneDelegate/g' $< > $@

$(classic_app)/ClassicToolbarProbe: $(mdp_src)/timing/classic.m tests/apps/TapLamp/UIKitAPI.h \
        $(mdp_src)/timing/UIKit.tbd $(mdp_src)/timing/QuartzCore.tbd $(mdp_src)/timing/Foundation.tbd \
        tests/apps/ControlProbe/libobjc.tbd tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd
	mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o build/tests/apps/ClassicToolbarProbe.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/ClassicToolbarProbe.o $(filter %.tbd,$^)
