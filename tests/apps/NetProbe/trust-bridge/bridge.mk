# Explicit second makefile. All patched source and relinked objects are private.
tb_src := tests/apps/NetProbe/trust-bridge
tb_out := build/trust-bridge
tb_flags := $(LSK_CFLAGS) -iquote $(tb_src)
tb_common := $(tb_out)/xpcwire.o $(tb_out)/daemons.o $(tb_out)/transport.o $(tb_out)/worker.o $(tb_out)/start.o build/lsk/gen/stubs.o
tb_stock := $(filter-out build/lsk/src/ipc.o build/lsk/src/xpcwire.o build/lsk/src/daemons.o,$(LSK_SRC_OBJS))
.PHONY: trust-bridge trust-bridge-network trust-bridge-host
trust-bridge: $(tb_out)/daemon.dylib $(tb_out)/client.dylib
# DNS-SD and endpoint transfer are part of the regular runtime. The runner
# selects the network namespace; both client roles use the same LSK.
trust-bridge-network: trust-bridge
trust-bridge-host: $(tb_out)/ipc.c $(tb_out)/xpcwire.c
	bash $(tb_src)/host-check.sh

$(tb_out)/%.c: libsystem_kernel/src/%.c $(tb_src)/%.patch
	@mkdir -p $(@D)
	patch --batch --fuzz=0 -o $@.tmp $< < $(tb_src)/$*.patch && mv $@.tmp $@

$(tb_out)/daemon.o $(tb_out)/client.o: $(tb_out)/%.o: $(tb_out)/ipc.c $(tb_src)/%.h $(tb_src)/mach.h $(tb_src)/bridge.h $(tb_src)/bridge.mk
	$(HOST_CLANG) $(tb_flags) -MMD -MP -MF $@.d -DTB_ROLE='"$*.h"' -c $< -o $@
-include $(tb_out)/daemon.o.d $(tb_out)/client.o.d
$(tb_out)/xpcwire.o: $(tb_out)/xpcwire.c $(tb_src)/inspect.h $(tb_src)/bridge.h
	$(HOST_CLANG) $(tb_flags) -c $< -o $@
$(tb_out)/daemons.o: libsystem_kernel/src/daemons.c
	@mkdir -p $(@D)
	$(HOST_CLANG) $(tb_flags) -Dsvchost_init=tb_runtime_init -c $< -o $@
$(tb_out)/bsd.o: $(tb_out)/bsd.c
	$(HOST_CLANG) $(tb_flags) -c $< -o $@
$(tb_out)/launchd.o: tests/apps/NetProbe/trust-launch/observer.c libsystem_kernel/src/launchd.c
	@mkdir -p $(@D)
	$(HOST_CLANG) $(tb_flags) -Dlaunchd_process_msg=trust_launch_handle -c $< -o $@
$(tb_out)/%.o: $(tb_src)/%.c $(tb_src)/bridge.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(tb_flags) -Wall -Wextra -Werror -c $< -o $@
$(tb_out)/worker.o: $(tb_src)/worker.S
	@mkdir -p $(@D)
	$(HOST_CLANG) -target arm64e-apple-ios17.0 -c $< -o $@

$(tb_out)/daemon.dylib: $(filter-out build/lsk/src/launchd.o build/lsk/src/bsd.o,$(tb_stock)) $(tb_common) $(tb_out)/daemon.o $(tb_out)/launchd.o $(tb_out)/bsd.o
$(tb_out)/client.dylib: $(tb_stock) $(tb_common) $(tb_out)/client.o
$(tb_out)/daemon.dylib $(tb_out)/client.dylib:
	$(LD64) $(LSK_LD64_FLAGS) -o $@ $^
	@python3 -c 'import struct; f=open("$@", "r+b"); f.seek(8); f.write(struct.pack("<I", 0x80000002)); f.close()'
