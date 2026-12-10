uikitcts_src := tests/apps/UIKitCTS
uikitcts_tbd := $(wildcard $(uikitcts_src)/tbd/*.tbd)

.PHONY: uikitcts-app
uikitcts-app: build/tests/apps/UIKitCTS.app/UIKitCTS build/tests/apps/UIKitCTS.app/Info.plist \
              build/tests/apps/UIKitCTSLegacy.app/UIKitCTS build/tests/apps/UIKitCTSLegacy.app/Info.plist

build/tests/apps/UIKitCTS.app/Info.plist: $(uikitcts_src)/Info.plist
	@mkdir -p $(@D)
	cp $< $@

build/tests/apps/UIKitCTSLegacy.app/Info.plist: $(uikitcts_src)/Info-legacy.plist
	@mkdir -p $(@D)
	cp $< $@

build/tests/apps/UIKitCTS.app/UIKitCTS: $(uikitcts_src)/main.m $(uikitcts_src)/API.h $(uikitcts_tbd)
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -fobjc-exceptions -fno-objc-constant-literals -Wall -Wextra -Werror \
		-Wno-unused-parameter -Wno-arc-retain-cycles -c $< -o build/tests/apps/UIKitCTS.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/UIKitCTS.o $(uikitcts_tbd)

build/tests/apps/UIKitCTSLegacy.app/UIKitCTS: build/tests/apps/UIKitCTS.app/UIKitCTS
	@mkdir -p $(@D)
	cp $< $@
