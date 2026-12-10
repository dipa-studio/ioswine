"""Capture the peer chain for the offline, default-store NetProbe controls (Python 3.13+)."""

import argparse
from datetime import datetime, timedelta, timezone
import hashlib
from pathlib import Path
import plistlib
import socket
import ssl
import subprocess
from tempfile import TemporaryDirectory

from cryptography import x509


HOST = 'valid-isrgrootx1.letsencrypt.org'
X1 = '96bcec06264976f37460779acf28c5a7cfe8a3c0aae11a8ffcee05c0bddf08c6'


def capture(root):
    if hashlib.sha256(root).hexdigest() != X1:
        raise ValueError('expected the pinned 23G90 ISRG Root X1')
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.load_verify_locations(cadata=ssl.DER_cert_to_PEM_cert(root))
    with socket.create_connection((HOST, 443), timeout=10) as sock:
        with ctx.wrap_socket(sock, server_hostname=HOST) as tls:
            peer = tls.get_unverified_chain()
            verified = tls.get_verified_chain()
    if verified[-1] != root:
        raise ValueError('host validation selected a different root')
    if peer and peer[-1] == root:
        peer.pop()
    if not 2 <= len(peer) <= 8 or root in peer or peer != verified[:-1]:
        raise ValueError('expected a complete leaf-first peer path, without the anchor')
    return peer


def reference(peer, root, directory):
    # Check the same DER inputs, names and verification instants as NetProbe.
    now = datetime.now(timezone.utc).replace(microsecond=0)
    expired = x509.load_der_x509_certificate(peer[0]).not_valid_after_utc + timedelta(seconds=1)
    if not now < expired < min(x509.load_der_x509_certificate(der).not_valid_after_utc for der in [*peer[1:], root]):
        raise ValueError('cannot isolate leaf expiry with this chain')
    for name, certs in [('root', [root]), ('leaf', peer[:1]), ('issuers', peer[1:])]:
        (directory / f'{name}.pem').write_text(''.join(map(ssl.DER_cert_to_PEM_cert, certs)), encoding='ascii')
    cases = [('valid', HOST, now, True, 0), ('wrong-name', 'wrong.invalid', now, True, 62),
             ('expired', HOST, expired, True, 10), ('incomplete', HOST, now, False, 20)]
    for label, host, when, issuers, error in cases:
        cmd = ['openssl', 'verify', '-no-CApath', '-no-CAstore', '-CAfile', 'root.pem',
               '-purpose', 'sslserver', '-verify_hostname', host, '-attime', str(int(when.timestamp()))]
        if issuers:
            cmd.extend(['-untrusted', 'issuers.pem'])
        result = subprocess.run([*cmd, 'leaf.pem'], cwd=directory, capture_output=True, text=True)
        if (error == 0 and result.returncode != 0) or (error and
                (result.returncode == 0 or f'error {error} at 0 depth lookup:' not in result.stderr)):
            raise ValueError(f'host {label}: {result.stdout}{result.stderr}')
        print(f'host {label}: verify_code={error}')
    return now, expired


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root', type=Path, help='ISRG Root X1 .cer from the pinned Certificates.bundle')
    parser.add_argument('output', type=Path, help='new public-chain.plist (will not overwrite)')
    args = parser.parse_args()
    root = args.root.read_bytes()
    peer = capture(root)
    with TemporaryDirectory(dir=args.output.parent) as tmp:
        now, expired = reference(peer, root, Path(tmp))
    fixture = {'peer': peer, 'date': now.replace(tzinfo=None), 'expired': expired.replace(tzinfo=None)}
    with args.output.open('xb') as f:
        plistlib.dump(fixture, f, fmt=plistlib.FMT_BINARY)
    print(f'{args.output}: {len(peer)} peer certificates; {now.isoformat()}, no root in guest input')


if __name__ == '__main__':
    main()
