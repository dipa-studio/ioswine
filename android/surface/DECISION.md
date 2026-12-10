# Decision: NativeActivity APK (a) vs root native binary (b)

**Picked: (a) minimal NativeActivity APK, no Java code of our own.**
Implemented in `src/server/` (`server.c` + `AndroidManifest.xml` +
`CMakeLists.txt` + `package.sh`).

**Update (surface v2, 081):** still an APK, but no longer a NativeActivity.
A standard Activity hosts the guest `SurfaceView` (its `ANativeWindow`
comes from `ANativeWindow_fromSurface`) plus a Java launcher, and
`presenter_jni.c` drives the same `server.c` core. The reasons below for
an app-owned window over a root binary still hold.

## Why (a) wins on Android 16

| Concern | (a) NativeActivity APK | (b) root binary via app_process / libgui |
|---|---|---|
| **Surface ownership** | `ANativeWindow` handed to us by the framework on `APP_CMD_INIT_WINDOW`. Public NDK API, stable since API 9. | `SurfaceComposerClient` / `SurfaceControl` are **private** (`libgui`, `libui`) APIs. Symbols are hidden, the ABI changes between releases, and on Android 16 the classes moved/changed again. You would be linking against a snapshot of AOSP internals and re-doing it per ROM. |
| **SurfaceFlinger permission** | None needed: the window is ours, created by the system for our activity. | Creating a surface from a random uid requires the surface to be parented to a layer you own. A root binary can inject a layer via `SurfaceComposerClient`, but on Android 12+ the `ACCESS_SURFACE_FLINGER` permission and SELinux `surfaceflinger` policies gate it; as uid `shell`/`root` with a permissive domain it can work, but it is one SELinux denial away from a black screen, and there is no public contract. |
| **Input** | `AInputQueue` via the glue: multi-touch, pointer ids, back key, all delivered by the framework with correct dispatch, batching and palm rejection. | No input queue at all. You would have to read `/dev/input/event*` directly as root, re-implement touch-slot tracking (MT protocol A/B), key mapping, and — worst — fight the system for the input stream: the foreground app (launcher or whatever is focused) also gets the touches. You cannot reliably steal input without being the focused window. |
| **Vsync** | `AChoreographer` — public API, gives the real vsync timestamps SurfaceFlinger uses. | No choreographer without a window. You would poll `SurfaceFlinger`'s vsync via private `IDisplayEventConnection` or guess from `CLOCK_MONOTONIC` — jittery pacing, no frame-deadline signal. |
| **Lifecycle** | Activity lifecycle is the contract: `INIT_WINDOW` / `TERM_WINDOW` / `CONFIG_CHANGED` / focus callbacks. Rotation and resize arrive as events we already handle. | A bare process has no lifecycle. Rotation changes the display size under you with no notification; you would poll `dumpsys display` or watch for `SurfaceFlinger` transactions. The surface can also be reclaimed when the display sleeps. |
| **SELinux** | Runs as a normal app in its own domain. No policy changes, works with SELinux enforcing (the target ROM can stay enforcing for this component). | A root binary needs a permissive domain or custom policy to talk to SurfaceFlinger, open `/dev/input/*`, and create sockets. On the zeus the ROM can be set permissive, so this is *possible*, but it couples the presenter to a device-wide security downgrade. |
| **Debuggability** | `logcat --pid=$(pidof org.ioswine.surface)`, normal tombstones, Play-style crash reporting. | A daemon with no app identity: logs go wherever you send them, crashes are silent, and `adb shell ps` shows an anonymous binary. |
| **Startup / integration** | The iOS side (later, the loader) can start the presenter with a plain `am start` / launcher tap; the activity is the visible app, which is also what the user expects to see. | Needs a root daemon started from init, Magisk service, or `adb shell` — an extra moving part with no UI, and the iOS process would have to know how to (re)start it. |

## What (b) would have going for it (honest counterpoints)

- **No APK install / no Activity to launch**: a daemon could start on
  boot and own the screen without user interaction. For a kiosk-style
  setup that is genuinely convenient — but it is convenience, not
  capability, and `am start` from the loader is one shell command.
- **No Java framework overhead**: the NativeActivity still runs inside
  the app process with the full framework around it. In practice the
  overhead is one activity and a window — negligible next to a
  1440×3200 blit.
- **Full-screen without a status bar**: an activity can do this with
  the fullscreen theme (we use `Theme.NoTitleBar.Fullscreen`); a
  SurfaceFlinger layer could also hide the status bar, but the
  activity route already achieves it.

## What (b) would break on Android 16, specifically

1. **Private API drift**: `SurfaceComposerClient::createSurface`
   and `SurfaceControl` internals are not in the NDK. The usual
   route (dlopen `libgui.so`, dlsym the mangled C++ symbols) breaks
   when the symbols change — and they did change in Android 14/15
   (`SurfaceComposerClient` gained transaction batching, `BLAST`
   buffer queues replaced the old path). There is no stable target.
2. **No input**: as above, a non-window process cannot receive
   dispatched touch events. Reading evdev directly races the focused
   app and requires re-implementing the MT slot state machine.
3. **No vsync contract**: `AChoreographer` needs a window/display
   connection owned by the framework. A daemon would use
   `IDisplayEventConnection` (private binder interface) or poll.
4. **SurfaceFlinger access control**: creating layers from an
   arbitrary process is mediated by the `ACCESS_SURFACE_FLINGER`
   signature permission and SELinux; root + permissive SELinux gets
   you past it today, but it is the kind of thing a ROM update
   silently closes, and it leaves the presenter broken with no
   diagnostic except a black screen.
5. **No lifecycle**: display on/off, rotation, and window loss are
   events the framework delivers to activities. A daemon must poll
   for all of them.

## What would make us revisit this

- If the presenter must run **before any activity can be launched**
  (e.g. a boot-time splash owned by the iOS side), (b) becomes the
  only option — but that is not our use case: the iOS app is launched
  by the user, and the presenter activity is its window.
- If the `ANativeWindow_lock` path turns out too slow at 1440×3200
  (measure first — the test client reports FPS and latency), the fix
  is the EGL texture-upload path (`src/server/server_egl.c`,
  experimental), not switching to (b): the bottleneck would be the
  copy, not the window ownership.

## Bottom line

(a) is the only option that uses public, stable APIs for all four
things the presenter needs — a surface, input, vsync, and lifecycle —
and it works with SELinux enforcing. (b) trades all four for a
daemon that is faster to start and harder to keep working. Pick (a).
