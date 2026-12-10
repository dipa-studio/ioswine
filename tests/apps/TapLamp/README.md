# TapLamp

`make taplamp-app` builds `build/tests/apps/TapLamp.app` with bundle ID
`org.ioswine.fixture.taplamp`. Pass the whole `.app` to the loader (or stage it
intact and pass `TapLamp.app/TapLamp`). The hand-written declarations and `.tbd`
files are link-time inputs; the app uses UIKit from the runtime's shared cache.

On the PC, run `QID=6808 QEXE="$PWD/build/tests/apps/TapLamp.app" tools/qtap build/taplamp-run shot 'tap 720 1600' 'wait 8' shot 'tap 720 1600' 'wait 8' shot`.

## Runtime acceptance

1. Launch a fresh instance and capture the first app screen. Expect a blue
   background with **Lamp OFF - tap to turn on** centered in white.
2. Tap the center of the displayed app once (e.g. `tap 720 1600` on a 1440×3200
   surface). After release, capture the screen. Expect yellow with **Lamp ON -
   tap to turn off** in black, and one `TapLamp: touchUpInside -> ON` log line.
3. Tap the same spot again. The blue OFF screen should return, with one
   `TapLamp: touchUpInside -> OFF` line.

For a pixel check, sample a patch a quarter of the way across and down the app
content, away from the text and system bars. It should go from blue (B > R and
B > G by at least 100 on an 8-bit RGB scale) to yellow (R and G > B by at least
100), then back to blue. `TapLamp: scene connected (OFF)` indicates window setup;
only a captured app frame demonstrates rendering. The button action runs on
UIKit's `UIControlEventTouchUpInside`; the app has no timer or synthetic taps.
