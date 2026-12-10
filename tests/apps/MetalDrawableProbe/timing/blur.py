"""Check independently composed private-display PNGs of ClassicToolbarProbe."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import statistics
import struct
import subprocess
import sys

from analyze import evidence, require

N = 512  # compare spatial frequencies at the same guest-relative scale for both targets


def capture(path, viewport):
    with path.open('rb') as f:
        hdr = f.read(24)
    require(hdr[:16] == b'\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR' and len(hdr) == 24, 'not a screen PNG')
    w, h = struct.unpack('>II', hdr[16:])
    require(240 <= w < h <= 8192 and w*h <= 18_000_000, 'invalid screen geometry')
    x, y, vw, vh = viewport or (0, 0, w, h)
    require(min(x, y) >= 0 and 240 <= vw < vh and x+vw <= w and y+vh <= h, 'invalid app viewport')
    cmd = ['magick', '-regard-warnings', f'png:{path.resolve()}', '-crop', f'{vw}x{vh}+{x}+{y}',
           '+repage', '-colorspace', 'sRGB', '-alpha', 'off', '-depth', '8']
    # Keep the measured rows at native resolution for the blur reference. The
    # geometry/barcode checks below retain the normalized coordinate system.
    for y_frac in (.43, .50):
        cmd += ['(', '+clone', '-crop', f'{vw}x1+0+{round(y_frac*vh)}', '+repage', '-write', 'rgb:-', '+delete', ')']
    cmd += ['-sample', f'{N}x{N}!', 'rgb:-']
    raw = subprocess.run(cmd, capture_output=True, check=True, timeout=20).stdout
    row = 3*vw
    require(len(raw) == 2*row+3*N*N, 'expected exactly one capture')
    return dict(size=(w, h), rgb=raw[2*row:], rows=(raw[:row], raw[row:2*row]))


def rgb(raw, x, y):
    i = 3*(y*N+x)
    return raw[i:i+3]


def code(raw):
    bits = []
    for i in range(20):
        tile = [v for y in range(374, 387, 4) for x in range(-3, 4, 3)
                for v in rgb(raw, round((.12+.04*i)*N) + x, y)]
        require(max(tile) < 40 or min(tile) > 215, 'unreadable content barcode')
        bits.append(int(max(tile) < 40))
    require(bits[:2] == [1, 0] and bits[-2:] == [0, 1], 'bad content barcode sync/rotation')
    return int(''.join(map(str, bits[2:-2])), 2)


def chroma_row(raw, y):
    return [rgb(raw, x, y)[0] - rgb(raw, x, y)[2] for x in range(N)]


def edges(row):
    return sorted(abs(b-a) for a, b in zip(row, row[1:]))


def material_profile(outside, indexes):
    # The classic light toolbar on a 360pt canvas requests Gaussian(30pt),
    # saturation(1.8), then a light tint. Convolve the actual sharp RGB row at
    # this resolution, not a periodic analytical square wave. At 4x the GPU
    # clamps its reduced 16px edge cell (= 4pt); at 3x it is 16px (= 5.33pt).
    # A sub-cell stripe at an edge must not be extended as a whole blue stripe.
    w = len(outside)
    sigma = 30*w/360
    radius = math.ceil(3*sigma)
    offsets = range(-radius, radius+1)
    kernel = [math.exp(-.5*(i/sigma)**2) for i in offsets]
    total = sum(kernel)
    kernel = [v/total for v in kernel]
    # The two target buffers have different reduced-cell phases. Test both
    # documented boundary footprints; interior sigma/saturation never change.
    for points in (4, 16/3):
        cell = max(1, round(points*w/360))
        channels = []
        for c in range(3):
            row = [pixel[c] for pixel in outside]
            padded = [statistics.mean(row[:cell])]*radius + row + [statistics.mean(row[-cell:])]*radius
            channels.append([math.sumprod(kernel, padded[x:x+len(kernel)]) for x in indexes])
        predicted = []
        for red,green,blue in zip(*channels):
            luma = .2126*red + .7152*green + .0722*blue
            predicted.append([min(255, max(0, luma+1.8*(channel-luma))) for channel in (red,green,blue)])
        yield predicted


def material_matches(model, inside):
    # Estimate the *one neutral white tint* over all three channels and both
    # sides of the mask. No per-channel fitting that could hide missing saturation.
    x = [255-c for pixel in model for c in pixel]
    y = [255-c for pixel in inside for c in pixel]
    gain = sum(a*b for a,b in zip(x,y)) / sum(a*a for a in x)
    errors = sorted(abs(gain*a-b) for a,b in zip(x,y))
    predicted = [red-blue for red, _, blue in model]
    observed = [red-blue for red, _, blue in inside]
    corr = statistics.correlation(predicted, observed)
    return .25 <= gain <= 1.02 and corr >= .97 and errors[math.ceil(.95*len(errors))-1] <= 7


def check_image(raw, rows=None):
    seq = code(raw)
    require(seq > 0, 'blank content ID')
    # Both sides of the mask should retain the same high-contrast, correctly
    # phased background. The side bands inside the toolbar exclude its label.
    outside = chroma_row(raw, round(.43*N))
    below = chroma_row(raw, round(.57*N))
    inside = chroma_row(raw, round(.50*N))
    sides = list(range(14, 214)) + list(range(298, 498))
    phase = (seq % 64) / 32
    correct = []
    for x in sides:
        pos = (x+.5)*8/N - phase
        if abs(pos - round(pos)) > .06:
            sign = 1 if math.floor(pos) % 2 == 0 else -1
            correct.append(sign*outside[x] > 150 and sign*below[x] > 150)
    require(sum(correct) > .97*len(correct) and edges(outside)[-5] > 170, 'outside pattern is stale or not sharp')
    signal = [inside[x] for x in sides]
    lo, hi = min(signal), max(signal)
    require(hi-lo > 24, 'flat/opaque toolbar')
    if rows is None:
        rows = tuple(raw[3*N*y:3*N*(y+1)] for y in (round(.43*N), round(.50*N)))
    sharp, material = (list(struct.iter_unpack('BBB', row)) for row in rows)
    sample = sorted({int((x+.5)*len(sharp)/N) for x in sides})
    observed = [material[i] for i in sample]
    models = material_profile(sharp, sample)
    require(any(material_matches(model, observed) for model in models),
            'toolbar differs from the finite-canvas Gaussian + saturation of the current backdrop')
    steps = [abs(inside[x+1]-inside[x])/(hi-lo) for x in sides]
    mixture = sum(lo+.15*(hi-lo) < v < hi-.15*(hi-lo) for v in signal) / len(signal)
    require(max(steps) < .34 and mixture > .055, 'tint or unblurred edges in toolbar')
    # E label: sample black foreground plus white backing, looking for three
    # horizontal strokes on the right and a left stem. Scaled bounds are not
    # font-specific; a plain checker/stripe or a blurred blob is insufficient.
    ink = set()
    for y in range(238, 275):
        for x in range(228, 284):
            if max(rgb(raw, x, y)) < 65:
                ink.add((x, y))
    require(ink, 'missing toolbar glyph')
    xs, ys = zip(*ink)
    x0, x1, y0, y1 = min(xs), max(xs), min(ys), max(ys)
    require(5 <= x1-x0 <= 36 and 6 <= y1-y0 <= 30, 'bad glyph extent')
    right = round(x0+.65*(x1-x0))
    strokes = [(right, y) in ink for y in range(y0, y1+1)]
    require(sum(b and not a for a, b in zip([False]+strokes, strokes)) == 3, 'E strokes missing')
    # A hinted UIKit glyph can split a crisp stem edge across pixels (e.g.
    # white -> 124 -> 14 -> black); no one adjacent jump need exceed 145.
    # Measure the white-to-black edge width along its stationary left stem.
    widths = []
    for y in range(y0, y1+1):
        blacks = [x for x in range(x0-1, right) if rgb(raw, x, y)[1] < 32]
        if blacks:
            left = blacks[0]
            whites = [x for x in range(x0-8, left) if rgb(raw, x, y)[1] > 223]
            if whites:
                widths.append(left-whites[-1])
    require(len(widths) >= .7*(y1-y0+1) and statistics.median(widths) <= 4,
            'toolbar glyph has no sharp high-contrast stem')
    return seq, signal


def verify(screens, viewport, guest, gpu):
    require(3 <= len(screens) <= 12, 'supply 3–12 ordered private compositor images')
    previous = None
    seen = set()
    rendered = set(gpu.values())
    ids = []
    for path in screens:
        image = capture(path, viewport)
        digest = hashlib.sha256(image['rgb']).digest()
        require(digest not in seen, 'duplicate capture')
        seen.add(digest)
        seq, signal = check_image(image['rgb'], image['rows'])
        require(guest.get(seq) == seq and (seq, seq) in rendered, 'captured content lacks same-run guest / GPU blur receipt')
        if previous:
            require(image['size'] == previous[0] and seq > ids[-1], 'capture geometry changed or frame ID reversed')
            require(statistics.mean(abs(a-b) for a, b in zip(signal, previous[1])) >= 5,
                    'stationary/interchangeable backdrop: sample further-apart phases')
        previous = (image['size'], signal)
        ids.append(seq)
    return ids


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('screens', type=Path, nargs='+', help='only private test surface compositor output')
    parser.add_argument('--run', required=True)
    parser.add_argument('--guest', type=Path, required=True)
    parser.add_argument('--gpu', type=Path, required=True)
    parser.add_argument('--viewport', type=int, nargs=4, metavar=('X', 'Y', 'W', 'H'))
    a = parser.parse_args()
    ids = verify(a.screens, a.viewport, evidence(a.guest, a.run, 'IWSCENE'), evidence(a.gpu, a.run, 'IWGPU'))
    print(json.dumps({'classic_toolbar_content_ids': ids, 'result': 'scoped capture pixel checks passed; no physical FPS'}))


if __name__ == '__main__':
    try:
        main()
    except (ValueError, OSError, subprocess.SubprocessError) as exc:
        sys.exit(f'NO VISUAL PASS: {exc}')
