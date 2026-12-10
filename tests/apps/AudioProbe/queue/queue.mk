# Private diagnostic targets; include after the main Makefile.
aq_dir := tests/apps/AudioProbe/queue
aq_out := build/audio-queue-receipt
.PHONY: aq-receipt aq-receipt-host
aq-receipt: $(aq_out)/AQReceipt $(aq_out)/receipt.dylib
aq-receipt-host: $(aq_out)/receipt-test
	$<

$(aq_out)/AQReceipt: $(aq_dir)/probe.c $(aq_dir)/fixture.h tests/apps/AudioProbe/AudioToolbox.tbd tests/libsys/libSystem.tbd
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -std=c11 -Wall -Wextra -Werror -c $< -o $@.o
	$(LD64) $(LD64_FLAGS) -o $@ $@.o $(filter %.tbd,$^)

$(aq_out)/receipt.o: $(aq_dir)/receipt.c $(aq_dir)/fixture.h libsystem_kernel/src/svchost.h libsystem_kernel/src/xpcwire.h libsystem_kernel/src/ipc.h libsystem_kernel/src/linux.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -std=c11 -Wall -Wextra -Werror -c $< -o $@

$(aq_out)/daemons.o: libsystem_kernel/src/daemons.c libsystem_kernel/src/daemons.h libsystem_kernel/src/svchost.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -Dsvchost_init=aq_receipt_init -c $< -o $@

$(aq_out)/receipt.dylib: $(filter-out build/lsk/src/daemons.o,$(LSK_SRC_OBJS)) build/lsk/gen/stubs.o $(aq_out)/daemons.o $(aq_out)/receipt.o
	$(LD64) $(LSK_LD64_FLAGS) -o $@ $^
	@python3 -c 'import struct; f=open("$@", "r+b"); f.seek(8); f.write(struct.pack("<I", 0x80000002)); f.close()'

$(aq_out)/receipt-test: $(aq_dir)/receipt_test.c $(aq_dir)/receipt.c $(aq_dir)/fixture.h libsystem_kernel/src/xpcwire.c libsystem_kernel/src/xpcwire.h libsystem_kernel/src/svchost.h libsystem_kernel/src/ipc.h tests/host/host-shim/linux.h
	@mkdir -p $(@D)
	$(HOST_CLANG) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
		-Itests/host/host-shim -iquote libsystem_kernel/src $(filter %.c,$^) -o $@
