# Included by the root Makefile.
pb_src := tests/apps/PasteboardProbe
pb_app := build/tests/apps/PasteboardProbe.app

.PHONY: pasteboardprobe-app
pasteboardprobe-app: $(pb_app)/PasteboardProbe $(pb_app)/Info.plist

$(pb_app)/Info.plist: $(pb_src)/Info.plist
	mkdir -p $(@D)
	cp $< $@

$(pb_app)/PasteboardProbe: $(pb_src)/main.m $(pb_src)/PasteboardAPI.h tests/apps/TapLamp/UIKitAPI.h \
        $(pb_src)/UIKit.tbd $(pb_src)/Foundation.tbd $(pb_src)/libobjc.tbd \
        tests/apps/TapLamp/CoreFoundation.tbd $(pb_src)/libSystem.tbd
	mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o build/tests/apps/PasteboardProbe.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/PasteboardProbe.o $(filter %.tbd,$^)
