# `tools/logmine.py`

Log-mining bug hunter for ioswine launcher, overnight, smoke, and UX logs.

## What it does

1. **Discovers runs** across `build/092-live/all/*.log`, `build/overnight/*/runs/*`, `build/zeus-smoke/*/results/*`, and `build/ux085-*` (or any explicit files/directories passed on the CLI).
2. **Extracts run outcomes**: exit code, crash state (`exit` 133/139/1/127, `[lsk CRASH]`, uncaught exceptions, `analysis.json`, `.status`), presented frame count (GPU scanout + CPU snapshot), median FPS (`[ca-prof-sum]` and same-generation `IWC1 complete` `latch_ns` deltas), short runs (`exit=143` with `duration <= 15s` = user gave up), CA declines, and Turnip HAL mid-run re-inits.
3. **Normalizes lines** into templates: strips timestamps, `App[pid:tid]` prefixes, UUIDs, hex addresses, random socket temp dirs, URLs, IPs, hostnames, dimensions, and measurements while **shielding** high-signal diagnostic tokens (`Error Domain=... Code=...`, `ioctl.0x...`, `fcntl.N`, `sysctl.mib.*`, `flavor:N`, `api slot N`, small `errno`/`rc`/`status`/`code` values, `[lsk CRASH]` `sig`/`pc`).
4. **Scores and ranks clusters** by lexical severity, smoothed outcome lift (crash, zero frames, low FPS, short run, hang), loop/retry-storm intensity (`max_in_run` & consecutive repeats), per-app/corpus IDF rarity, and within-scope build recency novelty (telemetry-scoped for `[gap]` and `[ca-prof]` so newly-enabled telemetry does not distort novelty).

## Usage

```bash
# Scan all four corpora under the repo root
python3 tools/logmine.py --root "$PWD" --top 35

# Filter to live phone runs only and export structured JSON
python3 tools/logmine.py --root "$PWD" --corpus 092-live --json /tmp/opencode/logmine.json

# Filter to one app
python3 tools/logmine.py --root "$PWD" --app duckduckgo --top 25

# Scan explicit recent log files (e.g. latest build only)
python3 tools/logmine.py --root "$PWD" build/092-live/all/run-17968*.log

# Run unit tests
python3 -m unittest tools/test_logmine.py
```
