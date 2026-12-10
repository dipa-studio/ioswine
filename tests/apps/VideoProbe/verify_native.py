"""Check Yattee's two-digit clock in the composited 360x800 ImageReader viewport."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

import numpy as np

from generate import CELL, DIGITS, FPS, HEIGHT, SECONDS, WIDTH
from gles_inputs import PLIST, digests, expected_inputs

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'TabBarVisual'))
from tabbar_visual import require, scene_receipt


REFERENCE = '081-yattee-mpv-profile-Q4jmgwWl/feed/clock-a.png'
REFERENCE_SHA = '082892206eba8820f33203520a7135602d0fe325e9e6bbc80091fefd72e90280'
LOAD = '[Yattee] loadfile -- [Optional("http://127.0.0.1:18780/clock.mp4")'
GL = '[ioswine-gles] '
SCENE = re.compile(r'^\[ca-layers\] accepted frame=(\d+) ', re.M)


def raster(path, reference=False):
    # Only the PC reference gets resized. Never resize or crop an input into
    # a plausible guest viewport before checking the receiver's RGBA digest.
    args = ['-filter', 'box', '-resize', '360x800!'] if reference else []
    raw = subprocess.check_output(['magick', '-regard-warnings', '-limit', 'width', '720' if reference else '360',
        '-limit', 'height', '1600' if reference else '800', 'png:'+str(path), '-format', '%w %h\n', '-write',
        'info:-', *args, '-depth', '8', 'rgba:-'], timeout=8)
    size, _, pixels = raw.partition(b'\n')
    require(size == (b'720 1600' if reference else b'360 800') and len(pixels) == 360*800*4, 'wrong viewport')
    return np.frombuffer(pixels, np.uint8).reshape(800, 360, 4)


def reference_chrome(path):
    require(hashlib.sha256(path.read_bytes()).hexdigest() == REFERENCE_SHA, 'wrong real Frame Clock player reference')
    # The reference's video rectangle is black; only match the actual app below it.
    return raster(path, reference=True)[:, :, :3].max(axis=2) < 183


def player_number(image, reference):
    ink = image[:, :, :3].max(axis=2) < 183
    for x, y, right, bottom in [(16,208,175,229), (68,238,183,256)]:  # Title and Fixture Channel
        ref = reference[y:bottom, x:right]
        best = 0.0
        for dy in range(-2,3):
            for dx in range(-2,3):
                area = ink[y+dy:bottom+dy, x+dx:right+dx]
                best = max(best, 2*np.count_nonzero(ref & area) / max(1, area.sum()+ref.sum()))
        require(best >= .58, 'no matching Yattee player title/channel below video')

    return clock_number(image[:203, :, :3])


def clock_number(player):
    # The measured compact player is full-width, 360x203, at the top. Ignore
    # antialiased edges, but require the interior of every ON and OFF glyph cell.
    rgb = player.astype(np.int16)
    r,g,b = rgb.transpose(2,0,1)
    white = (rgb.min(axis=2) >= 180) & (rgb.max(axis=2)-rgb.min(axis=2) < 36)
    blue = (r < 51) & (g < 77) & (b < 94) & (b-r > 12) & (g-r > 4)
    yellow = (r > 170) & (g > 122) & (b < 105) & (r-g > 10)

    def area(mask, left, top, right, bottom):
        return mask[round(top*203/HEIGHT):round(bottom*203/HEIGHT),
                    round(left*360/WIDTH):round(right*360/WIDTH)].mean()

    for left,right in [(16,148),(492,624)]:
        require(area(blue,left,74,right,282) > .84, 'missing dark-blue clock field')
    digits = ''
    for origin in (180,340):
        rows = []
        for row in range(5):
            bits = ''
            for col in range(3):
                x, y = origin + CELL*col, 80 + CELL*row
                box = x+8,y+8,x+CELL-8,y+CELL-8
                if area(white, *box) > .76:
                    bits += '1'
                elif area(blue, *box) > .76:
                    bits += '0'
                else:
                    raise ValueError('obscured or incorrect glyph cell')
            rows.append(bits)
        glyph = ' '.join(rows)
        require(glyph in DIGITS, 'not a fixture glyph')
        digits += str(DIGITS.index(glyph))
    n = int(digits)
    require(n < FPS*SECONDS, 'clock outside fixture')
    band = n % (2*FPS) < FPS//2
    require(area(yellow if band else blue, 12,7,628,34) > .84, f'band disagrees with clock {digits}')
    return n, band


def transfer(http, size):
    at = 0
    for path in ('/locations.json','/api/v1/trending','/api/v1/videos/ioswine0080'):
        match = re.search(r'^GET '+re.escape(path)+r' 200 [1-9]\d* B$', http[at:], re.M)
        require(match, 'missing/out-of-order fixture GET '+path)
        at += match.end()
    spans = []
    for length,start,end,total in re.findall(r'^GET /clock\.mp4 206 (\d+) B bytes (\d+)-(\d+)/(\d+)$',http[at:],re.M):
        n,a,b,total = map(int,(length,start,end,total))
        require(total==size and 0<=a<=b<size and n==b+1-a, 'incorrect media range receipt')
        spans.append((a,b+1))
    covered = 0
    for left,right in sorted(spans):
        require(left<=covered, 'gap in HTTP 206 media bytes'); covered=max(covered,right)
    require(covered==size and spans, 'no full media range transfer')


def contacts(guest):
    touches = re.split(r'^\[touch\] down x=',guest,flags=re.M)[1:]
    require(len(touches)==2, 'expected exactly the two private taps')
    for text,point,view in zip(touches,('180 y=776','180 y=151'), ('UITabBar','ScrollView')):
        require(text.startswith(point+' id=0\n') and '[touch] up x='+point+' id=0' in text and
                '[touch] direct phase=3 setters=' in text and re.search(r'^\[touch\] hit window=[^\n]*leaf.window=same[^\n]*'+view,text,re.M),
                'missing normal UIKit hit and release at '+point)


def playback(guest, gpu, control, pid):
    require(LOAD in guest and GL+'gles-client: connected IWG1' in guest, 'no real mpv load and EGL connection')
    drawables = re.findall(r'^\[ioswine-gles\] gliBindViewES OK (\d+)x(\d+) .*src=native$', guest, re.M)
    require(any(int(w) in (1080, 1440) and abs(int(h)-int(w)*HEIGHT/WIDTH) <= 2 for w,h in drawables),
            'no compact native GLES drawable')
    load_start = guest.rfind(LOAD)
    epoch = guest[load_start:]
    require('[Yattee] RECEIVED  event: file-loaded' in epoch, 'mpv has not loaded this file')
    counts = {key: epoch.count(GL+line+'\n') for key,line in (
        ('y','glTexSubImage2D(0, 0, 640, 360)'),('uv','glTexSubImage2D(0, 0, 320, 180)'),
        ('draws','glDrawArrays(0x4, 0x6)'),('presents','gliPresentViewES'))}
    require(counts['y'] and counts['uv']>=2 and counts['draws'] and counts['presents'], 'missing YUV, draw or present')
    # Only accept a CA scene submitted after the first actual video draw and
    # present in this mpv load, corroborated by the same serial/draws on op20.
    first_draw = guest.index(GL+'glDrawArrays(0x4, 0x6)', load_start)
    presented = guest.find(GL+'gliPresentViewES\n', first_draw)
    require(presented >= 0, 'no post-draw present')
    submitted = guest[first_draw:]
    require('gliPresentViewES FAIL' not in submitted and 'gliPresentViewES: no bound drawable' not in submitted,
            'rejected or deferred video present')
    prior = SCENE.findall(guest[:presented])
    scene = scene_receipt('yattee', guest, gpu, control, pid, 3, int(prior[-1]) if prior else 0, require_vibrant=False)
    return {'load':guest.count(LOAD), **counts, 'scene':scene['app_frame'], 'generation':scene['iwc1_generation']}


def check_inputs(out, mode):
    artifacts = digests((out/'artifacts.sha256').read_text().splitlines())
    app = '/data/local/tmp/ioswine/Yattee.app/'
    expected = {app+'Yattee':'eed01f9d9c3bacac8861681cccfd701f589fe81dcc4bf3565731683afdf387af',
                app+'Info.plist':'83023ec712cd4cac4f544cdaf063f87403508ac3e44828bc44a4a98a1d0fca35'}
    staged = digests((out/'SHA256SUMS').read_text().splitlines())
    gles = expected_inputs(out)
    require(all(staged.get(name) == sha for name,sha in gles.items()), 'wrong staged GLESProbe artifacts')
    expected.update(gles)
    if mode=='video' and not (out/'gles-probe').exists() and PLIST not in artifacts:
        del expected[PLIST]  # The legacy device receipt only hashed this plist at extraction.
    names = ['loader','kernel.dylib','helper','fixture/clock.mp4']
    if mode == 'av': names.append('pcm-sink')
    for name in names:
        require(name in staged, 'missing staged digest: '+name)
        expected[name] = staged[name]
    require(all(artifacts.get(name)==sha for name,sha in expected.items()), 'wrong Yattee or staged playback artifacts')
    clip = out/'payload/fixture/clock.mp4'
    require(hashlib.sha256(clip.read_bytes()).hexdigest()==expected['fixture/clock.mp4'], 'wrong local clock.mp4')
    return clip.stat().st_size


def verify(out, run, reference, mode='video'):
    require(re.fullmatch('[0-9a-f]{16}',run), 'invalid expected run')
    bind = (out/'binding').read_text().split()
    if len(bind)==5: bind.append('video')  # Legacy visual-only runs.
    require(len(bind)==6 and bind[5]==mode, 'wrong native probe mode')
    require(bind[0]==run and bind[2]!=bind[3] and
            all(re.fullmatch(r'net:\[\d+\]',ns) for ns in bind[2:4]) and bind[4]=='f216d3f470643359884041c1d1a2a72e',
            'wrong run, shared network namespace or cache UUID')
    pid = int(bind[1])
    require(1 < pid < 2**31, 'invalid guest PID')
    size = check_inputs(out, mode)
    owner = re.findall(r'^owned display=(\d+) stack=(\d+) app=yattee run='+run+r' guest='+str(pid)+r'$',
                       (out/'display.log').read_text(), re.M)
    require(len(owner)==1 and min(map(int,owner[0]))>0, 'missing identical guest grant on a private display')
    mark = hashlib.sha256(f'yattee:{run}:{pid}'.encode()).hexdigest()[:8]
    stage = f'/data/local/tmp/ioswine/tabbar-yattee-{run}'
    gles = (out/'gles.log').read_text()
    require(f'gles-helper: IWG1 listening: {stage}/g.sock (EGL ' in gles and
            ' | Qualcomm | Adreno (TM) 730 | OpenGL ES ' in gles, 'missing private Adreno EGL helper')
    transfer((out/'http.log').read_text(), size)
    control = (out/'control.log').read_text()
    guest = (out/'guest.log').read_bytes(); gpu = (out/'helper.log').read_bytes()
    contacts(guest.decode(errors='replace'))
    require(gpu.count(b'IWM2 AHB negotiated:')==1 and ('IWM1 listening: '+stage+'/iwm.sock').encode() in gpu,
            'replaced or foreign CA helper session')
    reference = reference_chrome(reference)
    matches = []; pair = None; stamp = 0; last = 'no post-grant sample'; offsets = (0,0)
    for seq,row in enumerate((out/'timeline').read_text().splitlines(),1):
        idx,g,m = map(int,row.split())
        require(seq==idx<=24 and offsets[0]<=g<=len(guest) and offsets[1]<=m<=len(gpu), 'invalid capture/log boundary')
        offsets = g,m
        meta = (out/f'capture-{seq}.meta').read_text().split()
        require(len(meta)==9 and meta[:6]==['yattee',run,str(pid),*owner[0],str(seq)] and meta[7]==mark,
                'wrong capture run, PID, display, stack, request or watermark')
        now = int(meta[6]); require(now>stamp, 'stale ImageReader timestamp'); stamp=now
        image = raster(out/f'capture-{seq}.png')
        require(hashlib.sha256(image.tobytes()).hexdigest()==meta[8], 'capture RGBA digest mismatch')
        if seq<3: continue  # Home and Trending precede the fixed card tap.
        try:
            n, band = player_number(image, reference)
            counts = playback(guest[:g].decode(errors='replace'), gpu[:m].decode(errors='replace'), control, pid)
        except ValueError as exc:
            last = str(exc); continue
        current = dict(capture=seq, image=f'capture-{seq}.png', timestamp_ns=now,
                       rgba_sha256=meta[8], glyphs=f'{n:02d}', number=n, band=band, **counts)
        for prior in matches:
            if (pair is None and prior['load']==current['load'] and prior['generation']==current['generation'] and
                    prior['number']<n and prior['band']!=band and all(prior[k]<current[k] for k in ('scene','y','draws','presents'))):
                pair = [prior,current]
        matches.append(current)
    if pair is None:
        try:
            source = playback(guest.decode(errors='replace'), gpu.decode(errors='replace'), control, pid)
        except ValueError as exc:
            source = str(exc)
        numbers = [match['number'] for match in matches]
        raise ValueError(f'no advancing player numbers with both band phases; matched {numbers}; '
                         f'last capture: {last}; final mpv/CA evidence: {source}')
    return dict(mode='video-only',run=run,guest=pid,display=int(owner[0][0]),stack=int(owner[0][1]),network=bind[3], frames=pair)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('out',type=Path); p.add_argument('run'); p.add_argument('reference',type=Path)
    a = p.parse_args()
    try:
        print(json.dumps(verify(a.out,a.run,a.reference),indent=2))
    except (OSError,ValueError,subprocess.SubprocessError) as e:
        sys.exit(f'PRIVATE VIDEO STOP: {e}')
