# General clipboard in an ordinary guest app

`guest/pasteboard/pasted.m` serves Apple's 23G90 `PBClientToServerProtocol` through a real `NSXPCListener` in each opted-in app process. The loader calls its single entry point after framework initializers, outside the loader lock and before executable initializers. Startup only publishes and checks the port. The `.app` does not register a service, implement a provider, link a clipboard shim or supply privileged paste credentials.

## Packaging and runtime contract

```sh
make -j4 HOST_CLANG=/usr/bin/clang loader lsk clipboard-runtime clipboard-runtime-probe
# For packaging, SYSROOT must be the actual IOSWINE_SYSROOT seen by the guest.
install -D -m 0555 build/guest-pasteboard/pasted.dylib "$SYSROOT/usr/lib/ioswine/pasted.dylib"
```

Ship **both** `build/ioswine-loader` and the normal `build/libsystem_kernel.dylib` from this build. Add `usr/lib/ioswine/pasted.dylib` to the guest-root manifest and to any per-session root assembled by the launcher. `usr`, `lib`, `ioswine` and the dylib must be real entries below that root: the loader opens them with `O_NOFOLLOW`. Reuse the launcher's trusted file owner and non-writable stage. The optional CLI fixture under `build/guest-pasteboard/ClipboardRuntimeProbe.app` is PC test material; no probe binary or private kernel is needed on Android.

On an opted-in Activity launch enable `--ez ioswine.clipboardBridge true`. Pass the following **only to the guest**:

```sh
IOSWINE_CLIPBOARD_BRIDGE=1
IOSWINE_CLIPBOARD_UID="$presenter_uid"  # Android package UID already resolved by tools/launch.sh
# Default: @ioswine-clipboard. For a session-specific address:
IOSWINE_CLIPBOARD_SOCKET="@$socket_name"  # Activity extra: --es ioswine.clipboardSocket "$socket_name"
```

These are launch environment variables, not IPA entitlements. Missing/invalid UID, missing flag, `0`, or a socket override alone do not activate the listener. An old kernel or missing dylib leaves the app running without it. A mismatched UID rejects the connection **before any IWPB frame**. Both peers verify kernel credentials: the server still independently enforces its client-UID policy. Scope is ordinary arm64 UIKit apps (including the three target executables); the helper is not loaded for an arm64e daemon. No Android UI, release script or phone launcher changes are part of this guest patch.

## Supported operations

* Only the exact `PBGeneralPasteboardName` can query or write the host. A lookup uses `GET_META`. An item read validates UUID, index, advertised type, auth/owner/sharing token, then fetches fresh bytes and checks the peer connection generation and host revision again. No stale/offline echo. A reconnect invalidates previous metadata; a fresh lookup is required. Sensitive or background-cached replies do not yield bytes.
* Only one public, data-backed text or HTTP(S) URL item is written. The real same-process provider is connected and queried for the representation; its cleanup UUID is returned even on refusal. A successful `PBSaveResponse` requires an actual successful `SET_TEXT` reply. File-backed representations, file URLs, private visibility, local-only/expiring, managed/locked/remote or mixed unsupported collections are refused. Empty saves (which can also be UIKit bootstrap traffic) do not clear Android's clipboard.
* Named boards never ask the host for metadata or values. Private tests can still opt into their original two-name fixture independently. This service does not implement a named-board store, persisted data, change broadcasts, paste-button UI, pattern detection or secure-paste authorization. It fabricates no auth message, sharing token or security-scoped URL. There are no content logs or disk writes by the service.

**URL representation:** On 23G90 `PBCoercionRegistry` registers the `NSURL` exporter/importer for `UTTypeURL` at `0x2687da200–0x2687da270`. Its exporter writes a format-200 binary plist with two strings: `[absoluteString, @""]`, or `[relativeString, baseURL.absoluteString]` (`0x2687da7ec–0x2687da8c0`). The importer uses `PBURLFromURLArchive` (`0x2687da998`), which parses a property list and inspects the two strings. Raw UTF-8 is valid IWPB text but not a UIKit URL representation. `url_archive.m` converts at this boundary, accepting only a two-string binary plist and validating HTTP(S) for both the base, when present, and the final address. No bookmark, keyed archive, file or other URL is resolved as a resource.

## Black-box PC acceptance (lead)

Use the integrated repo or this worktree with its built inputs. Keep any already-staged sysroot untouched by cloning the directory entries first; `install` installs a new file in the clone. The script runs the **built loader and normal kernel**, the supplied 23G90 cache/TLS sites, `tools/qhost_lock.py` and an independent nonce-named abstract Unix socket. It starts fresh app homes, never calls `adb`, and does not access the phone or desktop clipboard.

```sh
root=$(dirname "$(git rev-parse --path-format=absolute --git-common-dir)")
pcroot=$(mktemp -d "$PWD/build/guest-pasteboard/root.XXXXXXXX")
cp -al "$root/build/sysroot-23G90/." "$pcroot/"
install -D -m 0555 build/guest-pasteboard/pasted.dylib "$pcroot/usr/lib/ioswine/pasted.dylib"
python3 -B tests/apps/PasteboardProbe/runtime/pc.py --sysroot "$pcroot"
```

Defaults: `$HOME/bin/qemu-aarch64-ios`, `/data/local/tmp/ioswine/dsc/dyld_shared_cache_arm64e` and `/data/local/tmp/ioswine/tls_sites.bin` **on the PC**. Override via `--qemu`, `--dsc`, `--tls`. Positional phases select individual cases. A busy host lock returns 75; a missing receipt, wrong byte, unexpected operation, payload leaked to stdout/stderr, guest failure or timeout is not a pass. The synthetic payload canary is independent of the public random socket and board identifier: UIKit may log a board name, but a payload canary in output always fails the test.

| Phase | Required receipts |
|---|---|
| `off` | Socket override and UID present, enable absent: bootstrap `1102`, no ready marker, no socket connection. |
| `named` | Published normal listener; private named create/write/remove emits **zero connections**. |
| `bad-uid` | Listener exists, wrong server-UID pin: connection attempted, **zero frames** or bytes received by the server, no public value. |
| `sensitive`, `background` | Host marks metadata sensitive/cached: no public value, no GET_TEXT or SET_TEXT. |
| `file` | Public file-URL setter, no host write. |
| `text`, `url` | Public `.string`/`.URL` matches an externally selected value; independent server receives exactly one distinct expected guest write. The server never echoes it. UTF-8 accents, emoji, newline and two distinct HTTPS URLs are covered. |

## Linux host evidence (no Apple code executed)

* `make HOST_CLANG=/usr/bin/clang loader-plugin-test`: plain and sanitized exact-enable/off/pin checks, real `SO_PEERCRED` match/mismatch. The ordinary `launchd_listener_test` verifies unknown before declaration, unknown before Foundation checks in, then successful check-in/lookup. The old named/anonymous transport suite also passes.
* `bash android/surface/tests/host/test_clipboard_bridge.sh`: 489 C checks plain and sanitized; 187 Java checks plus 23 live C/Java interop checks per run; Android API 34/36 Java and API 34 JNI builds. Includes a listening but unverified server receiving no GET/SET. Since 082 the Android side itself refuses a sensitive clip (UNAUTHORIZED, no payload) and answers every request UNAVAILABLE while the presenter is stopped.
* `make HOST_CLANG=/usr/bin/clang clipboard-url-host-test` (Linux GNUstep): inspect the binary archive pair, decode independent absolute and relative HTTP(S) provider data, and reject raw text, malformed plists, wrong member classes/counts, file/custom schemes and non-HTTP bases.
* `python3 -B tests/apps/PasteboardProbe/contract_test.py "$cache"`: six client and three provider signatures matched. `tools/importcheck.py` resolves 59/59 dylib imports, 24/24 black-box client imports, 63/63 existing private fixture imports. `tools/check_lsk.sh` passed all 1,575 required exports. The new dylib has one exported entry point, no raw `svc`; the probe imports neither NSXPC nor the wire transport.

**Lead PC replay before the URL fix:** `build/081-clipboard-accept-zI7fslgu/diagnostic.log` records exact public text input and independent output (one META, GET and SET); off, wrong UID, sensitive, background and file controls passed. Named touched no peer and the client exited zero, but the old log check mistook the public board name for the payload. The URL case reached GET and failed public `.URL` comparison before SET. The new archive conversion and named-canary control still need PC replay. Android foreground copy/paste, cross-app changes and editing-menu gestures remain separate acceptance checks.
