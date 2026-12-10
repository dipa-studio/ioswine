# Feather 2.9.0: Add Source

**The white Add Source sheet has an attached but zero-sized NavigationStack.**
The blank Sources page after a successful Save is a separate observation. The
[081 comparison and replay](#081-collapsed-navigation-bridge-and-return-to-sources)
distinguish the two.

## 076 calibration

**The first known miss in the 076 Save run was the field tap, before any key.**
The `+` tap hit a SwiftUI toolbar item, then `(100,146)` pt hit the sheet's
`PresentationHostingController…HostingView`. So did all 23 keyboard-area taps
(including `123`) and the putative Save tap at `(325,48)`. The nav run repeated
that pattern with its keyboard observer ready and no `editing-began` or
`editing-changed` event. This localizes those runs to presentation/hit testing;
it doesn't identify why the form's contents were missing. In particular, no
pre-focus PNG was saved from either process.

In the separate focus-only calibration, the same field coordinate hit `UITextField`
and the frame showed **Add Source**, a caret, disabled **Save** and the letter
keyboard. A second calibration captured the numeric keyboard. The final typed,
Save and nav PNGs all have a solid white form area (720×750 crop at x=0, y=75).
The typed-only run has a wrapper log and a PNG, but no `feather-typed-guest.log`
in the evidence directory. Its first miss is unknown. All five native receipt
files are empty. These are separate launches with fresh homes.

## Replay

From the **integration checkout**, using its normal `tools/dev.sh` configuration
and private `067-calloc-20261205` stage:

```bash
bash tests/apps/FeatherSource/replay.sh net-sw-074.dylib
```

The argument is a staged guest library basename; `net-sw-074.dylib` is the
074 native loopback control. Substitute the candidate library for an A/B;
`STAGE` and `LOADER` override the stage and `loader-072` basenames. One invocation
uses one private app home, one unchanged Feather bundle, and `hostpresent-071`
at 1440×3200. It reuses NetProbe's `stage-app.sh`, measured URL taps, and the
isolated `stage-http.sh run` fixture on `127.0.0.1:18776`. This matters because
opening the sheet starts Featured requests. The controller and guest run as
UID 2000 and the replay is limited to 165 s after namespace setup.

Compare **successive frames from this run** in the printed `build/feather-source-*`
directory. Check their `ioswine.present` IDs (same session, increasing frame):

```bash
# Set out to the directory printed by replay.sh, e.g. build/feather-source-XXXXXXXX.
magick identify -format '%f %[ioswine.present]\n' "$out"/*.png
```

| Private presenter frame | What to check |
|---|---|
| `check.png`, `sheet.png` | Sources, then the Add Source title, empty field and disabled Save **before** touching the field. A white sheet here precedes editing. |
| `focus.png` | The same form, caret and local URL keyboard. Compare the actual down target and native begin-editing notification. The replay stops before typing if begin-editing isn't observed. |
| `first-key.png`, `numeric.png` | `h` in the field, then `http` and the numeric keyplane. Each character tap must produce a fresh UIKit editing-change notification; `123` is only a mode switch. `stopped.png` is captured on the first missing change. The observer caps all notifications at 32; a cap is inconclusive. |
| `typed.png` | Read **`http://127.0.0.1:18776`** and inspect whether Save has changed from disabled grey to enabled. The tap sequence or a count of notifications cannot establish either. |
| `result.png` | After the measured Save tap, check its hit target, visible error or dismissal, and `Loopback Shelf 076`. An empty or different URL, white frame, or missed toolbar tap leaves validation untested. |

The controller counts completed `GET /` responses before Save and again six
seconds after the tap. A new receipt proves that the isolated fixture received
and answered a request. It doesn't prove persistence. No receipt leaves task
creation, resume, delivery and reply unproven; don't infer an ATS/TLS error.
Record a specific validation or transport error only if actually observed.
`replay.sh` exits nonzero on a missing checkpoint/receipt but pulls the available
named app frames and private trace. An incomplete/failed setup is not a test
of the UI. The script does not read the app home, clipboard or Android screen.

## Offline check of the original evidence

In the 080 private `zeus` replay, `sheet.png` was already white before the
field tap; `focus.png` remained white. That contact hit the sheet host, the
editing observer was ready, and neither begin-editing nor editing-changed
fired. The controller stopped **before sending any character or tapping
Save**. The fixture had zero completed `GET /` responses. Evidence:
`build/feather-source-dh9UrqD1/{source-flow.png,guest.log,receipts}`. This is
a visible presentation/focus failure; repository URL validation and transport
were not tested by that run.

The PNGs are from presenter session 1: Sources frame **16**, sheet **92**,
focus **157**. The last two have identical RGBA pixels. All 720 columns from
row 60 through row 1599 are opaque white; the upper 60 rows retain sheet
chrome. In `guest.log:160–169` the top changes to `PresentationHostingController`
at frame 28. The backdrop count goes from two to one at 29. The collector skips
hidden or nonpositive-size subtrees, so this count cannot distinguish a hidden
or collapsed subtree from one that was never built. All 170 submitted
frames have `720x1600 windows=1 rc=0 src=pump`. Both taps hit the same UIWindow:
at `(100,146)` the leaf was the sheet's HostingView, then `UIView > UIView >
UIDropShadowView > UITransitionView > UIWindow` (`guest.log:315–339`). No
subtree or layer geometry was logged. `rc=0` means the frame was accepted;
it says nothing about which sheet children were drawable.

In the working 076 calibration (`build/076-real-results/feather-guest.log:138–150,231,263–275`),
the same modal kept **two** backdrops before focus. At the same point UIKit
found `UITextField` in `CellHostingView > _UICollectionViewListCellContentView >
SwiftUI.ListCollectionViewCell > SwiftUI.UpdateCoalescingCollectionView`.
The display-link callback, `_getfsstat` (`_getmntinfo_internal + 56`), and
Mach error 17 freeing a port set also occurred in that working process. The
080 run logged the port error at frame 70 and still delivered the tap and
another 72 frames after it. No fatal exception was recorded.

`ipsw macho info --swift` on the shipped ARM64 executable (UUID
`7B1EF251-2672-33ED-8922-6F3E858D30E3`) identifies `SourcesView.Body`'s sheet
content as `SourcesAddView`. Its body contains `NBNavigationView`, `Form`,
`NBSection`, `TextField`, toolbar and task modifiers. In the tagged source,
`NBNavigationView` builds a `NavigationStack`; the toolbar `+` sets the sheet
binding. Only the Featured section depends on fetched data. There is no custom
detent on **this** `SourcesView.sheet` (the separate `ExtendedTabbarView` sheet
does use one). A zero-sized navigation bridge, an unattached Form, or a clip
could explain both the lost backdrop and hit; the existing log cannot choose
among them. A render-only failure would also need to explain the changed hit.

### Same-binary 080 comparison

| Private `zeus` run | First two modal frames | Field at (100,146) pt |
|---|---|---|
| `build/feather-source-jSVTR1C5`, early tree trace | 31: two backdrops. First display-link callback returned, then 32: attached 360×780 pt navigation host and list, three backdrops. | The `UITextField` occupied `(32,133,296,23)` pt; one begin-editing notification. |
| `build/feather-source-lDF0pn21`, ordinary replay | 23: two backdrops. 24: one, then first display-link callback returned. One backdrop through the final frame (168). | Sheet host, no begin-editing. The form was already white at frame 93. |

In the successful run `guest.log:164–176,318–326`, enabling `sheet` only
scheduled future samples on frame 31. Both modes already walk the controller
chain and force layout/flush. The first extra UIKit query was the internal
window inventory on frame 32, **after** the callback. The field was recorded
before the backdrop count and render. Only three `_UIVisualEffectBackdropView`
layers were temporarily hidden. The transition coordinator was still present
then and nil at 51. The three CPU-capability calls between frames 31 and 32
are from libvDSP's `vDSP_vsub`, `vDSP_vsmsma`, and `vDSP_vadd` (each +0x10).
They don't establish which caller built a view. The failed process has no
view-tree sample. The older **failed** `feather-nav-guest.log:136–143,283–287`
also has the callback return *before* its first one-backdrop frame. Neither
the early trace nor callback order is established as the cause.

One independently reproducible bug is that snapshot's extra modal layout
used `-[UIViewController view]` immediately on seeing `presentedViewController`.
On 23G90 that getter (`0x18912df8c`) sends `loadViewIfRequired`; `viewIfLoaded`
(`0x18919e7dc`) just sends `_existingView`. Snapshot could therefore create a
view or force layout in the wrong window/at zero size before UIKit placed it.
The snapshot fix defers its two extra layout/flush passes until the already
loaded view has positive bounds in the captured window. Ordinary window layout,
rendering and display-link delivery continue. A `[snapshot] modal settle deferred`
line records when this guard actually engaged. No such readiness information
was present in the original A/B; its white frame is not proof the guard fired.

### Capture the presented view tree

With the diagnostic LSK staged, replay `+` and the field tap only:

```bash
bash tests/apps/FeatherSource/replay.sh STAGED_LIB_BASENAME --sheet-tree
```

The `IOSWINE_SNAPSHOT_TRACE_WINDOWS=sheet` mode samples one and twenty frames
after the presented top is detected, before snapshot-only layer hides. Match
frame numbers in `guest.log`:

* `window inventory` / `source=render` show omitted windows and whether the top
  view belongs to the rendered window. `tree-nav` shows the attached host,
  embedded navigation top/visible controllers, owner, presentation container,
  safe insets (top,left,bottom,right) and size classes when available.
* `sheet-view` gives parent/sibling indices, subview count, bounds and bounding
  rect in the owning window (tenths of a point), hidden, alpha, clipping and
  interaction. Follow the navigation bridge to the list/cells/field. A zero
  size, detached host or field away from `(100,146)` distinguishes layout
  failure from a normally sized control under another view. `capped=1` means
  up to 160 views were sampled; a missing field in a capped tree is inconclusive.
* `tree-layer` records model and presentation geometry/opacity, presence of
  backing contents and animation counts under the window, host and navigation
  destination. `render-hide` names layers hidden for the final render. Match
  these layer identities against `sheet-view` and the actual down target.
  No field text or private Swift state is read. A successful diagnostic exit
  means a trace was collected, not a UI pass.

To capture the **failing** state without querying the hierarchy during
presentation, use `--post-focus-tree` instead of `--sheet-tree`. It uses the
existing fixed-frame `tree:200` navigation/layer sampler (also usable with the
pre-fix LSK), waits after the normal field tap, and verifies the tree really
followed that tap. Compare the PNGs, the actual hit and the sampled host/top
ownership and sizes. This diagnostic also stops before typing or Save.

## 081: collapsed navigation bridge and return to Sources

On `zeus`, `build/feather-source-8kwtcmyX/guest.log:546–575` sampled the
white sheet **after** `(100,146)` pt hit its host. At frame 200 the host and
the visible, depth-one navigation destination belonged to the rendered window;
the navigation coordinator was nil. The host measured 360×780 pt. Its only
layer child, the navigation representable, measured **0×0 at (180,390)** in
both the model and presentation layers, with no animation. Its layout
container, destination and real `UpdateCoalescingCollectionView` were also
0×0. At the same settled point in the earlier working sheet (`jSVTR1C5`,
frame 51) this branch filled 360×780 pt and the real field covered the tap.
The form's list exists in the failed tree; its collapsed ancestor explains
both the blank pixels and the missed field. The tree does not tell us which
original SwiftUI size update was lost.

`IOSWINE_SNAPSHOT_NAV_RECOVERY=sheet` opts into a one-shot layout repair for
this shape. After both coordinators clear and the same visible zero-sized
branch persists, the snapshot asks the owner for a fresh layout. If still
collapsed, the owner's `sizeThatFits:` must match **both** a slightly smaller
proposal and the live host size. This rejects a fixed size or UIView's
default answer of its current bounds. In 23G90, `_UIHostingView.sizeThatFits:`
(`0x18c5d9cc0`) forwards the proposal to `UIHostingViewBase.sizeThatFits`
(`0x189512a0c`). Only the single centered bridge in an
otherwise empty host is assigned the measured frame. UIKit sizes its own
navigation content. `[snapshot] sheet-geometry` distinguishes `retryLayout`,
the proposed and returned sizes, `apply10` (request), and `bridgeFrame10`,
`navBounds10`, `topBounds10` (subsequent observation). The original push
fallback uses `=1`; the Feather replay defaults to `=0`.

The `zeus` A/B on the same binary (`build/081-classic-feather-BuURmJyG/`) verified this repair with Solarium disabled: the off run `feather-source-0hoJ7RXl` stayed white; in `feather-source-9bYrIU0e` the measured 0×0 bridge accepted both proposals, and bridge, navigation view and destination were all 360×780 pt on frame 36. The field received `editing-began` and visibly opened the keyboard. The normal Feather launcher now selects `sheet`; the A/B replay still accepts either mode explicitly.

In `build/feather-source-kYlpCIuM/` a separately repaired form took all 22 edits, enabled Save and fetched the fixture (two `GET /` responses). **After dismissal** the selected tab, navigation controller and destination were the same objects as before. The destination and list changed from 360×800 pt at frame 10 to **0×0** at frame 315. `save-classic.png` shows the blank area above the tab bar with just the first repair.

The additional tab-return repair passed on `zeus`: `build/feather-source-xJrAIuz1/guest.log` retained the pre-sheet baseline at frame 27, restored the same collapsed navigation bridge at frame 342 and measured 360×800 pt for all three views on frame 343. In a separate fresh run, `build/feather-source-DQ7L0xXP/{result,detail}.png` showed **Loopback Shelf 076** after Save and **Teal Notebook 076** after opening its row. The item row is clipped at the bottom in that detail capture. This is an in-process open, not persistence across process restarts.

From the integration checkout, using the **same privately staged candidate**:

```sh
lib=feather-sheet-081.dylib
src=tests/apps/FeatherSource/replay.sh
IOSWINE_SNAPSHOT_NAV_RECOVERY=0    bash "$src" "$lib" --post-focus-tree
IOSWINE_SNAPSHOT_NAV_RECOVERY=sheet bash "$src" "$lib" --post-focus-tree
IOSWINE_SNAPSHOT_NAV_RECOVERY=sheet bash "$src" "$lib"
IOSWINE_SNAPSHOT_NAV_RECOVERY=sheet bash "$src" "$lib" --post-save-tree
```

Require a run with the zero-bridge retry, a later full-size bridge and
destination, a visible Add Source form, a `UITextField` down hit and native
begin-editing. An already healthy sheet does not exercise the repair. On an
ordinary fresh run also check the typed URL, enabled Save and fresh receipt.
If the owner declines the fit, the logged measurement is the result.

In the older `build/feather-source-RaunONLE/` run, Save hit `_UIButtonBarButton`,
the fixture returned two `GET /` responses and `/shelf.png`, and frame 302
returned to the outer host; `result.png` was blank above the tab bar. There
was no post-dismissal navigation tree in that run. `--post-save-tree` records
the initial root and the root 20 frames after returning, without sampling the
sheet. Compare `tree-nav`'s tab, selected index/controller, its window and its
navigation top, then `root-view`'s list/cell sizes in the active destination.
`capped=1` means the dump was truncated. The script verifies the baseline
preceded `+` and the return followed the actual Save release. A nil `tab`
means UIKit tab selection was not observed in that sample. A receipt or
tab-bar-only screenshot is not a visible repository: check `Loopback Shelf
076` in `result.png` and reopen the row to verify `Teal Notebook 076`.

### Same-instance comparison after Save

On classic `zeus`, the sheet-only control remained white with recovery off
(`build/feather-source-0hoJ7RXl/`); with it on, `9bYrIU0e` and `kYlpCIuM`
reached the real field, typed the URL and saved. In
`build/feather-source-kYlpCIuM/guest.log:91–130,1666–1700`, compare frame 10
to frame 315, twenty frames after dismissal. This run received two successful
`GET /` responses after Save.

| Same object in both samples | Before `+` | After dismissal |
|---|---|---|
| Selected tab host `21486212112` | 360×800 pt, index 0 | 360×800 pt, index 0; tab bar still at `(0,751,360,49)` |
| Its sole navigation bridge `21622447616` (layer-tree node 18) | `(0,0,360,800)` | **`(180,376,0,0)`** in model and presentation, no animation |
| Navigation destination `21486221456` and collection `21486228880` | Both 360×800 pt | Both 0×0; same visible controller and window, nil nav coordinator |

The first collapsed ancestor is the selected tab's navigation bridge. The
surviving list is too small to display a repository; this capture does not
establish whether the row loaded. The return repair uses the same `=sheet`
switch. It records a full-size bridge in the last visible tab frame before a
real sheet attaches. For up to 30 frames after dismissal, it checks the same
window, tab index, controllers, views, host bounds and tab-bar frame. It
asks the tab host to retry layout; if the same branch is still 0×0 on the
next settled frame it restores **only that bridge's previously observed
frame**, once. The collapsed origin is not used to infer the tab height.

Keep Solarium disabled and compare the sheet-only control above against the
new private library, both with recovery on:

```sh
IOSWINE_SNAPSHOT_NAV_RECOVERY=sheet bash tests/apps/FeatherSource/replay.sh feather-return-081.dylib --post-save-tree
```

`[snapshot] tab-return baselineFrame=0` means no eligible pre-sheet sample.
For a repair, require a positive `baselineFrame`, the zero `retryLayoutFrame10`,
and `restore10` followed by full-sized `bridgeFrame10`, `navBounds10` and
`topBounds10` from the next observation. If the owner restores the size, the
readback follows the retry without `restore10`. Inspect the later root tree,
the actual `Loopback Shelf 076` row in `result.png` and its reopened contents
separately from layout and the HTTP receipts.

### Inspect earlier traces offline

```bash
src=tests/apps/FeatherSource
e=build/076-real-results
python3 "$src/inspect_trace.py" "$e/feather-save-guest.log" --receipts build/net076-feather-5ooABffs/receipts
python3 "$src/inspect_trace.py" "$e/feather-nav-guest.log"  --receipts build/net076-feather-WsApYejT/receipts
python3 "$src/inspect_trace.py" "$e/feather-guest.log"      --receipts build/net076-feather-jVHB4iHm/receipts
```

The trace summary reports the native hit **view**, not the action performed.
A missing notification with no ready observer is unknown. Receipt files have
no timestamps; only the new controller's before/after counts give ordering.

## Release and request path

The local release IPA SHA-256 is `833c57d3c4bf4b4a9fe408be72e1c720cbb949f736a00286750f50e7915730ea`;
its plist identifies `thewonderofyou.Feather` **2.9.0 (1)** with an ATS exception
for `claration.dev` and its subdomains. The source tag `v2.9.0` is
`4db3efff0b12dd2ed1ad424edfc4365164fdefc3`:

* [SourcesAddView.swift](https://github.com/claration/Feather/blob/4db3efff0b12dd2ed1ad424edfc4365164fdefc3/Feather/Views/Sources/SourcesAddView.swift#L124-L149): typing only changes `_sourceURL`. Save is disabled while it is empty. The independent `.task` fetches 14 Featured URLs when the sheet appears.
* [FR.handleSource](https://github.com/claration/Feather/blob/4db3efff0b12dd2ed1ad424edfc4365164fdefc3/Feather/Utilities/FR.swift#L155-L180): Save guards `URL(string:)` (silent return on nil), then calls the repository fetcher. A fetch error displays an alert; success checks for duplicates, adds the source and dismisses.
* [NBFetchService.swift](https://github.com/claration/Feather/blob/4db3efff0b12dd2ed1ad424edfc4365164fdefc3/NimbleKit/Sources/NimbleJSON/NBFetchService.swift#L46-L72): creates and resumes `URLSession.shared.dataTask` on a global queue, then decodes the body. Its use here is a source observation, not a runtime trace of that call.
* The [staged fixture](../NetProbe/real-apps.md) serves 294 JSON bytes for `/` and 74 PNG bytes for each of `/shelf.png` and `/notebook.png`. Only the first response is required for this dispatch checkpoint.
