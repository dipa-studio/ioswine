"""Exercise the real stage-only guest transport over a private host socket.

The peer ACK and grant/app checks are host stubs. Verify wire association and
that only an acknowledged scene can produce the source-side receipt.
"""
import ctypes as c
import os
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
from threading import Thread

from test_revision import ROOT, TAG, draw

IW_VIBRANT_MATRIX = 21
IW_SCROLL_TAGGED_SCENE = 0x7f000001
IW_SCROLL_SESSION = 0x7f000002

STUB = r'''
#include <stdint.h>
int allowed;
unsigned count, seq;
uint64_t key;
static const char run[]="12345678abcdef01";
const char *scroll_revision_session(const char *p) { return p ? run : 0; }
const char *scroll_revision_grant(void) { return allowed ? run : 0; }
void scroll_revision_receipt(uint32_t s, uint64_t k) { ++count; seq=s; key=k; }
'''


def main():
    header_text = (ROOT / 'tests/apps/ClassicScroll/revision.h').read_text()
    assert f'#define IW_SCROLL_TAGGED_SCENE 0x{IW_SCROLL_TAGGED_SCENE:08x}u' in header_text
    assert f'#define IW_SCROLL_SESSION 0x{IW_SCROLL_SESSION:08x}u' in header_text
    # Linux pathname sockets have a 108-byte filename limit.
    with tempfile.TemporaryDirectory(dir=ROOT/'build') as name:
        stage = Path(name)
        stub = stage/'stub.c'; stub.write_text(STUB)
        libpath = stage/'test.so'
        subprocess.run(['clang', '-shared', '-fPIC', '-DCA_LAYER_TRANSPORT_TEST', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-iquote', 'libsystem_kernel/src', 'tests/apps/ClassicScroll/revision-transport.c',
                        'tests/apps/ClassicScroll/revision.c', 'libsystem_kernel/src/csops.c',
                        'libsystem_kernel/src/bplist.c', stub, '-o', libpath], cwd=ROOT, check=True)
        lib = c.CDLL(str(libpath))
        lib.ca_layer_connect.argtypes = [c.c_char_p]
        lib.ca_layer_submit.argtypes = [c.c_void_p,c.c_size_t,c.c_void_p,c.c_size_t]
        lib.ca_layer_upload.argtypes = [c.c_uint32,c.c_uint32,c.c_void_p,c.POINTER(c.c_uint32)]
        flag=c.c_int.in_dll(lib,'allowed'); count=c.c_uint.in_dll(lib,'count')
        observed=[]; header=struct.Struct('<6I')
        expected_ops = (1, IW_SCROLL_SESSION, 14, 10, 10, 20, IW_SCROLL_TAGGED_SCENE, 20,
                        IW_SCROLL_TAGGED_SCENE, IW_SCROLL_TAGGED_SCENE)
        # ca_layer_connect explicitly requires an absolute path. /proc/self/fd
        # names the already-open stage, with the same inode for both local endpoints.
        fd=os.open(stage,os.O_RDONLY|os.O_DIRECTORY)
        try:
            path=f'/proc/self/fd/{fd}/iwm.sock'
            with socket.socket(socket.AF_UNIX,socket.SOCK_STREAM) as listener:
                listener.bind(path); listener.listen(1); listener.settimeout(5)
                def peer():
                    with listener.accept()[0] as client, client.makefile('rb') as read:
                        for op_expected in expected_ops:
                            magic,ver,op,n,st,flags=header.unpack(read.read(24)); payload=read.read(n)
                            assert (op,st,flags)==(op_expected,0,0) and len(payload)==n
                            assert op not in (IW_VIBRANT_MATRIX, 22)
                            observed.append(op); reply=b''; status=0
                            if op==1: reply=b'host transport control'
                            elif op==IW_SCROLL_SESSION: assert payload==TAG
                            elif op==14: reply=struct.pack('<I',4)
                            elif op==10: reply=struct.pack('<I',5 if len(observed)==4 else 7)
                            elif op==IW_SCROLL_TAGGED_SCENE:
                                draws_expected = 3 if len(observed)==9 else 2
                                assert n==16+20+100*draws_expected and payload[:16]==TAG
                                assert struct.unpack_from('<5I',payload,16)[:4]==(1080,2400,draws_expected,1)
                                status=int(len(observed)==len(expected_ops))
                            client.sendall(header.pack(magic,ver,op,len(reply),status,0)+reply)
                thread=Thread(target=peer); thread.start()
                assert lib.ca_layer_connect(path.encode()) and lib.ca_layer_configure_scanout(1080,2400)
                pixels=bytes([0,0,0,255])*64+bytes([255])*(64*15*4)
                for wanted in (5,7):
                    handle=c.c_uint32(); assert lib.ca_layer_upload(64,16,pixels,c.byref(handle)) and handle.value==wanted
                def submit(seq, extra=b''):
                    draws = 2 + len(extra) // 100
                    body=struct.pack('<5I',1080,2400,draws,1,seq)
                    body+=b''.join(draw(2,i,(96,y,192,48)) for i,y in [(5,600),(7,900)]) + extra
                    return lib.ca_layer_submit(body,len(body),None,0)
                assert submit(21) and count.value==0
                flag.value=1
                assert submit(22) and count.value==1
                assert c.c_uint.in_dll(lib,'seq').value==22
                assert c.c_uint64.in_dll(lib,'key').value==4266459288959354008  # also checked at Rust peer
                assert submit(22) and count.value==1  # duplicate uses untagged op20
                # Kind 5 vibrant mask outside body still submits over IW_SCROLL_TAGGED_SCENE with same key.
                tab_mask = draw(5, 88, (120, 2200, 60, 60), rgba=(3, 1, 0, 0))
                assert submit(23, tab_mask) and count.value==2
                assert c.c_uint.in_dll(lib,'seq').value==23
                assert c.c_uint64.in_dll(lib,'key').value==4266459288959354008
                assert not submit(24) and count.value==2  # refused by peer
                thread.join(timeout=5); assert not thread.is_alive() and len(observed)==len(expected_ops)
                assert IW_VIBRANT_MATRIX not in observed and 22 not in observed
                lib.ca_layer_disconnect()
        finally:
            os.close(fd)
    print('Real guest wire: app-scoped HELLO, high diagnostic opcodes (off op21), upload cache, kind5, grant, duplicate and failed submission controls passed.')


if __name__=='__main__':
    main()
