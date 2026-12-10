# Aidoku swipe: delivered display link, unfinished visual turn

`build/080-swipe-real-fvMkdtkI/first/` is the 32-second **PC content-swipe**
run. The last stored shot (`swipe-from-1/last.png`, `1:279`) still has the
same split as 079: 154 blue pixels then 566 yellow pixels on row 400. The
bounded replay sampled 73 distinct presenter frames after release. None met
the full page-2 check (`swipe-1.log:6–79`). Intermediate frames classified as
`None` are not necessarily pixel-identical; only the last sample was kept.

`guest.log:1169–1194`: the queue pan is changed at UP. `_UIQueuingScrollView`
`0x514111e00` requests `_smoothScrollDisplayLink:`; link `0x5a8c4f3c0` is
registered on the **main run loop, `kCFRunLoopCommonModes`**. That same link's
first callback **enters and returns**. No subsequent remove, pause, resume,
invalidate or hook replacement is logged for it. The added mask changes from
`1025` to `3073` and the last six samples keep `3073`; the shared pump's
drained-turn counter rises from 129 before release to 263. `cadisplay.c` logs
only the first callback per link; the shared counter is not its tick count.
This rules out a missing initial callback. It doesn't establish the number of
later callbacks, the time supplied to UIKit's scroll integrator, or the page
delegate result. In the successful 079 `progress/` and `restart/` logs the
gesture hit `Aidoku.ReaderSliderView`; neither log contains this smooth-scroll
selector. In the release source `sliderStopped` uses a **nonanimated**
`setViewControllers` path that calls the Swift finish handler directly.

## Probe the remaining boundary

Build the host plugin with the headers matching `qemu-aarch64` (plugin API 7):

```sh
mkdir -p build/swipe-boundary
cc -std=c11 -O2 -Wall -Wextra -Werror -shared -fPIC -fvisibility=hidden \
  tests/apps/AidokuLocal/swipe-boundary.c -o build/swipe-boundary/reader.so \
  $(pkg-config --cflags --libs glib-2.0)
export QEMU_PLUGIN="$PWD/build/swipe-boundary/reader.so"
export IOSWINE_CADISPLAYLINK_TRACE=1
```

Launch the same private PC pass with these settings; use the existing
`swipe_replay.py` once on page 1. The plugin observes instruction execution;
it issues no gesture and writes no guest registers or memory. On the first
hit it verifies the in-memory UUIDs of the release app and 23G90 UIKitCore at
their unslid addresses. In `guest.log`, match `smooth-callback scroll=… link=…`
(fields follow `#count`) to the actual factory target/link for this run.
Follow that **scroll address** through the UIKit sites and the reader address
through the app sites. Counts are per site and receiver; hot sites print the
first four hits and then powers of two. Do not use missing intermediate log
lines as skipped ticks. `unreadable` means register access was unavailable.

| `[swipe-boundary]` site | What it distinguishes |
| --- | --- |
| `queue-commit-gesture`, `queue-end-drag` | The queue's commit path with UIKit's proposed `canComplete`, and whether the queue is told to decelerate. Neither means the page actually turned. |
| `smooth-callback`, `time-source`, `times` | Actual `-[UIScrollView _smoothScrollDisplayLink:]` calls on this receiver, `_UIUpdateCycleEnabled()` bit 0, and the two doubles **UIKit sees**. With the update cycle enabled it selects `__currentModelMediaTime`; otherwise it asks the link for `timestamp`. It separately asks the link for `targetTimestamp`. A moving `target_s` with frozen `update_s` in the first case distinguishes the update-cycle clock from a missing link tick. |
| `update-gate`, `sync-step`, `async-step` | Bit 0 of `flags` causes `_smoothScrollWithUpdateTime:` to return immediately. Otherwise distinguish the async path from the sync calculation. At the sync conditional branch `elapsed_ms = (update_s − previousUpdate_s) × 1000`; values below 1 skip the stepping code for that turn. `paging-step-returned` marks return from the synchronous paging-offset helper. |
| `queue-end-deceleration`, `queue-notify-end`, `app-delegate` | Separate end-of-deceleration, the queue notifying end of manual scrolling (`finished`, `completed`), and Aidoku receiving the ObjC delegate (`finished`, `completed`). Interpret BOOLs by their low bit. |
| `app-finish-body`, `app-slider-stopped`, `app-will-transition` | The shared Swift finish body and its `completed` input, slider release, and the interactive will-transition delegate. Programmatic initial display or a later slider control can enter the shared body without entering the interactive ObjC delegate. Use the action interval; a body hit during setup is not evidence for the swipe. |

The PCs come from the staged release's `ipsw macho info --objc -V` method
list and `ipsw dyld symaddr -i UIKitCore` for 23G90. Three instruction-level
checks: the branch at `0x18974e9f8` bypasses `timestamp` when the update
cycle is enabled; at `0x18974ea10`, `d8` holds the selected update time and
`d0` the just-returned target time. At `0x18974ee20`, `d9` holds milliseconds
immediately before `b.lt`. Aidoku's delegate thunk at `0x10057cac4` passes
its `x5` completed argument to the shared Swift body (`0x1005820e4`, `x2`).
These are branch meanings, not results from running the plugin.

## 080 PC result: the update clock stays at zero

`build/080-swipe-boundary2-2PS27PkN/first/guest.log:1292–1413` records one
release on `_UIQueuingScrollView` `0x676ba4000`. The queue asks to decelerate,
and Aidoku receives `willTransition`. On the first smooth-link call UIKit
selects `update_s=0`, while `target_s=1796583402.962193`; the synchronous
integrator gets a negative delta. By call 32 `target_s=1796583414.421628`,
but the model time is still zero. The sampled deltas from call 2 onward
are zero. None passes the 1 ms comparison at `0x18974ee1c–0x18974ee20`.
The `completed=1` at lines 981–983 precedes the gesture.

### Where 23G90 gets those two clocks

These are unslid addresses from `ipsw dyld symaddr -i UIKitCore` and
`ipsw dyld disass -q -a <address>` on the iPhone17,3 cache:

* `-[UIScrollView _smoothScrollDisplayLink:]` (`0x18974e998`) asks
  `_UIUpdateCycleEnabled` at `0x18974e9dc`, loads `__currentModelMediaTime`
  from `0x1ecd52658` at `0x18974e9e4`, and tests the predicate again at
  `0x18974e9f4`. With bit 0 clear, `0x18974ea00` calls `timestamp`.
  Both paths call `targetTimestamp` at `0x18974ea0c`.
* `_UIUpdateCycleEnabled` (`0x189136150`) returns a byte cached by
  `dispatch_once`. Its block at `0x18920d1b0` queries the internal Boolean
  preference **`UpdateCycleEnabled`** (CFString `0x1ef32efc8`). An explicit
  value is parsed with `boolValue` at `0x1898a6280` and cached at
  `0x18920d214`; otherwise the built-in decision at `0x18920d3ac` consults
  `UpdateCycleCompatibility`, the linked SDK and, on the compatibility path,
  a bundle-ID list. The `D47.Default.plist` existence check can schedule a
  diagnostic but rejoins that decision at `0x18920d44c`.
* This is a preference in **`com.apple.UIKit`**, not a feature flag named
  `UIKit/UpdateCycleEnabled`. `_allowInternalPreferences` checks internal
  diagnostics or **`UIKit/UIPreferences`** (`0x1891b430c`). The normal UI
  launchers already enable the latter. UIKit constructs the suite at
  `0x1891b41a0`, adds `NSArgumentDomain` and snapshots `dictionaryRepresentation`
  at `0x18920c874`. A fresh-process A/B can use the guest argument
  `-UpdateCycleEnabled NO` or `-UpdateCycleEnabled YES` with that gate open.
* In cycle mode `_UIApplicationMainPreparations` starts the scheduler at
  `0x1891b550c`. At `0x18920e424` it registers a QuartzCore
  `+[CADisplayLink setWillFireHandler:]` block. That block (`0x189136084`)
  signals a pending display-link input and returns false to defer delivery;
  the UIKit sequence later calls `dispatchDeferredDisplayLinks` at
  `0x189222320`. The block itself does **not** set model time. The scheduler
  selects a CA display, creates `_UIUpdateTarget` only for a non-nil display,
  and obtains presentation timing from that target. A nil target explicitly
  returns an all-zero timing record (`0x189233f58` → `0x189234058`). Thus
  signaling will-fire alone cannot supply timing with the current empty
  CA display list.
* For a scheduled frame the call at `0x189236e2c` enters private
  `_UIUpdateSetCurrentTiming` (`0x18923494c`). It copies the three-word
  timing record into history, saves its first Mach tick value at
  `0x1892349fc`, divides by the Mach clock frequency and writes model seconds
  at `0x189234a20`. Neither the setter nor the data is a dynamic export.
  The exported `_UIUpdateModelMediaTime` at `0x18a6912ec` is a **getter**.

### Software display-link default and verification

**Why the registration attempt failed.** In
`build/080-swipe-pass2-wH2E5DL9/first/guest.log:48–94`, Aidoku's Library
controller and eight actual frames precede `registered UIKit ...=NO`.
`_UIApplicationMainPreparations` unconditionally calls the predicate at
`0x1891b54fc` before app launch completes. Its `dispatch_once` token is
`0x1ecd4ec30`; subsequent calls only load byte `0x1ecd4ec20` at
`0x189136164`. A later `initWithSuiteName:` (any caller constructing that
suite) cannot change it. The delayed **Misconfigured Device** diagnostic at
line 290 additionally identifies the built-in configuration path. At lines
1288–1463 the swipe still sees 1 and zero model time. The old probe did
not record whether the initial lookup missed the key or its internal gate
was closed. Calling `registerDefaults:` on the late instance would not
solve the ordering: Foundation forwards the dictionary to the same
`_CFXPreferencesRegisterDefaultValues` at `0x180830760` and CoreFoundation
appends `NSRegistrationDomain` to the search list at `0x1835013f8`.

**First read.** The fake `cfprefsd` now supplies the Boolean `false` in the
ordinary current-user, non-ByHost `com.apple.UIKit` source for the software
display (`IOSWINE_SNAPSHOT=1` or `IOSWINE_CARENDER=1`). In Aidoku's saved
11-source launch request this is **element 3**. It only adds a
missing key to the reply; the container file is not changed. The app's
preferences, managed and ByHost sources, an explicit saved value, and the
`IOSWINE_NO_CADISPLAYLINK=1` kill switch keep their behavior. The display
shim no longer replaces a Foundation method. The internal-preferences gate
still applies; the private run explicitly sets `FEATUREFLAGS_ENABLED=UIKit/UIPreferences`.

**Exact branch for a fresh process.** `_allowInternalPreferences` tests the
OS variant and then `_os_feature_enabled_impl("UIKit", "UIPreferences")`.
With the gate open, `_UIKitPreferencesOnce` takes its once-only snapshot:
`[[NSUserDefaults alloc] initWithSuiteName:@"com.apple.UIKit"]`,
`addSuiteNamed:NSArgumentDomain`, then `dictionaryRepresentation`. Foundation
calls `_CFPrefsCopyAppDictionaryWithContainer` with the instance's `_identifier`
and `_container` (`0x180804c9c–0x180804cb4`). The revision initializer
(`0x18920d240`) accepts a missing `InternalPreferencesEnabled` or a true
`boolValue`, saves the dictionary at `0x1ecd526d8` and sets revision 1.

| UIKitCore PC | With `UpdateCycleEnabled: false` in that first dictionary |
|---|---|
| `0x18920d35c`, `0x18920d36c` | Send `objectForKey:@"UpdateCycleEnabled"` **to the dictionary**. An NSNumber false is non-nil; continue into the Boolean converter. |
| `0x1898a6280–0x1898a6288` | Send `boolValue`, store byte 0 at preference record `0x1ecd36bc0 + 4`, and return **1** (“value supplied”). |
| `0x18920d380`, `0x18912d08c`, `0x18912d064` | Record revision becomes `1 + 1 = 2`. Retry, compare revision 1 against 2, take `b.lt`; `_UIInternalPreferenceUsesDefault` returns **0**. A missing key instead leaves record revision 1 and returns 1. |
| `0x18920d1e8` → `0x18920d208` | Select the preference byte at `0x1ecd36bc4`. The built-in source would be `0x1ecd4ec22`. |
| `0x18920d214`, `0x189136164–0x189136168` | Cache byte 0; the accessor returns **0**. `0x18974e9f8` now falls through to the link timestamp. |

This branch was checked offline with radare2 ESIL on the **original 23G90
instructions**, including the accessor, its block, revision initialization,
preference sync and Boolean conversion. The input was decoded from the
patched daemon's real host-test batch reply. Dispatch-once bookkeeping,
Objective-C messages (including dictionary lookup), the OS feature result
and system calls were modeled. Results: false → cached `00`, explicit true
→ `01`; an empty snapshot or closed gate selects the built-in value (`01`
for the modeled modern app). This is not an execution of the patched app.

Disabling the cycle also selects Apple's compatibility paths outside scrolling.
`UIAnimatorScreenLink` creates a regular display link (`0x18975d750` →
`0x18975d824`); `UIEventDispatcher` installs its other common-mode run-loop
source (`0x18924a22c` → `0x18924a280`); `UIHostingViewBase` takes the
async-main branch of `addPreCommitObserverOrAsyncMain` (`0x189a0bdac` →
`0x189a0bdec`). There is a limit: `UIUpdateLink` registers active phase
handlers with `_UIUpdateSequenceInsertItem` at `0x1892de4d0`. The software
link cannot execute those phases when UIKit skips scheduler startup. Apps
depending on `UIUpdateLink` therefore still need a CA timing target and a
driven update sequence. These are disassembly findings, not app regression
results.

`cfprefsd_test` decodes the first launch batch within the 1024-byte Mach
reply budget and checks scope, Boolean type, saved overrides and unchanged
preference files. `cadisplaylink_test` checks 32 successive 80 ms deltas
inside the callback. For app acceptance, rebuild the probe above and start a
new process. Its startup sites should report `internal-prefs-gate allowed=1`,
`cycle-key-lookup object` nonzero, `cycle-use-default usesBuiltin=0`,
`cycle-cache-store enabled=0 sourceAddress=0x1ecd36bc4`, and
`startup-cycle-result enabled=0`. Then look for `updateCycleEnabled=0`, advancing `update_s`,
`paging-step-returned`, a post-release delegate `completed=1` and a full
page-2 frame. Verify ordinary touch, SwiftUI transitions and keyboard input
in that same configuration.
