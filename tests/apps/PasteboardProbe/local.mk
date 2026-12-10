# Include after the root Makefile. The normal fixture and LSK are not relinked.
pb_local := build/pasteboard-local
pb_local_app := $(pb_local)/PasteboardProbe.app

.PHONY: pasteboard-local-probe
pasteboard-local-probe: $(pb_local_app)/PasteboardProbe $(pb_local_app)/Info.plist

# Optional host-only branch observations, with the repository's QEMU plugin API.
$(pb_local)/branch-trace.so: $(pb_src)/branch_trace.c
	mkdir -p $(@D)
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -shared -fPIC -fvisibility=hidden \
	    $< -o $@ $$(pkg-config --cflags --libs glib-2.0)

$(pb_local_app)/Info.plist: $(pb_src)/Info.plist
	mkdir -p $(@D)
	cp $< $@

$(pb_local)/local-store.o: $(pb_src)/local-store.m $(pb_src)/PasteboardAPI.h tests/apps/TapLamp/UIKitAPI.h
	mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o $@

$(pb_local_app)/PasteboardProbe: $(pb_local)/local-store.o $(pb_src)/UIKit.tbd $(pb_src)/Foundation.tbd \
        $(pb_src)/libobjc.tbd tests/apps/TapLamp/CoreFoundation.tbd $(pb_src)/local-libSystem.tbd
	mkdir -p $(@D)
	$(LD64) $(LD64_FLAGS) -o $@ $^
