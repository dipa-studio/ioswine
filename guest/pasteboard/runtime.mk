paste_src := guest/pasteboard
paste_out := build/guest-pasteboard
paste_stubs := $(wildcard $(paste_src)/stubs/*.tbd)
paste_cflags := $(MACHO_CFLAGS) -Wall -Wextra -Werror -Ilibsystem_kernel/src -I$(paste_src)
paste_shared := $(paste_out)/provider.o $(paste_out)/bridge_adapter.o $(paste_out)/pasteboard_bridge.o

.PHONY: clipboard-runtime clipboard-runtime-probe
clipboard-runtime: $(paste_out)/pasted.dylib
clip_probe := $(paste_out)/ClipboardRuntimeProbe.app
clipboard-runtime-probe: $(clip_probe)/ClipboardRuntimeProbe $(clip_probe)/Info.plist

$(paste_out)/%.o: $(paste_src)/%.m $(paste_src)/PastedAPI.h $(paste_src)/provider.h $(paste_src)/bridge_adapter.h libsystem_kernel/src/pasteboard_bridge.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(paste_cflags) -fobjc-arc -c $< -o $@

$(paste_out)/bridge_adapter.o: $(paste_src)/bridge_adapter.c $(paste_src)/bridge_adapter.h libsystem_kernel/src/pasteboard_bridge.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(paste_cflags) -c $< -o $@

$(paste_out)/pasteboard_bridge.o: libsystem_kernel/src/pasteboard_bridge.c libsystem_kernel/src/pasteboard_bridge.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(paste_cflags) -DPASTEBOARD_BRIDGE_GUEST_DARWIN -c $< -o $@

$(paste_out)/pasted.o $(paste_out)/url_archive.o: $(paste_src)/url_archive.h

$(paste_out)/pasted.dylib: $(paste_out)/pasted.o $(paste_out)/url_archive.o $(paste_shared) $(paste_stubs)
	$(LD64) -arch arm64 -dylib -install_name /usr/lib/ioswine/pasted.dylib -exported_symbol _ioswine_start_pasted \
		-platform_version ios 17.0 17.0 -fixup_chains -o $@ $^

$(clip_probe)/ClipboardRuntimeProbe: $(pb_src)/runtime/probe.m $(pb_src)/PasteboardAPI.h tests/apps/TapLamp/UIKitAPI.h \
                                    $(pb_src)/UIKit.tbd $(filter-out %/Pasteboard.tbd,$(paste_stubs))
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o $(paste_out)/probe.o
	$(LD64) $(LD64_FLAGS) -o $@ $(paste_out)/probe.o $(filter %.tbd,$^)

$(clip_probe)/Info.plist: $(pb_src)/runtime/Info.plist
	@mkdir -p $(@D)
	cp $< $@

# Native Foundation implementation on the Linux development host (GNUstep).
.PHONY: clipboard-url-host-test
clipboard-url-host-test: $(paste_out)/url-archive-host
	$<

$(paste_out)/url-archive-host: $(paste_src)/url_archive.m $(pb_src)/runtime/url_archive_test.m \
                             libsystem_kernel/src/pasteboard_bridge.c libsystem_kernel/src/pasteboard_bridge.h \
                             $(paste_src)/url_archive.h $(paste_src)/PastedAPI.h
	@mkdir -p $(@D)
	$(HOST_CLANG) -std=gnu11 -Wall -Wextra -Werror -fblocks -fobjc-exceptions -fexceptions \
		-fconstant-string-class=NSConstantString -iquote $(paste_src) -iquote libsystem_kernel/src \
		$(filter %.m %.c,$^) -lgnustep-base -lobjc -o $@
