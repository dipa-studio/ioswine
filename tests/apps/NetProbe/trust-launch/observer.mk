# Optional second makefile. Substitute only launchd.o in the private link.
tl_src := tests/apps/NetProbe/trust-launch
tl_out := build/trust-launch
.PHONY: trust-launch-observer
trust-launch-observer: $(tl_out)/observer.dylib

$(tl_out)/launchd.o: $(tl_src)/observer.c libsystem_kernel/src/launchd.c libsystem_kernel/src/launchd.h libsystem_kernel/src/ipc.h libsystem_kernel/src/xpcwire.h libsystem_kernel/src/linux.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -Dlaunchd_process_msg=trust_launch_handle -c $< -o $@

$(tl_out)/observer.dylib: $(filter-out build/lsk/src/launchd.o,$(LSK_SRC_OBJS)) $(tl_out)/launchd.o build/lsk/gen/stubs.o
	$(LD64) $(LSK_LD64_FLAGS) -o $@ $^
	@python3 -c 'import struct; f=open("$@", "r+b"); f.seek(8); f.write(struct.pack("<I", 0x80000002)); f.close()'
