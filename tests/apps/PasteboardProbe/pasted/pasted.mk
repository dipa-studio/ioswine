# Private in-process fixture; the normal runtime never links its store or probe.
pasted_src := $(pb_src)/pasted
pasted_out := build/pasteboard-pasted
pasted_app := $(pasted_out)/PasteboardProbe.app

.PHONY: pasteboard-pasted pasteboard-pasted-host
pasteboard-pasted: $(pasted_app)/PasteboardProbe $(pasted_app)/Info.plist $(pasted_out)/kernel.dylib

$(pasted_out)/launchd.o: libsystem_kernel/src/launchd.c libsystem_kernel/src/launchd.h $(pasted_src)/listener.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -include $(pasted_src)/listener.h -c $< -o $@

$(pasted_out)/kernel.dylib: $(filter-out build/lsk/src/launchd.o,$(LSK_SRC_OBJS)) $(pasted_out)/launchd.o build/lsk/gen/stubs.o
	$(LD64) $(LSK_LD64_FLAGS) -o $@ $^
	@python3 -c 'import struct; f=open("$@", "r+b"); f.seek(8); f.write(struct.pack("<I", 0x80000002)); f.close()'

$(pasted_out)/%.o: $(pasted_src)/%.m $(pasted_src)/service.h $(paste_src)/PastedAPI.h $(paste_src)/provider.h $(paste_src)/bridge_adapter.h libsystem_kernel/src/pasteboard_bridge.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(paste_cflags) -fobjc-arc -c $< -o $@

$(pasted_app)/PasteboardProbe: $(pasted_out)/probe.o $(pasted_out)/service.o $(paste_shared) $(paste_stubs) $(pb_src)/UIKit.tbd
	@mkdir -p $(@D)
	$(LD64) $(LD64_FLAGS) -o $@ $^

$(pasted_app)/Info.plist: $(pb_src)/Info.plist
	@mkdir -p $(@D)
	cp $< $@

pasteboard-pasted-host:
	CC="$(HOST_CLANG)" bash $(pasted_src)/host-test.sh
