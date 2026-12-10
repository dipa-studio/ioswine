"""Exercise the actual short controller against archived screens and an explicitly software backend."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import numpy as np
from gpu_visual import controller, recognize, references, viewport

RUN='6600011200000304'
PID=453
DIRECT='[touch] direct phase=3 setters=5/5\n'


class SoftwareStage:
    def __init__(self, pictures, out, defect='', buffers=2):
        self.pictures=pictures; self.out=out; self.defect=defect; self.requests=0; self.actions=[]; self.contacts=''; self.buffers=buffers
        self.gpu_reads=0

    def shell(self, command):
        if command=='cat guest.pid': return str(PID)
        action=command.split()
        if action[0]=='mkdir':
            self.requests+=1; assert action[1]==f'request-{self.requests}'; return ''
        if action[0]=='timeout': return ''
        assert action[:5]==['sh','gpu-device.sh',RUN,'action',str(PID)]
        name=action[-1]; self.actions.append(name)
        x,y={'home':(41,31),'settings':(307,143),'browsing':(76,500),'moved':(76,300)}[name]
        text='SwiftUI.UIKitBarItemHost' if name=='home' else '_UICollectionViewListCellContentView>SwiftUI.UpdateCoalescingCollectionView'
        self.contacts+=f'[touch] down x={x} y={y} id=0\n[touch] hit window=UIWindow@1 leaf.window=same responder=UIView chain={text}\n'
        if name in ('moved','browsing'): self.contacts+='[touch] hid-built move nx=211 ny=400 id=0 wire_ts=1000\n'
        self.contacts+=f'[touch] hid-built up nx=211 ny=400 id=0 wire_ts={1000*len(self.actions)+500}\n'+DIRECT
        return ''

    def pull(self, name):
        dest=self.out/name
        index=len(self.actions)
        if self.defect=='wrong settings' and index==1: index=2
        if self.defect=='frozen' and index==3: index=2
        if name.endswith('.meta'):
            mark=hashlib.sha256(f'{RUN}:{PID}'.encode()).hexdigest()[:8]
            if self.defect=='watermark': mark='00000000'
            raster=subprocess.check_output(['magick',self.pictures[index],'-depth','8','rgba:-'])
            digest=hashlib.sha256(raster).hexdigest() if self.defect!='wrong raster' else '0'*64
            stamp=1000*(index+1)+self.requests
            if self.defect=='pre-action image' and self.actions: stamp=1000+self.requests
            if self.defect=='pre-latch image': stamp=100+self.requests
            dest.write_text(f'{RUN} {PID} 3 6 {self.requests} {stamp} {mark} {digest}\n')
        else:
            shutil.copyfile(self.pictures[index],dest)
        return dest

    def log(self, name):
        if name=='control.log':
            return f'[classic-scroll] accepted single guest pid={PID}\n[hostpresent] client HELLO 1080x2400 stride=4320 -> INFO 1440x3200 scale=1.33 session=1\n'
        if name=='guest.log':
            return ('[ca-layers] armed source=UIWindow.layer snapshot=off\n[Yattee] software trace\n'+self.contacts+
                    f'[ca-layers] accepted frame={self.requests} windows=1 nodes=64 draws=18 textures=10 uploaded=1 reused=9 images=9 surfaces=0 stores=0 tinted=5 backdrops=0 output=scanout\n')
        self.gpu_reads+=1
        missing=self.defect=='no op20' or (self.defect=='late receipt' and self.gpu_reads==1)
        generation=11 if self.defect=='new generation' and self.actions else 10
        return (f'direct Android Vulkan HAL vk0: software fixture\nIWM1 device: Turnip Adreno (TM) 730 | Vulkan 1.4\n'
                 f'IWM2 AHB negotiated: guest={PID} RGBA8 1080x2400 stride=1088 buffers={self.buffers}\n'
                 f'IWC1 complete generation={generation} frame=1 released=0 latch_ns=500\n'
                 f'IWM2 layer frame={self.requests} draws={0 if missing else 18} output=1 pixel_readback=false scene_commands=0123456789abcdef\n')


class Tests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.data=tempfile.TemporaryDirectory(dir=BUILD)
        cls.addClassCleanup(cls.data.cleanup)
        cls.root=Path(cls.data.name)
        cls.refs=references(BUILD)
        paths=['071-yattee/presenter/home.png','071-yattee/after-release/settings.png','071-yattee/after-release/1-browsing.png']
        cls.pictures=[]
        for n,source in enumerate(paths):
            path=cls.root/f'original-{n}.png'
            subprocess.run(['magick',BUILD/source,'-filter','box','-resize','360x800!','-strip',path],check=True)
            cls.pictures.append(path)
        raw=subprocess.check_output(['magick',cls.pictures[2],'-depth','8','rgb:-'])
        original=np.frombuffer(raw,np.uint8).reshape(800,360,3)
        for shift in (72,32):
            image=original.copy(); image[68:800-2*shift]=original[68+2*shift:]
            path=cls.root/f'software-{shift}.png'
            subprocess.run(['magick','-size','360x800','-depth','8','rgb:-',path],input=image.tobytes(),check=True)
            cls.pictures.append(path)

    def drive(self, defect=''):
        out=Path(tempfile.mkdtemp(dir=self.root)); device=SoftwareStage(self.pictures,out,defect)
        if not defect:
            receipts=controller(device,out,RUN,self.refs,3)
            self.assertEqual(device.actions,['home','settings','browsing','moved'])
            self.assertEqual([row['image'] for row in receipts],['home.png','settings.png','browsing.png','moved.png','returned.png'])
            self.assertEqual(json.loads((out/'returned.json').read_text())['list_offset_at_180x400'],32)
        else:
            with self.assertRaises(ValueError): controller(device,out,RUN,self.refs,3)
        return device.actions

    def test_replay(self): self.drive()

    def test_timing_setup_stops_at_browsing(self):
        for buffers in (2,3):
            out=Path(tempfile.mkdtemp(dir=self.root)); device=SoftwareStage(self.pictures,out,buffers=buffers)
            if buffers == 2:
                with self.assertRaises(ValueError): controller(device,out,RUN,self.refs,3,timing_setup=True)
                self.assertEqual(device.actions,[])
            else:
                confirmed=controller(device,out,RUN,self.refs,3,timing_setup=True)
                self.assertEqual(confirmed[-1]['image'],'browsing.png')
                self.assertEqual(device.actions,['home','settings'])

    def test_fail_closed(self):
        for fault,actions in [('watermark',[]),('wrong raster',[]),('no op20',[]),('wrong settings',['home']),('frozen',['home','settings','browsing'])]:
            with self.subTest(fault=fault): self.assertEqual(self.drive(fault),actions)

    @patch('gpu_visual.time.sleep', return_value=None)
    def test_static_capture_boundaries(self, _sleep):
        for fault,actions in [('pre-action image',['home']), ('pre-latch image',[]), ('new generation',['home'])]:
            with self.subTest(fault=fault): self.assertEqual(self.drive(fault),actions)
        out=Path(tempfile.mkdtemp(dir=self.root)); dev=SoftwareStage(self.pictures,out,'late receipt')
        records=controller(dev,out,RUN,self.refs,3,stop_at_home=True)
        self.assertEqual((dev.requests,dev.gpu_reads,records[0]['image_timestamp']),(1,2,1001))

    def test_retains_unrequested_composition(self):
        here=Path(__file__).parent
        out=Path(tempfile.mkdtemp(dir=self.root))
        subprocess.run(['javac','--release','8','-d',out,here/'RequestedImage.java',here/'RequestedImageTest.java'],check=True)
        subprocess.run(['java','-cp',out,'org.ioswine.tests.surface.RequestedImageTest',out],check=True)

    def test_separate_landmarks(self):
        # A few large icons must not stand in for the actual Home title.
        path=self.root/'missing-title.png'
        subprocess.run(['magick',self.pictures[0],'-fill','white','-draw','rectangle 125,0 225,45',path],check=True)
        with self.assertRaisesRegex(ValueError,'text/icons'): recognize(self.refs,viewport(path),'home')


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__); p.add_argument('build',type=Path)
    BUILD=p.parse_args().build.resolve()
    unittest.main(argv=['test_gpu_visual'],verbosity=2)
