# PasteboardProbe

Does a guest process get its own synthetic string back from a named `UIPasteboard`?
This command-line `.app` links UIKit and runs on the main thread without a window,
text field, edit menu or keyboard. It first checks that a UUID-based name does not
resolve, creates the board, and checks its `name` before accessing its contents.
It removes that name on normal or caught-exception paths after the identity check,
then looks it up with `create:NO`. A killed or stuck process cannot confirm cleanup.
The fixture never opens the general pasteboard or Android clipboard. It logs
booleans and counts; neither the UUID, test value, readback nor exception text is printed.

**079 PC baseline:** the private board was created and removed. The test setter
returned and the observer fired, but the read returned nil and `changeCount`
stayed at 0 (exit 1). The independent bootstrap check returned `1102`, no port
(exit 2). Logs: `build/079-clipboard-gz0CYewn/{data,service}/result.log`.

## Build and run

From the repository root, using the same clang and `ld64.lld` as the other fixtures:

```sh
make pasteboardprobe-app
```

On a staged PC runtime, the lead can run the two checks in fresh fixture homes.
No presenter or IPC payload tracing is needed:

```sh
app="$PWD/build/tests/apps/PasteboardProbe.app"
run="pasteboard-$(date +%s)-$$"
log=/data/local/tmp/ioswine
QID="$run" tools/qrun 90 "$app" >/dev/null
grep -a '^PasteboardProbe:' "$log/q-q$run.log"

QID="$run-svc" IOSWINE_PASTEBOARD_SERVICE_ONLY=1 tools/qrun 90 "$app" >/dev/null
grep -a '^PasteboardProbe:' "$log/q-q$run-svc.log"
```

| Evidence | Interpretation |
| --- | --- |
| `boardExists=0` / `named board unavailable` | `create:YES` returned nil in this CLI context. No set/get was attempted. A missing API, occupied name or identity mismatch has a separate marker and also stops before any content access. |
| `setReturned=1` | The void setter returned. Only `getReturned=1 stringPresent=1 matchesFixture=1` proves this same board returned the exact synthetic value; `stringPresent=0` is nil, and `stringPresent=1 matchesFixture=0` is different data. |
| `before=…`, `after=… advanced=…` | Change count is sampled before setting and after a main run-loop turn. Count movement alone is not readback. |
| `observer=1 …`, `callbackSeen=1` | A public `UIPasteboardChangedNotification` callback for **this board object** was received. `callbackSeen=0 windowElapsed=1` means none observed by the two-second deadline; `windowElapsed=0` means the run loop returned earlier. With no observer, callback delivery was not tested. Neither result measures a private XPC completion. |
| `removed=1`, `result=0` | In the normal run: the synthetic string matched, the count advanced and the name stopped resolving. `result=1` is a data/count/cleanup failure, `2` means no verified new named board, `3` is setup failure or exception. A missing final marker is an incomplete run; use the last `begin`/return pair, not the timeout, to locate the stop. |
| `bootstrapStatus=1102 hasPort=0` | In the **separate service-only run**, launchd reports `BOOTSTRAP_UNKNOWN_SERVICE` for `com.apple.pasteboard.pasted`. `bootstrapStatus=0 hasPort=1` means its registration resolved; this mode deallocates the send right and sends no message to the service. Other errors are not evidence of absence. |

A pass covers one handle in one guest process. There is no foreground scene,
second application, paste-consent prompt, general-board access or Android transfer
in this test. Independent results are possible: for example, named data could work
locally while the service lookup fails or no change callback arrives.

## What to look for on 23G90

In the supplied cache's `Pasteboard.framework`, the block for
`-[PBServerConnection serverConnection]` passes `com.apple.pasteboard.pasted`
(CFString `0x28740ee20`) to `initWithMachServiceName:options:` at `0x2687b9ce4`–
`0x2687b9cf0`. In an existing metadata trace of the **normal** run, match the
*exact* name in `[launchd] routine=0x324` or `0xcf`: `unknown service (error=124)`
or `found port (complex reply)`. Only a lookup from that run is evidence UIKit
requested the service; seeing no line does not establish absence.

The framework's `PBClientToServerProtocol` declares the following requests of
interest if the service is reachable. These are static selector names, not a
claim they were sent or completed. `launchd` does not trace NSXPC completions.

| Operation | Request to look for |
| --- | --- |
| Open/create | `pasteboardWithName:createIfNeeded:completionBlock:` |
| Save | `savePasteboard:dataProviderEndpoint:completionBlock:` |
| Fetch an item, if needed | `requestItemFromPasteboardWithName:UUID:authenticationMessage:itemIndex:typeIdentifier:dataOwner:loadContext:completionBlock:` |
| Delete, if server-backed | `deletePersistentPasteboardWithName:completionBlock:` |

For an existing selector-level trace, pair the request with its own completion;
the return of a public API or a change notification does not prove that private
callback ran. A provider-backed read may also use `PBDataProviderProtocol`'s
`loadRepresentationForItemAtIndex:type:completionBlock:`. No private selector
is invoked by the fixture, and no message body is required to evaluate it.
