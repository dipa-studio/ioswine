"""Host protocol/analyzer controls only. Never assert a host machine's measured latency."""
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading

from analyze import LEGS, read_leg, summarize

ROOT = Path(__file__).resolve().parents[4]
BIN = (Path(sys.argv[1]) if len(sys.argv)>1 else ROOT/'build/net-latency/host').resolve()
OUT = Path(tempfile.mkdtemp(prefix='latency-host-', dir=ROOT/'build'))
TAG = 'deafbeef'


def client(port, mode):
    p = subprocess.run([BIN, mode, '127.0.0.1', str(port), TAG], text=True, capture_output=True, timeout=8)
    return p.stdout + f'IWRT process {p.returncode}\n'


def bad_peer(kind):
    with socket.socket() as listener:
        listener.bind(('127.0.0.1', 0)); listener.listen(1)
        def serve():
            with listener.accept()[0] as s:
                s.settimeout(4)
                data = s.recv(16, socket.MSG_WAITALL)
                if kind == 'mismatch': s.sendall(data[:-1]+bytes([data[-1]^1]))
                elif kind == 'eof': s.sendall(data[:3])
                else: assert s.recv(1) == b''  # client closes on its socket deadline
        t = threading.Thread(target=serve)
        t.start()
        path = OUT/(kind+'.log')
        path.write_text(client(listener.getsockname()[1], 'client'))
        t.join(timeout=5)
        assert not t.is_alive()
        _, samples, leg = read_leg(path, 'host-elf', None)
        assert not samples and leg['status'] == kind and not leg['valid']
        assert leg['timeouts'] == int(kind=='timeout')


def main():
    for bad in ('0.0.0.0', '8.8.8.8'):
        assert subprocess.run([BIN, 'serve', bad, '127.0.0.1', TAG]).returncode == 2
    with subprocess.Popen([BIN, 'serve','127.0.0.1','127.0.0.1',TAG], stdout=subprocess.PIPE, text=True) as server:
        port = int(server.stdout.readline().split()[2])
        for leg in ('preflight', *LEGS):
            (OUT/(leg+'.log')).write_text(client(port, 'preflight' if leg=='preflight' else 'client'))
        assert server.wait(timeout=5)==0 and server.stdout.read().strip()=='IWRT peer ok 5'
    host = summarize(OUT, host_control=True)
    assert host['complete'] and [s['count'] for s in host['stats'].values()] == [512,512]
    assert not summarize(OUT)['complete']  # host ELF cannot supply phone or guest evidence
    (OUT/'host-summary.json').write_text(json.dumps(host, indent=2)+'\n')
    for kind in ('mismatch','eof','timeout'): bad_peer(kind)
    synthetic = OUT/'synthetic'; synthetic.mkdir()
    for leg in ('preflight', *LEGS):
        lines = (OUT/(leg+'.log')).read_text().splitlines()
        for i, line in enumerate(lines):
            if line.startswith('IWRT sample '):
                seq = int(line.split()[2]); ns = 3_000_000 if leg.endswith('guest') else 1_000_000
                if leg=='2-guest' and seq==42: ns=102_000_000
                lines[i]=f'IWRT sample {seq} {ns}'
        (synthetic/(leg+'.log')).write_text('\n'.join(lines)+'\n')
    result = summarize(synthetic, True)
    assert result['added'] == {'p50_ms':2,'p95_ms':2}
    assert result['stats']['guest']['p99_ms']==3 and result['stats']['guest']['max_ms']==102
    assert result['at_least_100ms_above_native_p50'] == {'native':0,'guest':1}
    assert not result['observed_target_met']
    last = synthetic/'4-native.log'
    saved = last.read_text()
    for old,new in ((TAG,'bad12345'),('IWRT sample 1 ','IWRT sample 0 '),('IWRT end ok 16 256','IWRT end ok 15 256')):
        last.write_text(saved.replace(old,new)); assert not summarize(synthetic, True)['complete']
    last.unlink(); assert not summarize(synthetic, True)['complete']
    print(f'PASS: 4 verified host streams + preflight; mismatch/EOF/timeout, target/tail math, identity, warmup and missing/duplicate samples. {OUT}')


if __name__ == '__main__': main()
