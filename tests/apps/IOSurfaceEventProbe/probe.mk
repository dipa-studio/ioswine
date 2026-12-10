# Standalone private fixture: make -f Makefile -f tests/apps/IOSurfaceEventProbe/probe.mk iosurface-event-probe
event_probe := tests/apps/IOSurfaceEventProbe
.PHONY: iosurface-event-probe
iosurface-event-probe: build/tests/libsys/iosurface_event_probe

build/tests/libsys/iosurface_event_probe: $(event_probe)/probe.m $(event_probe)/IOSurface.tbd $(event_probe)/IOKit.tbd \
        guest/pasteboard/stubs/libobjc.tbd tests/libsys/libSystem.tbd
	mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fno-objc-arc -fno-objc-convert-messages-to-runtime-calls -Wall -Wextra -Werror -c $< -o $@.o
	$(LD64) $(LD64_FLAGS) -o $@ $@.o $(filter %.tbd,$^)
