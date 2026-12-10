# NamedListenerProbe

Build with `make namedlistenerprobe-app`. Run `build/tests/apps/NamedListenerProbe.app`
with the guest runtime containing the named-listener change. The fixture uses
the supplied Foundation and libxpc, in one process, on the fixed Mach service
`org.ioswine.test.named-listener`. No additional service or configuration is needed.

`NamedListenerProbe: listener:shouldAcceptNewConnection:` is logged inside the
Foundation delegate method. The server and client then log their respective
copies of the request nonce. Only a matching reply after both callbacks produces
`NamedListenerProbe: PASS code=0 accepted=1 handled=1` and exit 0. A proxy error
or a 20-second timeout fails. The original main thread pumps the Foundation run
loop and returns the logged code to the loader (12 on timeout). An outer launch
timeout should cover guest startup and any synchronous call that hangs.
The probe has no UIKit or keyboard-service dependency.

On 23G90, libxpc sets `MPO_CONNECTION_PORT` and passes the service's send
name at offset 8 in `mach_port_options_t` (`0x197f8e2f0`–`0x197f8e318`).
After checking the received `w00t` descriptors, its named-listener path can
call `mach_port_is_connection_for_service` (`0x197f8efe8`). The former shim
always returned 5, which that branch rejects at `0x197f8eff4`. With IPC tracing,
`is_connection_for_service ... -> match` confirms this check for the particular
guest run; it does not by itself prove Foundation invoked the delegate.
