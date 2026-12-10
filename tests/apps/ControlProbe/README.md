# ControlProbe

Three standard UIKit controls in a 360-point-wide portrait window. Tap the
switch at `(303, 253)` points (hostpresent: `(1212, 1012)` on a 1440×3200
surface). Each tap must change the knob, alternate the background between
green and white, and print exactly one `ControlProbe: switch valueChanged=1`
or `=0`. The background changes only in the value-changed callback.

The blue button at `(120, 150)` must change its title. Tapping the right
segment at `(195, 340)` must select it and print `segment valueChanged=1`.
`ProbeWindow` logs touch timestamps and the owner/class/state of the enrolled
recognizers **before** calling `super sendEvent:`. A long press still in
Possible (`0`) at UP differs from one already Began (`1`). Compare a normal
20 ms tap with a stationary 200 ms contact (hostpresent: `swipe 1212 1012
1212 1012 200`) to distinguish timer scheduling from hit testing.

Build from the repository root with the same host clang and LLVM Mach-O linker
as the other fixtures. Set `LD64` to the NDK's `ld64.lld` path.

```sh
src=tests/apps/ControlProbe
out=build/tests/apps/ControlProbe.app
mkdir -p "$out"
cp "$src/Info.plist" "$out/"
clang -target arm64-apple-ios17.0 -ffreestanding -nostdlib -fno-stack-protector \
  -fblocks -fobjc-arc -O2 -c "$src/main.m" -o build/tests/apps/ControlProbe.o
"$LD64" -arch arm64 -platform_version ios 17.0 17.0 -fixup_chains -e _main \
  -o "$out/ControlProbe" build/tests/apps/ControlProbe.o "$src/UIKit.tbd" \
  "$src/libobjc.tbd" tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd
```

### Short-press timing on zeus

`build/076-switch-zeus/ControlProbe/guest.log` records 20.115 ms on the
presenter wire and **19.056 ms** between the window's `UITouch.timestamp`
readings. Guest snapshot 34 completed between the phases. The switch long
press was still Possible at UP and there was no action. The 200.129 ms hold
measured **190.162 ms** at the window, spanned frames 98–101, and delivered
one action. In the earlier `build/072-live2/ctrl/guest.log:117–138`, a
21.304 ms UIKit interval with **no** intervening snapshot already worked.
In 076 Yattee the two short taps spanned frames 46→47 and 369→370; both the
switch press and the scroll delay were Possible at UP. During the hold
(207→211) the press began and the scroll delay left the touch. That list
dependency does not exist in ControlProbe. No 076 log gives the timer's
fire date or records whether its callback ran on a short tap.

With `IOSWINE_TOUCH_TRACE=1`, `switch-press down-after` and `up-before`
bracket the interval available to UIKit after DOWN dispatch. `frame` is the
last guest snapshot number (check its `rc`); `eventUs` and `touchUs` are the
actual UIKit getters in microseconds. Compare **deltas** with `wire_ts`
(nanoseconds, different epoch). `minUs` is the switch's configured press
duration. `remainingUs` reads the **actual** `NSTimer.fireDate` relative to
`NSDate` now; negative means the deadline has passed. `scheduled` tests the
held action's live timer, `holding` its explicit suspension, and `unmet` the
recognizer's current failure requirements (which can also include force).
`?` means unavailable; it is not a zero or a missed deadline.

In 23G90 `_startEnoughTimeElapsedTimer` stores a `UIHeldAction` in
`_enoughTimeElapsed` (`0x1896ff480–494`); `UIDelayedAction` registers its
`m_timer` on the current run loop (`0x1893b6c44–c9c`). Its callback invokes
the target and then cancels the action (`0x18960db94`); ordinary Ended
also clears the timer (`0x189842ea4`). A missing timer alone cannot tell
which happened. `switch-elapsed press=…` observes actual entry to
`enoughTimeElapsed:` on **that switch's** recognizer. This is upstream of
`setState:Began`, which still has its own guards; it is not a value change.

**Private replay** from the host repository root, using the 076 stage and its
existing apps. Each label creates its own socket and fresh home. No new app
build is needed. For a different private stage set `stage` to its relative
path under `/data/local/tmp/ioswine`; the 076 runner expects `loader-072`,
`hostpresent-071`, both `.app` folders and the private cache there.

```sh
wt=build/070-batches/078-switch-timing
stage=067-calloc-20261205
r=/data/local/tmp/ioswine/$stage
stamp=$(date +%s)
runner=press078-$stamp.sh
lib=press078-$stamp.dylib
tools/dev.sh push build/076-switch-zeus/base-runner.sh "$stage/$runner"
tools/dev.sh push "$wt/build/libsystem_kernel.dylib" "$stage/$lib"
sha256sum "$wt/build/libsystem_kernel.dylib"
tools/dev.sh root "sha256sum $r/$lib"
run() { tools/dev.sh root "cd $r && IOSWINE_TOUCH_TAP_HACK=0 ./$runner $*"; }
contacts='wait:3 shot:before tap:1210,1016 wait:3 shot:tap hold:1210,1016,200 wait:3 shot:hold'
run cp-$stamp ControlProbe "$lib" $contacts
run yt-$stamp Yattee "$lib" tap:164,124 wait:2 tap:1228,572 $contacts
for trial in cp-$stamp yt-$stamp; do
  out="$wt/build/$trial"
  mkdir -p "$out"
  for f in guest.log present.log before.png tap.png hold.png; do
    tools/dev.sh pull "$r/070-$trial/$f" "$out/$f"
  done
  grep -aE 'press elapsed hook|switch-(press|elapsed|action)|gestures phase=3 before|ControlProbe: switch' "$out/guest.log"
done
```

Require `press elapsed hook=1`, a nonzero `press`, and a matching elapsed
record followed by exactly one handled target/action for the positive hold
control. On a failing short tap, compare that **same** `press` across phases:

- `scheduled=1 holding=0` and substantially negative `remainingUs` without
  an elapsed entry before UP: the timer was past due but unserviced when
  Ended arrived. A positive value instead means the actual deadline was
  still ahead; the two UIKit timestamps include work before the timer armed.
- `holding=1` means UIKit explicitly suspended the timer. An elapsed entry
  while `unmet=1` and the press still Possible at UP points to arbitration
  after the elapsed callback. Compare with ControlProbe; `unmet` alone
  does not name the blocking recognizer or prove it caused failure.
- If the press reached Began, count `switch-action` **after** UP too. In
  ControlProbe require one `switchChanged:` plus the matching single app
  print and changed background. In Yattee count `toggleStateChanged:` and
  check native and persisted state separately.

Run a fresh pair if timing is marginal: tracing itself consumes main-thread
time. The samples do not service the run loop, delay a release or send an
action. For an untraced behavior comparison, use a private copy of the same
runner with `IOSWINE_TOUCH_TRACE=0` and compare the probe print and pixels.

### What the 078 captures establish

`build/078-press-native-bG5Do2be/{control,yattee}/guest.log` (ControlProbe
68–101, 120–159; Yattee 263–294, 330–371). Each pair is `down-after →
up-before`; `wire_ts` comes from the preceding `hid-built` line. The two
UIKit getters were equal in every row. `minUs=10000` and `holding=0` in all
eight samples. Both apps used the **80 ms** pump for this capture.

| App / contact | `frame` | `wire_ts` (ns) | `eventUs` = `touchUs` | `remainingUs` | `scheduled` | `unmet` |
|---|---|---|---|---|---|---|
| ControlProbe / tap | 35 → 35 | 85678913189658 → 85678933368095 | 89812730381 → 89812754058 | +5530 → +4357 | 1 → 1 | 0 → 0 |
| ControlProbe / hold | 50 → 52 | 85680100076949 → 85680300359241 | 89813910871 → 89814110071 | +9269 → ? | 1 → 0 | 0 → 0 |
| Yattee / tap | 60 → 60 | 85689148580696 → 85689168730175 | 89822999313 → 89823020441 | −3062 → −3744 | 1 → 1 | 1 → 1 |
| Yattee / hold | 76 → 79 | 85690470596372 → 85690670782883 | 89824289697 → 89824514466 | −5036 → ? | 1 → 0 | 1 → 1 |

- **ControlProbe:** 20.178437 ms on the wire and 23.677 ms between guest
  event stamps. The time remaining fell by only **1.173 ms**, leaving the
  UP sample 4.357 ms early. **Yattee:** 20.149479 ms on the wire and
  21.128 ms between guest stamps. The timer was overdue after DOWN; by UP
  it was a further **0.682 ms** overdue without a callback. `touch_inject`
  stamps the HID event before `sendEvent:`; UIKit arms its timer *during*
  Began. Those event intervals include work before the timer existed.
- Both short releases were inside, with the recognizer still Possible.
  Neither produced `switch-elapsed` or an action; `before.png` and
  `short.png` are pixel-identical in each app. Each hold produced one
  `switch-elapsed` on the same press object (ControlProbe `21502723072`,
  Yattee `22092682752`), Began at UP, one handled action, and `isOn=1` on
  the next frame. Yattee still reported `unmet=1` on the successful
  callback. `?` on those UPs means the timer was gone.
- No snapshot **completed** between either 078 short pair. A frame did
  complete between the failed 076 short phases; an earlier 20.620156 ms
  wire tap succeeded in `build/072-live2/ctrl/guest.log:117–138` without an
  intervening frame. Frame numbers count presents. The reader can queue
  several independent `dispatch_async_f` jobs; 078 did not log reader posts,
  GCD drain IDs, CF turns, timer-arm traps or wakes. These captures cannot
  identify a shared GCD batch, a particular snapshot stall or a clock error.

**23G90 UIKitCore, unslid addresses.** `initWithFrame:` assigns
`_handleLongPress:` and the double `0.01` at `0x18ae561d0` (`ipsw dyld disass
"$DSC" -a 0x18967e908 -c 28`; `ipsw dyld dump "$DSC" 0x18ae561d0 -s 8`).
`_gestureRecognizer:shouldReceiveEvent:` selects zero for a pointer and
`0.01` for this finger (`0x18a0e6d4c–84`). `delay` (`0x1896ff598`) and
`minimumPressDuration` (`0x189702488`) read the same ivar written by
`setMinimumPressDuration:` (`0x189162960`). This is a 10 ms `UIHeldAction`
relative to `NSDate.date`. The separate *select* recognizer has an empty
allowed-touch-types array (`0x189685410–418`, CoreFoundation's
`___NSArray0__struct` at `0x1ee944378`).

`enoughTimeElapsed:` can set Began (`0x189700718–738`). On ordinary release
`_interactionsEndedWithValidTouches:` **first clears all timers**
(`0x189842ea4`); Possible then fails (`0x189842f08`). For a recognized
inside contact the visual element records the inverse pending value
(`0x18a0e71a8–b4`) and schedules a post-commit block (`0x18a0e72b4`). The
block applies the value and sends actions (`0x18a0e7364`);
`visualElement:transitionedToOn:` sends valueChanged (`0x1000`,
`0x18a0df94c–968`). The later, conditional `visualElementHadTouchUpInside:`
sends **0x40** (`0x18a0e7398`, `0x18a0df96c–970`). It is downstream of
recognition. Apple's event-queue source can process up to four samples per
callback (`0x18a6052d0–d4`, loop at `0x18922087c–8b4`); even native UIKit
does not require a timer turn between every pair of samples.

**Evidence needed to choose a scheduling fix:** the retained
`build/070-batches/078-switch-timing/build/libsystem_kernel.dylib` already
supports `IOSWINE_TOUCH_TIMING=1` on the direct route. Its local ControlProbe
README describes the trace-off/on comparison. It records wire, reader post,
main entry, and both edges of `sendEvent:` on the same monotonic clock, plus
a common-mode `BeforeTimers` counter. `up.postNs <= down.doneNs` puts the
UP posting timestamp before DOWN returned; unchanged nonzero `turns` means
no `BeforeTimers` boundary was observed between dispatches. Neither identifies
a specific GCD drain. If turns advanced despite an overdue timer, inspect
the mode and timer port selected by CF. In 23G90 `__CFArmNextTimerInMode`
can use `mk_timer_arm` for zero leeway (`0x18355eae4`, `0x18355ebb8`) or a
dispatch timer for nonzero leeway (`0x18355eb1c`). The 078 phone captures
predate these timing records.
