# Named pasteboard: local storage versus the `pasted` save

On 23G90, UIKit has a real process-local store for **nonpersistent** item collections. A named board is not necessarily nonpersistent. The [079 default-board run](README.md) logged `PBErrorDomain/7` on both creation and the string write; it does not establish whether the local store works. `local-store.m` asks UIKit to disable persistence for two newly created, identity-checked fixture boards and uses only public calls. No backend or daemon is installed.

## Why the two paths differ

Static observations from the supplied cache (unslid addresses):

* In `UIKitCore`, the named-create block at `0x18a660314` passes `YES` to `_pasteboardCacheQueue_setPersistent:currentNotificationState:outNewNotificationState:`. When no collection exists, the true arm constructs one, sets its name and persistence, puts it in the name map, then tries to save (`0x18a660cfc–0x18a660d5c`). If a collection already exists, `0x18a660cf4` sends it `setPersistent:` with the caller's flag. The public instance setter at `0x18a660c9c` branches to the `_setPersistent:` selector. This shows an available path on this build, not a promise that the public setter changes every board.
* When setting items, `0x18a665448` copies a collection with the new items. `0x18a6654ec` sends `_saveItemCollection:`; `0x18a665510` sends the UIKit type-change notification. A notification is possible even if persistence fails.
* Inside the save, `0x18a65fa58` asks the **collection** `isPersistent`. The false branch (`0x18a65fb28`) writes it into the process's name map (`0x18a65fb38`) and increments its own `changeCount` by one (`0x18a65fb40–0x18a65fb4c`). Lookup checks the local collection at `0x1894adb28` before asking `PBServerConnection` with `createIfNeeded:NO` at `0x1894adb7c`.
* The true branch gets the collection's `dataConsumersEndpoint` and calls `savePasteboard:dataProviderEndpoint:error:` (`0x18a65fa90–0x18a65fab4`). `Pasteboard.framework` asks the synchronous proxy to `savePasteboard:dataProviderEndpoint:completionBlock:` at `0x2687c7b2c`. Its reply block (`0x2687c7c84`) reads the response count at `0x2687c7d54`; the caller applies it at `0x2687c7b58`. UIKit consumes `notificationState` and `sharingToken` on the no-error path at `0x18a65fb70` and `0x18a65fb7c`.

## Typed service contract

These are the declared **ordered** arguments and reply block values on `PBNewClientToServerXPCInterface` (`0x2687b9d70`) and the separate provider interface (`0x2687e1158`). `contract_test.py` matches selector and extended signature **in the same protocol method slot**. This is static ABI evidence, not a recording of a request or a genuine daemon reply.

| Operation | Request (excluding the reply block) | Reply block arguments, in order |
| --- | --- | --- |
| Look up/create | `NSString *name`, `BOOL createIfNeeded` | `PBItemCollection *`, `NSError *` |
| Save | `PBItemCollection *`, `NSXPCListenerEndpoint *` | `PBSaveResponse *`, `NSError *` |
| Request item | `NSString *name`, `NSUUID *`, `BKSHIDEventAuthenticationMessage *`, unsigned 64-bit index, `NSString *typeIdentifier`, signed 64-bit data owner, `PBLoadRequestContext *` | `NSData *`, `PBSecurityScopedURLWrapper *`, `PBResponseMetadata *`, `NSError *` |
| Delete persistent name | `NSString *name` | unsigned 64-bit value, `NSError *` |
| Provider: load representation | unsigned 64-bit index, `NSString *type` | `NSData *`, `PBSecurityScopedURLWrapper *`, **`NSError *`, `NSUUID *`** |

`-[PBSaveResponse encodeWithCoder:]` encodes `notificationState` with `encodeInt64:forKey:`, `changeCount` with `encodeInteger:forKey:`, and `sharingToken` with `encodeObject:forKey:` (`0x2687d4670`, `0x2687d4684`, `0x2687d4698`). `initWithCoder:` reads the corresponding values and asks for the token class (`0x2687d45ac–0x2687d4614`). A scalar count or a bare XPC success dictionary cannot stand in for this reply object. In `PBItem`'s encoder at `0x2687cf910–0x2687cf9d0`, the fields are `UUID`, `typeOrder`, `preferredRepresentation`, `visibility`, `dataAvailability`, `metadata`, `privateMetadata`, and `isStoredOnServer`. The presence of a representation type does not establish the presence of readable string bytes. The provider and item-fetch replies are distinct; do not forward one block's arguments unchanged into the other.

## Acceptance

From the repo root:

```sh
cache=vendor-local/23G90__iPhone17,3
python3 -B tests/apps/PasteboardProbe/contract_test.py "$cache"
make -j4 -f Makefile -f tests/apps/PasteboardProbe/local.mk \
    pasteboard-local-probe build/pasteboard-local/branch-trace.so
app="$PWD/build/pasteboard-local/PasteboardProbe.app"
python3 -B tools/importcheck.py "$app/PasteboardProbe" --cache-dir "$cache"
```

For the lead's PC guest, use the normal runtime with no `pasted` registered. The plugin is optional; it reads only the 16-byte cache UUID from guest memory. It samples fixed code locations without reading registers, objects, ports, board names or strings. It keeps its own output descriptor so the private fixture can redirect UIKit's diagnostics to `/dev/null` before it creates a name.

```sh
run="080-pblocal-$(date +%s)-$$"
env -u IOSWINE_IPC_TRACE -u QEMU_STRACE \
    QEMU_PLUGIN="$PWD/build/pasteboard-local/branch-trace.so" QID="$run" \
    tools/qrun 90 "$app" >/dev/null
grep -aE '^Pasteboard(Local|Branch):' "/data/local/tmp/ioswine/q-q$run.log"
```

* `result=0` requires exact readback by name after **A1, B1, A2**, a count advance at each write, unchanged contents/count on the other name, and removal of each name with B still intact after removing A. Values include a nonce, accented text, emoji and a newline. The other board is checked while the first is still alive.
* `result=1` is a read/count/isolation/cleanup failure. `result=2` is an unmet precondition (including a service present, non-new/incorrect name or inability to select nonpersistence); `3` is a setup error or exception. A missing final marker is an incomplete run. The property getter alone does not establish a usable collection.
* Compare the branch hits **after** each `write=` marker; creation itself may first take the persistent path. After `cache UUID verified`, `UIKit local map write` plus `UIKit local changeCount update` proves that execution reached those instructions. `… proxy call` is the client attempting an NSXPC call, not evidence that a daemon handled it. The proxy error block and the reply block have different markers; even the reply block can carry an error. Samples are capped at twelve per site. No string bytes or actual reference-daemon response have been captured.

**080 PC guest result:** after explicitly requesting nonpersistence, both boards reported it. All three writes (A1, B1, A2) were read back by name, each count advanced, the other board remained unchanged, and removing A preserved B. Both names were removed; `result=0`. See `build/080-guest-apis-YvMdDMmu/local-board/guest.log`. This is application-visible success for explicitly nonpersistent named boards within one process. It does not fix the [default named-board failure](README.md) or demonstrate cross-app/Android paste.
