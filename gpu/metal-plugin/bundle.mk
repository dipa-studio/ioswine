# No iOS SDK, Apple binary, translator or Android library in the guest link.
metal_src := gpu/metal-plugin
metal_out := build/metal-plugin
metal_bundle := $(metal_out)/IOSwineMetal.bundle

.PHONY: metal-plugin
metal-plugin: $(metal_bundle)/Info.plist $(metal_bundle)/IOSwineMetal

$(metal_bundle)/Info.plist: $(metal_src)/Info.plist
	@mkdir -p $(@D)
	cp $< $@

$(metal_out)/plugin.o: $(metal_src)/IOSwineMetal.m $(metal_src)/abi.h $(metal_src)/pixels.h $(metal_src)/wire.h $(metal_src)/wire087.h $(metal_src)/heap_ranges.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o $@

$(metal_out)/pixels.o: $(metal_src)/pixels.c $(metal_src)/pixels.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -Wall -Wextra -Werror -c $< -o $@

$(metal_out)/wire.o: $(metal_src)/wire.c $(metal_src)/wire.h $(metal_src)/pixels.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -Wall -Wextra -Werror -c $< -o $@

$(metal_out)/wire087.o: $(metal_src)/wire087.c $(metal_src)/wire087.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -Wall -Wextra -Werror -c $< -o $@

$(metal_out)/compiler.o: $(metal_src)/compiler.m $(metal_src)/abi.h $(metal_src)/wire.h $(metal_src)/pixels.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o $@

$(metal_bundle)/IOSwineMetal: $(metal_out)/plugin.o $(metal_out)/pixels.o $(metal_out)/wire.o $(metal_out)/wire087.o $(metal_out)/compiler.o $(wildcard $(metal_src)/stubs/*.tbd)
	@mkdir -p $(@D)
	$(LD64) -arch arm64 -bundle -platform_version ios 17.0 17.0 -fixup_chains -o $@ $^

# Independent guest witness for the array factory (the UI probe only uses the default).
$(metal_out)/factory-probe: $(metal_src)/factory_probe.m $(metal_src)/factory.tbd \
                       $(metal_src)/stubs/Foundation.tbd $(metal_src)/stubs/CoreFoundation.tbd \
                       $(metal_src)/stubs/libobjc.tbd tests/libsys/libSystem.tbd
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o $@.o
	$(LD64) $(LD64_FLAGS) -o $@ $@.o $(filter %.tbd,$^)
