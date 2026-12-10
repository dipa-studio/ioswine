# Did the Aidoku content swipe turn the page?

The 079 PC capture does not answer whether the turn eventually finished. In
`build/079-reader-pages-hN0eZefp/first/`, `reader-1.png` is full page 1 at
presenter frame `1:136`. At `1:159`, the background on row 400 of
`reader-2.png` is **154 px blue followed by 566 px yellow**; the 1 has shifted
right. Neither full numbered page matches that frame. The guest continued logging pump frames through
167, but `present.log` records no later shot. `snap.png` predates `reader-1.png`.
The successful page-2 and page-3 shots in `progress/` and `restart/` came
from separate passes whose drags hit `Aidoku.ReaderSliderView`.

## What happened between the two shots

`first/guest.log:700–941` records one down, 21 moves and one up. The hit
chain contains `Gifu.GIFImageView → Aidoku.ReaderPageView →
Aidoku.ZoomableScrollView → … → _UIQueuingScrollView`. Immediately before
dispatch of the up, the outer queue's `UIScrollViewPanGestureRecognizer` is
in state 2 (changed). `view` on the touch becomes nil after the second move;
the readback still shows window coordinates and the release reaches window
`sendEvent:`. A `_smoothScrollDisplayLink:` is created during that dispatch.
The trace shows neither an invocation of **that link** nor the page-controller
delegate result. The earlier “first display-link callback returned” was for
`displayLinkTimer:`, a different selector.

| Finger displacement (y = 390 pt) | Presenter wire clock | UITouch and UIEvent clocks |
| --- | ---: | ---: |
| Down → up, x = 80 → 277.5 pt | 350.080 ms; +564.2 pt/s | 762.327 ms; +259.1 pt/s |
| Penultimate → final move, +9.405 pt | 16.661 ms; +564.5 pt/s | 4.612 ms; +2039.2 pt/s |
| Final move → up, same position | 0.015 ms; 0 pt/s | 4.475 ms; 0 pt/s |

These are differences between recorded positions and timestamps, **not**
`velocity(in:)`, `targetContentOffset`, or a deceleration rate. For example,
move 2 → 3 took 446.487 ms on the touch clock against 16.662 ms on the wire;
absolute timestamps from these clocks have different origins. `cmd_swipe` in
`tools/hostpresent/hostpresent.c` sends the last move at the end point, then
up at that same point. `touch_inject` in `libsystem_kernel/src/touch.c` takes
guest Mach time while processing each event on main; the direct touch and
event use that timestamp. Neither the skew nor the nil view establishes why
frame 159 was split.

**080 private PC replay:** `swipe_replay.py` started on full page 1 and sent
one content swipe. No second touch was sent. The presenter continued to
produce frames (including frames 267 through 279 in the final three seconds),
but page 2 still had not filled the screen after 32 seconds. The last frame
showed strips of both pages and the toolbar remained at **1 of 3**. The
successful slider-and-resume tests therefore do not cover this gesture.
Evidence: `build/080-swipe-real-fvMkdtkI/first/{guest.log,swipe-1.log,swipe-from-1/}`.

**081 private PC pass:** `build/081-reader-pan-nAnNbdKS/first/` has the first two settled content turns in the same reader session. Batching overdue moves let UIKit see the pan before its long-press deadline. The first wire/touch durations were 350.155/350.156 ms, the second 350.076/350.077 ms. Each release reached the reader's window; each manual turn reported `completed=1` in both `_UIQueuingScrollView` and Aidoku's delegate. Page 2 matched on frames 133 and 138, page 3 on frames 146 and 148. `lapozas.png` shows the three actual pages; no slider action was used.

**081 private `zeus` pass:** same `11f61226` touch candidate and identical 350 ms horizontal gesture. Both down targets were `Gifu.GIFImageView → Aidoku.ReaderPageView → Aidoku.ZoomableScrollView` under `_UIQueuingScrollView`. In presenter session 1, `read_shot` matched page 1 at frame 176, page 2 at 215 and 237, and page 3 at 275 and 298, with identical centre rows for each repeated page. The isolated run and captures are `build/081-aidoku-native-Xzd6EAo2/{turns.sh,guest.log,present.log,zeus-lapozas.png}`. This check used a pre-staged CBZ and did not exercise Android file selection.

With the preference set before UIKit starts, a separate 080 PC replay using
the previous input dispatcher reached the reader and delivered all 21 moves
and the release to `_UIQueuingScrollView`. The 351.346 ms wire contact spanned
12,438.742 ms on both `UITouch` and `UIEvent`. The newly created smooth-scroll
display link fired and was invalidated during its first callback. Frame 137
was transitional; frames 138 through 144 showed full yellow **1**, including
the last capture at +31.43 s. This time it returned to page 1 rather than
staying between pages. No second swipe was sent. See
`build/080-reader-replay-hmymOZCw/first/{swipe-1.log,guest.log,from-1/swipe-result.png}`.

[Release v0.9-4, `ReaderPagedViewController.swift`](https://github.com/Aidoku/Aidoku/blob/ceee58b29d4f48106cf63042ca0cb075a8ac22b4/Aidoku/Features/Reader/Readers/Paged/ReaderPagedViewController.swift):

- Lines 66–90 and 1111–1128 use UIKit's scroll-style horizontal
  `UIPageViewController` for RTL and reverse the before/after data source.
  Aidoku sets no release-velocity threshold for this interaction.
- `willTransitionTo` (1084–1104) can load the incoming page while the old
  one is still visible. `didFinishAnimating` (975–1050) clears
  `isTransitioning`, then requires `transitionCompleted`, a known visible VC
  and `pagesToPreload > 0` to publish the page. In this single-page layout
  it calls `setCurrentPage`; `finished` alone is not the guard.
- `sliderStopped` (893–896) calls `move(toPage:animated: false)`, whose
  `setViewControllers` completion calls the same handler (390–420). A slider
  pass does not exercise interactive scroll deceleration. The archived
  runner set `IOSWINE_NO_ANIM=1`, which disables UIView animations; UIKit
  nevertheless requested the smooth-scroll link on release.

## Repeat one content turn, with a visual settling check

Use an already running **PC hostpresent pass** with the real reader on the
specified starting page. The 079 `session.sh` pass layout (`guest.log`,
`present.log`, `hostpresent.ctl`) works. Enable `IOSWINE_TOUCH_TRACE=1` for
the guest. No other input should be sent while this command runs:

```sh
T=tests/apps/AidokuLocal
python3 -B "$T/swipe_replay.py" "$PASS" "$PASS/swipe-1-to-2" 1 --timeout 30
# After a pass, or independently with the reader already on full page 2:
python3 -B "$T/swipe_replay.py" "$PASS" "$PASS/swipe-2-to-3" 2 --timeout 30
```

Each invocation checks the starting page, sends **one** 350 ms rightward
swipe at reader mid-height, and waits for the **guest's returned content
release** before taking samples. At the 079 geometry the FIFO command is
`swipe 320 1560 1110 1560 350`. It watches for the next full numbered page
on increasing frame IDs of that presenter. The target must match the
existing full-page checker, extend to both horizontal edges at mid-height,
and have an identical **native-resolution centre scanline** across distinct
frames sampled at least one host second apart. A different row or unmatched
frame resets that interval; repeated reads of one frozen frame cannot pass.
`before.png`, `candidate.png`, and `settled.png` are the evidence; on timeout
`last.png` retains the last sample. Use a new output directory for each run.
Exit 0 means visually settled in those samples, 1 an unmet milestone, 2 an
input/trace/transport error. This checks the visible turn, not whether a
delegate fired, history was saved, or the page stayed there indefinitely.

If it stalls, `IOSWINE_CADISPLAYLINK_TRACE=1` on a further run records the
link address alongside the selector at creation. Follow that **same** link's
`addToRunLoop:forMode:`, pause/invalidate, and `first callback entering` /
`returned` records. A returned callback is still distinct from Aidoku's
`transitionCompleted`. Keep `IOSWINE_NO_ANIM` and the gesture unchanged to
compare the same case.

Offline, without launching QEMU or contacting a device:

```sh
CAP=$HOME/ioswine/build/079-reader-pages-hN0eZefp
python3 -B tests/apps/AidokuLocal/swipe_trace.py "$CAP/first/guest.log"
python3 -B tests/apps/AidokuLocal/swipe_test.py "$CAP"
```

The host controls use a FIFO double, the original split frame and recorded
guest traces. The two **synthetic** increasing target frames use the known
slider page's pixels. They test the wait logic and are not a successful
swipe in Aidoku.
