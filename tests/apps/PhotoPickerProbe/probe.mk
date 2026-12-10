# Build from the repository root with -f Makefile -f tests/apps/PhotoPickerProbe/probe.mk.
photo_probe_src := tests/apps/PhotoPickerProbe
photo_probe_app := build/tests/apps/PhotoPickerProbe.app

.PHONY: photopickerprobe-app
photopickerprobe-app: $(photo_probe_app)/PhotoPickerProbe $(photo_probe_app)/Info.plist

$(photo_probe_app)/Info.plist: $(photo_probe_src)/Info.plist
	@mkdir -p $(@D)
	cp $< $@

$(photo_probe_app)/PhotoPickerProbe: $(photo_probe_src)/main.m $(photo_probe_src)/pixel.inc tests/apps/TapLamp/UIKitAPI.h \
        $(photo_probe_src)/PhotosUI.tbd $(photo_probe_src)/UIKit.tbd tests/apps/NetProbe/Foundation.tbd \
        tests/apps/TapLamp/libobjc.tbd tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o build/tests/apps/PhotoPickerProbe.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/PhotoPickerProbe.o $(filter %.tbd,$^)
