"""Exercise the actual native ISWA recorder on Linux; no Android audio output."""
import argparse
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile

from verify_native_av import native_audio

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent/'AudioProbe/remoteio'))
import iswa_sink as wire
from iswa_sink_test import send_pcm


def check(sink, clip, out):
    addr = str(out/'a.sock')
    rate = 48000
    for fmt in (wire.FMT_S16LE,wire.FMT_F32LE):
        kind = 's16le' if fmt==wire.FMT_S16LE else 'f32le'
        raw = subprocess.check_output(['ffmpeg','-nostdin','-v','error','-threads','1','-i',clip,'-map','0:a:0',
            '-ac','2','-f',kind,'-'],timeout=15)
        with subprocess.Popen([sink,addr,str(os.getpid())],cwd=out,stdout=subprocess.PIPE,text=True) as proc:
            try:
                first = proc.stdout.readline(); assert first == f'listening {addr}\n'
                for session, data in enumerate((b'',raw,raw+b'\0'*len(raw),b''),1):
                    with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as peer:
                        peer.settimeout(3); peer.connect(addr)
                        peer.sendall(wire.pack_msg(wire.MSG_OPEN,1,struct.pack('<7I',rate,2,fmt,0,0,1,0)))
                        assert wire.recv_msg(peer,False)[2:5] == (wire.MSG_READY,0,1)
                        send_pcm(peer,data,4 if fmt==wire.FMT_S16LE else 8)
                        peer.sendall(wire.pack_msg(wire.MSG_CLOSE,10000,b''))
                        assert wire.recv_msg(peer,False)[2:5] == (wire.MSG_ACK,0,10000)
                tail,_ = proc.communicate(timeout=5); assert proc.returncode==0
            finally:
                if proc.poll() is None: proc.kill()
        log = out/'audio.log'; log.write_text(first+tail)
        proof = native_audio(out,addr,os.getpid(),os.geteuid())
        assert proof['session']==2 and proof['frames']==rate*8 and len(proof['bursts'])==4
        assert (out/'audio-2.pcm').read_bytes()==raw and (out/'audio-3.pcm').stat().st_size==len(raw)*3//2
        for i in range(1,5): (out/f'audio-{i}.pcm').unlink()
        os.unlink(addr)
    with subprocess.Popen([sink,addr,str(os.getpid()+1)],cwd=out,stdout=subprocess.PIPE,text=True) as proc:
        assert proc.stdout.readline().startswith('listening ')
        with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as rogue:
            rogue.settimeout(3); rogue.connect(addr); assert not rogue.recv(1)
        tail,_=proc.communicate(timeout=3); assert proc.returncode==1 and 'rejected peer' in tail
        assert not list(out.glob('*.pcm'))
    print('Native sink: two real eight-second AAC decodes (stereo s16/f32), byte-exact PCM, four tone/quiet cycles, 12 s cap, empty/reopen and wrong peer controls passed.')


if __name__ == '__main__':
    p=argparse.ArgumentParser(description=__doc__); p.add_argument('sink',type=Path); p.add_argument('clip',type=Path)
    a=p.parse_args()
    with tempfile.TemporaryDirectory(dir=HERE.parents[2]/'build') as d:
        check(a.sink.resolve(),a.clip.resolve(),Path(d))
