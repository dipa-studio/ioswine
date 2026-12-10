# One-process `pasted` listener (23G90)

This private fixture connects the real `Pasteboard.framework` client to a guest `NSXPCListener`. It tests whether the **default named** and **general** `UIPasteboard` can return their own writes. The [nonpersistent test](../local-store.md) exercises a different UIKit path. The Linux host tests below cover transport and the pinned ABI; a guest `result=0` is required for a public API pass.

## Client contract from the cache

All addresses below are unslid, from iPhone17,3 cache `F216D3F4-7064-3359-8840-41C1D1A2A72E`. `-[PBServerConnection serverConnection]` constructs `NSXPCConnection` with service `com.apple.pasteboard.pasted`, options `0x1000`, then sets `PBNewClientToServerXPCInterface()` and resumes it (`0x2687b9ce8–0x2687b9d28`). This is a Foundation invocation over libxpc/Mach, not a raw `set`/`get` XPC dictionary.

These are required slots in `PBClientToServerProtocol` (`0x27ffb9b98`). The method encoding is the ordinary runtime encoding, **not** the on-wire `replysig`. The ordered object types, including the nested reply, come from the extended encoding for the same slot, checked in [contract_test.py](../contract_test.py). `Q` is unsigned 64-bit, `q` signed 64-bit, `B` BOOL, `@?` a block. All four methods return `void`.

| Selector | Method encoding | Request before completion block | Completion arguments (in order) |
|---|---|---|---|
| `pasteboardWithName:createIfNeeded:completionBlock:` | `v36@0:8@16B24@?28` | `NSString *name`, `BOOL create` | `PBItemCollection *`, `NSError *` |
| `savePasteboard:dataProviderEndpoint:completionBlock:` | `v40@0:8@16@24@?32` | `PBItemCollection *`, `NSXPCListenerEndpoint *` | `PBSaveResponse *`, `NSError *` |
| `deletePersistentPasteboardWithName:completionBlock:` | `v32@0:8@16@?24` | `NSString *name` | `uint64_t notificationState`, `NSError *` |
| `localGeneralPasteboardCompletionBlock:` | `v24@0:8@?16` | none | `PBItemCollection *`, `NSError *` |

* **General access has two paths.** `+[_UIConcretePasteboard generalPasteboard]` uses `UIPasteboardNameGeneral` and `_pasteboardNamed:createIfNotFound:` (`0x1894ad1a4–0x1894ad1b4`). `PBGeneralPasteboardName` points to `com.apple.UIKit.pboard.general`. On a cache miss, ordinary lookup asks for the **name with `createIfNeeded:NO`** (`0x1894adb4c–0x1894adb7c`); UIKit can then create locally and save. The activating/resigning branch at `0x1894ad828–0x1894ad858` can use `__getTemporaryLocalGeneralPasteboard`, which asks for local general at `0x18a660868` → `0x2687bddb4`. A general-board pass need not hit that selector. The probe checks it separately after the public operations.
* **Save and delete have different replies.** On a synchronous save the proxy call is at `0x2687c7b2c`; the reply block reads `changeCount` at `0x2687c7d54`, and the wrapper updates the source collection at `0x2687c7b58`. UIKit drops its persistent collection from the name cache, reads `notificationState` and `sharingToken` (`0x18a65fb5c–0x18a65fb94`). There is also an async save at `0x18a65fd8c`. `PBSaveResponse`'s actual initializer is `initWithNotificationState:changeCount:sharingToken:` (`0x2687d4508`); its keyed fields are `notificationState` (int64), `changeCount` (NSInteger), `sharingToken` (`UISPasteSharingToken *`, nullable). Delete calls the server at `0x18a6605c0` → `0x2687c7f98` and returns state directly, not a success BOOL or a save object.
* **Collection metadata is not the string.** `PBItemCollection` and `PBItem` conform to `NSSecureCoding`. The collection encoder (`0x2687bc490–0x2687bc664`) uses `items`, `metadata`, `privateMetadata`, `UUID`, `creationDate`, `saveBootSession`, `saveTimestamp`, `persistentIdentifier`, `bundleIdentifier`, `teamIdentifier`, `localizedName`, `remoteDeviceName`, `deviceLocked`, `isOrWasRemote`, `allowedToCopyOnPaste` and `originatorDataOwner`. Optional values need not be present. The decoder filters the `name`, `changeCount`, `persistent`, `localOnly` and `expirationDate` entries of `metadata` by class (`0x2687d8754`). Item metadata includes UUID, type order, preferred representation, availability and visibility; the encoded item does not serialize a callable string loader. The interface factory uses `PBItemCollection.allowedClassesForSecureCoding` for lookup reply slot 0 and save argument 0, `NSXPCListenerEndpoint` for save argument 1 (`0x2687b9db0–0x2687b9e5c`). The extended protocol supplies other concrete types; the local-general selector has no separate `setClasses:` entry in that factory.
* **Provider-backed reads need a second peer.** Upon lookup the client installs server-backed loaders; one sends `requestItemFromPasteboardWithName:UUID:authenticationMessage:itemIndex:typeIdentifier:dataOwner:loadContext:completionBlock:` (`0x2687d8970–0x2687d8a0c`). Inputs: `NSString *name`, **collection** `NSUUID *`, `BKSHIDEventAuthenticationMessage *`, `uint64_t index`, `NSString *type`, `int64_t dataOwner`, `PBLoadRequestContext *`. Reply: `(NSData *, PBSecurityScopedURLWrapper *, PBResponseMetadata *, NSError *)`. The original writer's collection supplies an anonymous listener and `PBItemCollectionServicer` (`0x2687d56fc`, `0x2687d6bec`, `0x2687d6c98`). Its **different** `PBDataProviderProtocol` (`0x27ffb9cb8`; factory `PBNewDataProviderXPCInterface()` at `0x2687e1158`) accepts `loadRepresentationForItemAtIndex:type:completionBlock:` with `(uint64_t index, NSString *type)` and replies `(NSData *, PBSecurityScopedURLWrapper *, NSError *, NSUUID *cleanup)`. The cleanup UUID is for `callCleanupBlockWithUUID:`, not an authentication or sharing token.

### Foundation serialization vs. the kernel shim

In Foundation's `_sendInvocation:orArguments:count:methodSignature:selector:withProxy:`, `replysig` is a string; `proxynum`, `f` (flags), and when applicable `sequence` are integers (`0x1807a0abc–0x1807a0e74`). The `root` value is serialization data with `bplist17` magic. Both invocation writers start an **array** (`0x1807ba5ac`, `0x1807a19b8`): tag `0xa0` then space for the eight-byte end offset (`0x1807a178c–0x1807a17c4`). The three elements are selector (null marker `0xe0` for replies), method/block type string, and the argument array. See `0x1807ba5ec–0x1807ba670` and the object-only fast path `0x1807a19f0–0x1807a1a5c`. The encoder installs `root` and optional `ool` in the XPC dictionary at `0x1807ba69c–0x1807ba6f4`. These are encoder branches, **not** an observed byte capture of a particular paste operation.

The objects do implement keyed secure coding, but the invocation is **not an `NSKeyedArchiver` archive**. `NSXPCEncoder` encodes custom objects via `encodeWithCoder:` at `0x18079dfe0`; `NSXPCDecoder` implements the corresponding class checks. In particular, `-[NSXPCListenerEndpoint encodeWithCoder:]` checks the coder, hands its underlying endpoint to `encodeXPCObject:forKey:` under the key `@"ep"` at `0x18088874c` and has an exception path for any other coder. The encoder calls `_addOOLXPCObject:` at `0x1807d71d4`. A copy of `root` alone cannot recreate the endpoint right.

`libsystem_kernel/src/nsxpc.c` recognizes some NSXPC envelopes but is a MobileGestalt-oriented subset. Its request parser *requires* `p[8] == 0xd0`, reads a selector and then at most a first string argument (UTF-16 is reduced to seven bits). That is already a layout mismatch with the invocation writers above. Its reply encoder always writes one argument from an `mg_answer_t`. It neither instantiates secure-coding objects nor handles endpoint attachments or these multi-value blocks. `svchost.c` processes a dictionary under `ipc_lock`, cannot call back into `mach_msg`, and sends simple replies without port descriptors (`svchost.h`'s nominal reply limit is 1024 bytes). `daemons_init()` registers no `pasted`. A production kernel implementation would need a connection transport, real multi-value/object encoding and endpoint lifetime/callback handling; adding a service name and returning a success dictionary would not implement this contract.

## Private implementation and evidence

Only the separately built `kernel.dylib` declares this name in the existing [NamedListenerProbe](../../NamedListenerProbe/README.md) MachServices slot. This changes **which listener may check in**, not how sends, receives or peer validation work. The ordinary runtime and existing app are not replaced. The executable additionally requires `IOSWINE_PASTED_PROBE=1`, an absent `pasted` at startup, and both sides of a `PBServerConnection.defaultConnection` hello before touching a board. The listener accepts one same-process peer and serves only the nonce-based fixture name and `PBGeneralPasteboardName`.

The store owns the decoded collection and establishes a connection to its actual provider before acknowledging a nonempty save. A successful provider hello keeps the writer's `PBItemCollectionServicer` and original loaders alive. Saves replace state only after setup succeeds; counts are per-board, the response's state is a fixture-wide revision. An item read checks name, collection UUID, index and advertised type, fetches real provider data, rejects file wrappers and data over 64 KiB, and releases any provider cleanup token. No request handler receives the expected string from the test. Secure authentication requests are declined, sharing tokens and authorization metadata are never manufactured. The private service does not implement Darwin change broadcasts or claim listeners in other processes are notified.

From the worker or integrated repo root:

```sh
root=$(dirname "$(git rev-parse --path-format=absolute --git-common-dir)")
cache="$root/vendor-local/23G90__iPhone17,3"
src=tests/apps/PasteboardProbe/pasted
out="$PWD/build/pasteboard-pasted"
python3 -B tests/apps/PasteboardProbe/contract_test.py "$cache"
make -j4 -f Makefile -f "$src/pasted.mk" pasteboard-pasted pasteboard-pasted-host
python3 -B tools/importcheck.py "$out/PasteboardProbe.app/PasteboardProbe" --cache-dir "$cache"
bash tools/check_lsk.sh "$out/kernel.dylib"
```

Host: **6 client + 3 provider** selector/signature pairs verified, guest app linked with **48/48 imports resolved**; all **1,575** required private-kernel exports present. The actual `launchd.c`/`ipc.c` listener test passes plain and with ASan+UBSan for the fixture name, including check-in, lookup, `w00t`, matching the peer's service port, stale rights and teardown. No Apple framework runs in that host test.

The same [host test](../../../host/launchd_listener_test.c) passes an anonymous endpoint as an XPC attachment, queues requests before two `w00t` handoffs finish, and checks FIFO replies and cancellation. With the old IPC, `NO_SENDERS` arrived before the first make-send despite `sync=1`, with a NULL `msgh_local_port`; an early request returned `MACH_SEND_INVALID_DEST` (`0x10000003`); destroying only the sender alias made the transferred receiver return `MACH_RCV_PORT_DIED` (`0x10004009`). The PC provider hello and byte receipts below are the end-to-end check for the observed `4097`.

Lead's acceptance command on the staged PC guest:

```sh
run="pasted-$(date +%s)-$$"
env -u IOSWINE_IPC_TRACE -u QEMU_STRACE IOSWINE_PASTED_PROBE=1 \
    IOSWINE_LSK="$out/kernel.dylib" IOSWINE_SYSROOT="$root/build/sysroot-23G90" \
    IOSWINE_TLS=/data/local/tmp/ioswine/tls_sites.bin QID="$run" \
    "$root/tools/qrun" 90 "$out/PasteboardProbe.app"
grep -a '^PasteboardPasted:' "/data/local/tmp/ioswine/q-q$run.log"
```

`board=0` is named; `board=1` is general. `public read … saved=1 exact=1 countAdvanced=1` must appear for **both**. The probe reopens by public API, compares every UTF-16 unit (including accent, emoji, newline and nonce), verifies named contents survive the general write, and checks that public removal actually reached the service, the name no longer resolves and general still has its value. `localGeneralMetadata=1` additionally checks the dedicated framework RPC. Empty initial saves do not satisfy `saved=1`. The last `result=0` is the combined pass. A public match alone can use UIKit's cache; only `load board=…` followed by `provider bytesAccepted=1` is a provider-byte receipt. A timeout before the hello, save, provider return, or final result is not a pass.

The fixture covers one process, one writer, at most one item per board, and only `NSData` representations returned to the client. State dies with the fixture. **No cross-app storage, restart durability, Android clipboard, foreground paste consent or device result** follows from this test. A cross-app service would need an independently owned IPC namespace and storage/provider lifetimes; a host clipboard bridge would additionally need Android's own foreground/user-consent path.
