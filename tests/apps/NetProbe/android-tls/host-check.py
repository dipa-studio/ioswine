"""Exercise the host build with exactly the identity staged for Android."""

from pathlib import Path
import socket
import ssl
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from https_fixture import HOST, check_host


def wrong_name(port, trusted):
    # Connect numerically; use a mismatched name only for certificate validation.
    with socket.create_connection((HOST, port), timeout=5) as tcp:
        try:
            with trusted.wrap_socket(tcp, server_hostname="wrong.invalid"):
                raise RuntimeError("wrong hostname accepted")
        except ssl.SSLCertVerificationError as exc:
            if exc.verify_code != 62:  # X509_V_ERR_HOSTNAME_MISMATCH
                raise
            print(f"host wrong hostname: certificate refused (verify_code={exc.verify_code})")


def check(out):
    deploy = out / "deploy"
    trusted = ssl.create_default_context(cafile=deploy / "ca.pem")
    with subprocess.Popen([out / "netprobe-tls-host", deploy, "0", "4", "30"],
                          stdout=subprocess.PIPE, text=True) as server:
        try:
            line = server.stdout.readline().rstrip()
            print(line, flush=True)
            if not line.startswith("PORT="):
                raise RuntimeError("missing listener port")
            port = int(line[5:])
            check_host(port, trusted, named=False)  # TCP close, trusted IP GET, unknown CA
            wrong_name(port, trusted)
            trace, _ = server.communicate(timeout=5)
        except BaseException:
            server.kill()
            print(server.stdout.read(), end="")
            raise
    print(trace, end="")
    expected = ["conn=1 tcp closed without data", "conn=2 tls ClientHello",
                "conn=2 tls negotiated", "conn=2 https GET received /fixture.json",
                "conn=2 GET /fixture.json status=200", "conn=3 tls ClientHello",
                "conn=3 handshake error=", "conn=4 tls ClientHello",
                "conn=4 handshake error=", "shutdown connection limit=4"]
    if (server.returncode or any(marker not in trace for marker in expected)
            or trace.count("https GET received") != 1):
        raise RuntimeError("listener receipts do not match the host controls")


if __name__ == "__main__":
    check(Path(sys.argv[1]).resolve())
