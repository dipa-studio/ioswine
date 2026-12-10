# Aidoku & Feather classic tab-bar vibrancy private GPU acceptance

Independent private-phone GPU visual acceptance suite for untouched **Aidoku 0.9-4** (`Library`) and **Feather 2.9.0** (`Sources` and `Library`), verifying both their real page content AND classic tab-bar vibrant icons rendered on Adreno 730 Turnip via AHB scanout (`IOSWINE_CA_LAYERS=1 IOSWINE_CA_LAYER_OUTPUT=scanout IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0 FEATUREFLAGS_DISABLED=SwiftUI/Solarium`).

Companion to `tests/apps/ClassicScroll/`; does not modify Yattee's scripts or behavior.

## Lead: native private-phone commands

```sh
t=tests/apps/TabBarVisual
bash "$t/run-gpu-zeus.sh" aidoku            # Aidoku 0.9-4 Library + 5 classic tab icons (zero touches)
bash "$t/run-gpu-zeus.sh" feather sources   # Feather 2.9.0 Sources + 3 classic tab icons (zero touches)
bash "$t/run-gpu-zeus.sh" feather sequence  # Feather 2.9.0 Sources -> tap Library -> Library + 3 classic tab icons
bash "$t/run-gpu-zeus.sh" both              # Separate fresh stages: aidoku, then feather sequence
bash "$t/run-gpu-zeus.sh" both repeat       # Two visually verified round trips per app
```

Override candidate artifacts or render scale cleanly:

```sh
IOSWINE_PROBE_LSK=/path/to/libsystem_kernel.dylib \
IOSWINE_VISUAL_HELPER=/path/to/metal-helper-android \
IOSWINE_VISUAL_LOADER=/path/to/ioswine-loader \
IOSWINE_PROBE_RENDER_SCALE=3 \
bash tests/apps/TabBarVisual/run-gpu-zeus.sh both
```

`IOSWINE_PROBE_RENDER_SCALE` accepts `3` (1080×2400, default) or `4` (1440×3200). `IOSWINE_VISUAL_EVIDENCE` locates the pinned reference captures if outside `$repo/build`.

## Repeated navigation

`aidoku repeat` visits **Library → Browse → Library → Browse → Library**;
`feather repeat` visits **Sources → Library → Sources → Library → Sources**.
Each stays in one guest, on one private display and one scanout generation.
The host verifies the initial screen before the first tap and each destination
before the next. It requires the complete ordered set of released `UITabBarButton`
contacts, a newer matched guest/helper scene logged after release, and new
watermarked viewport pixels showing **both** the selected accent icon and the
destination's content. For example, Aidoku Browse must show its title, globe,
“No Sources” text and guide link; Feather Library must show its own edit button,
title and empty-state controls. A menu highlight above a frozen body fails.

Aidoku repeat mode uses SHA-256-pinned 360×800 Library and Browse landmarks from
`082-aidoku-5tab-zeus-vW6rse1a/frame-{03,05}.png`. These known readbacks are
reference shapes only; the new live evidence still requires private AHB scanout.
The separate glyph silhouettes and their thresholds remain the same. Feather
uses the original Sources/Library references. The earlier five- and three-tab
device scripts ended with a guest-liveness check; their taps alone do not
establish repeated visible returns.

The repeat grant permits exactly four ordered taps. At most four capture attempts
per visit allow a transition to settle; the existing 120 s device deadline still
applies to the entire app run. `00-<home>.json` through `04-<home>.json` and their
PNGs retain each visit separately. The first rejected **visual** candidate at a
visit is retained as `first-mismatch-<step>-<page>.{png,json}`, even if it later
settles. On the first unconfirmed visit the controller stops sending taps;
`failure-<step>-<page>.json`, the raw captures and guest/helper/control/display
logs are left in the printed evidence directory. `both repeat` checks the other
app in a fresh stage even if the first fails, and exits nonzero if either failed.

## Security & isolation invariants

- Runs as shell UID 2000 inside a fresh `0700` stage `/data/local/tmp/ioswine/tabbar-<app>-<16 hex>` with a fresh empty dummy home (`HOME`, `CFFIXED_USER_HOME`, `TMPDIR`, `IPHONE_SHARED_RESOURCES_DIRECTORY`).
- Never installs an APK, launches an Activity, touches display 0, injects Android input, or reads installed user data.
- Verifies pinned SHA-256 hashes of the app executable and `Info.plist` on-device before launching:
  - Aidoku 0.9-4: `Aidoku` `9fb728032741641614d6d775becee8ec0aa5750665ad8437b00b836848b97063`, `Info.plist` `9b229d69d8ec71b7e52a9db40bf37e558f73c58e222d3047a24c502a4e7ed032`
  - Feather 2.9.0: `Feather` `d8de64675df6b8c3088341aeb481d0357796269e32837025f9dd43a75cd3ef4e`, `Info.plist` `9b14ec60e81b090fb96fe609a84681925383306627bf92148814f514590a495a`
- `TabBarDisplay.java` creates an own-content-only non-mirroring 360×808 `VirtualDisplay` backed by its own `ImageReader`, binds both initially hidden `SurfaceControl` layers to its private non-default layer stack before showing them, and encodes `SHA-256(app:run:pid)` in an 8-pixel top gutter outside the 360×800 app viewport. On a capture request it changes only the gutter's sequence stripe. This gets a fresh composition even if a static Library issued its last draw before the request. The receiver checks the sequence and watermark; saved PNGs strip the gutter and record a row-stride-correct RGBA SHA-256 receipt verified on the host.
- `private-host.c` verifies `SO_PEERCRED` (`pid == parent`, `uid == euid`) before accepting a single v1 guest connection. The ordinary sequence permits one fixed Feather Library tap. Only `repeat` grants its four numbered tab actions; callers cannot supply coordinates.

## Independent visual & log oracle

Each confirmed stage requires all of:

1. **Page landmarks** (at 360×800 against pinned 23G90 references `077-aidoku-views/classic-library.png`, `071-yattee/control-native/Feather-sources.png`, `071-yattee/control-native/Feather-library.png`): clean light canvas, top nav controls, bold large title, search bar text, empty-state icon & copy, action pill (Feather), and tab-bar labels (`min Dice >= 0.54`, `mean Dice >= 0.68`).
2. **Classic tab-bar icons** (every tab slot checked independently against its local tab-bar background using a relative-contrast core foreground mask `delta_luma >= max(24, 0.40 * p85)`):
   - Active tab icon: visible, properly sized (`area in [70, 760]`) and centered, strong contrast, app accent chroma (Aidoku red, Feather periwinkle), and silhouette match (`Dice >= 0.78` across `@2x` 1.0× and `@3x` 1.16× UIKit symbol scales).
   - Inactive vibrant tab icons (4 in Aidoku, 2 in Feather): visible and darker than the tab-bar background (rejects CPU snapshot white-on-white!), neutral low chroma (`<= 22`), genuine vibrant gray core luminance (`p15 in [85, 205]`, rejecting crushed-black fakes), clear active-vs-inactive chroma separation (`>= 35`), non-solid fill ratio, proper position, and real 23G90 silhouette match (`Dice >= 0.78` on all 5 Aidoku icons from `combined-Aidoku.png` and Feather `Sources`/`Library` icons).
3. **Hardware GPU & vibrant log receipts**: single private v1 peer, pinned guest app binary, zero CPU snapshots/readback, `Turnip Adreno (TM) 730` Vulkan HAL, current-epoch AHB negotiation (`360*scale x 800*scale`) + IWC1 completion, matched positive textured op20 scanout frame with `pixel_readback=false`, and matching positive guest and helper vibrant draw counts (`g_vib == h_vib > 0` on `[ca-layers] accepted ... vibrant=<n>` and `IWM2 layer ... vibrant=<n>`, rejecting absent, zero, mismatched, or decline-only vibrant logs).

On any mismatch, all `capture-*.png`, `capture-*.meta`, `capture-*.diag.json`, `mismatch-<stage>.png`, `failure-<stage>.json`, and device logs are retained under `Evidence: .../build/tabbar-<app>-<run>`.

## Host checks (software controls, not phone evidence)

```sh
t=tests/apps/TabBarVisual
python3 -B "$t/test_tabbar_visual.py" $HOME/ioswine/build
bash "$t/build-display.sh" "$PWD/build/tabbar-display-check" tabbar-hostcheck
```

The host controls replay both round trips. They also reject the archived Aidoku
`frame-04.png`: Browse is already red and its title is correct, but the page
body is still blank. A late frozen page, a swapped bar alone, changed content
with the old selection, and a scene logged only before release must all stop
the sequence without another tap.
