"""Run the existing offline NetProbe in fresh PC guests; report its actual CFError."""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[4]
POLICY_CASES = {
    "wrong-host": ("trust-wrong-name", -67602),
    "missing-issuer": ("trust-default", -25318),
    "untrusted-root": ("trust-ca", -67843),
    "expired": ("trust-ca", -67818),
}
CASES = {
    **POLICY_CASES,
    # None means record the client's generic error rather than guess its code.
    "no-details": ("trust-ca", None),
    "malformed-details": ("trust-ca", None),
    "service-error": ("trust-ca", -4),
}
API_RESULT = re.compile(r"^NetProbe: SecTrustEvaluateWithError accepted=(\d+) domain=(\S+) code=(-?\d+)\s*$", re.M)


def check_guest(case, log):
    receipt = f"[trust-reply] sent {case}"
    results = list(API_RESULT.finditer(log))
    if len(results) != 1:
        raise ValueError(f"expected one SecTrustEvaluateWithError result, found {len(results)}")
    result = results[0]
    accepted, domain, code = result.groups()
    print(f"{case}: accepted={accepted} domain={domain} code={code}", flush=True)
    if receipt not in log[:result.start()].splitlines() or "[trust-reply] fallback:" in log:
        raise ValueError("missing requested sender receipt or request/budget fallback")
    if accepted != "0" or domain == "(none)" or int(code) == 0:
        raise ValueError("the API did not return a failure with an error")
    _, expected = CASES[case]
    if expected is None:
        if domain == "NSOSStatusErrorDomain" and int(code) in {status for _, status in POLICY_CASES.values()}:
            raise ValueError("invalid/absent details were reported as a specific policy rejection")
    elif (domain, int(code)) != ("NSOSStatusErrorDomain", expected):
        raise ValueError(f"expected NSOSStatusErrorDomain/{expected}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("certs", type=Path, help="NetProbe public leaf.der and ca.der directory")
    args = parser.parse_args()
    certs = args.certs.resolve()
    if not all((certs / name).is_file() for name in ("leaf.der", "ca.der")):
        parser.error("need both leaf.der and ca.der")
    dylib = ROOT / "build/netprobe-trust-reply/reject.dylib"
    app = ROOT / "build/tests/apps/NetProbe.app"
    if not dylib.is_file() or not (app / "NetProbe").is_file():
        parser.error("build netprobe-trust-reply first")
    out = Path(tempfile.mkdtemp(prefix="trust-reply-", dir=ROOT / "build"))
    print(f"logs: {out}", flush=True)
    passed = True
    for name, (arm, _) in CASES.items():
        qid = f"{out.name}-{name}"
        env = dict(os.environ, IOSWINE_LSK=str(dylib), IOSWINE_TRUST_REPLY_CASE=name,
                   IOSWINE_NET_FIXTURE_PROBE=arm, IOSWINE_NET_FIXTURE_CERTS=str(certs), QID=qid)
        env.pop("IOSWINE_IPC_TRACE", None)
        run = subprocess.run([ROOT / "tools/qrun", "45", app], cwd=ROOT, env=env,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (out / f"{name}.runner.log").write_bytes(run.stdout)
        try:
            path = out / f"{name}.guest.log"
            shutil.copyfile(Path("/data/local/tmp/ioswine") / f"q-q{qid}.log", path)
            check_guest(name, path.read_text(errors="replace"))
            if run.returncode or not re.search(rb"^rc=25 frames=\d+$", run.stdout, re.M):
                raise ValueError("qrun did not report the offline probe's rejection exit (25)")
        except (OSError, ValueError) as exc:
            print(f"{name}: FAIL: {exc}", flush=True)
            passed = False
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
