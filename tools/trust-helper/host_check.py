"""Run the isolated native backend and an independent path-verifier control."""

from datetime import datetime, timedelta, timezone
from ipaddress import ip_address
import argparse
import os
from pathlib import Path
import shlex
import subprocess
from tempfile import TemporaryDirectory

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID, ObjectIdentifier
from cryptography.x509.verification import PolicyBuilder, Store, VerificationError


HERE = Path(__file__).resolve().parent
START = datetime(2030, 1, 1, tzinfo=timezone.utc)
END = START + timedelta(days=2)
CHECK_TIME = START + timedelta(hours=12)


def issue(label, *, parent=None, ca=False, path_length=None, eku=ExtendedKeyUsageOID.SERVER_AUTH,
          san=True, ku=True, signing=True, unknown_critical=False, malformed=None):
    """Fresh P-256 keys stay in memory; fixed public identity and validity intervals."""
    key = ec.generate_private_key(ec.SECP256R1())
    name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, label)])
    issuer_name, issuer_key = (name, key) if parent is None else (parent[0].subject, parent[1])
    cert = (x509.CertificateBuilder().subject_name(name).issuer_name(issuer_name)
            .public_key(key.public_key()).serial_number(x509.random_serial_number())
            .not_valid_before(START - timedelta(days=365) if ca else START)
            .not_valid_after(END + timedelta(days=365) if ca else END)
            .add_extension(x509.BasicConstraints(ca, path_length), critical=True)
            .add_extension(x509.SubjectKeyIdentifier.from_public_key(key.public_key()), critical=False)
            .add_extension(x509.AuthorityKeyIdentifier.from_issuer_public_key(issuer_key.public_key()),
                           critical=False))
    if ku:
        usage = x509.KeyUsage(digital_signature=not ca and signing, content_commitment=False,
                              key_encipherment=not ca and not signing, data_encipherment=False,
                              key_agreement=False, key_cert_sign=ca, crl_sign=ca,
                              encipher_only=False, decipher_only=False)
        cert = cert.add_extension(usage, critical=True)
    if not ca and eku is not None:
        cert = cert.add_extension(x509.ExtendedKeyUsage([eku]), critical=False)
    if not ca and san:
        names = [x509.DNSName("service.test"), x509.DNSName("127.0.0.9"),
                 x509.IPAddress(ip_address("127.0.0.1")), x509.IPAddress(ip_address("::1"))]
        cert = cert.add_extension(x509.SubjectAlternativeName(names), critical=False)
    if unknown_critical:
        cert = cert.add_extension(x509.UnrecognizedExtension(ObjectIdentifier("1.2.3.4.5"), b"\x05\x00"),
                                  critical=True)
    if malformed:
        # Well-signed outer cert, malformed extension value: not an absent extension.
        cert = cert.add_extension(x509.UnrecognizedExtension(malformed, b"\x05\x00"), critical=False)
    return cert.sign(issuer_key, hashes.SHA256()), key


def fixtures(directory):
    root = issue("Test root", ca=True, path_length=1)
    issuer = issue("Test issuer", parent=root, ca=True, path_length=0)
    unrelated = issue("Other test root", ca=True, path_length=1)
    replacement = issue("Test issuer", parent=root, ca=True, path_length=0)
    extra_ca = issue("Excess issuer", parent=issuer, ca=True, path_length=0)
    certs = {"root": root[0], "issuer": issuer[0], "unrelated": unrelated[0],
             "replacement": replacement[0], "extra_ca": extra_ca[0],
             "extra_leaf": issue("service.test", parent=extra_ca)[0]}
    for label, opts in {
        "leaf": {}, "client_only": {"eku": ExtendedKeyUsageOID.CLIENT_AUTH}, "no_eku": {"eku": None},
        "no_ku": {"ku": False}, "wrong_ku": {"signing": False}, "cn_only": {"san": False},
        "unknown_critical": {"unknown_critical": True},
        "any_eku": {"eku": ExtendedKeyUsageOID.ANY_EXTENDED_KEY_USAGE},
        "ms_sgc": {"eku": ObjectIdentifier("1.3.6.1.4.1.311.10.3.3")},
        "bad_eku": {"eku": None, "malformed": x509.ExtensionOID.EXTENDED_KEY_USAGE},
        "bad_ku": {"ku": False, "malformed": x509.ExtensionOID.KEY_USAGE},
    }.items():
        certs[label] = issue("service.test", parent=issuer, **opts)[0]
    for label, cert in certs.items():
        (directory / f"{label}.der").write_bytes(cert.public_bytes(serialization.Encoding.DER))
    # If a backend accidentally loads environmental roots, the unknown-issuer control breaks.
    (directory / "environment-ca.pem").write_bytes(root[0].public_bytes(serialization.Encoding.PEM))
    return certs


def reference_checks(certs):
    # PyCA's Rust X.509 path verifier, distinct from OpenSSL X509_verify_cert.
    dns = x509.DNSName("service.test")
    root, issuer, leaf = (certs[key] for key in ("root", "issuer", "leaf"))
    cases = [
        (root, [issuer], dns, CHECK_TIME, True),
        (root, [issuer], x509.IPAddress(ip_address("::1")), CHECK_TIME, True),
        (root, [issuer], x509.DNSName("other.test"), CHECK_TIME, False),
        (certs["unrelated"], [issuer, root], dns, CHECK_TIME, False),
        (root, [issuer], dns, END + timedelta(seconds=1), False),
        (root, [], dns, CHECK_TIME, False),
        (root, [certs["replacement"]], dns, CHECK_TIME, False),
    ]
    for anchor, candidates, name, when, should_accept in cases:
        verifier = PolicyBuilder().store(Store([anchor])).time(when).build_server_verifier(name)
        try:
            path = verifier.verify(leaf, candidates)
        except VerificationError:
            if should_accept:
                raise
        else:
            if not should_accept or path != [leaf, issuer, root]:
                raise RuntimeError("independent server verification differed from expected result")
    print(f"{len(cases)} independent PyCA path/name/time controls passed", flush=True)


def apple_controls(directory):
    # In the native check these same files are parsed by OpenSSL and compared to
    # the masks/raw OIDs from a real trust_decode_request result. Here PyCA decodes
    # the cert independently, using named KU attributes and dotted EKUs instead.
    allowed = {ExtendedKeyUsageOID.ANY_EXTENDED_KEY_USAGE, ExtendedKeyUsageOID.SERVER_AUTH,
               ObjectIdentifier("1.3.6.1.4.1.311.10.3.3"), ObjectIdentifier("2.16.840.1.113730.4.1")}
    with (directory / "attribute-controls").open("w", encoding="ascii") as out:
        for label in ["leaf", "wrong_ku", "no_ku", "no_eku", "client_only", "any_eku", "ms_sgc"]:
            cert = x509.load_der_x509_certificate((directory / f"{label}.der").read_bytes())
            try:
                ku = cert.extensions.get_extension_for_class(x509.KeyUsage).value
                sign, encrypt = ku.digital_signature, ku.key_encipherment
            except x509.ExtensionNotFound:
                sign = encrypt = True  # Each requested pair contains zero.
            try:
                eku = cert.extensions.get_extension_for_class(x509.ExtendedKeyUsage).value
                listed = bool(allowed.intersection(eku))
            except x509.ExtensionNotFound:
                listed = True  # Only for this list, which contains empty data.
            print(label, int(sign), int(encrypt), int(listed), file=out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--decoder-root", type=Path,
                        help="also test Apple coverage against the decoder in this source tree")
    selected_root = parser.parse_args().decoder_root
    root = (selected_root or HERE.parents[1]).resolve()
    decoder = root / "tests/apps/NetProbe"
    wire = root / "libsystem_kernel/src"
    build = HERE.parents[1] / "build"
    build.mkdir(exist_ok=True)
    with TemporaryDirectory(dir=build, prefix="trust-helper-") as tmp:
        directory = Path(tmp)
        reference_checks(fixtures(directory))
        apple_controls(directory)
        env = dict(os.environ, TMPDIR=tmp, OPENSSL_CONF=os.devnull,
                   SSL_CERT_FILE=str(directory / "environment-ca.pem"), SSL_CERT_DIR=tmp)
        common = ["-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fsanitize=address,undefined",
                  "-fno-sanitize-recover=all", "-iquote", str(decoder), "-iquote", str(wire)]
        cxx = [os.environ.get("CXX", "clang++"), "-std=c++17", *common]
        flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "libcrypto >= 3.0"],
                                        text=True, env=env)
        def run(command):
            subprocess.run(command, cwd=directory, env=env, check=True)

        run([*cxx, str(HERE / "server_auth.cc"), str(HERE / "test_server_auth.cc"), *shlex.split(flags), "-o", "check"])
        run(["./check"])
        if selected_root is None and not (decoder / "trust_request.h").is_file():
            print("Apple coverage not run: use --decoder-root with a tree containing trust_request.h")
            return
        run([os.environ.get("CC", "clang"), "-std=c11", *common, "-c", str(decoder / "trust_request.c"),
             str(wire / "xpcwire.c")])
        run([*cxx, str(HERE / "apple_ssl_coverage.cc"), str(HERE / "test_apple_ssl.cc"), "trust_request.o",
             "xpcwire.o", *shlex.split(flags), "-o", "apple-check"])
        run(["./apple-check"])


if __name__ == "__main__":
    main()
