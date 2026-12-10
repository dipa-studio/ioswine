# AuthSessionProbe

Both buttons create a new public `ASWebAuthenticationSession`, assign the visible
window as its presentation anchor, set the requested storage mode and call `start`.
The probe logs the URL or error **inside the app's completion block**. Use only
synthetic redirects with this fixture. It logs the entire callback URL.

## PC: real guest, scripted browser result

From a staged 23G90 checkout with `build/sysroot-23G90` and the QEMU loader in
place, run the following at the default 1440 × 3200 presenter resolution:

```sh
make -j1 authsessionprobe-app hostpresent lsk
out=$(mktemp -d "$PWD/build/authsession-XXXXXX")
id=${out##*/}
QID="$id" QCARENDER=0 HOSTPRESENT_AUTH=1 \
  QEXE="$PWD/build/tests/apps/AuthSessionProbe.app" \
  IOSWINE_LSK="$PWD/build/libsystem_kernel.dylib" IOSWINE_SYSROOT="$PWD/build/sysroot-23G90" \
  tools/qtap "$out" \
    'tap 720 800' 'wait-render sent Auth Tab open request' \
    'auth ok 1 ioswauth://done?code=a%2Fb&state=shared#test' \
    'wait-render AuthSessionProbe: callback url=ioswauth://done?code=a%2Fb&state=shared#test' \
    'wait-render nav top=AuthProbePage prev=SFAuthenticationViewController' \
    'tap 720 2400' 'wait-render sent Auth Tab open request' \
    'auth ok 2 ioswauth://done?code=private' \
    'wait-render AuthSessionProbe: callback url=ioswauth://done?code=private' \
    'wait-render nav top=AuthProbePage prev=SFAuthenticationViewController' \
    'tap 720 800' 'wait-render sent Auth Tab open request' \
    'auth cancel 3' 'wait-render AuthSessionProbe: error code=1' \
    'wait-render nav top=AuthProbePage prev=SFAuthenticationViewController' 'shot'

grep -aF 'AuthSessionProbe:' "$out/q.log"
grep -aF '[hostpresent] auth open' "/data/local/tmp/ioswine/hostpresent-q$id.log"
test "$(grep -acF 'AuthSessionProbe: callback url=' "$out/q.log")" = 2
test "$(grep -acF 'AuthSessionProbe: error code=1 domain=com.apple.AuthenticationServices.WebAuthenticationSession' "$out/q.log")" = 1
```

Require three accepted starts, in order (shared, ephemeral, shared), two exact
URLs, and one error in `com.apple.AuthenticationServices.WebAuthenticationSession`
with code 1. `hostpresent` must receive `flags=0x0`, `0x1`, `0x0`, all with
`cb_type=0`. Both buttons must be visible and usable again. This checks guest
presentation, dismissal and completion. `hostpresent` has no cookie jar or Chrome.

## Chrome: real profile persistence and isolation

Serve [`cookies.html`](cookies.html) at a dedicated, trusted HTTPS origin. Set
`IOSWINE_AUTH_PROBE_URL` in the guest environment to that URL. Use the Android
presenter with a disposable Chrome profile. The page checks and increments one
synthetic cookie. Tap **Return to AuthSessionProbe** to complete each Auth Tab;
the callback must be `ioswauth://done?before=N&stored=1`.

| Action, in order, starting with a fresh origin | Expected `N` |
| --- | ---: |
| Shared sign-in | 0 |
| Relaunch probe, shared sign-in | 1 |
| Ephemeral sign-in | 0 |
| Ephemeral sign-in in a new session | 0 |
| Open the fixture in regular Chrome; read “Previous visits” and close it | 2 |
| Shared sign-in from a copy of the probe with a distinct `CFBundleIdentifier` | 3 |

Prepare the second guest bundle from the same executable:

```sh
peer=$(mktemp -d "$PWD/build/auth-peer-XXXXXX")/AuthSessionProbe.app
cp -R build/tests/apps/AuthSessionProbe.app "$peer"
python3 - "$peer/Info.plist" <<'PY'
import pathlib, plistlib, sys
p = pathlib.Path(sys.argv[1])
info = plistlib.loads(p.read_bytes())
info['CFBundleIdentifier'] += '.peer'
p.write_bytes(plistlib.dumps(info))
PY
```

Use the same origin and Android user for both guest bundles. Android Back before tapping the return link must give
one guest cancellation and allow another sign-in. A callback with `stored=0`
is a failed cookie test even if it returns to the guest successfully.

## Cookie probe: 3-step persistence + long callback (zeus)

The green **Cookie probe** button runs three sessions back to back, each started
1 s after the previous completion handler (also exercises sequential sessions
in one process). Callback scheme is the Google reversed client id
`com.googleusercontent.apps.1062961139910-tjdcpu6g9ocbglsuhqdn3qdlo0d382id`.
Base URL comes from `IOSWINE_AUTH_COOKIE_BASE` (default `http://127.0.0.1:8765`).

| Step | Mode | URL | Expected callback |
| --- | --- | --- | --- |
| 1 | shared | `/login` (sets `ioswine_auth_user` to the server's test value, Max-Age 3600) | `…:/oauth2redirect/google?code=<2500 B>&state=step1` (len 2593) |
| 2 | shared | `/check?step=2` | `?cookie_memorized=1&user=<test value>&state=step2` |
| 3 | ephemeral | `/check?step=3` | `?cookie_memorized=0&state=step3` |

Run the fixture where Chrome can reach `127.0.0.1:8765`, e.g. on the PC with
`adb reverse tcp:8765 tcp:8765` and:

```sh
python3 tests/apps/AuthSessionProbe/run-cookie-server.py --port 8765
```

Use a fresh origin (clear the cookie in Chrome or change the port). Pass:
`AuthSessionProbe: cookie-probe RESULT=PASS failures=0`, with per-step
`cookie step=N callback len=… url=…` and `cookie step=N PASS` lines. Server
log lines show which `Cookie:` header Chrome sent. Host unit test:
`python3 tests/apps/AuthSessionProbe/test_cookie_server.py`.
