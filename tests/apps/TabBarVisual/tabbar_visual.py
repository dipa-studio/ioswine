"""Independent private-phone GPU visual oracle and log gate for Aidoku and Feather classic tab bars."""
import argparse
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

import numpy as np

REF_SPECS = {
    'aidoku_library': (
        '077-aidoku-views/classic-library.png',
        '92aeaba9a2de88f2e28583fdf12749153218ddb41402662be9935a002fd29e2a',
    ),
    'aidoku_tab_silhouettes': (
        '071-yattee/control-native/combined-Aidoku.png',
        '4b8fc4eea81e17d6142824b642b79de38ab0f76d52bfb9fcd7540ed38f9e7580',
    ),
    'feather_sources': (
        '071-yattee/control-native/Feather-sources.png',
        '04653f7142e8c7288cdc25e47baa23d06d50ff0e66c9c196eac11c57a45c5011',
    ),
    'feather_library': (
        '071-yattee/control-native/Feather-library.png',
        '74fdfd84f7d6d82bf797ff8e0fab2456abbcdace2113c7e86b39d18dc1dfc54f',
    ),
}

APP_REF_KEYS = {
    'aidoku': ('aidoku_library', 'aidoku_tab_silhouettes'),
    'feather': ('feather_sources', 'feather_library'),
    'both': tuple(REF_SPECS.keys()),
}

# These were GPU readbacks of actual Aidoku pages. Use them only as offline
# page landmarks at live UIKit's symbol size, never as scanout evidence.
NAVIGATION_PAGES = {
    'aidoku_library': ('082-aidoku-5tab-zeus-vW6rse1a/frame-03.png', 'cd7c40e0c9979c2365fdc7fa86df641970797027bca6527aaf639136133f2eb3'),
    'aidoku_browse': ('082-aidoku-5tab-zeus-vW6rse1a/frame-05.png', '92c43b9d3010d6c7b0f000defeb6d3c736b97dba325675be2030980be465a5c8'),
}
TAB_X = {'aidoku': {'library': 36, 'browse': 108}, 'feather': {'sources': 60, 'library': 180}}

APP_GUEST_MARKERS = {
    'yattee': '[Yattee]',  # VideoProbe uses the same private scene/owner check.
    'aidoku': '/data/local/tmp/ioswine/Aidoku.app/Aidoku:',
    'feather': '/data/local/tmp/ioswine/Feather.app/Feather:',
}

# Landmarks at native private-display 360x800 coordinates (1:1 with UIKit points).
# None of these boxes overlap inactive vibrant tab-bar icons (which CPU snapshots omit).
LANDMARKS = {
    ('aidoku', 'library'): {
        'nav_actions': (260, 6, 348, 38),
        'title': (12, 46, 146, 92),
        'search': (20, 102, 165, 128),
        'empty_icon': (145, 336, 215, 398),
        'empty_text': (52, 410, 308, 464),
        'tab_labels': (12, 785, 348, 799),
    },
    ('aidoku', 'browse'): {
        'nav_actions': (260, 6, 348, 38),
        'title': (12, 46, 146, 92),
        'search': (20, 102, 110, 128),
        'empty_globe': (148, 317, 212, 384),
        'no_sources': (100, 393, 260, 423),
        'add_source_hint': (42, 425, 318, 452),
        'guide_link': (88, 453, 272, 477),
        'tab_labels': (12, 785, 348, 799),
    },
    ('feather', 'sources'): {
        'nav_plus': (316, 8, 348, 36),
        'title': (12, 46, 165, 88),
        'search': (20, 102, 110, 128),
        'empty_icon': (150, 362, 210, 428),
        'empty_text': (30, 438, 330, 492),
        'action_button': (138, 510, 222, 528),
        'tab_labels': (32, 785, 328, 799),
    },
    ('feather', 'library'): {
        'nav_edit': (12, 8, 55, 34),
        'nav_plus': (316, 8, 348, 36),
        'title': (12, 46, 146, 92),
        'search': (20, 102, 110, 128),
        'empty_icon': (152, 368, 208, 424),
        'empty_text': (30, 434, 330, 488),
        'action_button': (154, 508, 206, 526),
        'tab_labels': (32, 785, 328, 799),
    },
}

# Classic tab bar layout at 360x800: (slot_width, active_idx, active_accent, tabs)
# Each tab entry is (index, name, expected_cx, silhouette_key_or_None).
AIDOKU_TABS = (
    (0, 'library', 34, 'aidoku:library'),
    (1, 'browse', 106, 'aidoku:browse'),
    (2, 'history', 179, 'aidoku:history'),
    (3, 'settings', 251, 'aidoku:settings'),
    (4, 'search', 322, 'aidoku:search'),
)
TAB_BARS = {
    ('aidoku', 'library'): (72, 0, 'red', AIDOKU_TABS),
    ('aidoku', 'browse'): (72, 1, 'red', AIDOKU_TABS),
    ('feather', 'sources'): (
        120, 0, 'blue',
        (
            (0, 'sources', 59, 'feather:sources'),
            (1, 'library', 179, 'feather:library'),
            (2, 'settings', 299, None),
        ),
    ),
    ('feather', 'library'): (
        120, 1, 'blue',
        (
            (0, 'sources', 59, 'feather:sources'),
            (1, 'library', 179, 'feather:library'),
            (2, 'settings', 299, None),
        ),
    ),
}

INK_THRESHOLD = 220
ICON_Y0, ICON_Y1 = 754, 785
ICON_HALF_W = 20
ICON_CORE_CONTRAST_FRAC = 0.40
ICON_MIN_AREA, ICON_MAX_AREA = 70, 760
# Pinned CPU reference PNGs are 720x1600 (@2x), whereas live @3x/@4x iOS 26 UIKit
# renders classic UITabBar SF Symbols ~1.16x larger around the same centroid.
SILHOUETTE_SCALES = (1.0, 1.16)
SILHOUETTE_MIN_DICE = 0.78
CANVAS_BOX = (40, 180, 320, 310)


class VisualMismatch(ValueError):
    def __init__(self, message, diagnostics):
        super().__init__(message)
        self.diagnostics = diagnostics


@dataclass
class Frame:
    rgb: np.ndarray
    ink: np.ndarray
    luma: np.ndarray


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def _luma(rgb):
    f = rgb.astype(np.float32)
    return 0.2126 * f[..., 0] + 0.7152 * f[..., 1] + 0.0722 * f[..., 2]


def _make_frame(rgb):
    return Frame(rgb=rgb, ink=rgb.min(axis=2) < INK_THRESHOLD, luma=_luma(rgb))


def _read_reference_png(path, expected_sha):
    require(path.is_file(), f'missing reference image: {path}')
    actual_sha = hashlib.sha256(path.read_bytes()).hexdigest()
    require(actual_sha == expected_sha, f'wrong reference hash for {path}: {actual_sha}')
    raw = subprocess.run(
        [
            'magick', '-regard-warnings', '-limit', 'width', '1440', '-limit', 'height', '3200',
            'png:' + str(path), '-format', '%w %h %[ioswine.present]\n', '-write', 'info:-',
            '-filter', 'box', '-resize', '360x800!', '-depth', '8', 'rgb:-',
        ],
        capture_output=True, check=True, timeout=10,
    ).stdout
    header, _, pixels = raw.partition(b'\n')
    tag = re.fullmatch(rb'(\d+) (\d+) ([1-9]\d{0,19}):(\d{1,20})', header)
    require(tag is not None and len(pixels) == 360 * 800 * 3, f'{path}: invalid reference header/pixels')
    w, h = int(tag.group(1)), int(tag.group(2))
    require(360 <= w <= 1440 and 20 * w == 9 * h, f'{path}: unexpected viewport {w}x{h}')
    rgb = np.frombuffer(pixels, dtype=np.uint8).reshape(800, 360, 3).copy()
    return _make_frame(rgb)


def _extract_silhouettes(frames):
    silhouettes = {}
    if 'aidoku_tab_silhouettes' in frames:
        # In combined-Aidoku.png the tab bar sits over #f2f2f7, exposing exact
        # white silhouettes of the 4 inactive icons and red silhouette of Settings.
        comb = frames['aidoku_tab_silhouettes'].rgb.astype(np.int16)
        for idx, name, cx in ((0, 'library', 34), (1, 'browse', 106), (2, 'history', 179),
                              (3, 'settings', 251), (4, 'search', 322)):
            patch = comb[ICON_Y0:ICON_Y1, cx - ICON_HALF_W:cx + ICON_HALF_W + 1]
            if idx == 3:
                mask = (patch[..., 0] - patch[..., 1]) > 30
            else:
                # Over #f2f2f7 (R=G=242), >245 (~31% of peak white contrast) preserves thin
                # strokes like the Search magnifying glass instead of eroding them to 1px.
                mask = (patch[..., 0] > 245) & (patch[..., 1] > 245)
            silhouettes[f'aidoku:{name}'] = mask
    if 'feather_sources' in frames:
        patch = frames['feather_sources'].rgb[ICON_Y0:ICON_Y1, 59 - ICON_HALF_W:59 + ICON_HALF_W + 1]
        silhouettes['feather:sources'] = patch.min(axis=2) < INK_THRESHOLD
    if 'feather_library' in frames:
        patch = frames['feather_library'].rgb[ICON_Y0:ICON_Y1, 179 - ICON_HALF_W:179 + ICON_HALF_W + 1]
        silhouettes['feather:library'] = patch.min(axis=2) < INK_THRESHOLD
    return silhouettes


def references(build, app='both', repeat=False):
    require(app in APP_REF_KEYS, f'unsupported app: {app}')
    frames = {}
    for key in APP_REF_KEYS[app]:
        if repeat and key in NAVIGATION_PAGES:
            continue
        rel, sha = REF_SPECS[key]
        frames[key] = _read_reference_png(Path(build) / rel, sha)
    if repeat and app in ('aidoku', 'both'):
        for key, (rel, sha) in NAVIGATION_PAGES.items():
            path = Path(build) / rel
            require(hashlib.sha256(path.read_bytes()).hexdigest() == sha, f'wrong navigation reference: {path}')
            frames[key] = viewport(path)
    return {'frames': frames, 'silhouettes': _extract_silhouettes(frames)}


def viewport(path):
    p = subprocess.run(
        [
            'magick', '-regard-warnings', '-limit', 'width', '360', '-limit', 'height', '800',
            'png:' + str(path), '-format', '%w %h\n', '-write', 'info:-', '-depth', '8', 'rgb:-',
        ],
        capture_output=True, check=True, timeout=6,
    )
    size, _, raw = p.stdout.partition(b'\n')
    require(size == b'360 800' and len(raw) == 360 * 800 * 3, 'wrong private guest viewport')
    rgb = np.frombuffer(raw, dtype=np.uint8).reshape(800, 360, 3).copy()
    return _make_frame(rgb)


def dice(a, b):
    denom = int(np.count_nonzero(a)) + int(np.count_nonzero(b))
    return 0.0 if denom == 0 else float(2 * np.count_nonzero(a & b) / denom)


def region_score(ref_ink, img_ink, box):
    x0, y0, x1, y1 = box
    target = ref_ink[y0:y1, x0:x1]
    h, w = img_ink.shape
    best = 0.0
    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            if y0 + dy < 0 or y1 + dy > h or x0 + dx < 0 or x1 + dx > w:
                continue
            score = dice(target, img_ink[y0 + dy:y1 + dy, x0 + dx:x1 + dx])
            if score > best:
                best = score
    return best


def _scale_mask(mask, scale):
    if scale == 1.0:
        return mask
    ys, xs = np.where(mask)
    if len(xs) == 0:
        return mask
    cy, cx = float(ys.mean()), float(xs.mean())
    h, w = mask.shape
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    sy = (yy - cy) / scale + cy
    sx = (xx - cx) / scale + cx
    y0 = np.floor(sy).astype(np.int32)
    x0 = np.floor(sx).astype(np.int32)
    fy = sy - y0
    fx = sx - x0

    def sample(yi, xi):
        ok = (yi >= 0) & (yi < h) & (xi >= 0) & (xi < w)
        out = np.zeros((h, w), dtype=np.float32)
        out[ok] = mask[yi[ok], xi[ok]].astype(np.float32)
        return out

    val = (
        sample(y0, x0) * (1.0 - fy) * (1.0 - fx)
        + sample(y0, x0 + 1) * (1.0 - fy) * fx
        + sample(y0 + 1, x0) * fy * (1.0 - fx)
        + sample(y0 + 1, x0 + 1) * fy * fx
    )
    return val >= 0.5


def patch_dice(ref_mask, img_mask, pad=1, scales=(1.0,)):
    h, w = ref_mask.shape
    best = 0.0
    for scale in scales:
        target = _scale_mask(ref_mask, scale)
        for dy in range(-pad, pad + 1):
            for dx in range(-pad, pad + 1):
                ry0, ry1 = max(0, -dy), min(h, h - dy)
                rx0, rx1 = max(0, -dx), min(w, w - dx)
                iy0, iy1 = max(0, dy), min(h, h + dy)
                ix0, ix1 = max(0, dx), min(w, w + dx)
                score = dice(target[ry0:ry1, rx0:rx1], img_mask[iy0:iy1, ix0:ix1])
                if score > best:
                    best = score
    return best


def _eval_tab_slot(frame, silhouettes, slot_w, active_idx, accent, idx, name, cx, sil_key):
    sx0, sx1 = idx * slot_w + 4, (idx + 1) * slot_w - 4
    top_ring = frame.rgb[750:754, sx0:sx1].reshape(-1, 3)
    bot_ring = frame.rgb[783:786, sx0:sx1].reshape(-1, 3)
    ring = np.concatenate([top_ring, bot_ring], axis=0).astype(np.float32)
    bg_rgb = np.median(ring, axis=0)
    bg_luma = float(0.2126 * bg_rgb[0] + 0.7152 * bg_rgb[1] + 0.0722 * bg_rgb[2])
    bg_dev = float(np.percentile(np.abs(ring - bg_rgb).max(axis=1), 90))

    x0, x1 = cx - ICON_HALF_W, cx + ICON_HALF_W + 1
    patch_rgb = frame.rgb[ICON_Y0:ICON_Y1, x0:x1].astype(np.float32)
    patch_luma = frame.luma[ICON_Y0:ICON_Y1, x0:x1]
    delta_luma = bg_luma - patch_luma
    cand = delta_luma >= 24.0
    if np.any(cand):
        # Trim 1px 3x->1x bilinear anti-aliased fringe around high-contrast glyphs
        # while keeping the 24-luma floor against faint or missing icons.
        cand_p85 = float(np.percentile(delta_luma[cand], 85))
        fg = delta_luma >= max(24.0, ICON_CORE_CONTRAST_FRAC * cand_p85)
    else:
        fg = cand
    ys, xs = np.where(fg)
    area = int(len(xs))

    is_active = (idx == active_idx)
    info = {
        'slot': idx,
        'name': name,
        'active': is_active,
        'bg_rgb': [round(float(v), 1) for v in bg_rgb],
        'bg_dev_p90': round(bg_dev, 1),
        'area': area,
    }
    failures = []
    if float(bg_rgb.min()) < 210.0 or bg_dev > 14.0:
        failures.append(f'tab {name}: non-light/non-uniform bar bg={info["bg_rgb"]} dev={info["bg_dev_p90"]}')

    if area == 0:
        failures.append(f'tab {name}: missing icon (0 foreground pixels darker than tab bar)')
        info['failures'] = failures
        return info, failures

    bw = int(xs.max() - xs.min() + 1)
    bh = int(ys.max() - ys.min() + 1)
    fill = float(area / max(1, bw * bh))
    mean_x = float(x0 + xs.mean())
    mean_y = float(ICON_Y0 + ys.mean())
    fg_rgb = patch_rgb[ys, xs]
    fg_luma = patch_luma[ys, xs]
    fg_delta = delta_luma[ys, xs]
    chroma = float((fg_rgb.max(axis=1) - fg_rgb.min(axis=1)).mean())
    contrast_p85 = float(np.percentile(fg_delta, 85))
    luma_p15 = float(np.percentile(fg_luma, 15))
    mean_rgb = fg_rgb.mean(axis=0)
    rg = float((fg_rgb[:, 0] - fg_rgb[:, 1]).mean())
    rb = float((fg_rgb[:, 0] - fg_rgb[:, 2]).mean())
    br = float((fg_rgb[:, 2] - fg_rgb[:, 0]).mean())
    bg_diff = float((fg_rgb[:, 2] - fg_rgb[:, 1]).mean())

    info.update({
        'bbox_wh': [bw, bh],
        'fill_ratio': round(fill, 3),
        'centroid': [round(mean_x, 1), round(mean_y, 1)],
        'expected_cx': cx,
        'contrast_p85': round(contrast_p85, 1),
        'luma_p15': round(luma_p15, 1),
        'mean_rgb': [round(float(v), 1) for v in mean_rgb],
        'mean_chroma': round(chroma, 1),
    })

    if not (ICON_MIN_AREA <= area <= ICON_MAX_AREA):
        failures.append(f'tab {name}: icon area {area} outside [{ICON_MIN_AREA}, {ICON_MAX_AREA}]')
    if not (15 <= bw <= 35 and 15 <= bh <= 31):
        failures.append(f'tab {name}: icon bbox {bw}x{bh} outside [15..35]x[15..31]')
    if not (0.18 <= fill <= 0.93):
        failures.append(f'tab {name}: icon fill ratio {fill:.2f} outside [0.18, 0.93]')
    if abs(mean_x - cx) > 4.5 or abs(mean_y - 769.0) > 4.0:
        failures.append(f'tab {name}: icon shifted centroid=({mean_x:.1f},{mean_y:.1f}) expected=({cx},769)')
    if contrast_p85 < 52.0:
        failures.append(f'tab {name}: low icon contrast p85={contrast_p85:.1f} (<52)')

    if sil_key is not None:
        s_dice = patch_dice(silhouettes[sil_key], fg, pad=1, scales=SILHOUETTE_SCALES)
        info['silhouette_dice'] = round(s_dice, 3)
        if s_dice < SILHOUETTE_MIN_DICE:
            failures.append(
                f'tab {name}: icon silhouette mismatch dice={s_dice:.2f} (<{SILHOUETTE_MIN_DICE:.2f})'
            )

    if is_active:
        if accent == 'red' and not (rg >= 45.0 and rb >= 35.0):
            failures.append(f'tab {name}: active red accent missing (R-G={rg:.1f}, R-B={rb:.1f})')
        elif accent == 'blue' and not (br >= 40.0 and bg_diff >= 35.0):
            failures.append(f'tab {name}: active blue accent missing (B-R={br:.1f}, B-G={bg_diff:.1f})')
    else:
        if chroma > 22.0:
            failures.append(f'tab {name}: inactive vibrant icon too chromatic (chroma={chroma:.1f} >22)')
        if not (85.0 <= luma_p15 <= 205.0):
            failures.append(f'tab {name}: inactive vibrant luminance p15={luma_p15:.1f} outside [85, 205]')

    info['failures'] = failures
    return info, failures


def recognize(refs, frame, app, stage):
    key = (app, stage)
    require(key in LANDMARKS and key in TAB_BARS, f'unsupported app/stage: {app}/{stage}')
    ref_frame = refs['frames'][f'{app}_{stage}']

    cx0, cy0, cx1, cy1 = CANVAS_BOX
    canvas = frame.rgb[cy0:cy1, cx0:cx1].astype(np.float32)
    canvas_mean = float(canvas.mean())
    canvas_p10 = float(np.percentile(canvas, 10))

    landmark_scores = {
        name: round(region_score(ref_frame.ink, frame.ink, box), 4)
        for name, box in LANDMARKS[key].items()
    }
    min_landmark = min(landmark_scores.values())
    mean_landmark = sum(landmark_scores.values()) / len(landmark_scores)

    slot_w, active_idx, accent, tabs = TAB_BARS[key]
    tab_metrics = []
    failures = []
    if canvas_mean < 235.0 or canvas_p10 < 225.0:
        failures.append(f'{app}/{stage} canvas not clean light page (mean={canvas_mean:.1f}, p10={canvas_p10:.1f})')
    if min_landmark < 0.54 or mean_landmark < 0.68:
        failures.append(
            f'{app}/{stage} page landmarks mismatch (min={min_landmark:.2f}, mean={mean_landmark:.2f}): '
            + str({k: round(v, 2) for k, v in landmark_scores.items()})
        )

    for idx, name, cx, sil_key in tabs:
        info, slot_fails = _eval_tab_slot(
            frame, refs['silhouettes'], slot_w, active_idx, accent, idx, name, cx, sil_key
        )
        tab_metrics.append(info)
        failures.extend(slot_fails)

    active_chroma = tab_metrics[active_idx].get('mean_chroma')
    inactive_chromas = [m['mean_chroma'] for m in tab_metrics if not m['active'] and 'mean_chroma' in m]
    chroma_gap = None
    if active_chroma is not None and len(inactive_chromas) == len(tabs) - 1:
        chroma_gap = round(active_chroma - max(inactive_chromas), 1)
        if chroma_gap < 35.0:
            failures.append(f'{app}/{stage} active vs inactive tab chroma separation too small ({chroma_gap:.1f} <35)')

    diag = {
        'app': app,
        'stage': stage,
        'canvas_mean': round(canvas_mean, 1),
        'canvas_p10': round(canvas_p10, 1),
        'landmark_scores': landmark_scores,
        'landmark_min': round(min_landmark, 4),
        'landmark_mean': round(mean_landmark, 4),
        'active_vs_inactive_chroma_gap': chroma_gap,
        'tab_icons': tab_metrics,
        'failures': failures,
    }
    if failures:
        raise VisualMismatch('; '.join(failures), diag)
    return diag


def dispatched(guest, app, expected_tabs):
    contacts = re.split(r'(?=^\[touch\] down x=)', guest, flags=re.M)[1:]
    require(len(contacts) == len(expected_tabs), f'expected {len(expected_tabs)} delivered tab taps, saw {len(contacts)}')
    for contact, tab in zip(contacts, expected_tabs):
        x = TAB_X[app][tab]
        require(contact.startswith(f'[touch] down x={x} y=788 id=0\n')
                and contact.count('[touch] direct phase=3 setters=') == 1
                and '[touch] switch-action' not in contact, f'wrong or incomplete tap for {tab}')
        hits = re.findall(r'^\[touch\] hit window=[^\n]+', contact, re.M)
        require(len(hits) == 1 and 'leaf.window=same' in hits[0]
                and re.search(r'\bchain=[^\n]*UITabBarButton', hits[0]) is not None,
                f'tab tap did not hit UITabBarButton in same window: {hits}')


def _extract_kv_int(tail, keys):
    for key in keys:
        m = re.search(rf'(?:^|\s){key}=(\d+)\b', tail)
        if m:
            return int(m.group(1))
    return None


def scene_receipt(app, guest, gpu, control, pid, scale, after, require_vibrant=True, after_release=False):
    require(
        f'[tabbar-visual] accepted single guest pid={pid}\n' in control
        and len(re.findall(r'^\[hostpresent\] client HELLO ', control, re.M)) == 1,
        'missing or replaced private v1 peer',
    )
    require(
        re.search(
            rf'client HELLO {360*scale}x{800*scale} stride=\d+ -> INFO 1440x3200 scale=[\d.]+ session=1$',
            control, re.M,
        ),
        'unmeasured v1 input coordinates',
    )
    require(
        '[ca-layers] armed source=UIWindow.layer snapshot=off' in guest
        and APP_GUEST_MARKERS[app] in guest
        and not re.search(r'\[(?:snapshot|carender)\] frame |output=readback|ClassicToolbarProbe', guest),
        f'wrong guest ({app}) or CPU snapshot/readback output',
    )
    require(
        'direct Android Vulkan HAL vk0:' in gpu
        and re.search(r'^IWM1 device: Turnip Adreno \(TM\) 730 .*Vulkan ', gpu, re.M),
        'no real Turnip Adreno 730 hardware identity',
    )
    offers = re.findall(
        r'^IWM2 AHB negotiated: guest=(\d+) RGBA8 (\d+x\d+) stride=(\d+) buffers=2$',
        gpu, re.M,
    )
    require(
        offers
        and all(int(p) == pid for p, _, _ in offers)
        and offers[-1][1] == f'{360*scale}x{800*scale}'
        and int(offers[-1][2]) >= 360 * scale,
        'wrong AHB owner, size or stride',
    )
    require('pixel_readback=true' not in gpu and 'cpu_readback=true' not in gpu, 'unexpected CPU/pixel readback')
    epoch = gpu[gpu.rfind('IWM2 AHB negotiated:'):]
    completions = re.findall(
        r'^IWC1 complete generation=([1-9]\d*) frame=[1-9]\d* released=\d+ latch_ns=[1-9]\d*',
        epoch, re.M,
    )
    require(completions and len(set(completions)) == 1, 'no ordinary IWC1 completion in current AHB session')

    rendered = {}
    for frame_s, draws_s, tail in re.findall(
        r'^IWM2 layer frame=(\d+) draws=(\d+) output=1 pixel_readback=false([^\n]*)$',
        epoch, re.M,
    ):
        rendered[(int(frame_s), int(draws_s))] = tail

    # Helper op21 registration lines in the current AHB epoch and non-decline guest vibrant traces.
    # Deliberately excludes decline-only "[ca-layers] vibrant list=..." diagnostics.
    helper_op21 = re.findall(r'^IWM2 (?:vibrant(?:[_ -]matrix)?|op21)\b[^\n]*', epoch, re.M)
    guest_vibrant_trace = re.findall(
        r'^\[ca-layers\] (?:native-vibrant|vibrant-matrix|vibrant_matrix)\b[^\n]*',
        guest, re.M,
    )

    accepted = re.findall(
        r'^\[ca-layers\] accepted frame=(\d+) windows=([1-9]\d*) nodes=(\d+) draws=(\d+) textures=(\d+)([^\n]*) output=scanout$',
        guest.rsplit('[touch] direct phase=3 setters=', 1)[-1] if after_release else guest, re.M,
    )
    vibrant_keys = ('vibrant', 'vibrants', 'vibrant_masks', 'vibrant_draws')
    matrix_keys = ('matrices', 'vibrant_matrices')

    matched_without_vibrant = False
    for frame_s, windows_s, nodes_s, draws_s, textures_s, g_tail in reversed(accepted):
        f, d = int(frame_s), int(draws_s)
        if f <= after or d <= 0 or int(textures_s) <= 0 or (f, d) not in rendered:
            continue
        h_tail = rendered[(f, d)]
        backdrops = _extract_kv_int(g_tail, ('backdrops',))
        g_vib = _extract_kv_int(g_tail, vibrant_keys)
        h_vib = _extract_kv_int(h_tail, vibrant_keys)
        g_mat = _extract_kv_int(g_tail, matrix_keys)
        h_mat = _extract_kv_int(h_tail, matrix_keys)

        if require_vibrant:
            if g_vib is not None and h_vib is not None and g_vib != h_vib:
                raise ValueError(f'vibrant draw count mismatch between guest ({g_vib}) and helper ({h_vib})')
            if g_mat == 0 or h_mat == 0 or g_vib is None or h_vib is None or g_vib <= 0 or h_vib <= 0:
                matched_without_vibrant = True
                continue

        return {
            'app_frame': f,
            'windows': int(windows_s),
            'nodes': int(nodes_s),
            'draws': d,
            'textures': int(textures_s),
            'backdrops': 0 if backdrops is None else backdrops,
            'guest_vibrant_draws': g_vib,
            'helper_vibrant_draws': h_vib,
            'guest_vibrant_matrices': g_mat,
            'helper_vibrant_matrices': h_mat,
            'helper_op21_count': len(helper_op21),
            'guest_vibrant_trace_count': len(guest_vibrant_trace),
            'ahb': offers[-1][1],
            'stride_px': int(offers[-1][2]),
            'iwc1_generation': completions[0],
        }

    if matched_without_vibrant:
        raise ValueError('accepted op20 scanout scene lacked matching guest/helper vibrant draw counts')
    raise ValueError('no newer accepted textured guest scene matched to op20 scanout')


class Device:
    def __init__(self, repo, out, app, run):
        self.dev = Path(repo) / 'tools/dev.sh'
        self.out = Path(out)
        self.dir = f'/data/local/tmp/ioswine/tabbar-{app}-{run}'

    def shell(self, command):
        out = subprocess.run(
            [str(self.dev), 'root', f'cd {self.dir} && su 2000 {command}'],
            capture_output=True, text=True, timeout=24, check=True,
        ).stdout
        lines = out.strip().splitlines()
        require(lines and lines[-1] == '[exit 0]', 'stage command failed: ' + command)
        return '\n'.join(lines[:-1])

    def pull(self, name):
        dest = self.out / name
        subprocess.run(
            [str(self.dev), 'pull', f'{self.dir}/{name}', str(dest)],
            capture_output=True, timeout=12, check=True,
        )
        return dest

    def log(self, name):
        return self.pull(name).read_text(errors='replace')


def _link_or_copy(src, dst):
    if dst.exists():
        dst.unlink()
    try:
        os.link(src, dst)
    except OSError:
        dst.write_bytes(src.read_bytes())


def capture(device, app, run, pid, mark, seq, owner, stamp):
    device.shell(f'mkdir request-{seq}')
    device.shell(f'timeout 20 sh wait-meta.sh {seq}')
    meta = device.pull(f'capture-{seq}.meta').read_text().split()
    require(len(meta) == 9 and meta[:3] == [app, run, str(pid)] and meta[5] == str(seq) and meta[7] == mark,
            'foreign app/run/PID/request/watermark')
    display, stack, now = map(int, (meta[3], meta[4], meta[6]))
    require(display > 0 and stack > 0 and now > stamp and owner in (None, (display, stack)),
            'stale or foreign private display identity')
    path = device.pull(f'capture-{seq}.png')
    raster = subprocess.check_output([
        'magick', '-regard-warnings', '-limit', 'width', '360', '-limit', 'height', '800',
        'png:' + str(path), '-depth', '8', 'rgba:-',
    ], timeout=6)
    require(len(raster) == 360 * 800 * 4 and hashlib.sha256(raster).hexdigest() == meta[8],
            'watermarked viewport digest mismatch')
    return path, meta, (display, stack), now


def controller(device, out, app, run, refs, scale, sources_only=False, retry_delay=0.4, max_attempts=8, repeat=False):
    out = Path(out)
    stamp = 0
    seq = 0
    serial = 0
    owner = None
    decisions = []

    pid = int(device.shell('cat guest.pid'))
    require(1 < pid < 2**31, 'bad guest PID')
    mark = hashlib.sha256(f'{app}:{run}:{pid}'.encode()).hexdigest()[:8]

    if repeat:
        require(not sources_only, 'cannot combine a round trip and sources-only')
        home, away = ('library', 'browse') if app == 'aidoku' else ('sources', 'library')
        stages = (home, away, home, away, home)
        max_attempts = min(max_attempts, 4)  # five visits, at most 20 of the receiver's 24 requests
    elif app == 'aidoku':
        stages = ('library',)
    else:
        stages = ('sources',) if sources_only else ('sources', 'library')

    for step, stage in enumerate(stages):
        label = f'{step:02d}-{stage}' if repeat else stage
        last_error = 'no viewport'
        last_diag = None
        last_capture = None
        first_mismatch = None
        limit = time.monotonic() + 35
        decision = None

        if step:
            args = f'{stage} {step}' if repeat else stage
            try:
                device.shell(f'sh gpu-device.sh {app} {run} action {pid} {args}')
            except (OSError, ValueError, subprocess.SubprocessError) as exc:
                # The command may have reached the FIFO. Never retry a tap.
                failure = dict(stage=stage, step=step, run=run, guest_pid=pid, error=str(exc),
                               phase='dispatch', previous_confirmed=decisions[-1]['image'])
                (out / f'failure-{label}.json').write_text(json.dumps(failure, indent=2) + '\n')
                raise

        for _ in range(max_attempts):
            if time.monotonic() >= limit:
                break
            seq += 1
            try:
                path, meta, owner, stamp = capture(device, app, run, pid, mark, seq, owner, stamp)
            except (OSError, ValueError, subprocess.SubprocessError) as exc:
                last_error = str(exc)
                last_diag = {'stage': stage, 'step': step, 'request': seq, 'error': last_error}
                break  # ownership/transport failure: never retry or send another tap
            last_capture = path

            visual = None
            try:
                visual = recognize(refs, viewport(path), app, stage)
                if repeat and decisions:
                    require(meta[8] != decisions[-1]['rgba_sha256'], 'unchanged guest viewport after tab tap')
                # The viewport pixels are already confirmed. If helper/guest logs are
                # still flushing (e.g. idle-reply IWC1 completion on a static screen),
                # recheck logs briefly before spending another capture request.
                log_checks = 4 if retry_delay > 0 else 2
                for check in range(log_checks):
                    try:
                        guest = device.log('guest.log')
                        dispatched(guest, app, stages[1:step+1])
                        evidence = scene_receipt(
                            app, guest, device.log('helper.log'), device.log('control.log'),
                            pid, scale, serial, require_vibrant=True, after_release=repeat and step > 0,
                        )
                        if repeat and decisions:
                            require(evidence['iwc1_generation'] == decisions[0]['scene']['iwc1_generation'],
                                    'replaced GPU scanout generation during navigation')
                        break
                    except ValueError:
                        if check + 1 == log_checks or time.monotonic() >= limit:
                            raise
                        if retry_delay > 0:
                            time.sleep(min(retry_delay, 0.25))
            except (OSError, ValueError, subprocess.SubprocessError) as exc:
                last_error = str(exc)
                last_diag = {'capture': path.name, 'stage': stage, 'step': step, 'request': seq,
                             'app': app, 'run': run, 'guest_pid': pid, 'display': owner[0], 'stack': owner[1],
                             'rgba_sha256': meta[8],
                             'error': last_error, 'visual': getattr(exc, 'diagnostics', visual)}
                (out / f'capture-{seq}.diag.json').write_text(json.dumps(last_diag, indent=2) + '\n')
                if repeat and first_mismatch is None and isinstance(exc, VisualMismatch):
                    first_mismatch = path.name
                    _link_or_copy(path, out / f'first-mismatch-{label}.png')
                    (out / f'first-mismatch-{label}.json').write_text(json.dumps(last_diag, indent=2) + '\n')
                print(f'{app}/{label} capture-{seq}: {last_error}', flush=True)
                if not isinstance(exc, ValueError):
                    break
                if retry_delay > 0:
                    time.sleep(retry_delay)
                continue

            decision = (evidence, visual, path, meta)
            break

        if decision is None:
            if last_capture is not None:
                _link_or_copy(last_capture, out / f'mismatch-{label}.png')
            if last_diag is not None:
                last_diag.update(run=run, guest_pid=pid, first_visual_mismatch=first_mismatch)
                (out / f'failure-{label}.json').write_text(json.dumps(last_diag, indent=2) + '\n')
            raise ValueError(f'{app}/{label}: {last_error}')

        evidence, visual, path, meta = decision
        serial = evidence['app_frame']
        target = out / f'{label}.png'
        _link_or_copy(path, target)
        record = {
            'app': app,
            'stage': stage,
            'run': run,
            'guest_pid': pid,
            'display': owner[0],
            'stack': owner[1],
            'watermark': mark,
            'image': target.name,
            'source_capture': path.name,
            'request': seq,
            'image_timestamp': stamp,
            'rgba_sha256': meta[8],
            'sha256': hashlib.sha256(path.read_bytes()).hexdigest(),
            'visual': visual,
            'scene': evidence,
        }
        if repeat:
            record.update(step=step, verified_taps=step, first_visual_mismatch=first_mismatch)
        with (out / f'{label}.json').open('x') as f:
            json.dump(record, f, indent=2)
            f.write('\n')
        decisions.append(record)
        print(f'CONFIRMED {app}/{stage}: {target} scene={serial}', flush=True)

    return decisions


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('app', choices=['aidoku', 'feather'])
    p.add_argument('run')
    p.add_argument('out', type=Path)
    p.add_argument('repo', type=Path)
    p.add_argument('evidence', type=Path)
    p.add_argument('scale', choices=[3, 4], type=int)
    modes = p.add_mutually_exclusive_group()
    modes.add_argument('--sources-only', action='store_true')
    modes.add_argument('--repeat', action='store_true', help='two verified round trips in one guest session')
    a = p.parse_args()
    try:
        require(re.fullmatch(r'[a-f0-9]{16}', a.run) is not None, 'invalid run id')
        refs = references(a.evidence, a.app, repeat=a.repeat)
        controller(Device(a.repo, a.out, a.app, a.run), a.out, a.app, a.run, refs, a.scale, a.sources_only, repeat=a.repeat)
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        print(f'PRIVATE GPU TABBAR STOP: {exc}', file=sys.stderr)
        sys.exit(1)


if __name__ == '__main__':
    main()
