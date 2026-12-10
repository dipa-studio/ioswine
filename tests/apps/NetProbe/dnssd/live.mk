# Build a drop-in LSK for ordinary NetProbe with no edits to shared IPC/launchd.
live_src := tests/apps/NetProbe/dnssd
live_out := build/netprobe-dnssd-live
.PHONY: netprobe-dnssd-live netprobe-dnssd-live-host netprobe-dnssd-live-host-sanitized
netprobe-dnssd-live: $(live_out)/live.dylib

$(live_out)/ipc.c: libsystem_kernel/src/ipc.c
	@mkdir -p $(@D)
	cp $< $@
$(live_out)/launchd.o: libsystem_kernel/src/launchd.c $(live_src)/live_listener.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -include $(live_src)/live_listener.h -c $< -o $@
$(live_out)/daemons.o: libsystem_kernel/src/daemons.c
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -Dsvchost_init=dnssd_live_init -c $< -o $@
$(live_out)/live_init.o: $(live_src)/live_init.c libsystem_kernel/src/dnssd.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -c $< -o $@
$(live_out)/live.dylib: $(filter-out build/lsk/src/daemons.o build/lsk/src/launchd.o,$(LSK_SRC_OBJS)) $(live_out)/launchd.o $(live_out)/daemons.o $(live_out)/live_init.o build/lsk/gen/stubs.o
	$(LD64) $(LSK_LD64_FLAGS) -o $@ $^
	@python3 -c 'import struct; f=open("$@","r+b"); f.seek(8); f.write(struct.pack("<I",0x80000002)); f.close()'

# Real netlink interface data on Linux, with the repository's x86 syscall shim.
$(live_out)/iflist.c: libsystem_kernel/src/iflist.c
	@mkdir -p $(@D)
	cp $< $@
$(live_out)/host-launchd.c: libsystem_kernel/src/launchd.c $(live_src)/live_listener.h $(live_src)/live.mk
	@mkdir -p $(@D)
	( echo '#include "live_listener.h"'; cat $< ) > $@
$(live_out)/transport-san: live_san := -fsanitize=address,undefined -fno-sanitize-recover=all
$(live_out)/transport $(live_out)/transport-san: tests/host/dnssd_client.h
$(live_out)/transport $(live_out)/transport-san: $(live_src)/live_transport_test.c $(live_src)/live_init.c $(live_out)/ipc.c $(live_out)/host-launchd.c $(live_out)/iflist.c libsystem_kernel/src/dnssd.c libsystem_kernel/src/dnssd.h libsystem_kernel/src/xpcwire.c tests/host/launchd_listener_test.c
	$(HOST_CLANG) -std=gnu11 -O1 -g $(live_san) -iquote $(live_out) -iquote $(live_src) -iquote tests/host/host-shim -iquote tests/host -iquote libsystem_kernel/src $< $(live_src)/live_init.c $(live_out)/host-launchd.c $(live_out)/iflist.c libsystem_kernel/src/dnssd.c libsystem_kernel/src/xpcwire.c -pthread -o $@
$(live_out)/host-san: live_san := -fsanitize=address,undefined -fno-sanitize-recover=all
$(live_out)/host $(live_out)/host-san: tests/host/dnssd_test.c libsystem_kernel/src/dnssd.c libsystem_kernel/src/dnssd.h libsystem_kernel/src/xpcwire.c $(live_out)/iflist.c
	$(HOST_CLANG) -std=gnu11 -O1 -g -Wall -Wextra -Werror $(live_san) -iquote tests/host/host-shim -iquote libsystem_kernel/src $< libsystem_kernel/src/xpcwire.c $(live_out)/iflist.c -pthread -o $@
netprobe-dnssd-live-host: $(live_out)/host $(live_out)/transport
	$<
	$(live_out)/transport
	$(live_out)/transport --bootstrap
netprobe-dnssd-live-host-sanitized: $(live_out)/host-san $(live_out)/transport-san
	$<
	$(live_out)/transport-san
	$(live_out)/transport-san --bootstrap
