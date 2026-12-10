# Explicit second makefile only. All replaced objects live in this private directory.
res_src := tests/apps/NetProbe/dnssd
res_out := build/netprobe-dnssd-result
res_qemu_include := $(if $(QEMU_SRC),$(QEMU_SRC)/include/plugins,/usr/include)
.PHONY: netprobe-dnssd-result netprobe-dnssd-result-host netprobe-dnssd-result-host-sanitized
netprobe-dnssd-result: $(res_out)/result.dylib $(res_out)/DNSResultProbe

$(res_out)/launchd.o: libsystem_kernel/src/launchd.c libsystem_kernel/src/launchd.h $(res_src)/result_listener.h $(res_src)/result.mk
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -include $(res_src)/result_listener.h -c $< -o $@

$(res_out)/daemons.o: libsystem_kernel/src/daemons.c libsystem_kernel/src/daemons.h $(res_src)/result.mk
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -Dsvchost_init=netprobe_result_init -c $< -o $@

$(res_out)/result_runtime.o: $(res_src)/result_runtime.c libsystem_kernel/src/launchd.h libsystem_kernel/src/svchost.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -c $< -o $@

$(res_out)/host/ipc.c: libsystem_kernel/src/ipc.c
	@mkdir -p $(@D)
	cp $< $@

$(res_out)/result.dylib: $(filter-out build/lsk/src/daemons.o build/lsk/src/launchd.o,$(LSK_SRC_OBJS)) $(res_out)/launchd.o $(res_out)/daemons.o $(res_out)/result_runtime.o build/lsk/gen/stubs.o
	$(LD64) $(LSK_LD64_FLAGS) -o $@ $^
	@python3 -c 'import struct; f=open("$@", "r+b"); f.seek(8); f.write(struct.pack("<I", 0x80000002)); f.close()'

$(res_out)/probe.o: $(res_src)/result_probe.m $(res_src)/result_xpc.h $(res_src)/result_state.h tests/apps/NetProbe/FixtureAPI.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -Wall -Wextra -Werror -fobjc-arc -c $< -o $@

$(res_out)/DNSResultProbe: $(res_out)/probe.o $(res_src)/libxpc.tbd tests/apps/NetProbe/Foundation.tbd tests/apps/TapLamp/libobjc.tbd tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd
	$(LD64) $(LD64_FLAGS) -o $@ $^

$(res_out)/host-test-sanitized $(res_out)/handoff-test-sanitized: res_sanitize := -fsanitize=address,undefined -fno-sanitize-recover=all
$(res_out)/host-test $(res_out)/host-test-sanitized: $(res_src)/result_test.c $(res_src)/result_state.h
	@mkdir -p $(@D)
	$(HOST_CLANG) -std=gnu11 -O1 -g -Wall -Wextra -Werror $(res_sanitize) $< -o $@

$(res_out)/host-launchd.c: libsystem_kernel/src/launchd.c
	@mkdir -p $(@D)
	cp $< $@

$(res_out)/handoff-test $(res_out)/handoff-test-sanitized: $(res_src)/result_handoff_test.c $(res_out)/host-launchd.c libsystem_kernel/src/xpcwire.c $(res_out)/host/ipc.c tests/host/launchd_listener_test.c tests/host/host-shim/linux.h
	$(HOST_CLANG) -std=gnu11 -O1 -g $(res_sanitize) -iquote $(res_out)/host -iquote $(res_src) \
	    -iquote tests/host/host-shim -iquote tests/host -iquote libsystem_kernel/src \
	    $< $(res_out)/host-launchd.c libsystem_kernel/src/xpcwire.c -o $@

netprobe-dnssd-result-host: $(res_out)/host-test $(res_out)/handoff-test
	$<
	$(res_out)/handoff-test

netprobe-dnssd-result-host-sanitized: $(res_out)/host-test-sanitized $(res_out)/handoff-test-sanitized
	$<
	$(res_out)/handoff-test-sanitized

$(res_out)/result-trace.so: $(res_src)/result_trace.c $(res_qemu_include)/qemu-plugin.h
	@mkdir -p $(@D)
	$(CC) -std=gnu11 -Wall -Wextra -Werror -shared -fPIC -O2 -I"$(res_qemu_include)" \
	    $$(pkg-config --cflags glib-2.0) $< $$(pkg-config --libs glib-2.0) -o $@
