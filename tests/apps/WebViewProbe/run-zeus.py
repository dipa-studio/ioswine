#!/usr/bin/env python3
"""Run the headless WKWebView probe on zeus, or verify saved evidence offline."""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import runpy
import secrets
import shlex
import struct
import subprocess
import sys
import tarfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
WEBCORE_PLIST = {'CFBundleDevelopmentRegion': 'English', 'CFBundleExecutable': 'WebCore',
                 'CFBundleIdentifier': 'com.apple.WebCore', 'CFBundleInfoDictionaryVersion': '6.0',
                 'CFBundleName': 'WebCore', 'CFBundlePackageType': 'FMWK', 'CFBundleSupportedPlatforms': ['iPhoneOS']}
PLIST_SHA = '1d0fb98025c9768141971fa71cd15ad0a14b62b0d1f7bdf15d24b5a578060aff'
ROLES = ('WebContent', 'Networking')
JS_RESULT = 'WebViewProbe: eval result=WK_READY_42:rgb(245, 158, 11) err=(null)'
CAPTCHA_RESULT = 'WebViewProbe: captcha result=WK_CAPTCHA|frame=ok|px=245,158,11 err=(null)'
PAGES = ('captcha', 'local')
LIVE_TITLES = {'https://example.com': 'Example Domain'}


def bootstrap(lines):
    roles, pending, replies = {}, set(), {role: set() for role in ROLES}
    for line in lines:
        if m := re.fullmatch(r'\[webkit\] spawned (WebContent|Networking) pid=(\d+)', line):
            roles[m[2]] = m[1]
        elif m := re.fullmatch(r'\[webkit\] relay rx bootstrap from pid=(\d+) to pid=(\d+)', line):
            if m[2] in roles and m[1] != m[2]:
                pending.add((m[2], m[1]))
        elif m := re.fullmatch(r'\[webkit\] relay rx process-finished-launching from pid=(\d+) to pid=(\d+)', line):
            if (m[1], m[2]) in pending:
                replies[roles[m[1]]].add(m[2])
    return bool(set.intersection(*replies.values())), {role: sorted(pids) for role, pids in replies.items()}


def paint(path):
    if not path.is_file():
        return False, {'error': 'no private presenter frame'}
    with path.open('rb') as image:
        header = image.read(24)
    if len(header) != 24 or not header.startswith(b'\x89PNG\r\n\x1a\n\0\0\0\rIHDR'):
        return False, {'error': 'invalid PNG header'}
    width, height = struct.unpack('>II', header[-8:])
    if not (160 <= width < height <= 4096):
        return False, {'error': f'unexpected viewport {width}x{height}'}
    # Point-sample fixed regions well inside the CSS rectangles; avoid borders,
    # safe-area insets and system bars. Swapped/missing tiles must fail.
    rgb = subprocess.run(['magick', 'png:-', '-colorspace', 'sRGB', '-background', 'white',
                          '-alpha', 'remove', '-alpha', 'off', '-filter', 'point',
                          '-resize', '64x64!', '-depth', '8', 'rgb:-'], input=path.read_bytes(),
                         capture_output=True, timeout=15)
    if rgb.returncode or len(rgb.stdout) != 64 * 64 * 3:
        return False, {'error': 'PNG decode failed'}
    regions = [('amber', (245, 158, 11), 16, 48, 16, 24),
               ('blue', (37, 99, 235), 22, 42, 42, 47),
               ('green-left', (22, 163, 74), 2, 5, 16, 24),
               ('green-below', (22, 163, 74), 16, 48, 54, 58)]
    coverage = {}
    for name, color, x0, x1, y0, y1 in regions:
        matched = 0
        for y in range(y0, y1):
            for x in range(x0, x1):
                i = 3 * (64 * y + x)
                matched += all(abs(rgb.stdout[i+j] - channel) <= 12 for j, channel in enumerate(color))
        coverage[name] = matched / ((x1 - x0) * (y1 - y0))
    return all(v >= 0.9 for v in coverage.values()), coverage


def live_paint(path):
    """Real page pixels: a decoded frame that is neither blank nor one flat colour."""
    if not path.is_file():
        return False, {'error': 'no private presenter frame'}
    rgb = subprocess.run(['magick', 'png:-', '-colorspace', 'sRGB', '-background', 'white', '-alpha', 'remove',
                          '-alpha', 'off', '-filter', 'point', '-resize', '64x64!', '-depth', '8', 'rgb:-'],
                         input=path.read_bytes(), capture_output=True, timeout=15)
    if rgb.returncode or len(rgb.stdout) != 64 * 64 * 3:
        return False, {'error': 'PNG decode failed'}
    px = [rgb.stdout[i:i+3] for i in range(0, len(rgb.stdout), 3)]
    dark = sum(sum(p) < 3 * 96 for p in px) / len(px)
    light = sum(sum(p) > 3 * 200 for p in px) / len(px)
    return 0.002 <= dark <= 0.4 and light >= 0.3, {'dark_text': dark, 'light_background': light}


def verify_live(out, lines, url):
    returned, parents = bootstrap(lines)
    painted, samples = live_paint(out/'host-frame.png')
    title = LIVE_TITLES.get(url.rstrip('/'))
    result = next((l for l in lines if l.startswith('WebViewProbe: live result=')), '')
    origin = url.split('/', 3)
    origin = '//'.join(origin[:3:2]) if len(origin) >= 3 else url
    gates = {'bootstrap_returns': returned,
             'http_ok': any(re.fullmatch(r'WebViewProbe: response status=2\d\d', l) for l in lines),
             'didFinish': 'WebViewProbe: didFinish' in lines,
             'document': bool(result) and result.endswith(f'|{origin}|complete err=(null)') and
                         (title is None or result.startswith(f'WebViewProbe: live result={title}|')),
             'paint': painted}
    return {'passed': all(gates.values()), 'url': url, 'gates': gates, 'live_result': result,
            'helper_exits': [l for l in lines if l.startswith('[webkit] helper exit')],
            'reply_destination_pids': parents, 'snapshot_pixel_coverage': samples}


def verify_page(out, lines, page):
    """hCaptcha-shaped page: script-inserted iframe, canvas + getImageData in both
    documents, postMessage; "local" also crosses the Networking helper twice
    (cross-site script and frame from 127.0.0.2)."""
    returned, parents = bootstrap(lines)
    painted, samples = paint(out/'host-frame.png')
    gates = {'bootstrap_returns': returned, 'didFinish': 'WebViewProbe: didFinish' in lines,
             'canvas_and_frame': CAPTCHA_RESULT in lines, 'paint': painted,
             'no_crash': not any(l.startswith('[lsk CRASH]') for l in lines)}
    if page == 'local':
        served = ' '.join(l for l in lines if l.startswith('WebViewProbe: served '))
        gates.update(http_ok=any(re.fullmatch(r'WebViewProbe: response status=200', l) for l in lines),
                     cross_site_script='site=1 /api.js' in served, cross_site_frame='site=1 /frame' in served)
    result = next((l for l in lines if l.startswith('WebViewProbe: captcha result=')), '')
    return {'passed': all(gates.values()), 'page': page, 'gates': gates, 'captcha_result': result,
            'gpu_requests': sum(l.startswith('[webkit] GPU process requested') for l in lines),
            'reply_destination_pids': parents, 'snapshot_pixel_coverage': samples}


def verify(out, url=None, page=None):
    log = out/'guest.log'
    text = log.read_bytes().replace(b'\0', b'').decode(errors='replace') if log.is_file() else ''
    # The probe, the relay trace and the helpers share one stderr/stdout file, so
    # a probe line can start in the middle of an unterminated trace line.
    lines = re.sub(r'(?<!^)(?<!\n)(WebViewProbe: )', r'\n\1', text).splitlines()
    if page:
        return verify_page(out, lines, page)
    if url:
        return verify_live(out, lines, url)
    returned, parents = bootstrap(lines)
    painted, samples = paint(out/'host-frame.png')
    # Without the probe's minimal WebCore plist (--device-webcore) the installed
    # sysroot must also carry WebCore's string tables.
    extras = extra_gates(lines, real_text=not (out/'WebCore-Info.plist').is_file())
    gates = {'bootstrap_returns': returned, 'didFinish': 'WebViewProbe: didFinish' in lines,
             'javascript': JS_RESULT in lines, 'paint': painted, **extras}
    return {'passed': all(gates.values()), 'gates': gates, 'reply_destination_pids': parents,
            'snapshot_pixel_coverage': samples,
            'extras': [l for l in lines if re.match(r'WebViewProbe: (extras|ui-localized|webextension|rules) ', l)]}


NOT_FOUND = 'localized string not found'  # WebCore's CFBundleCopyLocalizedString default


def extra_gates(lines, real_text=False):
    """Crash-index regressions: WKContentRuleList compile + lookup (API::createExtension
    maps the compiled file) and WebCore::copyLocalizedString in both processes.
    real_text also requires WebCore's string tables (not the not-found default)."""
    rules = ('WebViewProbe: rules compile=ok err=(null)' in lines and
             'WebViewProbe: rules lookup=ok err=(null)' in lines)
    message = next((m[1] for l in lines
                    if (m := re.fullmatch(r'WebViewProbe: extras result=([^|]+)\|none err=\(null\)', l))), None)
    ui = next((m[1] for l in lines if (m := re.fullmatch(r'WebViewProbe: ui-localized result=(.+)', l))), None)
    extension = any(l.startswith('WebViewProbe: webextension loaded=') for l in lines)
    localized = bool(message) and ui not in (None, '(null)') and extension
    if real_text:
        localized = localized and NOT_FOUND not in (message, ui)
    return {'content_rules': rules, 'localized_strings': localized,
            'no_crash': not any(l.startswith('[lsk CRASH]') for l in lines)}


def run(args):
    sys.path.insert(0, str(REPO/'tests/apps/MetalDrawableProbe/timing'))
    from record import BASE, dev, root_script

    if hashlib.sha256(args.plist.read_bytes()).hexdigest() != PLIST_SHA:
        raise ValueError('wrong 23G90 WebKit.framework/Info.plist')
    name = 'wk-stage2b-' + secrets.token_hex(6)
    stage = f'{BASE}/{name}'
    out = REPO/'build'/name
    out.mkdir(mode=0o700, parents=True)
    print('Evidence:', out, flush=True)
    files = {'loader': args.loader, 'kernel': args.kernel, 'hostpresent': args.hostpresent,
             'WebKitHelper': REPO/'build/tools/WebKitHelper', 'stage.sh': HERE/'stage-zeus.sh',
             'root/usr/lib/ioswine/webkit_bridge.dylib': REPO/'build/guest/webkit/webkit_bridge.dylib',
             'root/System/Library/Frameworks/WebKit.framework/Info.plist': args.plist}
    for leaf in ('Info.plist', 'WebViewProbe'):
        dest = 'WebViewProbe.app/' + leaf
        files[dest] = REPO/'build/tests/apps'/dest
    if args.gpu_payload:
        ux = runpy.run_path(str(REPO/'tests/apps/InteractiveUX/run-zeus.py'))
        files['relay'] = ux['ensure_capture_relay']()
        files['helper'] = args.gpu_payload/'android/metal-helper'
        bundle = 'System/Library/Extensions/IOSwineMetal.bundle'
        for leaf in ('Info.plist', 'IOSwineMetal'):
            files[f'root/{bundle}/{leaf}'] = args.gpu_payload/bundle/leaf
    # WebCore::copyLocalizedString() uses CFBundleGetBundleWithIdentifier("com.apple.WebCore")
    # with no NULL check; 23G90 ships WebCore.framework only in Cryptex1,SystemOS.
    # --device-webcore leaves it out, so the probe resolves com.apple.WebCore from
    # the installed sysroot exactly as a launcher-started app does.
    if args.webcore_resources:
        # The real SystemOS-cryptex bundle (Info.plist + *.lproj), as tools/mksysroot.sh installs it.
        for src in sorted(args.webcore_resources.rglob('*')):
            if src.is_file():
                files['root/System/Library/PrivateFrameworks/WebCore.framework/' +
                      src.relative_to(args.webcore_resources).as_posix()] = src
    elif not args.device_webcore:
        webcore = out/'WebCore-Info.plist'
        webcore.write_bytes(plistlib.dumps(WEBCORE_PLIST, fmt=plistlib.FMT_XML))
        files['root/System/Library/PrivateFrameworks/WebCore.framework/Info.plist'] = webcore
    sums = out/'SHA256SUMS'
    sums.write_text(''.join(f'{hashlib.sha256(src.read_bytes()).hexdigest()}  {dest}\n'
                            for dest, src in files.items()))
    archive = out/'inputs.tgz'
    with tarfile.open(archive, 'w:gz', compresslevel=1, dereference=True) as tar:
        for dest, src in files.items():
            tar.add(src, arcname=dest, recursive=False)
        tar.add(sums, arcname=sums.name)
    dev('verify-device')
    root_script(f'su 2000 mkdir -m 700 {stage}')
    try:
        dev('push', str(archive), name+'/inputs.tgz', timeout=60)
        archive.unlink()
        command = f'''orig=$(readlink /proc/self/ns/net)
exec timeout -k 5 160 {'' if args.url or args.page == 'local' else '/system/bin/unshare -n '}/data/adb/ksu/bin/busybox setuidgid 2000:2000 \
  /system/bin/env -i PATH=/system/bin /system/bin/sh -c '
    set -eu; cd -P "$1"; test "$PWD" = "$1"; tar -xzf inputs.tgz; exec sh ./stage.sh "$@"
  ' _ {stage} "$orig" {shlex.quote(args.url or args.page or '')}'''
        try:
            result = root_script(command, timeout=175)
        except (ValueError, subprocess.TimeoutExpired) as exc:
            (out/'run.log').write_text(str(exc) + '\n')
            print(f'Capture failed: {exc}', file=sys.stderr)
            captured = False
        else:
            (out/'run.log').write_text(result)
            captured = True
        finally:
            frames = ('helper.log', 'relay.log', 'latest.ppm') if args.gpu_payload else ('host-frame.png',)
            for leaf in ('guest.log', 'present.log', *frames):
                try:
                    dev('pull', f'{stage}/{leaf}', str(out/leaf), timeout=30)
                except (ValueError, subprocess.TimeoutExpired) as exc:
                    print(f'{leaf}: {exc}', file=sys.stderr)
            if args.gpu_payload and (out/'latest.ppm').is_file():
                subprocess.run(['magick', 'ppm:' + str(out/'latest.ppm'), out/'host-frame.png'], check=True, timeout=15)
    finally:
        root_script(f'cd {BASE}; test ! -L {name}; test "$(stat -c %u:%a {name})" = 2000:700; su 2000 rm -rf -- {name}')
    return out, captured


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_subparsers(dest='mode', required=True)
    live = mode.add_parser('run', help='lead only: capture fresh zeus evidence')
    live.add_argument('--plist', type=Path, required=True, help='authentic 23G90 WebKit.framework/Info.plist')
    live.add_argument('--hostpresent', type=Path, required=True, help='Android arm64 build of tools/hostpresent')
    live.add_argument('--loader', type=Path, default=REPO/'build/ioswine-loader')
    live.add_argument('--kernel', type=Path, default=REPO/'build/libsystem_kernel.dylib')
    live.add_argument('--url', help='live-internet gate (device network namespace), e.g. https://example.com')
    live.add_argument('--page', choices=PAGES, help='hCaptcha-shaped canvas+iframe page: inline (captcha) or '
                      'from two loopback origins through the Networking helper (local)')
    live.add_argument('--device-webcore', action='store_true',
                      help='use the installed sysroot WebCore.framework/Info.plist instead of the probe overlay')
    live.add_argument('--webcore-resources', type=Path,
                      help='WebCore.framework directory with Info.plist and *.lproj from the SystemOS cryptex')
    live.add_argument('--gpu-payload', type=Path, help='capture CA layer readback using this release payload’s Metal helper and bundle')
    check = mode.add_parser('verify', help='offline only')
    check.add_argument('directory', type=Path)
    check.add_argument('--url', help='verify a live-internet capture')
    check.add_argument('--page', choices=PAGES, help='verify a captcha/local capture')
    args = parser.parse_args()
    out, captured = run(args) if args.mode == 'run' else (args.directory, True)
    if args.url and not re.fullmatch(r'https?://[A-Za-z0-9.-]+(/[A-Za-z0-9._~/?=&%-]*)?', args.url):
        parser.error('--url must be a plain http(s) URL')
    if args.url and args.page:
        parser.error('--url and --page are exclusive')
    report = verify(out, args.url, args.page)
    if not captured:
        report['passed'] = False
        report['capture_error'] = 'see run.log'
    text = json.dumps(report, indent=2)
    if args.mode == 'run':
        (out/'gates.json').write_text(text + '\n')
    print(text)
    return 0 if report['passed'] else 1


if __name__ == '__main__':
    sys.exit(main())
