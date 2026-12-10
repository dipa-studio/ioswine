# SceneLifecycleProbe

A single-scene UIKit app with a button that cycles through three synthetic pages: A (blue), B (green), C (yellow). A tap changes memory only. The app has two independent restoration paths:

| Entry point | Action |
| --- | --- |
| `scene:willConnectToSession:options:` | Read `Documents/SceneLifecycleProbe-page.txt` in the guest's own home. Distinguish absent/invalid/read error/restored. Separately inspect `session.stateRestorationActivity`. |
| `sceneWillEnterForeground:`, `sceneDidBecomeActive:`, `sceneWillResignActive:`, `sceneDidDisconnect:` | Log the callback and current page; no checkpoint read or write. |
| `sceneDidEnterBackground:` | Write the current one-letter page atomically; report the Foundation write result. |
| `stateRestorationActivityForScene:` | Return a typed `NSUserActivity` with the page. An offer does not establish that UIKit archived it. |
| `scene:restoreInteractionStateWithUserActivity:` | If UIKit delivers the probe's activity with a valid page, restore the separate **UIKit** badge. The file cannot populate this badge. |

Each guest record has the PID, per-process sequence, per-event count, sampled `scene.activationState` (`-1` unattached, `0` active, `1` inactive, `2` background; `-9` means no scene argument) and `op`. Results reference the sequence of the callback that requested storage. Use callback names for the order: a `will…` callback can see the preceding activation state. The app logs process entry, app launch and optional app termination separately. It neither invokes lifecycle delegates nor posts lifecycle notifications.

## Linux build and import checks

From the repo root:

```sh
make scenelifecycleprobe-app
app=build/tests/apps/SceneLifecycleProbe.app
bin=$app/SceneLifecycleProbe
file "$bin"
llvm-objdump --macho --private-headers "$bin" | grep -E 'MH_MAGIC_64|LC_DYLD_CHAINED_FIXUPS|platform ios|minos'
llvm-nm --undefined-only --format=darwin "$bin" | grep -E 'UIApplicationMain|UIWindow |NSUserActivity |NSHomeDirectory'
llvm-objdump --macho --dylibs-used "$bin"
python3 -c 'import plistlib,sys; p=plistlib.load(open(sys.argv[1],"rb")); print(p["CFBundleIdentifier"], p["UIApplicationSceneManifest"]["UISceneConfigurations"]["UIWindowSceneSessionRoleApplication"])' "$app/Info.plist"
```

The `.tbd` files are declarations for `ld64.lld`. The result should be an arm64 iOS 17 executable importing `UIApplicationMain` and `UIWindow` from UIKit, `NSUserActivity` and `NSHomeDirectory` from Foundation. It also links CoreFoundation, libobjc and libSystem. The plist selects `ProbeSceneDelegate`. Those checks establish the build only.

Private PC smoke run (lead): `QID=scene080 QEXE="$PWD/$app" tools/qtap build/scene080-boot shot 'tap 720 1600' 'wait 2' shot`. Check `grep -a 'SceneLifecycleProbe:' build/scene080-boot/q.log` and the A→B frames. `tools/qrun` clears a nonempty `QID`'s app home at startup; two such runs cannot test persistence. For the following trial preserve **one private home with an existing `Documents/`**, stage the whole bundle, and retain separate guest logs for the two PIDs.

On PC, the private 080 smoke run delivered `willConnect` (no file),
`sceneWillEnterForeground` and `sceneDidBecomeActive` in that order. A
restoration callback followed with no matching activity. A real tap on A
changed the screen to B at activation state 0 and the checkpoint remained
absent. This verifies launch and foreground input, not Home/backgrounding.
Evidence: `build/080-scene-smoke-q7PEp58X/boot/{guest.log,start-and-tap.png}`.

## One discriminating trial: same guest, two Android interruptions, then cold reopen

Use an authorized private Android presenter session. Correlate the guest log with independent window/Activity state and the callback counts **between real taps**. For example, inspect Android's focused window with `tools/dev.sh root 'dumpsys window windows'` and the presenter's Activity state with `tools/dev.sh root 'dumpsys activity activities'`, filtering on the host. Capture only the presenter state needed for this test. Allow the UI to settle after each transition. If the selected overlay actually stops the Activity, repeat the focus-only leg with one that keeps it resumed. No visible interruption or no verified focus loss is inconclusive.

1. Fresh private home. Require one `processStart`, app launch, `willConnect` (`file-missing`, A), `sceneWillEnterForeground`, `sceneDidBecomeActive`. Tap once: B, `activation=0`. The checkpoint file must still be absent.
2. Open and close a focus-stealing system overlay (e.g. the shade), keeping the Activity **resumed and visible** throughout. The scene may remain active or resign/become active once. Require zero background entries, foreground entries and checkpoint writes, the same PID, and B still on screen. Tap once to bracket the end of this interval: C.
3. Press Android Home. Verify the presenter is stopped and the guest PID still exists. Require `sceneWillResignActive` → `sceneDidEnterBackground` exactly once since the C tap, `file-written`, and exactly the byte `C` in the checkpoint. Return via Recents to the **same instance**. Require `sceneWillEnterForeground` → `sceneDidBecomeActive` once, same PID, no second connect or disk restore; C is still visible. Tap once: A in memory; the saved byte remains `C`.
4. End **only that test guest** while it is foreground, without pressing Home or giving it another background callback. Reopen the same bundle with the same home; capture through the first active screen, before any input. Require a new PID and a new `processStart`, `willConnect` with `file-restored`, page C (not the last in-memory A). A termination callback is optional. Independently record whether the new PID received a matching scene restoration activity and which badge appeared. If UIKit never delivers one, leave framework restoration unverified even if the file passes.

```sh
python3 tests/apps/SceneLifecycleProbe/check_trace.py original-guest.log reopened-guest.log
```

The checker validates the guest side. A positive focus-only result in isolation is not enough: an unwired guest would also emit no background callback. The Home positive control, independently observed Android state, file bytes and visible pages discriminate that failure. For the cold log, capture startup only, without final Home/stop teardown.

## Replay Home/return on the PC

From the integrated repo, with the usual PC runtime staged in `/data/local/tmp/ioswine`:

```sh
make lsk hostpresent scenelifecycleprobe-app
out=$(mktemp -d "$PWD/build/scene-wire.XXXXXXXX")
QID="${out##*/}" QEXE="$PWD/build/tests/apps/SceneLifecycleProbe.app" \
  IOSWINE_LSK="$PWD/build/libsystem_kernel.dylib" \
  tools/qtap "$out" 'visibility started' 'tap 720 1600' 'wait 2' \
    'focus lost' 'wait 1' 'focus gained' 'wait 1' 'tap 720 1600' 'wait 2' \
    'visibility stopped' 'wait 2' 'visibility stopped' 'wait 1' \
    'visibility started' 'wait 2' 'tap 720 1600' 'wait 2' shot
grep -a 'SceneLifecycleProbe:' "$out/q.log"
```

In one PID expect taps B, C, A. Between B and C there is no background save. Between C and A require one resign/background pair, the `file-written` result for C, and one enter-foreground/active pair. Look for `stateRestorationActivityForScene` and `activity-offered` for C during the stop. Record its actual sequence: UIKit has a save hook on the *will-transition* path (`0x1892be2b8`, delegate send `0x18953a868`), so do not manufacture an order relative to `sceneDidEnterBackground:`. The cold-reopen and activity-redelivery checks above are separate.

## 23G90 workspace update

A connected window publishes `sceneID:didUpdateClientSettingsWithDiff:transitionContext:completion:` on the workspace child (send at `0x1a4765a60`). `fakeboard` matches the creation CID and scene identifier before delivering visibility on the same persistent Mach endpoint as create. The initial create already sets `foreground`; a `STARTED` replay changes nothing. Only accepted visibility edges count. Focus stays on the input queue; a disconnect is not a stop. The idle input reader can flush pending edges without presenting another frame.

Both transitions send a one-way Mach `0x10000000` message with no reply port. The XPC root has `bsxpc_CID` (the child's uint64), `bsxpc_CIDr: true`, `bsxpc_SEL: "sceneID:updateWithSettingsDiff:transitionContext:completion:"`, and three positional keys. `"1"` is the original `FBSSceneIdentity` (`i`, `w`, `iw`); `"2"` is `FBSSceneSettingsDiff` with `settingsClass: "UIApplicationSceneSettings"`; `"3"` is `UIApplicationSceneTransitionContext`. No `bsxpc` kind, fourth argument or workspace action is sent. The receiver looks up the identity and queues the diff at `0x1a475fa38` / `0x1a475fa64`.

| Transition | `"2".mainDiff` (`bsx_class: "BSKeyedSettingsDiff"`) |
| --- | --- |
| STOP | `_flagRemovals: ["foreground"]`. `-[FBSSceneSettingsCore setForeground:]` passes nil for NO at `0x1a474200c`. BaseBoard encodes the removed key as an NSString in an XPC array (`0x190704a7c`, `0x190705b98`) and clears the old flag at `0x190707188`. |
| START | `_changes: {bsx_class: "BSMutableKeyedSettings", BSKeys: ["foreground"], flags: [[uint64(0x2a71e1c084937645), true]]}`. |

`+[UIScene _activationStateFromSceneSettings:]` (`0x189165be0`) maps `isForeground == NO` to background for this scene, and `YES` with its existing zero `deactivationReasons` to active. Neither diff changes `occluded`, deactivation reasons, geometry or scene identity. Run `sh tests/host/fakeboard_visibility_test.sh` for the plain and ASan/UBSan [host wire regression](../../host/fakeboard_visibility_test.c). It decodes the Mach messages and exercises focus, duplicates, send retry, two edges in one drain and a stop before scene readiness. Guest callback and restoration evidence comes from the probe replay.
