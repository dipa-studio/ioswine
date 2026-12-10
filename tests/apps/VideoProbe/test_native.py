"""Host controls for the phone's actual listener and the independent display gate (no phone/QEMU)."""
import argparse
from contextlib import contextmanager
import hashlib
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile

import numpy as np

from host_test import check_container, check_wire, media_url
from gles_inputs import LEGACY, PLIST, probe_inputs
from stage_fixture import stage
from verify_native import GL, LOAD, REFERENCE, player_number, raster, reference_chrome, verify

HERE = Path(__file__).resolve().parent
RUN = '09abcdef12345678'
PID = 1234


@contextmanager
def listener(classes, fixture, port, connections=128, seconds=15):
    cmd = ['java','-cp',str(classes),'org.ioswine.tests.video.ClockServer',str(fixture),str(port),str(connections),str(seconds)]
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True) as server:
        try:
            line = server.stdout.readline().strip()
            assert line.startswith('loopback port='), line
            yield int(line.split('=')[1]),server
        finally:
            server.terminate(); server.wait(timeout=3)


def png(path, rgba):
    subprocess.run(['magick','-size','360x800','-depth','8','rgba:-','PNG32:'+str(path)],
                   input=rgba.tobytes(), check=True, timeout=5)


def expect_fail(fn, reason):
    try: fn()
    except ValueError as exc:
        assert reason in str(exc), (reason,exc)
    else: raise AssertionError('false pass: '+reason)


def host_oracle(out, ref, records, native):
    base = raster(ref,reference=True)
    template = reference_chrome(ref)
    video = subprocess.check_output(['ffmpeg','-nostdin','-v','error','-i',str(out/'payload/fixture/clock.mp4'),
        '-vf','scale=360:203','-map','0:v:0','-threads','1','-pix_fmt','rgb24','-f','rawvideo','-'],timeout=12)
    frames = np.frombuffer(video,np.uint8).reshape((96,203,360,3))

    def composite(n):
        image = base.copy(); image[:203,:,:3] = frames[n]
        return image

    for n in range(96): assert player_number(composite(n),template) == (n,n%24<6)
    expect_fail(lambda: player_number(base,template),'clock field')
    thumb = base.copy(); thumb[:203,:,:3] = (10,158,190)
    expect_fail(lambda: player_number(thumb,template),'clock field')
    band = composite(3); band[:22,:,:3] = (15,34,49)
    expect_fail(lambda: player_number(band,template),'band disagrees')
    no_chrome = composite(3); no_chrome[203:,:,:3] = 255
    expect_fail(lambda: player_number(no_chrome,template),'no matching Yattee')

    # Explicit stand-ins for device provenance/CA. GLES/motion/source and the
    # two UIKit contacts are from the archived mpv replay; never report these
    # composed host control PNGs as native evidence.
    stage_dir = f'/data/local/tmp/ioswine/tabbar-yattee-{RUN}'
    (out/'binding').write_text(f'{RUN} {PID} net:[10] net:[11] f216d3f470643359884041c1d1a2a72e\n')
    (out/'display.log').write_text(f'owned display=4 stack=5 app=yattee run={RUN} guest={PID}\n')
    (out/'control.log').write_text(f'[tabbar-visual] accepted single guest pid={PID}\n'
        '[hostpresent] client HELLO 1080x2400 stride=4320 -> INFO 1440x3200 scale=1.33 session=1\n')
    (out/'gles.log').write_text(f'gles-helper: IWG1 listening: {stage_dir}/g.sock (EGL 1.5 (default) | Qualcomm | Adreno (TM) 730 | OpenGL ES 3.2)\n')
    clip = out/'payload/fixture/clock.mp4'; size = clip.stat().st_size
    shutil.copyfile(records/'http.log',out/'http.log')
    # The encoder version is free to change the byte count.
    archived = (out/'http.log').read_text().split('GET /clock.mp4')[0]
    (out/'http.log').write_text(archived+f'GET /clock.mp4 206 {size} B bytes 0-{size-1}/{size}\n')
    inputs = (native/'device.log').read_text().splitlines()
    gles = next(line.split()[0] for line in inputs if line.endswith('  helper'))
    plugin = next(line.split()[0] for line in inputs if line.endswith('/IOSwineGLEngine'))
    fake_sha = hashlib.sha256(b'host control artifact').hexdigest()
    clip_sha = hashlib.sha256(clip.read_bytes()).hexdigest()
    generic = ''.join(f'{fake_sha}  ./{name}\n' for name in ('helper','kernel.dylib','loader','pcm-sink'))+f'{clip_sha}  ./fixture/clock.mp4\n'
    (out/'SHA256SUMS').write_text(generic+''.join(f'{sha}  ./{name}\n' for name,sha in LEGACY.items()))
    (out/'artifacts.sha256').write_text(generic.replace('  ./','  ')+
        'eed01f9d9c3bacac8861681cccfd701f589fe81dcc4bf3565731683afdf387af  /data/local/tmp/ioswine/Yattee.app/Yattee\n'
        '83023ec712cd4cac4f544cdaf063f87403508ac3e44828bc44a4a98a1d0fca35  /data/local/tmp/ioswine/Yattee.app/Info.plist\n'
        f'{gles}  gles-helper\n{plugin}  root/System/Library/Extensions/IOSwineGLEngine.bundle/IOSwineGLEngine\n{LEGACY[PLIST]}  {PLIST}\n')
    real = (records/'feed/guest.log').read_text(errors='replace')
    tap = real.index('[touch] down x=180 y=776'); load = real.index(LOAD)
    # Strip the explicitly invalid PC renderer; actual full PC logs are a negative control below.
    first = real[:real.index(GL+'gliPresentViewES\n',real.index(GL+'glDrawArrays',load))+len(GL+'gliPresentViewES\n')]
    guest = '[ca-layers] armed source=UIWindow.layer snapshot=off\n'+'\n'.join(line for line in first[tap:].splitlines() if not line.startswith('[snapshot]'))+'\n'
    gpu = (f'IWM1 listening: {stage_dir}/iwm.sock\ndirect Android Vulkan HAL vk0: private.so\n'
           'IWM1 device: Turnip Adreno (TM) 730 | Mesa | Vulkan 1.4\n'
           f'IWM2 AHB negotiated: guest={PID} RGBA8 1080x2400 stride=1088 buffers=2\n')
    mark = hashlib.sha256(f'yattee:{RUN}:{PID}'.encode()).hexdigest()[:8]

    def receipt(i, img):
        png(out/f'capture-{i}.png',img)
        (out/f'capture-{i}.meta').write_text(f'yattee {RUN} {PID} 4 5 {i} {i*1000} {mark} {hashlib.sha256(img.tobytes()).hexdigest()}\n')

    timeline = []
    for i,img in enumerate((base,thumb,composite(3),composite(14)),1):
        receipt(i,img)
        guest += f'[ca-layers] accepted frame={i} windows=1 nodes=42 draws=11 textures=4 backdrops=0 output=scanout\n'
        gpu += f'IWM2 layer frame={i} draws=11 output=1 pixel_readback=false scene_commands=0000\nIWC1 complete generation=20 frame={i} released=0 latch_ns=100\n'
        timeline.append(f'{i} {len(guest.encode())} {len(gpu.encode())}\n')
        # A new presented, drawn and uploaded video frame before the next request.
        guest += ''.join(GL+line+'\n' for line in ('glTexSubImage2D(0, 0, 640, 360)','glTexSubImage2D(0, 0, 320, 180)',
            'glTexSubImage2D(0, 0, 320, 180)','glDrawArrays(0x4, 0x6)','gliPresentViewES'))
    (out/'guest.log').write_text(guest); (out/'helper.log').write_text(gpu); (out/'timeline').write_text(''.join(timeline))
    check = lambda: verify(out,RUN,ref)
    assert [frame['number'] for frame in check()['frames']]==[3,14]
    receipt(4,composite(3)); expect_fail(check,'no advancing player'); receipt(4,composite(14))
    receipt(3,composite(26)); expect_fail(check,'no advancing player'); receipt(3,composite(3))
    receipt(3,base); receipt(4,base); expect_fail(check,'no advancing player'); receipt(3,composite(3)); receipt(4,composite(14))

    def change(path, old, new, reason):
        p = out/path; original = p.read_text(); assert old in original
        p.write_text(original.replace(old,new)); expect_fail(check,reason); p.write_text(original)

    change('capture-4.meta',str(PID)+' 4 5',str(PID+1)+' 4 5','wrong capture')
    change('capture-4.meta',' 4000 ',' 3000 ','stale ImageReader')
    change('capture-4.meta',(out/'capture-4.meta').read_text().split()[-1],'0'*64,'digest mismatch')
    change('helper.log','guest=1234','guest=9999','wrong AHB owner')
    change('helper.log','IWC1 complete','IWC1 inactive','no ordinary IWC1 completion')
    change('control.log','session=1','session=2','unmeasured v1 input coordinates')
    change('capture-3.meta',RUN,'f'*16,'wrong capture')
    change('guest.log','glDrawArrays(0x4, 0x6)','glNoDraws   (0x4, 0x6)','missing YUV, draw or present')
    change('http.log','GET /clock.mp4 206','HEAD /clock.mp4 200','media range transfer')
    change('binding','net:[11]','net:[10]','shared network namespace')
    # Splicing the CPU snapshot renderer into an otherwise positive run fails.
    change('guest.log','[ca-layers] armed source=UIWindow.layer snapshot=off','[snapshot] frame 57                     ','CPU snapshot/readback')
    from verify_native_av import verify_av
    expect_fail(lambda: verify_av(out,RUN,ref),'wrong native probe mode')
    (out/'binding').write_text((out/'binding').read_text().rstrip()+' av\n')
    (out/'audio.log').write_text(f'listening {stage_dir}/clock.iswa\npeer session=1 pid={PID+1} uid=2000\n')
    expect_fail(lambda: verify_av(out,RUN,ref),'wrong ISWA peer')
    expect_fail(check,'wrong native probe mode')
    # As with the synthetic display receipts above, these are host-only stand-ins.
    (out/'audio.log').write_text(f'listening {stage_dir}/clock.iswa\npeer session=1 pid={PID} uid=2000\n'
                                 'open session=1 rate=48000 channels=2 format=1\n')
    raw = subprocess.check_output(['ffmpeg','-nostdin','-v','error','-i',clip,'-map','0:a:0','-ac','2','-f','s16le','-'],timeout=10)
    pcm = out/'audio-1.pcm'; pcm.write_bytes(raw)
    combined = verify_av(out,RUN,ref)
    assert combined['audio']['peer_pid']==combined['guest'] and combined['mode']=='private-av' and len(combined['audio']['bursts'])==4
    pcm.write_bytes(bytes(len(raw))); expect_fail(lambda: verify_av(out,RUN,ref),'no four')
    print('Host-only pixel controls: decoded clock 00..95; both bands, player chrome, same-load 03 -> 14; frozen/black/thumbnail, wrong owner, missing media/GPU and stale captures rejected.')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('evidence_build',type=Path); p.add_argument('--gles-manifest',type=Path); args=p.parse_args()
    build = HERE.parents[2]/'build'; build.mkdir(exist_ok=True)
    ref = args.evidence_build/REFERENCE
    with tempfile.TemporaryDirectory(dir=build) as tmp:
        out=Path(tmp); (out/'payload').mkdir(); fixture=out/'payload/fixture'
        if args.gles_manifest:
            manifest = args.gles_manifest.resolve()
            pair = probe_inputs(manifest)
            copied = out/manifest.parent.name; copied.mkdir()
            for name in ('device.log','guest.log','helper.log'): shutil.copyfile(manifest.parent/name,copied/name)
            candidate = copied/'device.log'; assert probe_inputs(candidate)==pair
            old = candidate.read_text(); candidate.write_text(old.replace('[exit 0]','[exit 1]'))
            expect_fail(lambda: probe_inputs(candidate),'completed zeus')
            candidate.write_text(old+old); expect_fail(lambda: probe_inputs(candidate),'invalid or duplicate')
            candidate.write_text(old.replace('/Info.plist','/other')); expect_fail(lambda: probe_inputs(candidate),'incomplete GLESProbe')
            candidate.write_text(old); (copied/'guest.log').write_text('GLESProbe: PASS\n')
            expect_fail(lambda: probe_inputs(candidate),'triangle=ok')
            print('GLESProbe: passed real manifest and Adreno controls; failed/duplicated/incomplete/unwitnessed evidence rejected.')
        with socket.socket() as sock:
            sock.bind(('127.0.0.1',0)); port=sock.getsockname()[1]
        stage(fixture,port)
        subprocess.run(['javac','--release','8','-d',str(out),str(HERE/'ClockServer.java')],check=True)
        key,size=check_container(fixture/'clock.mp4')
        with listener(out,fixture,port):
            assert media_url(port) == f'http://127.0.0.1:{port}/clock.mp4'
            check_wire(port,(fixture/'clock.mp4').read_bytes(),key,size)
        with listener(out,fixture,0,connections=1) as (port,server):
            with socket.create_connection(('127.0.0.1',port),timeout=2): pass
            assert server.wait(timeout=3)==0
        with listener(out,fixture,0,seconds=1) as (port,server):
            with socket.create_connection(('127.0.0.1',port),timeout=2): assert server.wait(timeout=3)==0
        print('Actual device listener (host JVM): loopback manifest/detail/media, range wire bytes, HEAD, 416, connection limit and wall deadline passed.')
        host_oracle(out,ref,ref.parents[1],args.evidence_build/'iwgles-lsdGL4lf')


if __name__ == '__main__': main()
