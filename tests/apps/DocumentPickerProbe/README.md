# DocumentPickerProbe

This UIKit app opens a Files picker for plain text. Successive taps request a single copy, multiple files opened in place (`asCopy:NO`), then a copy with a nil delegate. It counts both selection APIs, cancellations and subsequent taps on the presenter. It neither chooses a URL nor dismisses the picker on the delegate's behalf.

**Lead PC acceptance** (from the integrated repository root, with the staged 23G90 PC runtime, `build/sysroot-23G90`, the matching QEMU plugin header and the default 1440×3200 portrait input surface):

```sh
make -f Makefile -f tests/apps/DocumentPickerProbe/probe.mk documentpickerprobe-pc
```

The target builds the probe, kernel, presenter and read-only branch tracer. It writes fresh `off/` and `on/` captures under the printed `build/files-*/` directory. The first guest sets `IOSWINE_FILES_PLACEHOLDER=0`, opens the picker and measures the sheet center. The replay proceeds only after the nil-extension branch and `_displayError:` have executed. The second guest taps that center and then the presenter, three times, before opening an unrelated alert. Inspect the PNGs as well as the checked `q.log` counts:

| Frames | Required result |
|---|---|
| `off/shot-2.png` | Missing Files service; no local **Cancel / Files unavailable** control. |
| `on/shot-2,4,6.png` | The local button visibly reads **Cancel** and **Files unavailable** on each opening. |
| `on/shot-3,5,7.png` | Sheet gone; **Presenter taps: 1**, **2**, **3**. Exactly one cancel for each delegated opening, none for the nil delegate, zero selections throughout. |
| `on/shot-8.png` | The unrelated alert has its own **OK** and no Files control. |

The full 23G90 PC replay passed in `build/files-wevqxk1h/` (`files-pc.png` shows all eight checkpoints). `qtap` waits for a new marker and two successful frames after each action; a prior opening cannot satisfy a later wait. Supply the matching QEMU plugin include directory via `CPPFLAGS=-I/path/to/include/plugins` if the header is not on the default search path.

**23G90 branch identity:** `+[DOCRemoteViewController serviceExtension]` (`0x20e5d5818`) supplies the extension to **`DOCRemoteContainerViewController`**. With nil, the inherited initializer branches at `0x18a0f9868` and sends `_displayError:` at `0x18a0f99a4`; the container override at `0x20e5d4be0` is `ret`. A non-nil extension starts instantiation at `0x18a0f98f0`, even while still waiting. UIKit's `_didTapCancel` (`0x18a0f7d88`) dismisses the standard picker at `0x18a0f7e20`; its completion reaches the optional `documentPickerWasCancelled:` send at `0x18a0f7894`.

`make snapshot-test` exercises the real placeholder code against host doubles, including an available service, a service change between drawing and tapping, a second tap during dismissal, and reuse of a picker view. Guest drawing, UIKit callback delivery and physical input require the PC run above.

For a copy-delivery run with the private presenter, set `IOSWINE_DOCPICKER_FIXTURE_BYTES=1` and stage the bytes `ioswine picker\0\xff\n` in the request's read-only Inbox file. The delegate reads its received file URL with `NSData` and reports `copy fileURL=1 bytes=17 exact=1`. This and the other three cycles passed natively on `zeus` (`build/081-zeus-picker-bn8soDYU/`). This test does not open Android's system picker.
