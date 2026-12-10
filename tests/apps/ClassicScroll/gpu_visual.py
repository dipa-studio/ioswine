"""Guard real Yattee actions using the independent watermarked Android viewport and matching op20 logs."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

import numpy as np
from pixels import View, dice, offset, read, reference

HOME_HASH = 'dc5b341139af3c061277f8f7dca85ffe71a143d7108932f7177c20553ee3f243'
SETTINGS_HASH = '302a60f4a798d31a8a87b1e06a3441ace05016285f34cade429dbb6586240c86'
REGIONS = {
    'home': [(3, 2, 25, 20), (66, 2, 111, 20), (17, 32, 163, 51), (78, 375, 101, 399)],
    'settings': [(6, 41, 82, 61), (36, 67, 80, 82), (36, 91, 81, 103), (36, 134, 82, 215)],
}


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def references(build):
    refs = {'browsing': reference(build/'071-yattee/pc-after/shot-2.png')}
    for key, rel, sha in [('home','presenter/home.png',HOME_HASH), ('settings','after-release/settings.png',SETTINGS_HASH)]:
        path = build/'071-yattee'/rel
        require(hashlib.sha256(path.read_bytes()).hexdigest() == sha, 'wrong reference: '+str(path))
        refs[key] = read(path)
    return refs


def viewport(path):
    p = subprocess.run(['magick','-regard-warnings','-limit','width','360','-limit','height','800','png:'+str(path),
        '-format','%w %h\n','-write','info:-','-filter','box','-resize','180x400!','-depth','8','rgb:-'],
        capture_output=True,check=True,timeout=6)
    size, _, raw = p.stdout.partition(b'\n')
    require(size == b'360 800' and len(raw) == 180*400*3, 'wrong private guest viewport')
    rgb = np.frombuffer(raw,np.uint8).reshape(400,180,3).astype(np.int16)
    r,g,b = rgb.transpose(2,0,1)
    return View(360,800,0,0,rgb.max(axis=2)<158,(g>r+45)&(g>b+18))


def region_score(ref, image, box):
    x,y,right,bottom = box
    target = ref.ink[y:bottom,x:right]
    # Allow the different GPU and snapshot sample grids a one-pixel phase.
    return float(max(dice(target,image.ink[y+dy:bottom+dy,x+dx:right+dx]) for dy in (-1,0,1) for dx in (-1,0,1)))


def recognize(refs, image, stage, previous=0):
    if stage in REGIONS:
        scores = [region_score(refs[stage],image,box) for box in REGIONS[stage]]
        require(min(scores)>=.54 and sum(scores)/len(scores) >= .66,
                f'{stage} text/icons mismatch: {[round(s,2) for s in scores]}')
        return {'region_scores': scores}
    ref = refs['browsing']
    shift = offset(ref,image)  # labelled rows, fixed Back item AND visible switch states
    if stage == 'browsing':
        require(abs(shift)<=2 and region_score(ref,image,(7,41,91,60)) >= .66,'not at Browsing top')
    elif stage == 'moved':
        require(35 <= shift <= 118, f'no substantial forward row displacement: {shift}')
    else:
        require(-2 <= shift <= previous-15, f'no substantial reverse row displacement: {previous} -> {shift}')
    return {'list_offset_at_180x400':shift}


def dispatched(guest, stage):
    contacts=re.split(r'(?=^\[touch\] down x=)',guest,flags=re.M)[1:]
    expected={'home':0,'settings':1,'browsing':2,'moved':3,'returned':4}[stage]
    require(len(contacts)==expected, 'expected exactly the private controller contacts')
    if not expected: return 0
    last=contacts[-1]
    start={'settings':(41,31),'browsing':(307,143),'moved':(76,500),'returned':(76,300)}[stage]
    require(last.startswith(f'[touch] down x={start[0]} y={start[1]} id=0\n') and
            '[touch] direct phase=3 setters=' in last and '[touch] switch-action' not in last,
            'wrong or incomplete delivered touch, or switch action')
    hits=re.findall(r'^\[touch\] hit window=[^\n]+',last,re.M)
    require(len(hits)==1 and 'leaf.window=same' in hits[0] and 'UISwitch' not in hits[0], 'wrong hit window/accessory')
    if stage=='settings':
        require('BarItem' in hits[0], 'Home tap missed the settings toolbar item')
    else:
        require('CollectionView' in hits[0] and 'ListCell' in hits[0], 'contact missed the list')
    if stage in ('moved','returned'):
        require('[touch] hid-built move ' in last, 'no real delivered move')
    releases = re.findall(r'^\[touch\] hid-built up nx=\d+ ny=\d+ id=0 wire_ts=([1-9]\d*)$', last, re.M)
    require(len(releases) == 1, 'missing or repeated monotonic input release')
    return int(releases[0])


def scene_receipt(guest, gpu, control, pid, scale, after, credits=1, after_action=False):
    require(f'[classic-scroll] accepted single guest pid={pid}\n' in control and
            len(re.findall(r'^\[hostpresent\] client HELLO ',control,re.M)) == 1, 'missing or replaced private v1 peer')
    require(re.search(rf'client HELLO {360*scale}x{800*scale} stride=\d+ -> INFO 1440x3200 scale=[\d.]+ session=1$',control,re.M),
            'unmeasured v1 input coordinates')
    require('[ca-layers] armed source=UIWindow.layer snapshot=off' in guest and '[Yattee]' in guest and
            not re.search(r'\[(?:snapshot|carender)\] frame |output=readback|ClassicToolbarProbe',guest),'wrong guest or CPU output')
    require('direct Android Vulkan HAL vk0:' in gpu and re.search(r'^IWM1 device: Turnip Adreno \(TM\) 730 .*Vulkan ',gpu,re.M),
            'no real Turnip hardware identity')
    offers = re.findall(rf'^IWM2 AHB negotiated: guest=(\d+) RGBA8 (\d+x\d+) stride=(\d+) buffers={credits+1}(?: credits={credits})?$', gpu,re.M)
    require(len(offers) == gpu.count('IWM2 AHB negotiated:') == 1 and 'IWC1 two credits declined' not in gpu,
            'scanout session was missing, replaced or downgraded')
    require(offers and all(int(p)==pid for p,_,_ in offers) and offers[-1][1] == f'{360*scale}x{800*scale}' and
            int(offers[-1][2]) >= 360*scale, 'wrong AHB owner, size or stride')
    require('pixel_readback=true' not in gpu and 'cpu_readback=true' not in gpu, 'unexpected readback')
    epoch=gpu[gpu.rfind('IWM2 AHB negotiated:'):]
    completions=re.findall(r'^IWC1 complete generation=([1-9]\d*) frame=[1-9]\d* released=\d+ latch_ns=([1-9]\d*)',epoch,re.M)
    require(completions and len({g for g,_ in completions})==1, 'no ordinary IWC1 completion in the current AHB session')
    rendered = {(int(f),int(d)) for f,d in re.findall(r'^IWM2 layer frame=(\d+) draws=(\d+) output=1 pixel_readback=false ',epoch,re.M)}
    # The guest and op20 helper share the actual submitted frame serial. The
    # independent virtual display image has its own timestamp, not that serial.
    # A swipe can commit its final model frame during contact. Check the
    # independent image against UP, and the renderer against the current DOWN.
    accepted_log = guest.rsplit('[touch] down x=', 1)[-1] if after_action else guest
    accepted = re.findall(r'^\[ca-layers\] accepted frame=(\d+) windows=([1-9]\d*) nodes=(\d+) draws=(\d+) textures=(\d+) [^\n]*backdrops=(\d+)(?: pathClips=\d+)? output=scanout$',accepted_log,re.M)
    for frame, windows, nodes, draws, textures, backdrops in reversed(accepted):
        f,d = int(frame),int(draws)
        if f>after and d>0 and int(textures)>0 and (f,d) in rendered:
            return dict(app_frame=f,windows=int(windows),nodes=int(nodes),draws=d,textures=int(textures),backdrops=int(backdrops),
                        ahb=offers[-1][1],stride_px=int(offers[-1][2]),iwc1_generation=completions[0][0],
                        first_latch_ns=min(int(ts) for _,ts in completions))
    raise ValueError('no newer accepted textured guest scene matched to op20 scanout')


class Device:
    def __init__(self, repo, out, run, timed=False):
        self.dev = repo/'tools/dev.sh'; self.out = out; self.dir = '/data/local/tmp/ioswine/'+('scroll-' if timed else 'yattee-')+run

    def shell(self, command):
        out = subprocess.run([self.dev,'root',f'cd {self.dir} && su 2000 {command}'],capture_output=True,text=True,timeout=24,check=True).stdout
        lines = out.strip().splitlines()
        require(lines and lines[-1]=='[exit 0]', 'stage command failed: '+command)
        return '\n'.join(lines[:-1])

    def pull(self, name, timeout=12):
        dest = self.out/name
        subprocess.run([self.dev,'pull',self.dir+'/'+name,str(dest)],capture_output=True,timeout=timeout,check=True)
        return dest

    def log(self, name):
        return self.pull(name).read_text(errors='replace')


def controller(device, out, run, refs, scale, stop_at_home=False, timing_setup=False):
    stamp=0; seq=0; serial=0; moved=0; owner=None; decisions=[]
    pid=int(device.shell('cat guest.pid'))
    require(1<pid<2**31,'bad guest PID')
    mark=hashlib.sha256(f'{run}:{pid}'.encode()).hexdigest()[:8]
    for stage in ('home','settings','browsing','moved','returned'):
        last='no viewport'; limit=time.monotonic()+30; decision=None
        for attempt in range(4):
            if time.monotonic()>=limit: break
            seq+=1; device.shell(f'mkdir request-{seq}')
            # Host poll is bounded; when a scene stops after an unsupported
            # detail, keep the confirmed previous stage and its raw evidence.
            device.shell(f'timeout 20 sh wait-meta.sh {seq}')
            meta=device.pull(f'capture-{seq}.meta').read_text().split()
            require(len(meta)==8 and meta[0]==run and meta[1]==str(pid) and meta[4]==str(seq) and meta[6]==mark,
                    'foreign run/PID/request/watermark')
            display, stack, now=map(int,(meta[2],meta[3],meta[5]))
            require(display>0 and stack>0 and now>stamp and owner in (None,(display,stack)), 'stale/private display identity changed')
            owner=(display,stack); stamp=now; path=device.pull(f'capture-{seq}.png')
            raster=subprocess.check_output(['magick','-regard-warnings','-limit','width','360','-limit','height','800',
                                            'png:'+str(path),'-depth','8','rgba:-'],timeout=6)
            require(len(raster)==360*800*4 and hashlib.sha256(raster).hexdigest()==meta[7],'watermarked viewport digest mismatch')
            try:
                visual=recognize(refs,viewport(path),stage,moved)
                # The private image is immutable. If the matching IWM logs
                # arrive later, recheck those logs instead of asking the OS to
                # present the same static page again or minting a new stamp.
                for check in range(4):
                    guest=device.log('guest.log')
                    try:
                        release=dispatched(guest,stage)
                        evidence=scene_receipt(guest,device.log('helper.log'),device.log('control.log'),pid,scale,serial,
                                               2 if timing_setup else 1, after_action=bool(decisions))
                        break
                    except ValueError:
                        if check == 3 or time.monotonic() >= limit: raise
                        time.sleep(.25)
                require(now >= evidence['first_latch_ns'] and now > release, 'image predates scanout or delivered action')
                require(not decisions or evidence['iwc1_generation'] == decisions[0]['iwc1_generation'],
                        'capture spans different IWC1 generations')
            except ValueError as e:
                last=str(e); print(f'{stage} capture-{seq}: {last}',flush=True); time.sleep(.25); continue
            decision=(evidence,visual); break
        if decision is None: raise ValueError(stage+': '+last)
        evidence,visual=decision
        serial=evidence['app_frame']; moved=visual.get('list_offset_at_180x400',moved)
        target=out/(stage+'.png'); os.link(path,target)
        decision=dict(run=run,guest_pid=pid,display=display,stack=stack,watermark=mark,
                       image=target.name,request=seq,image_timestamp=stamp,action_up_ns=release,rgba_sha256=meta[7],sha256=hashlib.sha256(path.read_bytes()).hexdigest(),
                      **visual,**evidence)
        with (out/(stage+'.json')).open('x') as f: json.dump(decision,f,indent=2)
        decisions.append(decision); print(f'CONFIRMED {stage}: {target} scene={serial}',flush=True)
        if stage=='returned' or stop_at_home or (timing_setup and stage=='browsing'): break
        device.shell(f'sh gpu-device.sh {run} action {pid} {stage}')
    return decisions


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('run'); p.add_argument('out',type=Path); p.add_argument('repo',type=Path)
    p.add_argument('evidence',type=Path); p.add_argument('scale',choices=[3,4],type=int); p.add_argument('--home-only',action='store_true')
    a=p.parse_args()
    try:
        require(re.fullmatch('[a-f0-9]{16}',a.run),'invalid run')
        controller(Device(a.repo,a.out,a.run),a.out,a.run,references(a.evidence),a.scale,a.home_only)
    except (OSError,ValueError,subprocess.SubprocessError) as exc:
        print(f'PRIVATE GPU STOP: {exc}',file=sys.stderr); sys.exit(1)
