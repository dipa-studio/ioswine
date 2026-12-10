# Private only: include explicitly after the top-level Makefile.
reply_src := tests/apps/NetProbe/trust-reply
reply_out := build/netprobe-trust-reply
reply_decoder := tests/apps/NetProbe/trust_request.c
reply_headers := tests/apps/NetProbe/trust_request.h libsystem_kernel/src/xpcwire.h libsystem_kernel/src/svchost.h libsystem_kernel/src/ipc.h

.PHONY: netprobe-trust-reply netprobe-trust-reply-host
netprobe-trust-reply: $(reply_out)/reject.dylib netprobe-app
netprobe-trust-reply-host: $(reply_out)/host-test
	$<

$(reply_out)/host-test: $(reply_src)/host_test.c $(reply_src)/sender.c $(reply_decoder) libsystem_kernel/src/xpcwire.c $(reply_headers) tests/host/host-shim/linux.h
	@mkdir -p $(@D)
	$(HOST_CLANG) -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
		-Itests/host/host-shim -iquote libsystem_kernel/src -iquote tests/apps/NetProbe $(filter %.c,$^) -o $@

$(reply_out)/sender.o: $(reply_src)/sender.c $(reply_headers) libsystem_kernel/src/linux.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -Itests/apps/NetProbe -c $< -o $@

$(reply_out)/request.o: $(reply_decoder) tests/apps/NetProbe/trust_request.h libsystem_kernel/src/xpcwire.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -c $< -o $@

$(reply_out)/daemons.o: libsystem_kernel/src/daemons.c libsystem_kernel/src/daemons.h
	@mkdir -p $(@D)
	$(HOST_CLANG) $(LSK_CFLAGS) -Dsvchost_init=netprobe_trust_reply_init -c $< -o $@

$(reply_out)/reject.dylib: $(filter-out build/lsk/src/daemons.o,$(LSK_SRC_OBJS)) build/lsk/gen/stubs.o $(reply_out)/daemons.o $(reply_out)/sender.o $(reply_out)/request.o
	$(LD64) $(LSK_LD64_FLAGS) -o $@ $^
	@python3 -c 'import struct; f=open("$@", "r+b"); f.seek(8); f.write(struct.pack("<I", 0x80000002)); f.close()'
