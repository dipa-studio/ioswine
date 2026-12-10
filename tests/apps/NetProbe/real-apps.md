# Real app HTTP on phone loopback

**First case: Yattee 1.5.1 (174), Home → Trending.** The test supplies a
one-location manifest and an anonymous country selection as launch arguments.
The guest fetches the manifest, selects the instance, and a user tap on
**Trending** requests the video list. Only the response contains the title
`Teal Cinema 076`. This variant needs no keyboard. The separate Add Location
case below tests the actual form, without any instance setup arguments.

Use the integration checkout containing `tools/dev.sh`, its normal zeus
configuration, and the working private presenter stage. The host wire check
exercises the Python listener and, with `--nc`, the generated responses/worker
used by Android. On `zeus`, Yattee fetched the 119-byte manifest, 228-byte
Trending response and 74-byte thumbnail from isolated loopback. The native
screen showed **Teal Cinema 076**, **Fixture Channel**, **04:00** and **76**
in the listing (`build/076-real-results/yattee-feed-check.png`).

```bash
src=tests/apps/NetProbe
python3 "$src/fixture_test.py"
# Also test the phone's transport locally if a host build of toybox nc is available:
# python3 "$src/fixture_test.py" --nc /absolute/path/to/toybox-netcat
# For manual host requests: python3 "$src/server.py" --app yattee --port 18776

# Phone: set this to the staged filename that passed all five native NetProbe arms.
: "${LIB:?export LIB to the passing guest dylib basename in the private stage}"
bash "$src/real-app-run.sh" yattee-feed "$LIB" shot:check
```

`real-app-run.sh` stages `stage-app.sh`, which owns the per-run presenter
socket, app home, frame wait, input and child cleanup. It uses the
`067-calloc-20261205` phone stage, `loader-072` and `hostpresent-071`; `STAGE`
and `LOADER` override the stage and loader basenames. The app-local keyboard
settings match the keyboard run.
If using another harness, put the following **after** `Yattee.app/Yattee` in
its guest argv for the shortcut only:

```text
-instancesManifest http://127.0.0.1:18776/locations.json -countryOfPublicInstances Loopback-076
```

The initial `/locations.json` GET can precede any tap; do not count it as the
Trending action. The fresh-home defaults are Home, Trending and Search after
selection. First try the middle tab at `(720,3104)` on the 1440×3200
presenter. That tap opened Trending on `zeus`. Missing manifest traffic means the setup
did not take effect; use `yattee-form` to distinguish argument handling from
network handling. If only the manifest arrived, check whether Trending actually
appeared and received the tap before attributing the failure to networking.

## Isolated stage and evidence

The wrapper generates the static HTTP replies once on the PC and pushes them
via `tools/dev.sh` into a new private stage directory. On the phone the
equivalent invocation, **from the existing private runtime stage**, is:

```sh
sh "$http/stage-http.sh" run timeout -k 5 180 env PTHREAD_MUTEX_USE_ULOCK=1 \
  IOSWINE_KEYBOARD=0 IOSWINE_KEYBOARD_LOCAL_TOUCH=1 \
  sh "$http/probe.sh" "$label" yattee-feed Yattee "$lib" loader-072 wait:5 tap:720,3104 wait:10 shot:check
```

Here `http` is the generated remote directory (absolute path), `probe.sh` is
the staged copy of `stage-app.sh`, and `label` is fresh. `stage-http.sh run` creates
a disposable network namespace, brings up only its `lo`, and checks that the
runner and listener remain in it as UID 2000. They share the namespace with
the presenter (abstract Unix sockets are namespaced). This matters especially
for Feather: merely opening Add Source starts a parallel fetch of featured
public repositories. No device-wide network or SELinux settings are changed
by this wrapper. Use the stage's already-working execution context. If the
kernel/`unshare`/`su` does not preserve the private namespace, this command
stops before launching the app. A failed namespace setup is not an HTTP test.

For a **Yattee shortcut** comparison in the same network environment as the
passing NetProbe, run:

```bash
YATTEE_SAME_NET=1 bash "$src/real-app-run.sh" yattee-feed "$LIB" shot:check
```

The only configured manifest, instance
and assets still point at `127.0.0.1`; the listener binds only that address.
The app keeps its private presenter and fresh home but has the device's normal
available routes. Do not use this mode for Feather's featured-source requests.

Only the generated directory's `receipts` is pulled. The worker records the
allowlisted method, route, status and **response body** length after writing
the response. It categorizes the Host and optional app/CFNetwork User-Agent;
unknown paths become `other`. No raw query, header, body, screen or preference
data is in a receipt. Leave guest logs, homes and optional `shot:check` private;
use a fresh generated directory for a repeat. `shot:check` is the **test app's**
private presenter image, not an Android screen capture. To verify it, inspect
only that frame locally and report whether the expected label was visible. A
runner exit of zero checks the required HTTP receipts; it does not read pixels.

| Case | Phone request and reply at port 18776 | Application-level evidence |
|---|---|---|
| Yattee shortcut | `GET /locations.json` → 200, 119 B; after tap `GET /api/v1/trending` with region/optional type → 200, 228 B | Trending displays `Teal Cinema 076`. `GET /cinema.png` → 200, 74 B is an independent follow-up: the asset URL occurs only in the list's video record. |
| Yattee custom instance | On Address change, `/` → 404 and `/streams/dQw4w9WgXcQ` → 404 let it try Invidious; `GET /api/v1/videos/dQw4w9WgXcQ` → 200, 25 B | `Connected successfully (Invidious)` and Save enabled. The validator checks `author == "Rick Astley"`. Name is optional; no Save or login is needed. If testing the list too, Save, leave Settings and open Trending. |
| Feather 2.9.0 (1) | Save → `GET /` → 200, 294 B; the separate source and app `iconURL`s return an 8×8 PNG, 74 B each | Sheet dismisses, `Loopback Shelf 076` appears under Repositories. Open that row and find `Teal Notebook 076`. `/shelf.png` shows consumption of the repo URL; `/notebook.png` is the distinct app-row asset. A second feed GET on refresh is normal. |

These are local HTTP/JSON and optional image checks. A 200 alone is transport
evidence. Neither a passing validator nor a list entry tests TLS, installation
or video playback. Feather's **upstream** plist only names `claration.dev`
under ATS exceptions; do not assume NetProbe's IP exception applies. If the
unmodified Feather refuses the URL before GET, record the observed error
(e.g. `NSURLErrorDomain/-1022` if shown) rather than modifying its bundle.
Yattee's iOS plist sets `NSAllowsArbitraryLoads`.

## Manual Address / Enter Source URL

Both form cases use `http://127.0.0.1:18776` (type the scheme; no path). The
existing headless presenter understands `tap`, `swipe` and `shot`, **not** a
`text` or `paste` command. Do not use `adb shell input text` or the phone's
clipboard. Use the app-local iPhone URL keyplane, or a private test presenter
that already supports committed text into the focused field. Commit the whole
literal in one event if supported; do not enable the host IME for K2 tap runs.

* **Yattee:** the measured Settings → Locations → Add Location sequence is
  `(164,124)`, `(1228,1480)`, `(520,1352)`. Name was at `(320,540)`; **Address**
  is the next field, estimated at `(320,716)`. Leave Name blank. After typing,
  wait past the 2 s validator debounce. Ignore any probes for partial input.
* **Feather:** a fresh compact launch starts at Sources. Tap the toolbar `+`
  or empty-state **Add Source**, then **Enter Source URL**. The wrapper's first
  estimates are `(1328,120)` and `(400,584)`. Use the actual field and the
  enabled top-right **Save** centre from the private presenter if they differ.
  Ignore the Featured list; **Import** reads a pasteboard and is unnecessary.

Set `AUTO_FOCUS=0` to supply the **entire** touch sequence after the library
argument, replacing the provisional tap coordinates. To inspect `shot:check`,
use `tools/dev.sh pull` on just the private `check.png` path printed by the
wrapper, into the mode-0700 host run directory. Do not capture the Android
display or export the app home.

For calibration, `bash "$src/real-app-run.sh" yattee-form "$LIB" shot:check`
(or `feather`) should reach the empty field; missing HTTP receipts are expected.
The saved test-frame size is 720×1600; multiply its pixel coordinates by two
for a direct presenter tap. Alternatively resize the frame to 360×800 points
and enter key centres in `build/url-keys.txt` as `key x y`, one per line:
`h`, `t`, `p`, `123` from the letter pane; `:`, `/`, `.`, `0`, `1`, `2`, `6`,
`7`, `8` from the numeric pane. `123` is the mode key, not three digit taps.
For a numeric-pane calibration shot append `tap:X,Y wait:1 shot:check` using
the measured 123 centre. The synthetic URL has no letters after the switch.

```bash
keys=$(python3 "$src/url-taps.py" build/url-keys.txt) || exit 1
read -ra taps <<<"$keys"
bash "$src/real-app-run.sh" yattee-form "$LIB" "${taps[@]}" wait:8 shot:check
# Example only: substitute the measured Save and repository-row presenter centres.
bash "$src/real-app-run.sh" feather "$LIB" "${taps[@]}" \
  wait:1 "tap:$SAVE_X,$SAVE_Y" wait:6 "tap:$ROW_X,$ROW_Y" wait:4 shot:check
```

**Contract sources:** [Yattee form](https://github.com/yattee/yattee/blob/9c51f24d3f3cb82154a5beb3b55c991f1377cf22/Shared/Settings/InstanceForm.swift),
[validator](https://github.com/yattee/yattee/blob/9c51f24d3f3cb82154a5beb3b55c991f1377cf22/Model/Accounts/AccountValidator.swift),
[startup selection](https://github.com/yattee/yattee/blob/9c51f24d3f3cb82154a5beb3b55c991f1377cf22/Shared/YatteeApp.swift#L139-L160),
[manifest](https://github.com/yattee/yattee/blob/9c51f24d3f3cb82154a5beb3b55c991f1377cf22/Model/InstancesManifest.swift),
[Invidious API](https://github.com/yattee/yattee/blob/9c51f24d3f3cb82154a5beb3b55c991f1377cf22/Model/Applications/InvidiousAPI.swift),
[Feather Add Source](https://github.com/claration/Feather/blob/4db3efff0b12dd2ed1ad424edfc4365164fdefc3/Feather/Views/Sources/SourcesAddView.swift),
[repository decoder](https://github.com/claration/Feather/blob/4db3efff0b12dd2ed1ad424edfc4365164fdefc3/AltSourceKit/Sources/AltSourceKit/Models/ASRepository.swift).
The [source build guide](../../../docs/do-it-yourself.md#3-get-apps) lists the versions and checksums for the open-source test apps.
