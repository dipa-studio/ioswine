#!/usr/bin/env python3
"""Real-phone Interactive UX Acceptance Harness (Gate 2 + Gate 4 contact sheet).

Drives real Aidoku 0.9-4 on private zeus through real human interactions and
evaluates machine-verifiable pixel + log oracles:
  1. Scroll drag moves content (overscroll-peak != settings-top)
  2. Overscroll bounce-back actually snaps back (after-bounce ~= settings-top)
  3. Scroll down reaches lower content (scrolled-down != settings-top)
  4. Settings submenu navigation opens a real non-white screen (not frozen/white)
  5. Dark Mode actually switches to dark UI (mean luminance < 0.35)
  6. Dark Mode keyboard actually renders in the bottom 35% with 0 backdrop declines
  7. Zero crashes, zero helper Broken pipe / Connection reset / Vulkan re-inits
  8. Type qwer, hold on the word, then cancel: check text growth, the gesture,
     a visible response during the hold and return to the original search screen.

Usage:
  python3 tests/apps/InteractiveUX/run-zeus.py [--payload DIR] [--label NAME]
  python3 tests/apps/InteractiveUX/run-zeus.py --verify BUILD_DIR
"""
import argparse
import hashlib
import json
import os
import plistlib
import re
import secrets
import subprocess
import sys
import tarfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / 'tests/apps/MetalDrawableProbe/timing'))
from record import BASE, dev, root_script

APP = REPO / 'vendor-local/apps/aidoku-0.9-4/x/Payload/Aidoku.app'
PRESENTER = REPO / 'build/081-zeus-picker-bn8soDYU/hostpresent'
BUNDLE = 'System/Library/Extensions/IOSwineMetal.bundle'

# Uncapped capture relay: identical IWM2 wire/SO_PEERCRED protocol to the old
# 12-frame relay, but atomically updates latest.ppm + latest.seq on every
# distinct readback frame so >12-frame UX sequences never capture stale frames.
CAPTURE_RELAY_C = r'''#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define MAX_PAYLOAD (64u * 1024u * 1024u)
#define OUT_W 360u
#define OUT_H 800u

static int read_full(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        p += (size_t)r;
        n -= (size_t)r;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        p += (size_t)w;
        n -= (size_t)w;
    }
    return 0;
}

static int endpoint(const char *path, int listen_mode) {
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (!path || strlen(path) >= sizeof(sa.sun_path)) return -1;
    strcpy(sa.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (listen_mode) {
        unlink(path);
        if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(fd, 8) < 0) {
            close(fd);
            return -1;
        }
    } else {
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
            close(fd);
            return -1;
        }
    }
    return fd;
}

static int belongs_to(int fd, pid_t expected_pid) {
    struct ucred cred;
    socklen_t len = sizeof(cred);
    memset(&cred, 0, sizeof(cred));
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || len != sizeof(cred))
        return 0;
    return cred.uid == getuid() && cred.pid == expected_pid;
}

static void save_latest_ppm(uint32_t seq, const uint8_t *bgra, uint32_t w, uint32_t h) {
    FILE *fp = fopen("tmp-latest.ppm", "wb");
    if (!fp) return;
    static const char hdr[] = "P6\n360 800\n255\n";
    if (fwrite(hdr, 1, sizeof(hdr) - 1, fp) != sizeof(hdr) - 1) {
        fclose(fp);
        return;
    }
    uint8_t row[OUT_W * 3u];
    for (uint32_t y = 0; y < OUT_H; y++) {
        uint32_t sy = (uint32_t)(((uint64_t)(2u * y + 1u) * h) / (2u * OUT_H));
        if (sy >= h) sy = h - 1u;
        const uint8_t *src_row = bgra + (size_t)sy * (size_t)w * 4u;
        for (uint32_t x = 0; x < OUT_W; x++) {
            uint32_t sx = (uint32_t)(((uint64_t)(2u * x + 1u) * w) / (2u * OUT_W));
            if (sx >= w) sx = w - 1u;
            const uint8_t *px = src_row + (size_t)sx * 4u;
            row[x * 3u + 0u] = px[2];
            row[x * 3u + 1u] = px[1];
            row[x * 3u + 2u] = px[0];
        }
        if (fwrite(row, 1, sizeof(row), fp) != sizeof(row)) {
            fclose(fp);
            return;
        }
    }
    if (fclose(fp) != 0) return;
    if (rename("tmp-latest.ppm", "latest.ppm") != 0) return;
    FILE *sf = fopen("tmp-latest.seq", "wb");
    if (sf) {
        fprintf(sf, "%u\n", seq);
        if (fclose(sf) == 0) rename("tmp-latest.seq", "latest.seq");
    }
}

static void relay_conn(int cfd, int hfd) {
    uint32_t seq = 0;
    uint64_t prev_hash = 0;
    for (;;) {
        uint32_t req[6];
        if (read_full(cfd, req, sizeof(req)) != 0) return;
        uint32_t op = req[2];
        uint32_t plen = req[3];
        if (plen > MAX_PAYLOAD || req[4] != 0 || req[5] != 0) return;
        uint8_t *pbuf = (uint8_t *)malloc(plen ? plen : 1u);
        if (!pbuf) return;
        if (plen && read_full(cfd, pbuf, plen) != 0) { free(pbuf); return; }
        if (write_full(hfd, req, sizeof(req)) != 0 ||
            (plen && write_full(hfd, pbuf, plen) != 0)) {
            free(pbuf);
            return;
        }
        int is_rb = 0;
        uint32_t w = 0, h = 0;
        if (op == 20u && plen >= 20u) {
            uint32_t count = 0, output = 0;
            memcpy(&w, pbuf + 0, 4);
            memcpy(&h, pbuf + 4, 4);
            memcpy(&count, pbuf + 8, 4);
            memcpy(&output, pbuf + 12, 4);
            if (w >= 1u && w <= 4096u && h >= 1u && h <= 4096u &&
                count <= 2048u && output == 0u && plen == 20u + count * 100u) {
                is_rb = 1;
            }
        }
        free(pbuf);

        uint32_t rep[6];
        if (read_full(hfd, rep, sizeof(rep)) != 0) return;
        if (rep[0] != req[0] || rep[1] != req[1] || rep[2] != req[2]) return;
        uint32_t rlen = rep[3];
        uint32_t rstatus = rep[4];
        if (rlen > MAX_PAYLOAD) return;
        uint8_t *rbuf = (uint8_t *)malloc(rlen ? rlen : 1u);
        if (!rbuf) return;
        if (rlen && read_full(hfd, rbuf, rlen) != 0) { free(rbuf); return; }
        if (is_rb && rstatus == 0u && (uint64_t)rlen == (uint64_t)w * (uint64_t)h * 4u) {
            uint64_t hash = 14695981039346656037ULL;
            for (size_t i = 0; i < rlen; i += 17u) {
                hash ^= rbuf[i];
                hash *= 1099511628211ULL;
            }
            if (seq == 0u || hash != prev_hash) {
                seq++;
                save_latest_ppm(seq, rbuf, w, h);
                fprintf(stderr, "saved frame-%04u hash=%016" PRIx64 "\n", seq, hash);
                fflush(stderr);
                prev_hash = hash;
            }
        }
        if (write_full(cfd, rep, sizeof(rep)) != 0 ||
            (rlen && write_full(cfd, rbuf, rlen) != 0)) {
            free(rbuf);
            return;
        }
        free(rbuf);
    }
}

int main(int argc, char **argv) {
    if (argc != 5) return 2;
    if (getuid() != 2000) return 2;
    pid_t guest_pid = (pid_t)atoi(argv[3]);
    pid_t helper_pid = (pid_t)atoi(argv[4]);
    if (guest_pid < 2 || helper_pid < 2) return 2;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);
    umask(077);
    int lfd = endpoint(argv[1], 1);
    if (lfd < 0) return 3;
    for (;;) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) return 4;
        if (!belongs_to(cfd, guest_pid)) {
            close(cfd);
            continue;
        }
        if (fork() == 0) {
            close(lfd);
            int hfd = endpoint(argv[2], 0);
            if (hfd >= 0) {
                if (belongs_to(hfd, helper_pid)) relay_conn(cfd, hfd);
                close(hfd);
            }
            close(cfd);
            _exit(0);
        }
        close(cfd);
    }
}
'''


def ensure_capture_relay() -> Path:
    """Build or reuse the uncapped Android aarch64 capture relay binary."""
    override = os.environ.get('IOSWINE_UX_RELAY')
    if override:
        p = Path(override)
        if not p.is_file():
            raise RuntimeError(f'IOSWINE_UX_RELAY not found: {p}')
        return p
    src_hash = hashlib.sha256(CAPTURE_RELAY_C.encode()).hexdigest()[:12]
    out_dir = REPO / 'build' / 'ux-capture-relay'
    out_dir.mkdir(parents=True, exist_ok=True)
    binary = out_dir / f'relay-{src_hash}'
    if binary.is_file():
        return binary
    ndk_home = os.environ.get('ANDROID_NDK_HOME')
    if not ndk_home:
        ndks = sorted((Path.home() / 'Android/ndk').glob('*'))
        if not ndks:
            raise RuntimeError('Android NDK not found; set ANDROID_NDK_HOME or IOSWINE_UX_RELAY')
        ndk_home = str(ndks[-1])
    cc = Path(ndk_home) / 'toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang'
    if not cc.is_file():
        raise RuntimeError(f'NDK clang not found: {cc}')
    src_file = out_dir / f'capture_relay-{src_hash}.c'
    tmp_bin = out_dir / f'.relay-{src_hash}.{os.getpid()}'
    src_file.write_text(CAPTURE_RELAY_C)
    subprocess.run(
        [str(cc), '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
         '-Wl,-z,max-page-size=16384', str(src_file), '-o', str(tmp_bin)],
        check=True,
    )
    tmp_bin.chmod(0o755)
    tmp_bin.replace(binary)
    return binary


def sha(path: Path) -> str:
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def load_rgb_thumb(path: Path, w: int = 180, h: int = 400) -> bytes:
    out = subprocess.check_output(
        ['magick', str(path), '-colorspace', 'sRGB', '-alpha', 'off',
         '-resize', f'{w}x{h}!', '-depth', '8', 'rgb:-'],
        timeout=20,
    )
    if len(out) != w * h * 3:
        raise RuntimeError(f'unexpected rgb size {len(out)} for {path}')
    return out


def mean_abs_diff(a: bytes, b: bytes, y0_frac: float = 0.0, y1_frac: float = 1.0,
                  w: int = 180, h: int = 400) -> float:
    r0 = int(h * y0_frac) * w * 3
    r1 = int(h * y1_frac) * w * 3
    sa = a[r0:r1]
    sb = b[r0:r1]
    if not sa:
        return 0.0
    total = sum(abs(x - y) for x, y in zip(sa, sb))
    return total / len(sa)


def white_fraction(img: bytes) -> float:
    n = len(img) // 3
    whites = 0
    for i in range(0, len(img), 3):
        if img[i] >= 245 and img[i + 1] >= 245 and img[i + 2] >= 245:
            whites += 1
    return whites / max(n, 1)


def mean_luma(img: bytes, y0_frac: float = 0.05, y1_frac: float = 0.90,
              w: int = 180, h: int = 400) -> float:
    r0 = int(h * y0_frac) * w * 3
    r1 = int(h * y1_frac) * w * 3
    s = img[r0:r1]
    if not s:
        return 1.0
    total = 0.0
    for i in range(0, len(s), 3):
        total += (0.2126 * s[i] + 0.7152 * s[i + 1] + 0.0722 * s[i + 2]) / 255.0
    return total / (len(s) // 3)


def make_contact_sheet(out_dir: Path, pngs: list[Path]) -> Path | None:
    if not pngs:
        return None
    sheet = out_dir / 'contact-sheet.png'
    cmd = ['magick', 'montage']
    for p in pngs:
        cmd += ['-label', p.stem, str(p)]
    cmd += ['-tile', f'{min(len(pngs), 5)}x', '-geometry', '216x480+8+8',
            '-background', '#18181b', '-fill', '#f4f4f5', '-pointsize', '16',
            str(sheet)]
    try:
        subprocess.run(cmd, check=True, timeout=45)
        return sheet
    except (OSError, subprocess.SubprocessError):
        return None


def evaluate_dir(out: Path) -> dict:
    guest = (out / 'guest.log').read_bytes().replace(b'\0', b'').decode(errors='replace') if (out / 'guest.log').is_file() else ''
    action_lines = (out / 'action.log').read_text().splitlines() if (out / 'action.log').is_file() else []
    helper_text = (out / 'helper.log').read_text(errors='replace') if (out / 'helper.log').is_file() else ''
    run_log = (out / 'run.log').read_text() if (out / 'run.log').is_file() else ''
    steps = (out / 'steps.txt').read_text().splitlines() if (out / 'steps.txt').is_file() else []
    planned_shots = {step[5:] for step in steps if step.startswith('shot ')}

    declines = {}
    for m in re.finditer(r'\[ca-layers\] declined reason=([^\s]+)(?: layer=([^\s]+))?', guest):
        k = f'{m.group(1)}({m.group(2) or "?"})'
        declines[k] = declines.get(k, 0) + 1
    accepted = len(re.findall(r'\[ca-layers\] accepted frame=', guest))
    crashes = len(re.findall(r'\[lsk CRASH\]|Terminating app', guest))
    broken = len(re.findall(r'Broken pipe|Connection reset', guest + '\n' + helper_text))
    vulkan_inits = len(re.findall(r'IWM2 AHB negotiated:', guest))

    # Load all numbered PNGs by tag suffix
    pngs = sorted(p for p in out.glob('*.png') if p.name != 'contact-sheet.png')
    by_tag = {}
    for p in pngs:
        # Strip leading NN- or NN-NN- prefixes
        tag = re.sub(r'^(?:\d\d-)+', '', p.stem)
        by_tag[tag] = p
    thumbs = {tag: load_rgb_thumb(p) for tag, p in by_tag.items()}

    tags = planned_shots | thumbs.keys()
    scroll_run = 'settings-top' in tags
    selection_run = bool({'dark-search', 'dark-keyboard', 'typed-qwer'} & tags)
    checks = {'recognized_scenario': scroll_run or selection_run,
              'all_planned_shots_present': bool(planned_shots) and planned_shots <= thumbs.keys(),
              'guest_alive_at_end': bool(re.search(r'^t1=.* alive=1$', run_log, re.M)),
              'render_evidence': accepted > 0 and bool(helper_text.strip())}
    metrics = {}

    if scroll_run:
        checks['scroll_evidence_complete'] = {'settings-top', 'overscroll-peak', 'after-bounce',
                                              'scrolled-down', 'scrolled-back-top', 'appearance-submenu'} <= thumbs.keys()

    if {'settings-top', 'overscroll-peak', 'after-bounce'} <= thumbs.keys():
        d_over = mean_abs_diff(thumbs['settings-top'], thumbs['overscroll-peak'], 0.05, 0.90)
        d_bounce = mean_abs_diff(thumbs['settings-top'], thumbs['after-bounce'], 0.05, 0.90)
        metrics['overscroll_diff'] = round(d_over, 2)
        metrics['after_bounce_residual_diff'] = round(d_bounce, 2)
        checks['overscroll_moved'] = d_over >= 3.0
        # Bounce-back must return close to top (residual < 2.5 AND less than 40% of peak diff)
        checks['bounce_back_snapped'] = (d_bounce < 2.5) and (d_over >= 3.0 and d_bounce < d_over * 0.4)

    if {'settings-top', 'scrolled-down'} <= thumbs.keys():
        d_down = mean_abs_diff(thumbs['settings-top'], thumbs['scrolled-down'], 0.05, 0.90)
        metrics['scrolled_down_diff'] = round(d_down, 2)
        checks['scrolled_down_moved'] = d_down >= 5.0

    if {'scrolled-back-top', 'appearance-submenu'} <= thumbs.keys():
        d_sub = mean_abs_diff(thumbs['scrolled-back-top'], thumbs['appearance-submenu'], 0.05, 0.90)
        wf_sub = white_fraction(thumbs['appearance-submenu'])
        metrics['submenu_diff'] = round(d_sub, 2)
        metrics['submenu_white_frac'] = round(wf_sub, 3)
        checks['submenu_opened_nonwhite'] = (d_sub >= 5.0) and (wf_sub < 0.96)

    if 'dark-search' in thumbs:
        luma = mean_luma(thumbs['dark-search'])
        metrics['dark_mode_luma'] = round(luma, 3)
        checks['dark_mode_active'] = luma < 0.35

    if {'dark-search', 'dark-keyboard'} <= thumbs.keys():
        d_kb = mean_abs_diff(thumbs['dark-search'], thumbs['dark-keyboard'], 0.60, 0.98)
        metrics['dark_keyboard_bottom_diff'] = round(d_kb, 2)
        checks['dark_keyboard_visible'] = d_kb >= 8.0 and declines.get('filter-order-or-type(UICABackdropLayer)', 0) == 0

    if selection_run:
        typing = ('dark-keyboard', 'typed-q', 'typed-qw', 'typed-qwe', 'typed-qwer')
        required = {*typing, 'dark-search', 'selection-held', 'cancel-unfrozen'}
        checks['selection_evidence_complete'] = required <= thumbs.keys()
        if checks['selection_evidence_complete']:
            # At 180x400 the dark field's text begins at (24, 13). Its white
            # glyphs are brighter than the placeholder on all three channels;
            # the pink caret cannot count as new text.
            ends = []
            for tag in typing:
                img = thumbs[tag]
                ends.append(max((x for x in range(23, 65) for y in range(7, 19)
                                 if min(img[3*(180*y+x):3*(180*y+x)+3]) >= 155), default=0))
            metrics['typed_text_right_edges'] = ends
            checks['four_visible_edits'] = ends[0] == 0 and all(a < b for a, b in zip(ends, ends[1:]))
            checks['text_field_recognized_hold'] = bool(re.search(
                r'\[touch\] gestures phase=3 before=[^\n]*UISearchBarTextField/UIVariableDelayLoupeGesture=[12]\+', guest))
            # Only compare the area around the held word. The spinner and
            # keyboard can keep animating while the text overlay is frozen.
            typed, held = thumbs['typed-qwer'], thumbs['selection-held']
            changed_columns = 0
            for x in range(4, 110):
                for y in range(0, 30):
                    i = 3 * (180*y + x)
                    if any(abs(a-b) >= 24 for a, b in zip(typed[i:i+3], held[i:i+3])):
                        changed_columns += 1
                        break
            metrics['hold_changed_columns'] = changed_columns
            checks['visible_hold_response'] = changed_columns >= 6  # exclude a blinking caret
            cancelled = thumbs['cancel-unfrozen']
            checks['cancel_restored_search'] = (mean_abs_diff(cancelled, thumbs['dark-search']) < 2.5
                                                and mean_abs_diff(cancelled, held, 0.60, 0.98) >= 8.0)
            checks['selection_no_declines'] = not declines

    checks['zero_crashes'] = (crashes == 0)
    checks['zero_helper_resets'] = (broken == 0 and vulkan_inits <= 1)

    sheet = make_contact_sheet(out, pngs)
    passed = bool(checks) and all(checks.values())
    summary = {
        'out': str(out),
        'passed': passed,
        'checks': checks,
        'metrics': metrics,
        'accepted_frames': accepted,
        'declines': declines,
        'crashes': crashes,
        'helper_resets': broken,
        'vulkan_inits': vulkan_inits,
        'contact_sheet': str(sheet) if sheet else None,
        'action_log': action_lines,
    }
    if 'IWC1 complete ' in helper_text or 'IWC1 complete ' in guest:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import fps_gate
        summary['gate3_fps'] = fps_gate.analyze_dir(out)
    (out / 'eval.json').write_text(json.dumps(summary, indent=2) + '\n')
    return summary


def run_scenario(payload: Path, label: str, steps: list[str], dark_mode: bool = False) -> dict:
    name = f'ux085-{label}-' + secrets.token_hex(4)
    out = REPO / 'build' / name
    out.mkdir(mode=0o700, parents=True)
    stage = BASE + '/' + name

    relay_bin = ensure_capture_relay()
    files = {
        'loader': payload / 'ioswine-loader',
        'kernel': payload / 'libsystem_kernel.dylib',
        'helper': payload / 'android/metal-helper',
        'hostpresent': PRESENTER,
        'relay': relay_bin,
        'IOSwineMetal.bundle/Info.plist': payload / BUNDLE / 'Info.plist',
        'IOSwineMetal.bundle/IOSwineMetal': payload / BUNDLE / 'IOSwineMetal',
    }
    (out / 'SHA256SUMS').write_text(''.join(f'{sha(s)}  {d}\n' for d, s in files.items()))
    (out / 'steps.txt').write_text('\n'.join(steps) + '\n')

    prefs_path = out / 'GlobalPreferences.plist'
    # Aidoku 0.9 is app.aidoku.Aidoku (Info.plist). It follows the system style unless
    # General.useSystemAppearance is false; then General.appearance picks 1=light, 2=dark.
    prefs = {'AppleInterfaceStyle': 'Dark'} if dark_mode else {}
    prefs_path.write_bytes(plistlib.dumps(prefs, fmt=plistlib.FMT_BINARY))
    app_prefs_path = out / 'Aidoku.plist'
    app_prefs = {'General.useSystemAppearance': False, 'General.appearance': 2} if dark_mode else {}
    app_prefs_path.write_bytes(plistlib.dumps(app_prefs, fmt=plistlib.FMT_BINARY))

    archive = out / 'inputs.tgz'
    with tarfile.open(archive, 'w:gz', compresslevel=1) as tar:
        for d, s in files.items():
            tar.add(s, arcname=d, recursive=False)
        tar.add(out / 'SHA256SUMS', arcname='SHA256SUMS')
        tar.add(out / 'steps.txt', arcname='steps.txt')
        tar.add(prefs_path, arcname='GlobalPreferences.plist')
        tar.add(app_prefs_path, arcname='Aidoku.plist')
        tar.add(APP, arcname='Aidoku.app')

    dev('verify-device')

    root_script(f'su 2000 mkdir -m 700 {stage}')
    try:
        dev('push', str(archive), f'{name}/inputs.tgz', timeout=180)
        archive.unlink()
        script = r'''set -eu
umask 077; stage=$1; parent_net=$2; dark=$3; base=/data/local/tmp/ioswine
test "$(id -u)" = 2000; test "$(readlink /proc/self/ns/net)" != "$parent_net"
cd -P "$stage"
tar -xzf inputs.tgz; sha256sum -c SHA256SUMS
mkdir -p control shots home/tmp home/Documents home/Library/Preferences home/Library/Caches 'home/Library/Application Support' home/Library/SharedResources root/System/Library/Extensions
cp GlobalPreferences.plist home/Library/Preferences/.GlobalPreferences.plist
if [ "$dark" = 1 ]; then
    cp Aidoku.plist home/Library/Preferences/app.aidoku.Aidoku.plist
fi
for path in '' /System /System/Library /System/Library/Extensions; do
    for e in "$base/root$path"/*; do
        [ -e "$e" ] || continue; leaf=${e##*/}
        case "$path/$leaf" in /System|/System/Library|/System/Library/Extensions|/System/Library/Extensions/IOSwineMetal.bundle) continue;; esac
        ln -s "$e" "root$path/$leaf"
    done
done
cp -a IOSwineMetal.bundle root/System/Library/Extensions/
export HOME=$PWD/home TMPDIR=$PWD/home/tmp/ CFFIXED_USER_HOME=$PWD/home IPHONE_SHARED_RESOURCES_DIRECTORY=$PWD/home/Library/SharedResources
export IOSWINE_SYSROOT=$PWD/root IOSWINE_DSC=$base/dsc/dyld_shared_cache_arm64e IOSWINE_TLS=$base/tls_sites.bin IOSWINE_LSK=$PWD/kernel
export IOSWINE_FAKEBOARD=1 IOSWINE_IOKIT=1 IOSWINE_RENDERS_LOCALLY=1 IOSWINE_SWIFT_CACHE=1 PTHREAD_MUTEX_USE_ULOCK=1
export IOSWINE_CA_LAYERS=1 IOSWINE_CA_LAYER_OUTPUT=readback IOSWINE_CA_SCENE_TRACE=1 IOSWINE_METAL_PLUGIN=1 IOSWINE_METAL_SCANOUT=0
export IOSWINE_VULKAN_HAL=$base/turnip-ad07xx-080.so IOSWINE_METAL_HELPER_SOCK=$PWD/client.sock
export IOSWINE_SURFACE_SOCKET=${stage##*/} IOSWINE_SNAPSHOT=0 IOSWINE_CARENDER=0 IOSWINE_LIQUID_GLASS=0 IOSWINE_NO_ANIM=0
export IOSWINE_SCREEN=1080x2400@3 IOSWINE_SNAPSHOT_SCALE=3 IOSWINE_TOUCH=1 IOSWINE_TOUCH_DIRECT=1 IOSWINE_TOUCH_TRACE=1
export FEATUREFLAGS_DISABLED=SwiftUI/Solarium:UIKit/keyboard_oop FEATUREFLAGS_ENABLED=UIKit/UIPreferences IOSWINE_KEYBOARD_LOCAL_TOUCH=1
export IOSWINE_SNAPSHOT_NAV_RECOVERY=1 IOSWINE_ATT_DEFAULT=denied JavaScriptCoreUseJIT=0 JSC_useJIT=0 GIGACAGE_ENABLED=0
hp= cp= gp= proxy=
finish() { for p in "$gp" "$proxy" "$cp" "$hp"; do [ -z "$p" ] || kill "$p" 2>/dev/null || :; done; for p in "$gp" "$proxy" "$cp" "$hp"; do [ -z "$p" ] || wait "$p" 2>/dev/null || :; done; : > stopped; }
trap finish EXIT; trap 'exit 1' INT TERM HUP
./helper "$PWD/gpu.sock" >helper.log 2>&1 & hp=$!
./hostpresent --dir "$PWD/control" --socket "$IOSWINE_SURFACE_SOCKET" >control.log 2>&1 & cp=$!
( n=0; until [ -S client.sock ] && [ -p control/hostpresent.ctl ] && [ -S gpu.sock ]; do n=$((n+1)); [ "$n" -lt 250 ] || exit 78; sleep .05; done; exec ./loader "$PWD/Aidoku.app/Aidoku" -_UIRemoteKeyboardsEnabled NO ) >guest.log 2>&1 & gp=$!
./relay "$PWD/client.sock" "$PWD/gpu.sock" "$gp" "$hp" >relay.log 2>&1 & proxy=$!
read -r t0 _ < /proc/uptime
echo "t0=$t0 gp=$gp"
k=0
while read -r line; do
    [ -n "$line" ] || continue
    kill -0 "$gp" 2>/dev/null || break
    read -r ts _ < /proc/uptime
    set -- $line
    op=$1; shift
    case "$op" in
        wait) sleep "$1";;
        tap)
            echo "[$ts] tap $1 $2" >> action.log
            timeout 2 sh -c 'echo "tap $1 $2" > control/hostpresent.ctl' sh "$1" "$2" || :;;
        swipe)
            echo "[$ts] swipe $1 $2 $3 $4 $5" >> action.log
            timeout 2 sh -c 'echo "swipe $1 $2 $3 $4 $5" > control/hostpresent.ctl' sh "$1" "$2" "$3" "$4" "$5" || :;;
        shot)
            k=$((k+1)); tag=$1
            ac=$(grep -ac '\[ca-layers\] accepted frame=' guest.log || true)
            dc=$(grep -ac '\[ca-layers\] declined reason=' guest.log || true)
            if [ -s latest.ppm ]; then
                seq=$(cat latest.seq 2>/dev/null || echo 0)
                cp latest.ppm "shots/$(printf %02d "$k")-${tag}.ppm"
                echo "[$ts] shot $tag src=frame-${seq}.ppm accepted=${ac:-0} declined=${dc:-0}" >> action.log
            else
                latest=$(ls -1t frame-*.ppm 2>/dev/null | head -1) || latest=
                if [ -n "$latest" ]; then
                    cp "$latest" "shots/$(printf %02d "$k")-${tag}.ppm"
                    echo "[$ts] shot $tag src=$latest accepted=${ac:-0} declined=${dc:-0}" >> action.log
                else
                    echo "[$ts] shot $tag src=NONE accepted=${ac:-0} declined=${dc:-0}" >> action.log
                fi
            fi;;
    esac
done < steps.txt
read -r t1 _ < /proc/uptime
echo "t1=$t1 alive=$(kill -0 "$gp" 2>/dev/null && echo 1 || echo 0)"
'''
        res = root_script(
            f'orig=$(readlink /proc/self/ns/net); exec timeout -k 5 180 /system/bin/unshare -n '
            f'/data/adb/ksu/bin/busybox setuidgid 2000:2000 /system/bin/env -i PATH=/system/bin TMPDIR=/data/local/tmp '
            f'/system/bin/sh -s -- {stage} "$orig" {1 if dark_mode else 0} <<\'EOF\'\n{script}\nEOF',
            timeout=200,
        )
        (out / 'run.log').write_text(res)
        for f in ('guest.log', 'helper.log', 'control.log', 'action.log'):
            try:
                dev('pull', f'{stage}/{f}', str(out / f), timeout=30)
            except ValueError:
                pass
        shots = root_script(f'cd {stage}/shots 2>/dev/null && ls -1 || :').splitlines()
        for s in sorted(x.strip() for x in shots if x.strip().endswith('.ppm')):
            dev('pull', f'{stage}/shots/{s}', str(out / s), timeout=30)
            png = (out / s).with_suffix('.png')
            subprocess.run(['magick', out / s, png], check=True)
            (out / s).unlink()
    finally:
        root_script(f'cd {BASE}; if [ -f {name}/stopped ] && [ ! -L {name} ]; then rm -rf {name}; fi')

    return evaluate_dir(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--payload', type=Path, default=REPO / 'build/classic-gpu-Vz9m6FwY/payload')
    ap.add_argument('--label', default='candidate')
    ap.add_argument('--verify', type=Path, help='Evaluate an existing capture directory offline')
    args = ap.parse_args()

    if args.verify:
        res = evaluate_dir(args.verify)
        print(json.dumps(res, indent=2))
        sys.exit(0 if res['passed'] else 1)

    scroll_steps = [
        'wait 6',
        'shot home',
        'tap 1008 3040',                # Settings tab (4th tab)
        'wait 2',
        'shot settings-top',
        'swipe 720 1100 720 2500 300',  # pull DOWN hard into overscroll!
        'wait 0.35',
        'shot overscroll-peak',
        'wait 1.5',
        'shot after-bounce',            # MUST bounce back to settings-top!
        'swipe 720 2400 720 800 300',   # scroll DOWN through Settings list
        'wait 1.2',
        'shot scrolled-down',           # MUST show lower rows!
        'swipe 720 900 720 2400 300',   # scroll back UP to top
        'wait 2.0',                     # let scroll deceleration fully settle before row tap
        'shot scrolled-back-top',
        'tap 720 1060',                 # tap Appearance row -> Settings submenu!
        'wait 1.8',
        'shot appearance-submenu',      # MUST show Appearance submenu, NOT white/frozen!
    ]
    dark_steps = [
        'wait 6',
        'shot dark-home',
        'tap 1296 3040',                # Search tab (5th tab)
        'wait 1.5',
        'shot dark-search',             # MUST be dark (luma < 0.35)!
        'tap 720 500',                  # tap Search bar -> Dark Mode keyboard!
        'wait 2',
        'shot dark-keyboard',           # MUST show keyboard in bottom 35%, 0 backdrop declines!
        'tap 72 2448', 'wait 0.45', 'shot typed-q',
        'tap 216 2448', 'wait 0.45', 'shot typed-qw',
        'tap 360 2448', 'wait 0.45', 'shot typed-qwe',
        'tap 504 2448', 'wait 0.45', 'shot typed-qwer',
        # Focusing search moves the field to the top. Hold on the word,
        # capture before UP, then verify the next tap dismisses the keyboard.
        'swipe 256 104 256 104 1800', 'wait 1.1', 'shot selection-held',
        'wait 1.0', 'tap 1272 104', 'wait 1.2', 'shot cancel-unfrozen',
    ]
    r_scroll = run_scenario(args.payload, f'{args.label}-scroll', scroll_steps, dark_mode=False)
    r_dark = run_scenario(args.payload, f'{args.label}-dark', dark_steps, dark_mode=True)
    ok = r_scroll['passed'] and r_dark['passed']
    print(json.dumps({'passed': ok, 'scroll_settings': r_scroll, 'dark_keyboard': r_dark}, indent=2))
    sys.exit(0 if ok else 1)


if __name__ == '__main__':
    main()
