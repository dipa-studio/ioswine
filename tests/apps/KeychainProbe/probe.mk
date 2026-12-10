kc_app := build/tests/apps/KeychainProbe.app
kc_src := tests/apps/KeychainProbe
.PHONY: keychainprobe-app secitem-test
keychainprobe-app: $(kc_app)/KeychainProbe $(kc_app)/Info.plist

$(kc_app)/Info.plist: $(kc_src)/Info.plist
	@mkdir -p $(@D)
	cp $< $@

$(kc_app)/KeychainProbe: $(kc_src)/main.m tests/apps/NetProbe/FixtureAPI.h $(kc_src)/Security.tbd \
        tests/apps/NetProbe/Foundation.tbd tests/libsys/CoreFoundation.tbd tests/apps/TapLamp/libobjc.tbd tests/libsys/libSystem.tbd
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o build/tests/apps/KeychainProbe.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/KeychainProbe.o $(filter %.tbd,$^)

kc_lsk := libsystem_kernel/src
kc_tests := tests/host/secitem_test.c $(addprefix $(kc_lsk)/,secitem.c secitem_store.c container.c xpcwire.c pasteboard_bridge.c)
kc_headers := $(addprefix $(kc_lsk)/,secitem.h secitem_store.h container.h xpcwire.h svchost.h ipc.h pasteboard_bridge.h)
kc_svchost := build/tests/host/secitem/svchost.c
$(kc_svchost): $(kc_lsk)/svchost.c
	@mkdir -p $(@D)
	cp $< $@

build/tests/host/secitem_test_san: kc_san := -fsanitize=address,undefined -fno-sanitize-recover=all
build/tests/host/secitem_test build/tests/host/secitem_test_san: $(kc_tests) $(kc_headers) $(kc_svchost) tests/host/host-shim/linux.h
	@mkdir -p $(@D)
	$(HOST_CLANG) -std=gnu11 -Wall -Wextra -Werror -O1 -g $(kc_san) -iquote tests/host/host-shim -iquote $(kc_lsk) $(kc_tests) $(kc_svchost) -o $@

secitem-test: build/tests/host/secitem_test build/tests/host/secitem_test_san
	build/tests/host/secitem_test
	build/tests/host/secitem_test_san
