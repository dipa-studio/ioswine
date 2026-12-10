"""Private zeus runner for Ookla SpeedTest 7.1.3 (lead-only: drives tools/dev.sh via record.py).

usage: [RENDER=gpu|cpu] [TRUST=1|0] [ATT=denied|authorized|restricted|prompt]
       python3 tests/apps/SpeedTest/replay.py offline|live [tap:X,Y|wait:S|shot ...]

RENDER=gpu (default) Metal helper + CA layer readback; `shot` copies the newest frame-*.ppm.
RENDER=cpu  no Metal helper/relay; native UIKit snapshots (IOSWINE_SNAPSHOT=1, CA layers off)
            and `shot` asks hostpresent to write shots/step-NN.png directly.
ATT         IOSWINE_ATT_DEFAULT for the guest (default denied; prompt = show the real alert).

offline  uid 2000 in an empty network namespace (unshare -n), as third-party.py.
         First screen / onboarding diagnosis only.
live     private mount namespace. GPU helper, hostpresent and relay run as uid 2000
         (busybox setuidgid). The guest is started by the trust broker:
         `ioswine-trust-broker-android exec-app 2000 ROOT /loader ...`
         (setgroups AID_INET 3003, NO_NEW_PRIVS, no capabilities, guest seccomp filter,
         chroot), exactly the proven LIVE_APP path of tools/trust-broker/run-zeus-lsk.sh.
         The broker is the freshly built build/ioswine-trust-broker-android (IOSWINE_BROKER),
         copied to a root-owned file and sha-checked before use (auto-respawns trustd).
         With TRUST=1 (default) the broker also spawns the isolated uid-282 trustd
         from the trust-081 stage and the guest gets IOSWINE_TRUST_SOCK=/client.sock.
Both modes: readback-only presentation (IOSWINE_CA_LAYER_OUTPUT=readback, private
hostpresent socket), fresh HOME, nothing on the phone's display.
Taps are presenter pixels (1440x3200 for IOSWINE_SCREEN=1080x2400@3).
"""
import hashlib, os, re, secrets, shlex, subprocess, sys, tarfile
from pathlib import Path

repo = Path.cwd()
sys.path.insert(0, str(repo / 'tests/apps/MetalDrawableProbe/timing'))
try:
    from record import BASE, dev, root_script  # noqa: E402
except ImportError:  # host unit tests without the timing helpers
    BASE, dev, root_script = '/data/local/tmp/ioswine', None, None

APP = repo / 'vendor-local/apps/com.ookla.speedtest-7.1.3/x/Payload/SpeedTest.app'
candidate = Path(os.environ.get('IOSWINE_DIAG_PAYLOAD', repo / 'build/classic-gpu-dCed5vQO/payload')).resolve()
relay = Path(os.environ.get('IOSWINE_RELAY', repo / 'build/083-aidoku-kb-perfect-zeus-FEqRlptF/relay'))
presenter = Path(os.environ.get('IOSWINE_HOSTPRESENT', repo / 'build/081-zeus-picker-bn8soDYU/hostpresent'))
broker = Path(os.environ.get('IOSWINE_BROKER', repo / 'build/ioswine-trust-broker-android'))
TRUST_STAGE = os.environ.get('IOSWINE_TRUST_STAGE', BASE + '/trust-081')  # protected stage with broker, trustd, daemon.dylib, Certificates.bundle
bundle = 'System/Library/Extensions/IOSwineMetal.bundle'

# Placeholders until the first frames show the real onboarding geometry.
DEFAULT_LIVE = ['wait:12', 'shot', 'tap:720,2900', 'wait:4', 'shot', 'tap:720,2900', 'wait:4', 'shot',
                'tap:720,1950', 'wait:4', 'shot', 'tap:720,1600', 'wait:3', 'shot',
                'wait:8', 'shot', 'wait:10', 'shot', 'wait:10', 'shot', 'wait:15', 'shot']
DEFAULT_OFFLINE = ['wait:12', 'shot', 'tap:720,2900', 'wait:5', 'shot', 'wait:10', 'shot']


def sha(p):
    with p.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


RENDERS = ('gpu', 'cpu')
ATTS = ('denied', 'authorized', 'restricted', 'prompt')
SAFE = re.compile(r'[A-Za-z0-9_./:@=+,-]+')


def render_env(render, att):
    """Static guest.env lines that depend on the render mode (no paths)."""
    if render not in RENDERS: raise ValueError(f'bad RENDER {render!r}')
    if att not in ATTS: raise ValueError(f'bad ATT {att!r}')
    common = ['IOSWINE_FAKEBOARD=1', 'IOSWINE_IOKIT=1', 'IOSWINE_RENDERS_LOCALLY=1', 'IOSWINE_SWIFT_CACHE=1',
              'PTHREAD_MUTEX_USE_ULOCK=1', 'IOSWINE_CARENDER=0', 'IOSWINE_LIQUID_GLASS=0',
              'IOSWINE_SCREEN=1080x2400@3', 'IOSWINE_TOUCH=1', 'IOSWINE_TOUCH_DIRECT=1',
              'FEATUREFLAGS_DISABLED=SwiftUI/Solarium:UIKit/keyboard_oop', 'FEATUREFLAGS_ENABLED=UIKit/UIPreferences',
              'IOSWINE_KEYBOARD_LOCAL_TOUCH=1', 'JavaScriptCoreUseJIT=0', 'JSC_useJIT=0', 'GIGACAGE_ENABLED=0',
              f'IOSWINE_ATT_DEFAULT={att}']
    if render == 'gpu':
        mode = ['IOSWINE_CA_LAYERS=1', 'IOSWINE_CA_LAYER_OUTPUT=readback', 'IOSWINE_METAL_PLUGIN=1',
                'IOSWINE_METAL_SCANOUT=0', 'IOSWINE_SNAPSHOT=0', 'IOSWINE_SNAPSHOT_SCALE=3']
    else:
        mode = ['IOSWINE_CA_LAYERS=0', 'IOSWINE_SNAPSHOT=1', 'IOSWINE_SNAPSHOT_MS=100', 'IOSWINE_SNAPSHOT_SCALE=2']
    lines = common + mode
    assert all(SAFE.fullmatch(l) and l.count('=') >= 1 for l in lines)
    return lines


def parse(actions):
    out = []
    for a in actions:
        if m := re.fullmatch(r'tap:(\d{1,4}),(\d{1,4})', a): out.append(f'tap {m[1]} {m[2]}')
        elif m := re.fullmatch(r'wait:(\d{1,3})', a): out.append(f'wait {m[1]}')
        elif a == 'shot': out.append('shot')
        else: sys.exit(f'bad action {a!r}')
    return out


# Runs as uid 2000 in both modes. $3 is the guest root prefix: '' offline, /stage in the
# live chroot (where $stage is bound at /stage and $base/root at /baseroot).
PREP = r'''set -eu
umask 077; stage=$1; base=/data/local/tmp/ioswine; g=$2
test "$(id -u)" = 2000
cd -P "$stage"; test "$(stat -c %u:%a .)" = 2000:700
tar -xzf inputs.tgz; sha256sum -c SHA256SUMS >/dev/null
mkdir -p control shots home/tmp home/Documents home/Library/Preferences home/Library/Caches 'home/Library/Application Support' home/Library/SharedResources root/System/Library/Extensions
if [ -n "$g" ]; then target=/baseroot; else target=$base/root; fi
for path in '' /System /System/Library /System/Library/Extensions; do
    for e in "$base/root$path"/*; do
        [ -e "$e" ] || continue; leaf=${e##*/}
        case "$path/$leaf" in /System|/System/Library|/System/Library/Extensions|/System/Library/Extensions/IOSwineMetal.bundle) continue;; esac
        ln -s "$target$path/$leaf" "root$path/$leaf"
    done
done
[ ! -d IOSwineMetal.bundle ] || cp -a IOSwineMetal.bundle root/System/Library/Extensions/
G=${g:-$PWD}
{
echo "HOME=$G/home"; echo "TMPDIR=$G/home/tmp/"; echo "CFFIXED_USER_HOME=$G/home"; echo "IPHONE_SHARED_RESOURCES_DIRECTORY=$G/home/Library/SharedResources"
echo "IOSWINE_SYSROOT=$G/root"; echo "IOSWINE_LSK=$G/kernel"; echo "IOSWINE_METAL_HELPER_SOCK=$G/client.sock"
if [ -n "$g" ]; then echo IOSWINE_DSC=/dsc/dyld_shared_cache_arm64e; echo IOSWINE_TLS=/tls; echo IOSWINE_VULKAN_HAL=/turnip.so; echo IOSWINE_DNSSD_UDS=1
else echo "IOSWINE_DSC=$base/dsc/dyld_shared_cache_arm64e"; echo "IOSWINE_TLS=$base/tls_sites.bin"; echo "IOSWINE_VULKAN_HAL=$base/turnip-ad07xx-080.so"; echo IOSWINE_NO_DNSSD=1; fi
echo "IOSWINE_SURFACE_SOCKET=${stage##*/}"
cat <<'ENV'
@RENDER_ENV@
ENV
} > guest.env
'''

# Background services + action loop; sourced by both modes. $launch starts the guest.
DRIVE = r'''
render=@RENDER@
: "${base:=/data/local/tmp/ioswine}"
waitsock() { n=0; until [ -p control/hostpresent.ctl ] && { [ "$render" = cpu ] || { [ -S client.sock ] && [ -S gpu.sock ]; }; }; do n=$((n+1)); [ "$n" -lt 250 ] || exit 78; sleep .05; done; }
hp= cp= gp= proxy= bp=
cleanup_extra() { :; }
finish() { for p in "$gp" "$bp" "$proxy" "$cp" "$hp"; do [ -z "$p" ] || kill "$p" 2>/dev/null || :; done; for p in "$gp" "$bp" "$proxy" "$cp" "$hp"; do [ -z "$p" ] || wait "$p" 2>/dev/null || :; done; cleanup_extra; : > stopped; }
trap finish EXIT; trap 'exit 1' INT TERM HUP
if [ "$render" = gpu ]; then /system/bin/env IOSWINE_VULKAN_HAL="$base/turnip-ad07xx-080.so" $as2000 ./helper "$PWD/gpu.sock" >helper.log 2>&1 & hp=$!; fi
$as2000 ./hostpresent --dir "$PWD/control" --socket "${PWD##*/}" >control.log 2>&1 & cp=$!
launch >guest.log 2>&1 & gp=$!
if [ "$render" = gpu ]; then $as2000 ./relay "$PWD/client.sock" "$PWD/gpu.sock" "$gp" "$hp" >relay.log 2>&1 & proxy=$!; fi
echo "guest_pid=$gp netns=$(readlink /proc/self/ns/net)"
k=0
while read -r op a b; do
    kill -0 "$gp" 2>/dev/null || break
    case $op in
        wait) sleep "$a";;
        tap) echo "tap $a $b" >>action.log; timeout 2 sh -c 'echo "tap $1 $2" >control/hostpresent.ctl' sh "$a" "$b" || :;;
        shot) k=$((k+1)); n=$(printf %02d "$k")
            if [ "$render" = cpu ]; then
                f=$PWD/shots/step-$n.png; timeout 2 sh -c 'echo "shot $1" >control/hostpresent.ctl' sh "$f" || f=
                i=0; while [ -n "$f" ] && [ ! -s "$f" ] && [ "$i" -lt 40 ]; do sleep .05; i=$((i+1)); done
            else
                f=$(ls -1t frame-*.ppm 2>/dev/null | head -1) || f=; [ -z "$f" ] || cp "$f" "shots/step-$n.ppm"
            fi
            echo "shot $k ${f:-none}" >>action.log;;
        *) echo "bad op $op" >&2; exit 65;;
    esac
done < actions.txt
if kill -0 "$gp" 2>/dev/null; then echo guest_alive_at_stop; else rc=0; wait "$gp" || rc=$?; gp=; echo "guest_exit=$rc"; fi
tr -d '\000' < guest.log | grep -aE '\[lsk CRASH\]|Terminating app|Fatal error|unimplemented|nw_connection|connectx|trust-bridge' | sort | uniq -c | sort -rn | head -40 > net-summary.log || :
'''

OFFLINE = r'''set -eu
stage=$1; cd -P "$stage"
as2000=
launch() { waitsock; set -a; . ./guest.env; set +a; exec ./loader "$PWD/SpeedTest.app/SpeedTest" -_UIRemoteKeyboardsEnabled NO; }
''' + DRIVE

LIVE = r'''set -eu
stage=$1; trust=$2; base=/data/local/tmp/ioswine; ts=$3
BB=/data/adb/ksu/bin/busybox
test "$(id -u)" = 0
case $trust in 0|1) ;; *) exit 64;; esac
bin=$(mktemp "$base/trustd-state/broker.XXXXXXXX")
cat "$stage/broker" > "$bin"; chmod 0500 "$bin"
test "$(sha256sum "$bin" | cut -d' ' -f1)" = @BROKER_SHA@ || { rm -f "$bin"; exit 66; }
current=$(readlink /proc/self/ns/mnt); test "$current" != "$4"
mnt() { "$BB" mount -n "$@"; }
mnt --make-rprivate /
robind() { mnt -o bind "$1" "$2"; mnt -o remount,bind,ro,nosuid "$1" "$2"; }
fbind() { : > "$2"; robind "$1" "$2"; }
cd -P "$stage"
"$bin" check-guest-uids
R=$stage/approot
mkdir -m 755 "$R"; cd "$R"
mkdir -p stage baseroot dsc proc/self/fd dev system vendor apex linkerconfig
mkdir -p var/run; chmod 0700 var/run; chown 2000:2000 var/run
for n in maps smaps; do : > proc/self/$n; done
mnt -o bind "$stage" stage          # writable: HOME, frames, sockets
robind "$base/root" baseroot; robind "$base/dsc" dsc
fbind "$base/tls_sites.bin" tls; fbind "$base/turnip-ad07xx-080.so" turnip.so; fbind "$stage/loader" loader
for d in system vendor apex linkerconfig; do [ -d /$d ] && robind /$d $d || :; done
for d in null zero random urandom; do fbind /dev/$d dev/$d; done
mkdir -p dev/socket
fbind /dev/socket/dnsproxyd dev/socket/dnsproxyd
chmod 0555 dev/socket dev
ln -s system/etc etc
if [ "$trust" = 1 ]; then
    D=$(mktemp -d "$base/trust-081/runs/st.XXXXXXXX")
    st=$(mktemp -d "$base/trustd-state/case.XXXXXXXX")
    mkdir -p "$D/private/var" "$D/sysroot" "$D/dsc" "$D/proc/self/fd" "$D/dev" "$D/usr/libexec" "$D/System/Library/Security/Certificates.bundle"
    for n in maps smaps; do : > "$D/proc/self/$n"; done
    for d in null zero random urandom; do fbind /dev/$d "$D/dev/$d"; done
    ln -s private/var "$D/var"; ln -s var/tmp "$D/tmp"
    mkdir -p "$st/run" "$st/tmp" "$st/protected/trustd" "$st/preferences" "$st/db/home"; chown -R 282:282 "$st"
    mnt -o bind "$st" "$D/private/var"
    robind "$base/root" "$D/sysroot"; robind "$base/dsc" "$D/dsc"
    robind "$ts/System/Library/Security/Certificates.bundle" "$D/System/Library/Security/Certificates.bundle"
    fbind "$ts/usr/libexec/trustd" "$D/usr/libexec/trustd"; fbind "$ts/daemon.dylib" "$D/kernel"
    fbind "$ts/ioswine-loader" "$D/loader"; fbind "$base/tls_sites.bin" "$D/tls"
    chmod 0555 "$D/System/Library/Security" "$D/System/Library" "$D/System" "$D/usr/libexec" "$D/usr"
    chmod 0555 "$D/private" "$D/dev" "$D/proc/self" "$D/proc" "$D"
fi
chmod 0555 "$R/proc/self" "$R/proc"; cd "$stage"
as2000="$BB setuidgid 2000:2000"
launch() {
    waitsock; while [ ! -f start ]; do sleep .05; done
    set -a; . ./guest.env; set +a
    set --
    if [ "$trust" = 1 ]; then set -- IOSWINE_TRUST_SOCK=/client.sock.trust; fi
    exec /system/bin/env "$@" "$bin" exec-app 2000 "$R" /loader /stage/SpeedTest.app/SpeedTest -_UIRemoteKeyboardsEnabled NO
}
''' + DRIVE.replace('cleanup_extra() { :; }', 'cleanup_extra() { rm -f "$bin"; chmod 0644 "$stage"/*.log 2>/dev/null || :; chmod 0644 "$stage"/shots/* 2>/dev/null || :; }').replace('launch >guest.log 2>&1 & gp=$!', r'''launch >guest.log 2>&1 & gp=$!
if [ "$trust" = 1 ]; then
    env -i IOSWINE_DSC=/dsc/dyld_shared_cache_arm64e IOSWINE_LSK=/kernel IOSWINE_TLS=/tls IOSWINE_SYSROOT=/sysroot IOSWINE_IOKIT=1 \
        HOME=/var/db/home TMPDIR=/var/tmp/ IOSWINE_TRUST_LAUNCH=declare IOSWINE_TRUST_BRIDGE_SOCK=/var/run/bridge.sock \
        "$bin" --app-uid 2000 --app-pid "$gp" --app-sock "$R/client.sock.trust" --ready-file "$stage/trust.ready" \
        --daemon-sock "$D/var/run/bridge.sock" --daemon-root "$D" --spawn-daemon /loader /usr/libexec/trustd >trustd.log 2>&1 &
    bp=$!; i=0
    until [ -f trust.ready ]; do kill -0 "$bp" && [ "$i" -lt 600 ] || { echo 'trustd not ready'; break; }; sleep .1; i=$((i+1)); done
fi
: > start''')


def config(argv, environ):
    """Validate everything up front; raises SystemExit (fail closed) on any bad input."""
    mode, *acts = argv or ['offline']
    if mode not in ('offline', 'live'): sys.exit(__doc__)
    render = environ.get('RENDER', 'gpu')
    att = environ.get('ATT', environ.get('IOSWINE_ATT_DEFAULT', 'denied'))
    trust = environ.get('TRUST', '1') if mode == 'live' else '0'
    if render not in RENDERS: sys.exit(f'bad RENDER {render!r} (gpu|cpu)')
    if att not in ATTS: sys.exit(f'bad ATT {att!r} ({"|".join(ATTS)})')
    if trust not in ('0', '1'): sys.exit(f'bad TRUST {trust!r} (0|1)')
    if not SAFE.fullmatch(TRUST_STAGE) or not TRUST_STAGE.startswith('/'): sys.exit(f'bad trust stage {TRUST_STAGE!r}')
    actions = parse(acts or (DEFAULT_LIVE if mode == 'live' else DEFAULT_OFFLINE))
    return mode, render, att, trust, actions


def scripts(mode, render, att, broker_sha=''):
    """Returns (prep, run) shell scripts for the device."""
    env = '\n'.join(render_env(render, att))
    prep = PREP.replace('@RENDER_ENV@', env)
    if mode == 'offline':
        run = OFFLINE
    else:
        if not re.fullmatch(r'[0-9a-f]{64}', broker_sha): raise ValueError('bad broker sha')
        run = LIVE.replace('@BROKER_SHA@', broker_sha)
    return prep, run.replace('@RENDER@', render)


def main():
    mode, render, att, trust, actions = config(sys.argv[1:], os.environ)
    name = 'speedtest-' + secrets.token_hex(4)
    out = repo / 'build' / name
    out.mkdir(mode=0o700, parents=True)
    (out / 'actions.txt').write_text('\n'.join(actions) + '\n')
    files = {'loader': candidate / 'ioswine-loader',
             'kernel': Path(os.environ.get('IOSWINE_LSK_HOST', candidate / 'libsystem_kernel.dylib')),
             'hostpresent': presenter, 'actions.txt': out / 'actions.txt'}
    if render == 'gpu':
        files |= {'helper': candidate / 'android/metal-helper', 'relay': relay,
                  'IOSwineMetal.bundle/Info.plist': candidate / bundle / 'Info.plist',
                  'IOSwineMetal.bundle/IOSwineMetal': candidate / bundle / 'IOSwineMetal'}
    if mode == 'live': files['broker'] = broker
    prep, run = scripts(mode, render, att, sha(broker) if mode == 'live' else '')
    (out / 'config.txt').write_text(f'mode={mode} render={render} att={att} trust={trust} trust_stage={TRUST_STAGE}\n'
                                    + ''.join(f'{d} {s}\n' for d, s in files.items()))
    (out / 'SHA256SUMS').write_text(''.join(f'{sha(s)}  {d}\n' for d, s in files.items()))
    with tarfile.open(out / 'inputs.tgz', 'w:gz', compresslevel=1) as tar:
        for d, s in files.items(): tar.add(s, arcname=d, recursive=False)
        tar.add(out / 'SHA256SUMS', arcname='SHA256SUMS')
        tar.add(APP, arcname='SpeedTest.app')
    dev('verify-device')
    stage = BASE + '/' + name
    root_script(f'su 2000 mkdir -m 700 {stage}')
    as2000 = '/data/adb/ksu/bin/busybox setuidgid 2000:2000 /system/bin/env -i PATH=/system/bin TMPDIR=/data/local/tmp /system/bin/sh -s --'
    q = shlex.quote
    try:
        dev('push', str(out / 'inputs.tgz'), name + '/inputs.tgz', timeout=300)
        (out / 'inputs.tgz').unlink()
        root_script(f"{as2000} {stage} {q('/stage' if mode == 'live' else '')} <<'PREP'\n{prep}\nPREP", timeout=120)
        if mode == 'offline':
            res = root_script(f"exec timeout -k 5 150 /system/bin/unshare -n {as2000} {stage} <<'RUN'\n{run}\nRUN",
                              timeout=180)
        else:
            res = root_script(f"orig=$(readlink /proc/self/ns/mnt); exec timeout -k 5 330 /system/bin/unshare -m "
                              f"/system/bin/sh -s -- {stage} {trust} {q(TRUST_STAGE)} \"$orig\" <<'RUN'\n{run}\nRUN",
                              timeout=360)
    except ValueError as e:
        res = str(e)
    (out / 'run.log').write_text(res); print(res)
    for f in ('guest.log', 'helper.log', 'control.log', 'relay.log', 'action.log', 'net-summary.log', 'trustd.log'):
        try: dev('pull', f'{stage}/{f}', str(out / f), timeout=30)
        except ValueError: pass
    guest_log = out / 'guest.log'
    if guest_log.is_file():
        summary = parse_guest_log(guest_log.read_text(errors='replace'))
        report = format_oracle_summary(summary)
        (out / 'oracle-summary.txt').write_text(report)
        print('=== SpeedTest Oracle ===\n' + report, end='')
    shots = root_script(f"cd {stage}/shots 2>/dev/null && ls -1 || :").splitlines()
    for s in sorted(s.strip() for s in shots):
        if not SHOT.fullmatch(s): continue
        try: dev('pull', f'{stage}/shots/{s}', str(out / s), timeout=30)
        except ValueError as e: print('pull failed:', s, e); continue
        png = (out / s).with_suffix('.png')
        if s.endswith('.ppm'):
            subprocess.run(['magick', out / s, png], check=True); (out / s).unlink()
        print('PNG:', png)
    # Mounts lived only in the unshared namespace; approot/daemonroot/trustd dirs are plain dirs now.
    root_script(f'cd {BASE}; if [ -f {name}/stopped ] && [ ! -L {name} ]; then rm -rf {name}; fi; rm -rf {BASE}/trust-081/runs/st.* 2>/dev/null || :')
    print('Receipts:', out)


def parse_guest_log(text):
    """Parse guest.log into a structured SpeedTest live-run oracle summary."""
    clean = text.replace('\x00', '')
    crashes = []
    ca_declines = {}
    unimpl = set()
    dns_failures = 0
    nav_screens = []
    speedtest_metrics = []
    for raw in clean.splitlines():
        line = raw.strip()
        if not line:
            continue
        if any(tok in line for tok in ('[lsk CRASH]', 'Terminating app', 'FATAL ERROR', 'Fatal error')):
            crashes.append(line)
        if m := re.search(r'\[ca-layers\] declined reason=([^\s]+)(?: layer=([^\s]+))?', line):
            key = f'{m[1]}:{m[2]}' if m[2] else m[1]
            ca_declines[key] = ca_declines.get(key, 0) + 1
        if m := re.search(r'\[lsk\] unimplemented: ([^\s]+)', line):
            unimpl.add(m[1])
        if 'Failed to resolve host' in line:
            dns_failures += 1
        if m := re.search(r'\[snapshot\] nav top=([^\s]+)', line):
            if not nav_screens or nav_screens[-1] != m[1]:
                nav_screens.append(m[1])
        if re.search(r'(Ping|Latency|Download|Upload|Mbps|ms|server|SpeedTestEngine)', line, re.I):
            if any(k in line for k in ('Mbps', 'Download', 'Upload', 'Ping', 'Server', 'Selected server', 'latency')):
                if len(speedtest_metrics) < 30:
                    speedtest_metrics.append(line)
    return {
        'crashes': crashes,
        'ca_declines': ca_declines,
        'unimpl': sorted(unimpl),
        'dns_failures': dns_failures,
        'nav_screens': nav_screens,
        'speedtest_metrics': speedtest_metrics,
    }


def format_oracle_summary(summary):
    lines = [
        f"crashes={len(summary['crashes'])}",
        f"ca_declines={sum(summary['ca_declines'].values())}",
        f"dns_failures={summary['dns_failures']}",
        f"unimpl={','.join(summary['unimpl']) or 'none'}",
        f"nav_screens={' -> '.join(summary['nav_screens']) or 'none'}",
    ]
    for k, v in sorted(summary['ca_declines'].items()):
        lines.append(f"ca_decline[{k}]={v}")
    for m in summary['speedtest_metrics'][:12]:
        lines.append(f"metric: {m}")
    return '\n'.join(lines) + '\n'


SHOT = re.compile(r'step-\d\d\.(ppm|png)')


if __name__ == '__main__':
    main()
