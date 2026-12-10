#!/usr/bin/env python3
"""Fast (<60s) automated real-app GPU + click-latency + HTTPS pre-release oracle on zeus.

Runs completely privately via headless `hostpresent` + `metal-helper` + isolated `trustd`
(ZERO GUI impact on the user's phone screen or UID 282 active session!).
Verifies real App Store apps (Aidoku + click-latency + long-press, Telegram 13.5, Gemini,
Spotube 5.1.2, Spotube 6.2.0, AIDA64 + submenu tap) AND live HTTPS (`NetProbe`) BEFORE any
candidate is promoted onto `zeus`, generating one `contact-sheet.png` for Gate 4 review.

`--apps` selects a subset (default: core fast suite; `all` adds Feather, Overcast, OpenCode,
DuckDuckGo). Spotube 6 and the added apps run with an isolated trustd broker wired through
`IOSWINE_TRUST_SOCK`, so GPU and live TLS are exercised together.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import secrets
import statistics
import subprocess
import sys
import tarfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(ROOT / 'tests/apps/MetalDrawableProbe/timing'))
from record import BASE, dev, root_script  # noqa: E402

CORE_APPS = ['netprobe', 'aidoku', 'telegram', 'gemini', 'spotube5', 'spotube6', 'aida64']
ALL_APPS = CORE_APPS + ['feather', 'overcast', 'opencode', 'duckduckgo']
# GPU runs that get an isolated trustd broker wired through IOSWINE_TRUST_SOCK.
TRUST_APPS = {'spotube6', 'feather', 'overcast', 'opencode', 'duckduckgo'}


def ppm_stats(path: Path) -> dict:
    """Compute basic visual stats on a binary P6 PPM (no external deps)."""
    data = path.read_bytes()
    pos = 0
    tokens = []
    while len(tokens) < 4:
        while pos < len(data) and data[pos] in b' \t\r\n':
            pos += 1
        if pos < len(data) and data[pos:pos + 1] == b'#':
            while pos < len(data) and data[pos] != 10:
                pos += 1
            continue
        start = pos
        while pos < len(data) and data[pos] not in b' \t\r\n':
            pos += 1
        tokens.append(data[start:pos].decode('ascii'))
    pos += 1  # single whitespace after maxval
    w, h = int(tokens[1]), int(tokens[2])
    rgb = data[pos:]
    # Sample every 16th pixel for <5ms speed
    step = 16 * 3
    total = 0
    white = 0
    black = 0
    luma_sum = 0.0
    for i in range(0, min(len(rgb), w * h * 3) - 2, step):
        r, g, b = rgb[i], rgb[i + 1], rgb[i + 2]
        total += 1
        if r >= 248 and g >= 248 and b >= 248:
            white += 1
        if r <= 8 and g <= 8 and b <= 8:
            black += 1
        luma_sum += (0.299 * r + 0.587 * g + 0.114 * b) / 255.0
    if total == 0:
        return {'w': w, 'h': h, 'pct_white': 100.0, 'pct_black': 0.0, 'mean_luma': 1.0}
    return {
        'w': w,
        'h': h,
        'pct_white': round(100.0 * white / total, 2),
        'pct_black': round(100.0 * black / total, 2),
        'mean_luma': round(luma_sum / total, 3),
    }


def make_contact_sheet(out_dir: Path, tiles: list[tuple[str, Path, bool, str]]) -> Path | None:
    if not tiles:
        return None
    sheet = out_dir / 'contact-sheet.png'
    cmd = ['magick', 'montage']
    for title, png, passed, detail in tiles:
        badge = 'PASS' if passed else 'FAIL'
        label = f'{badge} {title}\\n{detail}'
        cmd += ['-label', label, str(png)]
    cols = min(len(tiles), 4)
    cmd += [
        '-tile', f'{cols}x',
        '-geometry', '240x534+10+10',
        '-background', '#18181b',
        '-fill', '#f4f4f5',
        '-pointsize', '14',
        str(sheet),
    ]
    subprocess.run(cmd, check=True)
    return sheet


def parse_iwm_profile(helper_log: str) -> dict:
    totals = []
    uploads = []
    submits = []
    for m in re.finditer(
        r'\[iwm-prof\] frame=(\d+) uploads=(\d+) upload_us=(\d+) decode_us=(\d+) acquire_us=(\d+) submit_us=(\d+) total_us=(\d+)',
        helper_log,
    ):
        uploads.append(int(m.group(3)) / 1000.0)
        submits.append(int(m.group(6)) / 1000.0)
        totals.append(int(m.group(7)) / 1000.0)
    if not totals:
        return {'frames': 0}
    s_tot = sorted(totals)
    p95 = s_tot[int((len(s_tot) - 1) * 0.95)]
    return {
        'frames': len(totals),
        'p50_ms': round(statistics.median(totals), 2),
        'p95_ms': round(p95, 2),
        'max_ms': round(max(totals), 2),
        'max_upload_ms': round(max(uploads), 2),
        'p50_submit_ms': round(statistics.median(submits), 2),
    }


def build_remote_runner(stage: str, cand_dir: str, apps: list[str]) -> str:
    """Shell script executed ONCE on zeus to run all real-app smoke checks in ~55s."""
    return f'''#!/system/bin/sh
set -eu
STAGE={stage}
CAND={cand_dir}
APPS="{' '.join(apps)}"
BB=/data/adb/ksu/bin/busybox
TDIR=/data/local/tmp/ioswine/trust-081
cd "$STAGE"
mkdir -p out results

# Reusable clean home maker
mkhome() {{
    h="$1"
    rm -rf "$h"
    mkdir -p "$h/tmp" "$h/Documents" "$h/Library/Preferences" "$h/Library/Caches" \
        "$h/Library/Application Support" "$h/Library/SharedResources"
}}

# --- Isolated trustd broker for an app run dir $1 (app pid $2). Guest must wait for $1/go. ---
trust_prepare() {{
    r="$1"
    mkdir -p "$r/tstate/run" "$r/tstate/tmp" "$r/tstate/protected/trustd" "$r/tstate/preferences" \
        "$r/tstate/db/home/Documents" "$r/tstate/db/home/Library/Preferences" \
        "$r/tstate/db/home/Library/Caches" "$r/tstate/db/home/Library/Application Support" \
        "$r/tstate/db/home/Library/SharedResources"
    chown -R 282:282 "$r/tstate"
    chmod 755 "$STAGE" "$r"
    chmod 700 "$r/tstate"
    d="$r/daemon"
    mkdir -p "$d/private/var" "$d/sysroot" "$d/dsc" "$d/proc/self/fd" "$d/dev" \
        "$d/usr/libexec" "$d/System/Library/Security/Certificates.bundle"
    chmod 755 "$d" "$d/private" "$d/dev" "$d/proc" "$d/proc/self" "$d/usr" "$d/usr/libexec" \
        "$d/System" "$d/System/Library" "$d/System/Library/Security"
    for n in maps smaps; do : > "$d/proc/self/$n"; done
    for dev in null zero random urandom; do : > "$d/dev/$dev"; done
    ln -s private/var "$d/var"; ln -s var/tmp "$d/tmp"
    : > "$d/loader"; : > "$d/tls"; : > "$d/kernel"; : > "$d/usr/libexec/trustd"
    chmod 555 "$d/loader" "$d/usr/libexec/trustd"; chmod 444 "$d/tls" "$d/kernel"
    cp "$CAND/ioswine-loader" "$r/dl"; chmod 555 "$r/dl"
    cp "$CAND/tls_sites.bin" "$r/dt"; chmod 444 "$r/dt"
    cp "$CAND/trustd/daemon.dylib" "$r/dk"; chmod 444 "$r/dk"
}}

# Starts the broker in the background (pid in $tbpid), waits for ready, then releases the guest.
trust_start() {{
    r="$1"; tgpid="$2"; tlog="$3"
    /system/bin/unshare -m /system/bin/sh -c '
        set -eu
        bb=$1; r=$2; d=$2/daemon; cand=$3; tdir=$4; gpid=$5
        "$bb" mount -n --make-rprivate /
        robind() {{ "$bb" mount -n -o bind "$1" "$2" && "$bb" mount -n -o remount,bind,ro,nosuid "$1" "$2"; }}
        "$bb" mount -n -o bind "$r/tstate" "$d/private/var"
        "$bb" mount -n -o remount,bind,rw,nosuid,nodev,noexec "$r/tstate" "$d/private/var"
        for dev in null zero random urandom; do robind "/dev/$dev" "$d/dev/$dev"; done
        robind /data/local/tmp/ioswine/root "$d/sysroot"
        robind /data/local/tmp/ioswine/dsc "$d/dsc"
        robind "$r/dl" "$d/loader"
        robind "$r/dt" "$d/tls"
        robind "$r/dk" "$d/kernel"
        robind "$tdir/usr/libexec/trustd" "$d/usr/libexec/trustd"
        robind "$tdir/System/Library/Security/Certificates.bundle" "$d/System/Library/Security/Certificates.bundle"
        cd "$r"
        exec env -i HOME=/var/db/home CFFIXED_USER_HOME=/var/db/home TMPDIR=/var/tmp/ \
            IOSWINE_DSC=/dsc/dyld_shared_cache_arm64e IOSWINE_LSK=/kernel IOSWINE_TLS=/tls \
            IOSWINE_SYSROOT=/sysroot IOSWINE_IOKIT=1 IOSWINE_TRUST_LAUNCH=declare \
            IOSWINE_TRUST_BRIDGE_SOCK=/var/run/bridge.sock \
            "$cand/android/trust-broker" \
            --app-uid 0 --app-pid "$gpid" --app-sock app.sock \
            --daemon-uid 282 --daemon-sock daemon/var/run/bridge.sock \
            --daemon-root daemon --ready-file ready \
            --spawn-daemon /loader /usr/libexec/trustd
    ' _ "$BB" "$r" "$CAND" "$TDIR" "$tgpid" >"$tlog" 2>&1 &
    tbpid=$!
    i=0; while [ ! -f "$r/ready" ] && [ "$i" -lt 80 ]; do sleep 0.1; i=$((i+1)); done
    : > "$r/go"
}}

# --- 1. Live HTTPS NetProbe via candidate trustd + loader + lsk ---
run_netprobe() {{
    r="$STAGE/np"
    rm -rf "$r"
    mkhome "$r/home"
    mkdir -p "$r/tstate/run" "$r/tstate/tmp" "$r/tstate/protected/trustd" "$r/tstate/preferences" \
        "$r/tstate/db/home/Documents" "$r/tstate/db/home/Library/Preferences" \
        "$r/tstate/db/home/Library/Caches" "$r/tstate/db/home/Library/Application Support" \
        "$r/tstate/db/home/Library/SharedResources"
    chown -R 282:282 "$r/tstate"
    chmod 755 "$STAGE" "$r"
    chmod 700 "$r/tstate"
    d="$r/daemon"
    mkdir -p "$d/private/var" "$d/sysroot" "$d/dsc" "$d/proc/self/fd" "$d/dev" \
        "$d/usr/libexec" "$d/System/Library/Security/Certificates.bundle"
    chmod 755 "$d" "$d/private" "$d/dev" "$d/proc" "$d/proc/self" "$d/usr" "$d/usr/libexec" \
        "$d/System" "$d/System/Library" "$d/System/Library/Security"
    for n in maps smaps; do : > "$d/proc/self/$n"; done
    for dev in null zero random urandom; do : > "$d/dev/$dev"; done
    ln -s private/var "$d/var"; ln -s var/tmp "$d/tmp"
    : > "$d/loader"; : > "$d/tls"; : > "$d/kernel"; : > "$d/usr/libexec/trustd"
    chmod 555 "$d/loader" "$d/usr/libexec/trustd"; chmod 444 "$d/tls" "$d/kernel"
    cp "$CAND/ioswine-loader" "$r/dl"; chmod 555 "$r/dl"
    cp "$CAND/tls_sites.bin" "$r/dt"; chmod 444 "$r/dt"
    cp "$CAND/trustd/daemon.dylib" "$r/dk"; chmod 444 "$r/dk"

    /system/bin/sh -c '
        r=$1; cand=$2
        while [ ! -f "$r/go" ]; do sleep 0.05; done
        exec env HOME="$r/home" CFFIXED_USER_HOME="$r/home" TMPDIR="$r/home/tmp/" \
            IOSWINE_SYSROOT=/data/local/tmp/ioswine/root \
            IOSWINE_DSC=/data/local/tmp/ioswine/dsc/dyld_shared_cache_arm64e \
            IOSWINE_TLS="$cand/tls_sites.bin" \
            IOSWINE_LSK="$cand/libsystem_kernel.dylib" \
            IOSWINE_TRUST_SOCK="$r/app.sock" \
            IOSWINE_NET_FIXTURE_PROBE=urlsession-public \
            IOSWINE_IOKIT=1 PTHREAD_MUTEX_USE_ULOCK=1 \
            "$cand/ioswine-loader" /data/local/tmp/ioswine/trust-081/tests/apps/NetProbe.app/NetProbe
    ' _ "$r" "$CAND" >"$STAGE/results/netprobe.log" 2>&1 &
    gpid=$!

    /system/bin/unshare -m /system/bin/sh -c '
        set -eu
        bb=$1; r=$2; d=$3; cand=$4; tdir=$5; gpid=$6
        "$bb" mount -n --make-rprivate /
        robind() {{ "$bb" mount -n -o bind "$1" "$2" && "$bb" mount -n -o remount,bind,ro,nosuid "$1" "$2"; }}
        "$bb" mount -n -o bind "$r/tstate" "$d/private/var"
        "$bb" mount -n -o remount,bind,rw,nosuid,nodev,noexec "$r/tstate" "$d/private/var"
        for dev in null zero random urandom; do robind "/dev/$dev" "$d/dev/$dev"; done
        robind /data/local/tmp/ioswine/root "$d/sysroot"
        robind /data/local/tmp/ioswine/dsc "$d/dsc"
        robind "$r/dl" "$d/loader"
        robind "$r/dt" "$d/tls"
        robind "$r/dk" "$d/kernel"
        robind "$tdir/usr/libexec/trustd" "$d/usr/libexec/trustd"
        robind "$tdir/System/Library/Security/Certificates.bundle" "$d/System/Library/Security/Certificates.bundle"
        cd "$r"
        exec env -i HOME=/var/db/home CFFIXED_USER_HOME=/var/db/home TMPDIR=/var/tmp/ \
            IOSWINE_DSC=/dsc/dyld_shared_cache_arm64e IOSWINE_LSK=/kernel IOSWINE_TLS=/tls \
            IOSWINE_SYSROOT=/sysroot IOSWINE_IOKIT=1 IOSWINE_TRUST_LAUNCH=declare \
            IOSWINE_TRUST_BRIDGE_SOCK=/var/run/bridge.sock \
            "$cand/android/trust-broker" \
            --app-uid 0 --app-pid "$gpid" --app-sock app.sock \
            --daemon-uid 282 --daemon-sock daemon/var/run/bridge.sock \
            --daemon-root daemon --ready-file ready \
            --spawn-daemon /loader /usr/libexec/trustd
    ' _ "$BB" "$r" "$d" "$CAND" "$TDIR" "$gpid" >"$STAGE/results/netprobe-trustd.log" 2>&1 &
    bpid=$!

    i=0; while [ ! -f "$r/ready" ] && [ "$i" -lt 80 ]; do sleep 0.1; i=$((i+1)); done
    : > "$r/go"
    i=0; while kill -0 "$gpid" 2>/dev/null && [ "$i" -lt 100 ]; do sleep 0.1; i=$((i+1)); done
    rc=0; wait "$gpid" 2>/dev/null || rc=$?
    kill -9 "$bpid" 2>/dev/null || true
    echo "exit=$rc" > "$STAGE/results/netprobe.status"
    rm -rf "$r"
}}

# --- 2. Generic GPU app runner with uncapped PPM capture relay & optional actions ---
# Args: name app_exe boot_wait action_script
run_gpu_app() {{
    name=$1; exe=$2; boot_s=$3; actions=$4; trust=${{5:-0}}
    r="$STAGE/app-$name"
    rm -rf "$r"
    if [ ! -e "$exe" ]; then
        echo "missing exe=$exe" > "$STAGE/results/$name.status"
        return 0
    fi
    mkdir -p "$r/ctrl" "$r/shots" "$r/root/System/Library/Extensions"
    mkhome "$r/home"
    # Merge candidate Metal/GLES plugins with installed sysroot
    for p in /data/local/tmp/ioswine/root/*; do
        bn=${{p##*/}}
        [ "$bn" = System ] || ln -s "$p" "$r/root/$bn"
    done
    mkdir -p "$r/root/System/Library"
    for p in /data/local/tmp/ioswine/root/System/*; do
        bn=${{p##*/}}
        [ "$bn" = Library ] || ln -s "$p" "$r/root/System/$bn"
    done
    for p in /data/local/tmp/ioswine/root/System/Library/*; do
        bn=${{p##*/}}
        [ "$bn" = Extensions ] || ln -s "$p" "$r/root/System/Library/$bn"
    done
    if [ -d "$CAND/System/Library/Extensions/IOSwineMetal.bundle" ]; then
        mkdir -p "$r/root/System/Library/Extensions/IOSwineMetal.bundle"
        cp "$CAND/System/Library/Extensions/IOSwineMetal.bundle/"* "$r/root/System/Library/Extensions/IOSwineMetal.bundle/"
        chmod 555 "$r/root/System/Library/Extensions/IOSwineMetal.bundle/IOSwineMetal"
        chmod 444 "$r/root/System/Library/Extensions/IOSwineMetal.bundle/Info.plist"
    fi
    if [ -d "$CAND/System/Library/Extensions/IOSwineGLEngine.bundle" ]; then
        mkdir -p "$r/root/System/Library/Extensions/IOSwineGLEngine.bundle"
        cp "$CAND/System/Library/Extensions/IOSwineGLEngine.bundle/"* "$r/root/System/Library/Extensions/IOSwineGLEngine.bundle/"
        chmod 555 "$r/root/System/Library/Extensions/IOSwineGLEngine.bundle/IOSwineGLEngine"
        chmod 444 "$r/root/System/Library/Extensions/IOSwineGLEngine.bundle/Info.plist"
    fi

    sock_name="smoke-$name-$$"
    "$STAGE/hostpresent" --dir "$r/ctrl" --socket "$sock_name" >"$STAGE/results/$name-present.log" 2>&1 &
    hppid=$!
    IOSWINE_VULKAN_HAL="$CAND/android/turnip.so" \
    IOSWINE_METAL_PROFILE=1 \
    IOSWINE_VK_PIPELINE_CACHE="$STAGE/vk.cache" \
        "$CAND/android/metal-helper" "$r/real-iwm.sock" >"$STAGE/results/$name-helper.log" 2>&1 &
    mhpid=$!
    "$STAGE/relay" "$r/iwm.sock" "$r/real-iwm.sock" "$r/latest.ppm" >"$STAGE/results/$name-relay.log" 2>&1 &
    rlpid=$!

    i=0
    while [ ! -S "$r/iwm.sock" ] || [ ! -S "$r/real-iwm.sock" ] || [ ! -p "$r/ctrl/hostpresent.ctl" ]; do
        [ "$i" -lt 60 ] || break; i=$((i+1)); sleep 0.05
    done

    tbpid=""
    trust_env=""
    if [ "$trust" = 1 ]; then
        trust_prepare "$r"
        trust_env="IOSWINE_TRUST_SOCK=$r/app.sock"
    else
        : > "$r/go"
    fi
    (while [ ! -f "$r/go" ]; do sleep 0.05; done
    exec env $trust_env \
    HOME="$r/home" CFFIXED_USER_HOME="$r/home" TMPDIR="$r/home/tmp/" \
    IPHONE_SHARED_RESOURCES_DIRECTORY="$r/home/Library/SharedResources" \
    IOSWINE_SYSROOT="$r/root" \
    IOSWINE_DSC=/data/local/tmp/ioswine/dsc/dyld_shared_cache_arm64e \
    IOSWINE_TLS="$CAND/tls_sites.bin" \
    IOSWINE_LSK="$CAND/libsystem_kernel.dylib" \
    IOSWINE_FAKEBOARD=1 IOSWINE_IOKIT=1 IOSWINE_RENDERS_LOCALLY=1 IOSWINE_SWIFT_CACHE=1 \
    IOSWINE_CA_LAYERS=1 IOSWINE_CA_LAYER_OUTPUT=readback IOSWINE_METAL_PLUGIN=1 IOSWINE_METAL_SCANOUT=0 \
    IOSWINE_METAL_HELPER_SOCK="$r/iwm.sock" \
    IOSWINE_SURFACE_SOCKET="$sock_name" \
    IOSWINE_TOUCH=1 IOSWINE_TOUCH_DIRECT=1 IOSWINE_CA_SCENE_TRACE=1 \
    IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0 IOSWINE_NO_ANIM=0 \
    IOSWINE_SCREEN=1080x2400@3 IOSWINE_SNAPSHOT_SCALE=3 \
    FEATUREFLAGS_DISABLED=SwiftUI/Solarium:UIKit/keyboard_oop FEATUREFLAGS_ENABLED=UIKit/UIPreferences \
    PTHREAD_MUTEX_USE_ULOCK=1 \
        "$CAND/ioswine-loader" "$exe" -_UIRemoteKeyboardsEnabled NO) >"$STAGE/results/$name-guest.log" 2>&1 &
    gpid=$!
    if [ "$trust" = 1 ]; then
        trust_start "$r" "$gpid" "$STAGE/results/$name-trustd.log"
    fi

    sleep "$boot_s"
    alive_after_boot=0
    if kill -0 "$gpid" 2>/dev/null; then alive_after_boot=1; fi

    if [ "$alive_after_boot" = 1 ] && [ -n "$actions" ]; then
        printf '%s\n' "$actions" | while IFS= read -r act; do
            [ -n "$act" ] || continue
            case "$act" in
                sleep\\ *) sleep "${{act#sleep }}" ;;
                shot\\ *)
                    tag=${{act#shot }}
                    [ -s "$r/latest.ppm" ] && cp "$r/latest.ppm" "$STAGE/out/$name-$tag.ppm" || true
                    ;;
                *)
                    echo "$act" > "$r/ctrl/hostpresent.ctl" 2>/dev/null || true
                    ;;
            esac
        done
    fi

    alive_end=0
    if kill -0 "$gpid" 2>/dev/null; then
        alive_end=1
        [ -s "$r/latest.ppm" ] && cp "$r/latest.ppm" "$STAGE/out/$name.ppm" || true
        kill -9 "$gpid" 2>/dev/null || true
        rc=0
    else
        rc=0; wait "$gpid" 2>/dev/null || rc=$?
    fi
    sleep 0.2
    kill -TERM "$rlpid" "$mhpid" "$hppid" 2>/dev/null || true
    sleep 0.2
    kill -9 "$rlpid" "$mhpid" "$hppid" 2>/dev/null || true
    [ -z "$tbpid" ] || kill -9 "$tbpid" 2>/dev/null || true
    echo "alive_boot=$alive_after_boot alive_end=$alive_end exit=$rc" > "$STAGE/results/$name.status"
    rm -rf "$r"
}}

want() {{ case " $APPS " in *" $1 "*) return 0 ;; esac; return 1; }}

if want netprobe; then echo "=== NetProbe live HTTPS ==="; run_netprobe; fi

if want aidoku; then
echo "=== Aidoku GPU + tab clicks + search-bar long-press ==="
run_gpu_app aidoku /data/local/tmp/ioswine/Aidoku.app/Aidoku 4 "tap 1008 3040
sleep 1.2
tap 1296 3040
sleep 1.2
tap 720 500
sleep 1.2
swipe 720 500 720 500 800
sleep 1.2
shot after-longpress"
fi

if want telegram; then echo "=== Telegram 13.5 GPU ==="; run_gpu_app telegram /data/local/tmp/ioswine/Telegram.app/Telegram 5 ""; fi
if want gemini; then echo "=== Gemini GPU ==="; run_gpu_app gemini /data/local/tmp/ioswine/Gemini.app/Gemini 5 ""; fi
if want spotube5; then echo "=== Spotube 5.1.2 GPU ==="; run_gpu_app spotube5 /data/local/tmp/ioswine/Spotube5.app/stable 5 ""; fi
if want spotube6; then echo "=== Spotube 6.2.0 GPU + trustd ==="; run_gpu_app spotube6 /data/local/tmp/ioswine/Spotube.app/Spotube 6 "" 1; fi

if want aida64; then
echo "=== AIDA64 GPU + submenu tap ==="
run_gpu_app aida64 /data/local/tmp/ioswine/AIDA64.app/AIDA64 4 "tap 720 750
sleep 1.5
shot submenu"
fi

if want feather; then echo "=== Feather GPU + trustd ==="; run_gpu_app feather /data/local/tmp/ioswine/Feather.app/Feather 5 "" 1; fi
if want overcast; then echo "=== Overcast GPU + trustd ==="; run_gpu_app overcast /data/local/tmp/ioswine/Overcast.app/Overcast 6 "" 1; fi
if want opencode; then echo "=== OpenCode GPU + trustd ==="; run_gpu_app opencode /data/local/tmp/ioswine/OpenCode.app/OpenCode 6 "" 1; fi
if want duckduckgo; then echo "=== DuckDuckGo GPU + trustd ==="; run_gpu_app duckduckgo /data/local/tmp/ioswine/DuckDuckGo.app/DuckDuckGo 6 "" 1; fi

echo "SMOKE_ALL_DONE"
'''


# Tiny freestanding C capture relay (copied from InteractiveUX/run-zeus.py concept:
# forwards IWM packets between guest and metal-helper and dumps the latest readback BGRA
# frame to latest.ppm without capping frame count).
RELAY_C = r'''
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int read_all(int fd, void *buf, size_t n) {
    uint8_t *p = buf;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r == 0) return 0;
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        p += r; n -= (size_t)r;
    }
    return 1;
}
static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; return -1; }
        p += w; n -= (size_t)w;
    }
    return 0;
}
static void save_ppm(const char *path, const uint8_t *bgra, uint32_t w, uint32_t h) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    char hdr[64];
    int hl = snprintf(hdr, sizeof(hdr), "P6\n%u %u\n255\n", w, h);
    size_t npix = (size_t)w * h;
    uint8_t *rgb = malloc(npix * 3);
    if (rgb) {
        for (size_t i = 0; i < npix; ++i) {
            rgb[i * 3 + 0] = bgra[i * 4 + 2];
            rgb[i * 3 + 1] = bgra[i * 4 + 1];
            rgb[i * 3 + 2] = bgra[i * 4 + 0];
        }
        if (write_all(fd, hdr, (size_t)hl) == 0 && write_all(fd, rgb, npix * 3) == 0) {
            close(fd);
            rename(tmp, path);
            free(rgb);
            return;
        }
        free(rgb);
    }
    close(fd);
    unlink(tmp);
}
static int connect_unix(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) { close(fd); return -1; }
    return fd;
}
typedef struct {
    int cfd;
    const char *target_path;
    const char *ppm_path;
} conn_ctx_t;

static void *relay_thread(void *arg) {
    conn_ctx_t *ctx = (conn_ctx_t *)arg;
    int cfd = ctx->cfd;
    const char *target_path = ctx->target_path, *ppm_path = ctx->ppm_path;
    free(ctx);
    int sfd = connect_unix(target_path);
    if (sfd < 0) { close(cfd); return NULL; }
    size_t cap = 4 * 1024 * 1024;
    uint8_t *buf = malloc(cap);
    if (!buf) { close(sfd); close(cfd); return NULL; }
    for (;;) {
        uint32_t req[6];
        int rr = read_all(cfd, req, sizeof(req));
        if (rr <= 0) break;
        uint32_t op = req[2], len = req[3];
        if (len > 64 * 1024 * 1024 || req[4] != 0 || req[5] != 0) break;
        if (len > cap) {
            uint8_t *nb = realloc(buf, len);
            if (!nb) break;
            buf = nb; cap = len;
        }
        if (len && read_all(cfd, buf, len) <= 0) break;
        uint32_t scene_w = 0, scene_h = 0, scene_cnt = 0, scene_out = 1;
        int is_rb = 0;
        if (op == 20u && len >= 20u) {
            memcpy(&scene_w, buf + 0, 4);
            memcpy(&scene_h, buf + 4, 4);
            memcpy(&scene_cnt, buf + 8, 4);
            memcpy(&scene_out, buf + 12, 4);
            if (scene_w >= 1u && scene_w <= 4096u && scene_h >= 1u && scene_h <= 4096u &&
                scene_cnt <= 2048u && scene_out == 0u && len == 20u + scene_cnt * 100u) {
                is_rb = 1;
            }
        }
        if (write_all(sfd, req, sizeof(req)) || (len && write_all(sfd, buf, len))) break;
        uint32_t rep[6];
        if (read_all(sfd, rep, sizeof(rep)) <= 0) break;
        if (rep[0] != req[0] || rep[1] != req[1] || rep[2] != req[2]) break;
        uint32_t rlen = rep[3], rstatus = rep[4];
        if (rlen > 64 * 1024 * 1024) break;
        if (rlen > cap) {
            uint8_t *nb = realloc(buf, rlen);
            if (!nb) break;
            buf = nb; cap = rlen;
        }
        if (rlen && read_all(sfd, buf, rlen) <= 0) break;
        if (is_rb && rstatus == 0u && (size_t)rlen == (size_t)scene_w * scene_h * 4u) {
            save_ppm(ppm_path, buf, scene_w, scene_h);
        }
        if (write_all(cfd, rep, sizeof(rep)) || (rlen && write_all(cfd, buf, rlen))) break;
    }
    free(buf);
    close(sfd); close(cfd);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    const char *listen_path = argv[1], *target_path = argv[2], *ppm_path = argv[3];
    unlink(listen_path);
    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0) return 1;
    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", listen_path);
    if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(lfd, 16) < 0) return 1;
    for (;;) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) { if (errno == EINTR) continue; break; }
        conn_ctx_t *ctx = malloc(sizeof(*ctx));
        if (!ctx) { close(cfd); continue; }
        ctx->cfd = cfd; ctx->target_path = target_path; ctx->ppm_path = ppm_path;
        pthread_t th;
        if (pthread_create(&th, NULL, relay_thread, ctx) == 0) pthread_detach(th);
        else { free(ctx); close(cfd); }
    }
    return 0;
}
'''


def ensure_relay_binary(out_bin: Path) -> Path:
    if out_bin.exists():
        return out_bin
    ndk = os.environ.get('ANDROID_NDK_HOME')
    if not ndk:
        raise SystemExit('Set ANDROID_NDK_HOME to build the Android capture relay.')
    ndk_cc = Path(ndk) / 'toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang'
    src = out_bin.with_suffix('.c')
    src.write_text(RELAY_C)
    subprocess.run([str(ndk_cc), '-O2', '-Wall', '-Wextra', str(src), '-o', str(out_bin)], check=True)
    return out_bin


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--candidate-dir', required=True,
                    help='Remote candidate dir on zeus (e.g. /data/local/tmp/ioswine/classic-gpu/<sha>)')
    ap.add_argument('--label', default='smoke')
    ap.add_argument('--hostpresent', type=Path, default=ROOT / 'build/081-zeus-picker-bn8soDYU/hostpresent')
    ap.add_argument('--open-loupe', action='store_true', help='Open contact-sheet.png in loupe')
    ap.add_argument('--apps', default=','.join(CORE_APPS),
                    help=f"Comma-separated subset of {','.join(ALL_APPS)} or 'all' (default: core fast suite)")
    args = ap.parse_args()
    apps = ALL_APPS if args.apps.strip() == 'all' else [a.strip() for a in args.apps.split(',') if a.strip()]
    unknown = [a for a in apps if a not in ALL_APPS]
    if unknown:
        ap.error(f'unknown apps: {unknown}')

    dev('verify-device')

    run_id = f'{args.label}-{secrets.token_hex(4)}'
    out = ROOT / 'build' / 'zeus-smoke' / run_id
    out.mkdir(parents=True, exist_ok=True)
    relay_bin = ensure_relay_binary(ROOT / 'build' / 'zeus-smoke' / 'iwm-ppm-relay-android')

    stage = f'{BASE}/smoke-{secrets.token_hex(4)}'
    script_path = out / 'run.sh'
    script_path.write_text(build_remote_runner(stage, args.candidate_dir, apps))

    run_budget = max(110, 20 + 15 * len(apps))
    t0 = time.monotonic()
    root_script(f'su 2000 mkdir -m 700 {stage}')
    try:
        dev('push', str(args.hostpresent), f'{stage[len(BASE)+1:]}/hostpresent', timeout=30)
        dev('push', str(relay_bin), f'{stage[len(BASE)+1:]}/relay', timeout=30)
        dev('push', str(script_path), f'{stage[len(BASE)+1:]}/run.sh', timeout=30)
        receipt = root_script(
            f'chown 0:0 {stage} {stage}/hostpresent {stage}/relay {stage}/run.sh && chmod 555 {stage}/hostpresent {stage}/relay {stage}/run.sh && exec timeout -k 5 {run_budget} /system/bin/sh {stage}/run.sh',
            timeout=run_budget + 10,
        )
        (out / 'runner.log').write_text(receipt)
        # Stage a single archive readable by the adb shell, then use the
        # same verified USB or network transport as every other operation.
        tar_local = out / 'results.tar'
        root_script(f'cd {stage}\ntar -czf results.tar.gz results out\nchgrp 2000 . results.tar.gz\nchmod 710 .\nchmod 440 results.tar.gz', timeout=300)
        dev('pull', f'{stage}/results.tar.gz', str(tar_local), timeout=300)
        with tarfile.open(tar_local, 'r:gz') as tf:
            tf.extractall(out, filter='data')
        tar_local.unlink(missing_ok=True)
    finally:
        root_script(f'rm -rf {stage}')

    elapsed = round(time.monotonic() - t0, 1)
    results_dir = out / 'results'
    shots_dir = out / 'out'
    report: dict = {'run_id': run_id, 'elapsed_s': elapsed, 'checks': {}}
    tiles: list[tuple[str, Path, bool, str]] = []
    all_passed = True

    # 1. NetProbe live HTTPS
    np_log = (results_dir / 'netprobe.log').read_text(errors='replace') if (results_dir / 'netprobe.log').exists() else ''
    np_ok = 'http status=200' in np_log and 'public HTTPS body OK' in np_log
    if 'netprobe' in apps:
        report['checks']['netprobe_https'] = {'passed': np_ok, 'snippet': np_log.splitlines()[-3:] if np_log else []}
        if not np_ok:
            all_passed = False

    # 2..7. GPU real-app checks
    specs = [
        ('aidoku', True, True, 'aidoku-after-longpress.ppm', 'Aidoku (tabs+longpress)'),
        ('telegram', True, True, 'telegram.ppm', 'Telegram 13.5'),
        ('gemini', False, True, 'gemini.ppm', 'Gemini'),
        ('spotube5', False, False, 'spotube5.ppm', 'Spotube 5.1.2'),
        ('spotube6', False, True, 'spotube6.ppm', 'Spotube 6.2.0'),
        ('aida64', True, True, 'aida64-submenu.ppm', 'AIDA64 (submenu)'),
        ('feather', True, True, 'feather.ppm', 'Feather (trustd)'),
        ('overcast', False, True, 'overcast.ppm', 'Overcast (trustd)'),
        ('opencode', False, True, 'opencode.ppm', 'OpenCode (trustd)'),
        ('duckduckgo', False, True, 'duckduckgo.ppm', 'DuckDuckGo (trustd)'),
    ]
    specs = [sp for sp in specs if sp[0] in apps]

    for key, req_zero_declines, req_nonwhite, shot_name, title in specs:
        glog = (results_dir / f'{key}-guest.log').read_text(errors='replace') if (results_dir / f'{key}-guest.log').exists() else ''
        hlog = (results_dir / f'{key}-helper.log').read_text(errors='replace') if (results_dir / f'{key}-helper.log').exists() else ''
        st = (results_dir / f'{key}.status').read_text(errors='replace').strip() if (results_dir / f'{key}.status').exists() else ''
        tlog = (results_dir / f'{key}-trustd.log').read_text(errors='replace') if (results_dir / f'{key}-trustd.log').exists() else ''

        accepted = len(re.findall(r'\[ca-layers\] accepted ', glog))
        declines = [
            d for d in re.findall(r'\[ca-layers\] declined reason=([^\s]+)', glog)
            if d != 'no-complete-visible-windows'
        ]
        crashed = '[lsk CRASH]' in glog or 'FATAL:' in glog or 'alive_end=0' in st
        mslc_errs = len(re.findall(r'mslc:', glog))
        prof = parse_iwm_profile(hlog)

        shot_path = shots_dir / shot_name
        if not shot_path.exists():
            shot_path = shots_dir / f'{key}.ppm'
        vstats = ppm_stats(shot_path) if shot_path.exists() else None
        png_path = None
        if shot_path.exists():
            png_path = out / f'{key}.png'
            subprocess.run(['magick', str(shot_path), str(png_path)], check=True)

        reasons = []
        if st.startswith('missing'):
            reasons.append('app-not-installed')
        if key in TRUST_APPS and not tlog:
            reasons.append('trustd-not-started')
        if crashed:
            reasons.append(f'crashed({st})')
        if accepted < 1 and key != 'spotube5':
            reasons.append('no-gpu-frame')
        if req_zero_declines and declines:
            reasons.append(f'declines={sorted(set(declines))}')
        if key == 'spotube6' and mslc_errs > 0:
            reasons.append(f'mslc_errs={mslc_errs}')
        if key == 'spotube5' and 'not found (ordinal' in glog:
            reasons.append('missing-reexport-symbol')
        if req_nonwhite and vstats and vstats['pct_white'] >= 99.0:
            reasons.append(f"white({vstats['pct_white']}%)")

        passed = len(reasons) == 0
        if not passed:
            all_passed = False

        report['checks'][key] = {
            'passed': passed,
            'status': st,
            'accepted_frames': accepted,
            'declines': sorted(set(declines)),
            'mslc_errors': mslc_errs,
            'profile': prof,
            'visual': vstats,
            'failures': reasons,
        }
        if png_path:
            p_str = f"f={accepted} dec={len(declines)}"
            if prof.get('frames'):
                p_str += f" p50={prof['p50_ms']}ms"
            if reasons:
                p_str += f" {reasons[0][:26]}"
            tiles.append((title, png_path, passed, p_str))

    sheet = make_contact_sheet(out, tiles)
    report['passed'] = all_passed
    report['contact_sheet'] = str(sheet) if sheet else None
    (out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))

    if args.open_loupe and sheet and sheet.exists():
        subprocess.Popen(['loupe', str(sheet)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return 0 if all_passed else 1


if __name__ == '__main__':
    raise SystemExit(main())
