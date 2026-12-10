# DialogProbe

`make -j1 dialogprobe-app` builds `build/tests/apps/DialogProbe.app` with bundle ID
`org.ioswine.fixture.dialogprobe`. Launch that bundle in portrait. It links to UIKit
using the same hand-written declarations and text stubs as TapLamp. The two apps
have separate entry points and can be tested independently.

## Gestures and pass criteria

On a fresh launch the top half is a blue **Open alert** button; the bottom half is
a black **Open action sheet** button. Each row below can start from a fresh launch,
or they can run in sequence. Capture a frame after opening and another after choosing
the action. For the action tap, use the center of the named **visible action**: UIKit
places the buttons according to the screen size and OS version.

| First tap (1440×3200 app surface) | Required open frame | Second tap | Required frame after dismissal | Required action log (once) |
| --- | --- | --- | --- | --- |
| `(720, 800)` | **Alert probe** centered, with **Apply** and **Cancel** | **Apply** | Top half green, **Alert: applied** | `DialogProbe: alert -> Apply` |
| `(720, 800)` | **Alert probe** centered, with **Apply** and **Cancel** | **Cancel** | Top half yellow, **Alert: cancelled** | `DialogProbe: alert -> Cancel` |
| `(720, 2400)` | **Sheet probe** at the bottom, with **Apply** and **Cancel** | **Apply** | Bottom half green, **Sheet: applied** | `DialogProbe: sheet -> Apply` |
| `(720, 2400)` | **Sheet probe** at the bottom, with **Apply** and **Cancel** | **Cancel** | Bottom half yellow, **Sheet: cancelled** | `DialogProbe: sheet -> Cancel` |

On another surface use `(50% width, 25% height)` for the alert and `(50%, 75%)`
for the sheet. On each opening expect one `DialogProbe: alert presented` or
`DialogProbe: sheet presented` completion line and no new action line before the
second tap. After that tap, the modal must disappear, the other half must retain
its previous color and title, and the same trigger must reopen the modal. The
colors change only in the `UIAlertAction` handler; UIKit owns dismissal. Log lines
alone do not demonstrate either the open frame or the return to the buttons.

## Offline qtap check

From the repository root, check the four-shot **alert Apply → sheet open** run
with Python 3 and ImageMagick 7 (`magick` on `PATH`):

```sh
python3 tests/apps/DialogProbe/verify.py build/070-batches/dialog-baseline/run --alert Apply
```

Pass any finished `tools/qtap` output directory in place of the baseline path.
The expected shots, in order, are: blue/black buttons; centered alert; green/black
buttons after Apply; bottom sheet. The four-shot run ends with the sheet open.

To capture the same sequence on a configured PC, use a fresh directory and
the default 1440×3200 portrait tap surface (720×1600 snapshot PNGs):

```sh
out=$(mktemp -d build/dialogprobe.XXXXXX)
QID=dialogprobe QEXE="$PWD/build/tests/apps/DialogProbe.app" QCARENDER=0 \
  tools/qtap "$out" shot 'tap 720 800' 'wait 5' shot 'tap 720 1632' 'wait 5' shot \
  'tap 720 2400' 'wait 5' shot &&
  python3 tests/apps/DialogProbe/verify.py "$out" --alert Apply
```

For a longer capture, append `'tap 720 3054' 'wait 5' shot` to the **same qtap
invocation** and pass `--sheet Cancel` to the verifier: shot 5 must show the
buttons again, green/yellow. Append `'tap 720 2400' 'wait 5' shot` and pass
`--reopen-sheet` as well to require the same sheet to reopen in shot 6 with no
extra action callback. To expect Apply on the sheet, tap `(720, 2800)` and use
`--sheet Apply`; for Cancel on the alert, replace `(720, 1632)` with `(720, 1812)`
and use `--alert Cancel`. These variants require their own capture.

The verifier exits nonzero on a mismatch. It checks the button colors, dimming,
unchanged button lettering, contrast in the title/action regions, and the bottom
sheet's light Cancel row.
It requires increasing PNG `ioswine.present` IDs in one session and checks each
shot against the ordered `DialogProbe:` callbacks in `q.log`, including duplicates.
This timing check requires a complete snapshot-only stream at the fixed resolution:
the first successful snapshot (1) supplies PRESENT ID 0. The pixel checks are
specific to this fixture's portrait plain-backdrop rendering; they do not read
the label text or establish behavior for other popup types or apps.
