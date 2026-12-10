# EditProbe

Build from the repository root with `make editprobe-app`.
Launch the whole `build/tests/apps/EditProbe.app` bundle. All controls are standard
UIKit text controls (`UITextField` and `UITextView`). The probe observes UIKit
delegate and editing callbacks without modifying the system edit menu or logging
secure-field contents. An ordinary launch does not query `UIPasteboard` directly.

## Bounded Select All → Copy/Cut → Paste (PC)

From the integrated repo with the 23G90 PC `tools/qrun` runtime, `hostpresent`,
normal kernel, and `pasted.dylib` from `clipboard-runtime` already built:

```sh
make -j1 HOST_CLANG=/usr/bin/clang editprobe-app
pcroot="$PWD/build/082-clipboard-pc-4oa5P6kS/sysroot"
cmp build/guest-pasteboard/pasted.dylib "$pcroot/usr/lib/ioswine/pasted.dylib" &&
python3 -B tests/apps/EditProbe/replay.py --sysroot "$pcroot"
```

Alternatively use the [private runtime sysroot staging recipe](../PasteboardProbe/runtime/README.md#black-box-pc-acceptance-lead).
Each phase starts with a new EditProbe home and an empty in-memory IWPB peer; only that
guest PID and UID can connect. No desktop or phone clipboard is used. Pass `Copy` or
`Cut` as the last argument to replay just one phase. Each run has a 240-second guest
deadline, bounded waits per step and its own `build/edit-{copy,cut}-*/` log and PNGs.

The host taps the stock source field, **Select All**, **Copy** or **Cut**, the empty
destination and **Paste**. It locates the actual English menu labels and caret in
the attached scene; no selector invocation, assigned selection, pasteboard setter,
or synthetic typing can substitute for a tap. Inspect the menu and `pasted.png`
shots. The replay requires all of the following:

* Source caret `{17,0}` → selection `{0,17}`, with no field edit or count advance.
* One exact `Mango river stone` write to the peer. Copy leaves the source intact;
  Cut emits one source edit and leaves an empty source with caret `{0,0}`.
* The public `UIPasteboard.changeCount` advances by one after the write and remains
  unchanged on paste. The private peer serves bytes only after accepting the write.
* Exactly one destination edit, exact text equality to the source fixture and
  final caret `{17,0}`. In the Cut run the selected dummy secure field must also
  deny Copy and Cut; it is never asked to export anything.

Only a nonce-matched private replay observes the public clipboard **count**. The
fixture never reads the board's string. The normal runtime's bridge opt-in, named
boards, and foreground/sensitive filters are exercised separately by PasteboardProbe.

## Replay in portrait

| Target | 360×800 UIKit points | 1440×3200 hostpresent input pixels |
|---|---:|---:|
| Read-only selectable `Cedar note` (`Cedar`) | (56, 96) | (224, 384) |
| Secure field (`secureTextEntry=YES`) | (232, 96) | (928, 384) |
| Source, past the end of `Mango river stone` | (276, 192) | (1104, 768) |
| `Mango` | (60, 192) | (240, 768) |
| Empty destination | (60, 312) | (240, 1248) |
| Outside dismiss strip (`Outside` over root view) | (280, 403) | (1120, 1612) |
| Multiline `UITextView`, line 1 (`Alpha`) | (52, 428) | (208, 1712) |
| Multiline `UITextView`, line 2 (`Gamma`) | (52, 450) | (208, 1800) |

1. Capture the initial phrase and the empty destination (the grey `Empty` is a
   placeholder). Tap the end of the source, wait for the keyboard and capture the caret.
2. Double-tap `Mango`: two taps about 100 ms apart. For `tools/qtap` on a 1440×3200
   presenter: `'tap 240 768' 'wait 0.1' 'tap 240 768' 'wait 2' shot`.
   In a fresh run, repeat the focus step and instead hold `Mango` still for 800 ms:
   `'swipe 240 768 240 768 800' 'wait 2' shot`. Record each gesture separately.
3. **Selection:** the status label and `EditProbe:` callback read `field=source
   start=0 length=5` for the word (`textLength=17 matchesFixture=1`). Check the
   captured highlight covers `Mango` and record whether both handles are visible.
   Length zero is a caret; `-1` means UIKit returned no range. If the hold only
   offers **Select**, record that first, then capture the result of tapping it.
4. **Visible menu:** capture the settled frame and identify the actual action
   titles. `menu-will-present` and `menu-will-dismiss` are lifecycle callbacks;
   neither proves that an option rendered or that a command ran.
5. **Command result:** using a test-only clipboard, tap the visible **Copy** for
   `Mango`. The source must stay unchanged. Focus the empty destination, tap its
   caret or hold to show its menu, and tap the visible **Paste**. Locate action
   coordinates from the current frame. Require visible `Mango` in the destination
   and `EditProbe: edit field=destination` with `textLength=5 matchesFixture=1`,
   without typing. If either action is absent, record where the sequence stopped.
   To exclude a stale `Mango`, repeat in a fresh instance with `river` at (118, 192)
   points: source `start=6 length=5`, destination visibly `river` with length 5 and
   `matchesFixture=0` (only `Mango` matches in the destination).
6. **Additional selection action checks:**
   - **Select / Select All / Cut / Paste (`source`, `destination`, `multiline`):**
     With a caret in `source` or `multiline`, open the edit menu and confirm
     `EditProbeMenu:` reports `canSelect=1 canSelectAll=1` and `offered` includes
     `select` / `selectAll`. Select All on `multiline` (`start=0 length=22`), tap
     **Cut** (`edit field=multiline` with `textLength=0 matchesFixture=0`), then
     tap **Paste** (`textLength=22 matchesFixture=1`).
   - **Read-only selectable text (`readonly`):** double-tap `Cedar` at `(56, 96)` pt;
     confirm `EditProbe: selection field=readonly start=0 length=5 textLength=10
     matchesFixture=1` and `EditProbeMenu: field=readonly ... canCopy=1 canCut=0
     canPaste=0`. Tapping **Copy** must leave `readonly` unchanged (`matchesFixture=1`,
     no `edit` event), and pasting into `destination` produces `textLength=5`.
   - **Secure text field (`secure`):** focus and double-tap or hold `(232, 96)` pt;
     confirm `EditProbeMenu: field=secure ... canCopy=0 canCut=0` and that neither
     `copy` nor `cut` appears in `offered`. The fixture never logs the secure text.
   - **Outside dismissal:** while any edit menu is visible, tap the non-interactive
     `Outside` region at `(280, 403)` pt (`(1120, 1612)` px). Confirm
     `EditProbeOutside: tap` and `EditProbe: menu-will-dismiss` fire without
     focusing a different text control.

On the PC with the installed 078 runtime binaries, the double tap set
`start=0 length=5`. After twelve further guest frames, the screenshot showed
the word highlight and both handles, but no edit menu and no UIKit presentation
callback. See `build/079-edit-settled-BnUReRcH/double/{after.png,guest.log}`.
With the word still selected, a separate tap inside the highlight tests the
normal UIKit command-menu toggle. The selection callback alone cannot establish
whether that menu was requested, drawn or usable.

With the candidate touch tracking and the [23G90 method-entry trace](trace-menu.c),
the double tap on the same field still highlighted `Mango`. A separate tap
inside selected all 17 characters. UIKit entered `_handleMultiTapGesture:`
but did not enter the observed edit-menu presentation methods in that run.
Fresh screenshots showed both selection handles without any menu actions.
The actual touch object still reported `tapCount=1` for both quick taps on
this UIKit view. See `build/079-edit-settled-BnUReRcH/079-double/`.

The subsequent PC fix tracks the original weak hit view across an Ended
event where UIKit has cleared `touch.view`. The real `UITouch` getter now
returns `1/1 → 2/2` (Began/Ended) across the two contacts on the same canvas.
Word selection and both handles were visible; the command menu still did not
appear after the double tap or after another tap inside the selection. The
latter expanded the range to all 17 characters. Logs and four ordered frames:
`build/079-edit-settled-BnUReRcH/refined-double/`.

## Locate the first missing step (23G90, PC only)

From the integrated repository root with the PC runtime installed:

```sh
make editprobe-app hostpresent
out=$(mktemp -d "$PWD/build/edit-menu-XXXXXX")
cc -O2 -Wall -Wextra -Werror -fPIC -shared \
  -I"${QEMU_SRC:-$HOME/src/qemu-11.1.3}/include/plugins" \
  tests/apps/EditProbe/trace-menu.c $(pkg-config --cflags --libs glib-2.0) -o "$out/menu.so"
QEMU_PLUGIN="$out/menu.so" QID="edit-menu-$$" QEXE="$PWD/build/tests/apps/EditProbe.app" \
  tools/qtap "$out" 'tap 1104 768' 'wait 24' shot \
  'tap 240 768' 'wait 0.12' 'tap 240 768' 'wait 32' shot \
  'tap 240 768' 'wait 24' shot \
  'tap 240 1248' 'wait 8' 'tap 1104 768' 'wait 24' \
  'swipe 240 768 240 768 650' 'wait 32' shot
grep -aE '\[edit-menu\]|^EditProbe(Window)?:|\[touch\] (down|up|direct tapCount)|\[snapshot\] frame' \
  "$out/q.log" > "$out/selection.log"
```

One guest, in order: source focus, double tap, separate tap inside, refocus the
source from the destination, then stationary hold on the word. With identical
coordinates `ti_mapper_feed` drops duplicate move samples: the last gesture is
DOWN, ~650 ms on the wire, UP. Use the two `touchUs` values to check its actual
guest duration. Check for the `armed` line and fresh frames after each contact.
The four shots are observations; only visible action titles count as a menu.

**Double tap and the tap inside.** In `refined-double/guest.log`, lines 143–167
show `UITouch.tapCount=2`, `start=0 length=5`, and `UITextMultiTapRecognizer`
still Changed (2) at lift. At lines 269–291, over 32 seconds later, the touch
count is back to 1 but the recognizer is still Changed before DOWN; UIKit
extends the range to 17. The old trace sampled four `_handleMultiTapGesture:`
entries and no menu entries. It did not measure the recognizer's count.

| First relevant trace point | What to check in the new run |
|---|---|
| `0x1896dc804` → `0x18a99aadc` → `0x18a99ab74` | Actual `_setType:` argument (0 direct, 2 Pencil, 3 indirect pointer), then the **recognizer's** count and resulting granularity. For ordinary text: 2 → 1 (word); >2 → 3 (paragraph). A late count >1 takes `0x18a99acf0`'s repeat path before the single-tap toggle can execute. An explicit one-finger select-all has a separate entry `0x18a99b73c`. |
| `0x189843b30` → `0x1898599e4` → `0x18a2072c8` → `0x18a207310` | Inter-tap expiry: match `tapEngine` at arm/`tooSlow:` and `gesture` at state change/reset. `UITapRecognizer.startTapTimer:` uses `performSelector:withObject:afterDelay:`. A correct `UITouch` count does not reset the private recognizer. |
| `0x18a99af20`, `0x18a99af58` | A genuine single inside tap needs ordinary direct selection, a nonempty range, a hit inside it, and `_wasOriginallyFirstResponder && _textInputLivesInKeyWindow`. The latter tests `_isTextEffectsWindow || _isApplicationKeyWindow`; `eligible=0` skips the send at `0x18a99af74`. Compare `EditProbeWindow:` (public key/first responder and scene activation, 0 = foreground active). |
| `0x18a99b690` → `0x18a99b008` → `0x18a99be30` → `0x18a99bee0` | Repeated tap passes a completion to `selectTextWithGranularity:atPoint:completionHandler:`. The synchronous controller calls a nonnull block at `0x18a5b5ec4`. In `didUpdateSelectionWithGesture:` a repeated tap with a nonempty range takes the **show** send, without a key-window check first. `assistant=0` here is a send to nil. An empty range has a different path involving the refinement recognizer and a possible 0.2 s delayed show. |
| `0x18a0a452c` → `0x18a0a4a7c` → `0x1808e3158` → `0x18a0a4a8c` → `0x18a0a4abc` | Even ordinary **show** goes through a one-shot `NSTimer`, normally with **zero** delay (`0x18a0a49a8`). Foundation adds the timer to `CFRunLoopGetCurrent()` in `kCFRunLoopDefaultMode`. Match the block/timer identities; the Foundation line also samples the active mode at registration. If the timer was stored, the same timer wasn't invalidated at `0x18945d81c`, and no matching block fired before the next contact despite advancing frames, the missing step in that interval is timer delivery. A different active mode at scheduling alone does not prove starvation. |
| `0x18a0a4c70`, `0x18a0a4c98`, `0x18a0a4ccc` | After the timer: `shouldSuppressSelectionCommands`, reuse of an already-visible menu, or keyboard `hasMarkedText`. The suppression subtrace distinguishes the assistant's automatic-suppression flag, hidden selection UI, keyboard and input-client vetoes. |
| `0x18a0a3050`, `0x18a0a30dc`, `0x18a0a3124`, `0x18a98e6b8`, `0x18ab80268` | Presentation requires a selection view attached to a window, no optional `_shouldShowEditMenu` veto, intersecting raw/clipped target rects, a real edit interaction and an attached interaction view. Menu/action preparation follows at `0x18ab802f0`; a nil prepared menu or cleared configuration exits at `0x18ab8049c/a8`. Only then does `_isOutOfProcessEditMenusEnabled` choose the overlay client vs in-process presentation, when no driver already exists. |

**Long press.** In the old touch inventory the text field owns a
`UIVariableDelayLoupeGesture`, a `UILongPressGestureRecognizer` subclass.
It chooses the delay at `0x18a97e448`: normally 0.5 s, short near-caret paths
0.25 or 0.07 s, eligible pointer path 0. Match the same `gesture` at timer arm
(`0x1896ff480`), elapsed (`0x189700698`), recognition (`0x189700738`), and
lift (`0x189842eb0`). Lift clears the timer and fails if still Possible; valid
touches and Began/Changed/Ended lead to Ended. `_UITextSelectionForceGesture`
is a distinct path; `0x18a5c5670/56c8` distinguish force checking/failure.

`UITextRefinementInteraction.loupeGesture:` routes state at `0x18a9971fc` to
the chosen behavior. The touch behavior checks interactivity, the saved vs
current range and cursor distance (`0x18a1a0530/0a30/0b3c`); the accelerated
behavior checks the root's `_allowsSelectionCommands` (`0x18ab37b44`). The
cursor behavior has no show send in its state handler. If either of the first
two actually calls `showSelectionCommands`, follow **the same assistant and
timer** as for the double tap. A hold with no elapsed callback and a failed
lift stops earlier. Neither archived run contains that hold.

**Input and flags.** The refined run used direct injection with a
display-integrated Hand collection and Finger child, child radius zero, and
`senderID=925149084` (window/layer context). `touch.c` calls UIKit's
`_UITouchSetBasicTouchPropertiesFromEvent` and sets phase, location, timestamps,
tap count and the event HID; it does not explicitly set an indirect-pointer type.
`hidevent.c`'s flat serializer does not carry sender/time, and `bkshid.c`'s XPC
handler does not construct this `UITouch`. Selection handles already rendered.
There is no direct scene-activation, pasteboard or action-availability test in
the nonempty repeated-tap show send. `SwiftUI/Solarium`, `UIKit/keyboard_oop`,
`-_UIRemoteKeyboardsEnabled NO` and disabled UIView animations were held fixed;
the old capture cannot identify any of them as the blocker. Querying the
pasteboard, forcing `presentEditMenu…` or invoking Copy would skip the gates
under investigation. The symbol for the separate async path in this cache is
`-[UIAsyncTextInteraction presentEditMenuForSelection]` (`0x18a11ca3c`).
