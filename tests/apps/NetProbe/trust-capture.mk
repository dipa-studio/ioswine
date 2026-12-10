# Include after the repository Makefile. Relink only a private test dylib.
trust_out := build/netprobe-trust-capture
.PHONY: netprobe-trust-capture
netprobe-trust-capture: $(trust_out)/capture.dylib

$(trust_out)/daemons.o: libsystem_kernel/src/daemons.c libsystem_kernel/src/daemons.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -Dsvchost_init=netprobe_trust_capture_init -c $< -o $@

$(trust_out)/capture.o: tests/apps/NetProbe/trust_capture.c tests/apps/NetProbe/trust_request.h libsystem_kernel/src/svchost.h libsystem_kernel/src/xpcwire.h libsystem_kernel/src/linux.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -DNETPROBE_TYPED_CAPTURE -c $< -o $@

$(trust_out)/request.o: tests/apps/NetProbe/trust_request.c tests/apps/NetProbe/trust_request.h libsystem_kernel/src/xpcwire.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -c $< -o $@

$(trust_out)/capture.dylib: $(filter-out build/lsk/src/daemons.o,$(LSK_SRC_OBJS)) build/lsk/gen/stubs.o $(trust_out)/daemons.o $(trust_out)/capture.o $(trust_out)/request.o
	$(LD64) $(LSK_LD64_FLAGS) -o $@ $^
	@python3 -c 'import struct; f=open("$@", "r+b"); f.seek(8); f.write(struct.pack("<I", 0x80000002)); f.close()'
