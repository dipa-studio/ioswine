"""Check a private-CA HTTPS fixture on host loopback, then serve it to NetProbe."""

import argparse
from contextlib import closing
from http.client import HTTPSConnection
from pathlib import Path
import socket
from socketserver import TCPServer
import ssl
import subprocess
from tempfile import TemporaryDirectory
from threading import Thread

from server import FixtureHandler, routes_for


HOST = "127.0.0.1"


def make_contexts(directory):
    # OpenSSL 3: sign the loopback leaf directly with a fresh local root. No AIA
    # or revocation URLs, system anchors or modifications to a trust store.
    req = ["openssl", "req", "-config", "/dev/null", "-x509", "-newkey", "ec",
           "-pkeyopt", "ec_paramgen_curve:P-256", "-noenc", "-sha256", "-days", "2"]
    subprocess.run(req + ["-subj", "/CN=NetProbe test root", "-keyout", "ca.key", "-out", "ca.pem",
                          "-addext", "subjectKeyIdentifier=hash", "-addext", "basicConstraints=critical,CA:TRUE,pathlen:0",
                          "-addext", "keyUsage=critical,keyCertSign"], cwd=directory, check=True)
    subprocess.run(req + ["-subj", "/CN=NetProbe loopback", "-keyout", "server.key", "-out", "server.pem",
                          "-CA", "ca.pem", "-CAkey", "ca.key", "-addext", "basicConstraints=critical,CA:FALSE",
                          "-addext", "authorityKeyIdentifier=keyid:always", "-addext", "keyUsage=critical,digitalSignature",
                          "-addext", "extendedKeyUsage=serverAuth",
                          "-addext", f"subjectAltName=IP:{HOST},DNS:localhost"], cwd=directory, check=True)
    server = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    server.load_cert_chain(directory / "server.pem", directory / "server.key")
    # Called on a parsed ClientHello even when an IP-literal client omits SNI.
    def hello(sock, name, ctx):
        label = "none" if name is None else "localhost" if name == "localhost" else "other"
        print(f"tls ClientHello sni={label}", flush=True)

    server.sni_callback = hello
    trusted = ssl.create_default_context(cafile=directory / "ca.pem")
    return server, trusted


class HTTPSHandler(FixtureHandler):
    def do_GET(self):
        # The ordinary receipt is printed only after writing the response.
        print("https GET received", flush=True)
        super().do_GET()


class LoopbackTLS(TCPServer):
    allow_reuse_address = True

    def finish_request(self, sock, address):
        print("tcp accepted", flush=True)
        sock.settimeout(25)  # Outlast the guest's 20 s completion deadline.
        try:
            if not sock.recv(1, socket.MSG_PEEK):
                print("tcp closed without data", flush=True)
                return
            with self.context.wrap_socket(sock, server_side=True) as tls:
                print(f"tls negotiated {tls.version()}", flush=True)
                super().finish_request(tls, address)
        except ssl.SSLError as exc:
            print(f"tls error={exc.reason}", flush=True)
        except OSError as exc:
            print(f"socket error={type(exc).__name__} errno={exc.errno}", flush=True)


def check_host(port, trusted, named):
    with socket.create_connection((HOST, port), timeout=5):
        pass  # The guest also starts with a bare TCP connect/close.
    host = "localhost" if named else HOST
    with closing(HTTPSConnection(host, port, context=trusted, timeout=5)) as conn:
        conn.request("GET", "/fixture.json")
        response = conn.getresponse()
        if response.status != 200 or response.read() != b'{"fixture":"ioswine-loopback-v1"}\n':
            raise RuntimeError("host trusted HTTPS: wrong status or body")
    print(f"host trusted: {host} HTTP 200, exact fixture body", flush=True)

    # Still requires certificate and IP validation, but has no trusted roots.
    untrusted = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    with closing(HTTPSConnection(host, port, context=untrusted, timeout=5)) as conn:
        try:
            conn.connect()
        except ssl.SSLCertVerificationError as exc:
            if exc.verify_code not in (20, 21):  # missing issuer / unable to verify leaf
                raise
            print(f"host untrusted: certificate refused (verify_code={exc.verify_code})", flush=True)
        else:
            raise RuntimeError("host accepted fixture without its CA")

    if named:
        # Same TCP peer, same leaf, same trusted root. Only the TLS reference
        # name changes; the wrong name is never used for a DNS query.
        with socket.create_connection((HOST, port), timeout=5) as sock:
            try:
                with trusted.wrap_socket(sock, server_hostname="wrong.invalid"):
                    raise RuntimeError("host accepted fixture for wrong DNS name")
            except ssl.SSLCertVerificationError as exc:
                if exc.verify_code != 62:  # X509_V_ERR_HOSTNAME_MISMATCH
                    raise
                print("host wrong name: certificate refused (verify_code=62)", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=0, help="default: choose a free port")
    parser.add_argument("--named", action="store_true", help="use https://localhost and verify hostname mismatch")
    parser.add_argument("--export-certs", metavar="NEW_DIR", type=Path,
                        help="write public ca.der and leaf.der for the offline guest trust diagnostic")
    parser.add_argument("--self-test", action="store_true", help="exit after the host TLS controls")
    args = parser.parse_args()
    if not 0 <= args.port <= 65535:
        parser.error("use a port in 0..65535")
    build = Path(__file__).resolve().parents[3] / "build"
    build.mkdir(exist_ok=True)
    with TemporaryDirectory(dir=build) as tmp:
        context, trusted = make_contexts(Path(tmp))
        if args.export_certs:
            args.export_certs.mkdir(mode=0o700)
            for source, dest in [("ca.pem", "ca.der"), ("server.pem", "leaf.der")]:
                der = ssl.PEM_cert_to_DER_cert(Path(tmp, source).read_text(encoding="ascii"))
                (args.export_certs / dest).write_bytes(der)
    with LoopbackTLS((HOST, args.port), HTTPSHandler) as server:
        port = server.server_address[1]
        server.context = context
        server.routes = routes_for("netprobe", port)
        print("host controls begin", flush=True)
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            check_host(port, trusted, args.named)
        finally:
            server.shutdown()
            thread.join()
        if not args.self_test:
            # The host controls have finished on this very listener/identity.
            print(f"guest ready: https://{'localhost' if args.named else HOST}:{port}/fixture.json", flush=True)
            server.serve_forever()


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
