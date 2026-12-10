# Optional second makefile. No objects used by the production dylib change.
dns_src := tests/apps/NetProbe/dnssd
dns_out := build/netprobe-dnssd-capture
.PHONY: netprobe-dnssd-capture netprobe-dnssd-host
netprobe-dnssd-capture: $(dns_out)/capture.dylib

$(dns_out)/daemons.o: libsystem_kernel/src/daemons.c libsystem_kernel/src/daemons.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -Dsvchost_init=netprobe_dnssd_capture_init -c $< -o $@

$(dns_out)/capture.o: $(dns_src)/capture.c libsystem_kernel/src/svchost.h libsystem_kernel/src/xpcwire.h libsystem_kernel/src/linux.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -c $< -o $@

$(dns_out)/capture.dylib: $(filter-out build/lsk/src/daemons.o,$(LSK_SRC_OBJS)) $(dns_out)/daemons.o $(dns_out)/capture.o build/lsk/gen/stubs.o
	$(LD64) $(LSK_LD64_FLAGS) -o $@ $^
	@python3 -c 'import struct; f=open("$@", "r+b"); f.seek(8); f.write(struct.pack("<I", 0x80000002)); f.close()'

$(dns_out)/svchost.c: libsystem_kernel/src/svchost.c
	@mkdir -p $(@D)
	cp $< $@

$(dns_out)/host-test: $(dns_src)/host_test.c $(dns_src)/capture.c $(dns_out)/svchost.c libsystem_kernel/src/xpcwire.c libsystem_kernel/src/xpcwire.h libsystem_kernel/src/svchost.h tests/host/host-shim/linux.h
	$(HOST_CLANG) -std=gnu11 -O1 -g -Wall -Wextra -Werror -iquote tests/host/host-shim -iquote libsystem_kernel/src $(filter %.c,$^) -o $@

netprobe-dnssd-host: $(dns_out)/host-test
	$<
