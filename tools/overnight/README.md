# Overnight bug hunter (`tools/overnight/`)

Runs the target apps on zeus in a loop overnight and reports bugs, so we find crashes, hangs and
blank screens before users hit them. It produces one deduplicated report per night.

| File | Role |
|---|---|
| `hunt.py` | Host orchestrator (python3 stdlib only). Plans runs, checks phone health, parses logs, symbolicates crashes and writes the report. |
| `zeus-run.sh` | Device runner, adapted from `build/092-rc0/zeus-run.sh`. Starts one app with hostpresent, metal-helper, the ppm relay and trust-broker, replays actions, and copies logs and screenshots out. It always removes its stage dir. |
| `ovn.sh` | Device hygiene helper: `install`, `status`, `kill`, `clean`, `pack`, `drop`, `dropphome`, `teardown`. |
| `flows.json` | Scripted flows for specific apps. |
| `fakephone.py` | `--dry-run` stand-in for `tools/dev.sh`. It replays recorded zeus logs. |
| `idle/<App>/*.png` | Optional reference screenshots of known idle screens. A final screen that matches one is not reported as stuck or as a spinner. |

## Tonight

```sh
python3 tools/overnight/hunt.py \
  --payload-digest "$(cat build/091-release/digest.txt)" \
  --hours 8 --seed "$(date +%Y%m%d)" --out build/overnight/$(date +%Y%m%d)
```

Optional flags:

- `--lsk <local dylib>` pushes and uses a different `libsystem_kernel.dylib`, the same way `zr.sh` does. It is also used for symbols.
- `--metal-helper <local>` pushes and uses a different metal-helper.
- `--apps Telegram,YouTube` limits the run to those apps. The default is all 20.
- `--scenarios cold,monkey,relaunch,flows` selects which scenarios run.
- `--rounds N` caps the number of rounds.
- `--extra-env 'K=V ...'` passes extra environment to the guest.

To rebuild `report.md`, `findings.json` and `runs.json` for an existing night from its saved run directories, without touching the phone:

```sh
python3 tools/overnight/hunt.py --reanalyze build/overnight/<night>
```

The first reanalysis keeps the previous files as `*.orig.*`.

To stop cleanly, run `touch build/overnight/STOP`. The hunter checks for that file before every run, then tears down `.ovn` on the phone and writes the report. Delete the file before the next night. `report.md` and `findings.json` are rewritten after every run, so partial results are always available.

## What it runs

Each round shuffles the apps using the seed. Every app then goes through these scenarios:

1. **cold**: fresh empty home, a 25 s launch, and screenshots at 5, 15, 23, 24 and 25 s.
2. **monkey**: fresh home, after a 12 s settle. It performs 40–80 seeded random actions: taps, vertical and horizontal swipes, left-edge back swipes and 900 ms long-presses. It takes a screenshot every 4–7 actions, then three final screenshots.
3. **relaunch1/relaunch2**: two 20 s launches that share one persistent home (`.ovn/phome/<name>`). The app's logged-in clone is used when it exists; otherwise the home is fresh. These runs contain no input at all. The home is deleted after the pair.
4. **flows**: the entries in `flows.json` for that app.

All coordinates use the 1440x3200 presenter space (guest 1080x2400@3; guest px × 4/3).

### Safety rules (enforced in code, covered by tests)

- Monkey runs only on fresh homes. Logged-in `bundle-*` clones are used only for read-only scripted flows and for relaunches with no input.
- No action types text: no such action exists.
- On clone homes, flows are rejected if they contain any of the following:
  - a tap or swipe in the bottom 12% (y ≥ 2816), where send bars are
  - a long-press
  - a horizontal row swipe (Telegram archive or delete actions). Only vertical scrolls and left-edge back swipes are allowed.
- For account apps (Telegram, Discord, Reddit, Claude, ChatGPT, Gemini, OpenCode, Spotify, Messenger), monkey touches stay in the top 58% of the screen. They never reach keyboards or send bars, and there are no long-presses, so no Paste callout can appear.
- Spotify 9.2.6 and Messenger 590.0.0 have no clones and use fresh homes only.
- `/data/local/tmp/ioswine/home/*` originals are only read (`cp -a` into the stage). Everything the hunter creates lives under `/data/local/tmp/ioswine/.ovn` and `.ovn-*` files, and is removed at the end.
- `ovn.sh kill` only kills processes whose cmdline, cwd, root or `HOME=` points into `.ovn`. The user's own ioswine sessions are never touched.

### Phone hygiene

`ovn.sh status` runs before every run and takes well under 2 s. It used to take 12–17 s, and teardown 97 s, because it forked a `grep` per `/proc` entry. Now a handful of bulk `grep -l` / `ls -l /proc/*/cwd` calls find `.ovn` processes. The hunter acts on the status as follows:

- **Leftovers:** kills leftover `.ovn` processes and removes stale stage dirs.
- **Free space:** if `/data/local/tmp` has less than 2 GB free after cleaning, the hunter stops.
- **Battery:** pauses in 5 min steps while the battery is below 30% and not charging.
- **Temperature:** pauses in 5 min steps while the battery is at or above 42 °C.
- **Pause limit:** stops after 90 min of pausing (`--max-pause-min`).
- **adb hiccups:** every idempotent phone call is retried 3 times with a 5 s, then 10 s backoff. This covers status, pack, drop, pull, push, kill, clean and teardown. If status still fails (for example rc 255), the hunter logs an event and retries every 60 s. It stops only when the device has been unreachable for more than 10 min (`--max-unreachable-min`).

A runner that overruns its time budget is killed together with its process group on the host and its `.ovn` processes on the device.

### Phone access audit

Every phone access goes through `hunt.phone()`, which runs `bash tools/dev.sh push|pull|root ...`. Root commands must match `[A-Za-z0-9_./@:=,&+ -]`, so pipes, quotes, `;` and `$` are rejected. Every call is logged to `<out>/phone-audit.log`. Run parameters and actions travel in a pushed job file, `.ovn-job-<label>.sh`, which `run.sh` sources and deletes.

## Findings

Each run directory, `runs/<NNNN>-<app>-<scenario>/`, contains:

- `guest.log`, `mh.log`, `trustd.log`, `sockets.txt`
- `timeline.txt`, one line per action:
  - uptime and the action
  - `acc`: the count of sparse guest `[ca-layers] accepted` lines
  - `lines`: the guest log line count
  - `alive`: whether the guest process is still running
  - `gf`: the highest guest `accepted frame=N` so far
  - `mhf`: the highest metal-helper `IWM2 layer frame=N` / `[iwm-prof] frame=N` so far
- `maps.txt`: the last live snapshot of the app's `.app/` mappings
- `shots/*.png`
- `job.sh`, `runner.txt` and `analysis.json`

| kind | severity | signature basis |
|---|---|---|
| crash | 10 | `[lsk CRASH]` signal and symbolicated pc, lr and the first 3 frames; the `[lsk TRAP msg]` text is appended |
| uncaught-exception | 10 | exception name and normalised reason |
| trap | 9 | a `[lsk TRAP msg]` with no crash block |
| launch-fail, no-frames, relaunch-regression | 8 | app and cause: dead, crash, blank, or fewer than 2 presented frames |
| hang | 7 | app and scenario: alive, but the per-step frame counter (max of `gf`, `mhf`) did not move for at least 10 s while 4 or more further inputs, at least one a swipe, were delivered. Timelines without `gf`/`mhf` skip this check |
| blank-screen | 6 | app: final screenshot at least 97% one colour, with or without a spinner |
| helper-reinit / helper-pipe | 6 | Vulkan device re-init after the first frame; `Broken pipe` or `Connection reset` |
| spinner | 5 | app and region: one small area (under 3%, at least 3x3 grid cells, so a blinking caret does not count) changes in both of the last two screenshot pairs |
| stuck | 3 | last 3 screenshots identical and identical to the screenshot taken before the 3rd-last input, and no new frame since then (monkey and flows) |
| unimplemented, gap, trust-unsupported, trust-op-error (`op=8 result=5`), trust-service-error, dnssd, ca-decline | 1–3 | key/value of the log line; `[gap]` is parsed generically on its `kind=` and `name=` fields |

Spinner and stuck findings are suppressed when the final screenshot matches a PNG in `idle/<App>/`. To mark a screen as a known idle state, copy a run's screenshot there.

**Frames.** The guest prints `[ca-layers] accepted frame=N` only now and then. Counting those lines was wrong: it produced the false `launch-fail frames=1` and hang findings in validate-1. A run's frame count is the highest frame number in the guest log or in the metal-helper `IWM2 layer frame=N` / `[iwm-prof] frame=N` lines, or the number of `[iwm-prof]` samples, whichever is largest. `tools/zeus-app-smoke.py` reports the same profile.

Findings are deduplicated across the night. Each is ranked by **severity × number of apps × runs where seen**. The report has three parts:

- a "Bugs (severity ≥ 5)" table and a separate telemetry table
- per-finding details: signature, apps, scenarios, a link to the first-seen run, symbolicated frames, a log excerpt and up to 6 screenshots
- a per-app health table: launch OK %, crash and hang counts, median frames per run, median metal-helper `[iwm-prof]` p50 frame time, median time to first frame, maximum sockets and CA declines

`contact-sheet.png` (index in `contact-sheet.txt`) shows the last screenshot of each app. Open it with `loupe`.

### Symbolication

- **DSC** (0x180000000 + 5 GB): `ipsw dyld a2s vendor-local/23G90__iPhone17,3/dyld_shared_cache_arm64e <addr>`, cached in `build/overnight/symcache.json`. `--cache` is never passed. Itanium names are demangled with the NDK `llvm-cxxfilt`.
- **LSK** (base 0x300000000): NDK `llvm-nm --no-dyldinfo` over the local dylib. The hunter uses `--lsk-symbols`, then `--lsk`, then `build/*/payload/libsystem_kernel.dylib`, whichever is found first among those whose `digest.txt` matches `--payload-digest`.
- **App images and embedded frameworks**: the hunter maps each image to its host copy in `vendor-local/apps/*/x/Payload/*.app`. It uses two sources:
  1. `maps.txt`: the loader maps every Mach-O segment from the file, so the executable mapping with the lowest offset is `__TEXT`, and slide = start − `__TEXT` vmaddr. This covers images without TLVs, such as Spotify's `SpotifyShared`, `RiveRuntime` and `MetaSmartGlassesKit`.
  2. `[tlv] <path>: … template 0x…` lines: slide = template − `__thread_data` (or `__thread_bss`), which must be 16 KiB aligned. Telegram 13.5 and 10.0.3 are told apart this way.

  The result is `Image!symbol+off` when a symbol lies within 16 KiB, otherwise `Image+0xoff`. Most App Store binaries are stripped.

  `--no-dyldinfo` is required: walking the exports trie takes more than 5 minutes on 100 MB Swift binaries.

## Dry run and tests

```sh
python3 -B tests/host/overnight_hunt_test.py          # ~25 s, no device
python3 tools/overnight/hunt.py --dry-run --payload-digest <any> \
  --lsk build/092-rc0/lsk-rc1.dylib --rounds 1 --out build/overnight/dryrun
```

`--dry-run` replays recorded logs and screenshots from these directories:

- `build/092-rc0/tg-rc1/`
- `build/092-spinner-diag/`
- `build/092-realworld-repro/` (including `user-logs/`)
- `build/092-tg-chat-crash/`

The tg-chat-crash tails borrow the `[tlv]` anchors of the same Telegram 13.5 build from tg-rc1. Apps with no recording get a synthetic, healthy log with striped screenshots. The fake device is checked for leftovers at the end (`dryrun-device-check.txt`). `build/overnight/dryrun/` holds a sample report.

## Known limits

- Flow coordinates marked `"verified": false` in `flows.json` are estimates. Check those flows' screenshots after the first night and fix the coordinates.
- Hang detection needs frames after input. A screen that truly does not react to scrolls or back swipes looks the same as a frozen main thread. `log_quiet` in the finding says whether the guest log also stopped.
- Screenshots are about 0.1–1 MB each, so a full night uses roughly 1–2 GB on the host.
