#!/usr/bin/env python3
"""Drive the real Surface launcher on zeus (not headless).

  tools/surface-ui.py launch <App> [--wait S]   LAUNCH broadcast (Aidoku, RedditApp, RedditApp.app...);
                                                 waits up to S s (default 8) for the first frame.
                                                 Requires an APK with the API (no screen tapping, user rule).
  tools/surface-ui.py status                     one-line STATUS (state app pid renderer frames root apps ...)
  tools/surface-ui.py stop                       libioswine-storage.so --session-stop (falls back to Stop)
  tools/surface-ui.py inject tap X Y [MS] | swipe X1 Y1 X2 Y2 [MS] | scroll X1 Y1 X2 Y2 [MS]
                                                 INPUT broadcast: a finger in iOS points (STATUS points=WxH)
                                                 fed to the guest through the presenter's touch path, never
                                                 Android input. scroll = drag then hold (no fling).
  tools/surface-ui.py shot <out.png>                 screencap
  (this interface does not send physical taps, swipes or text)
  tools/surface-ui.py log <out.log>                  pull the newest run log
  tools/surface-ui.py dump                           print clickable UI nodes (text/desc/bounds)
  tools/surface-ui.py run <AppName> <out-dir> [steps...]
      steps: wait:S shot:NAME status inject-tap:X:Y[:MS] inject-swipe:X1:Y1:X2:Y2[:MS]
             inject-scroll:X1:Y1:X2:Y2[:MS]  (stop + log pulled at the end)

Hold /tmp/opencode/zeus-phone.lock around a session to serialize device access.
"""
import os, re, subprocess, sys, time, xml.etree.ElementTree as ET

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ENV = dict(os.environ, DEV_PREFER_TAILSCALE='1')
D = '/data/local/tmp/ioswine'


def dev(*args, timeout=60, check=True):
    r = subprocess.run(['bash', os.path.join(REPO, 'tools/dev.sh'), *args], env=ENV, cwd=REPO,
                       capture_output=True, text=True, timeout=timeout)
    if check and r.returncode not in (0,):
        raise SystemExit(f'dev.sh {args[0]} failed rc={r.returncode}: {r.stderr.strip()[:400]}')
    return r.stdout


def root(cmd, timeout=60):
    out = dev('root', cmd, timeout=timeout, check=False)
    return re.sub(r'\[exit \d+\]\s*$', '', out)


def nodes():
    root(f'uiautomator dump {D}/.ui.xml >/dev/null 2>&1; chmod 644 {D}/.ui.xml')
    local = '/tmp/opencode/.surface-ui.xml'
    dev('pull', f'{D}/.ui.xml', local)
    res = []
    for n in ET.parse(local).iter('node'):
        b = re.findall(r'\d+', n.get('bounds', ''))
        if len(b) != 4:
            continue
        x1, y1, x2, y2 = map(int, b)
        res.append({'text': n.get('text', ''), 'desc': n.get('content-desc', ''), 'pkg': n.get('package', ''),
                    'click': n.get('clickable') == 'true', 'cx': (x1 + x2) // 2, 'cy': (y1 + y2) // 2,
                    'bounds': (x1, y1, x2, y2)})
    return res


def find(label, ns=None):
    ns = ns if ns is not None else nodes()
    lab = label.lower()
    exact = [n for n in ns if n['text'].lower() == lab or n['desc'].lower().split(':')[0] == lab]
    loose = [n for n in ns if lab in n['text'].lower() or lab in n['desc'].lower()]
    return (exact or loose or [None])[0]


def tap(x, y):
    raise SystemExit('refused: physical screen input is disabled in this interface. '
                     'Use the automation API / --session-stop; inject in-app input only in headless harnesses.')


def foreground():
    # A pulled-down shade hides the presenter: scanout then declines the GPU buffer.
    root('cmd statusbar collapse >/dev/null 2>&1')
    root('am start -n org.ioswine.surface/android.app.NativeActivity >/dev/null 2>&1')
    time.sleep(1.5)


AUTO = 'org.ioswine.surface/.AutomationReceiver'
_bal_flag = ['--allow-background-activity-starts']


def auto(action, extras=''):
    """Automation API broadcast as root: (code, data), or None when the installed APK lacks it."""
    while True:
        out = root(f'am broadcast {" ".join(_bal_flag)} -n {AUTO} -a org.ioswine.surface.action.{action} {extras}'.strip(),
                   timeout=60)
        if _bal_flag and re.search(r'Unknown option|Error: Unknown', out):
            _bal_flag.clear()  # older am: the prior am start already brought the presenter forward
            continue
        break
    m = re.search(r'Broadcast completed: result=(-?\d+)(?:, data="(.*)")?', out)
    if not m or m.group(2) is None:
        return None  # no receiver: am reports result=0 without data
    return int(m.group(1)), m.group(2)


def status():
    r = auto('STATUS')
    if r is None:
        return None
    return dict(kv.split('=', 1) for kv in r[1].split() if '=' in kv)


def launch(app, wait=8.0):
    foreground()
    r = auto('LAUNCH', f'--es bundle {app}')
    if r is not None:
        code, data = r
        print(data)
        if code != 0:
            raise SystemExit(f'launch refused ({code}): {data}')
        deadline = time.time() + wait
        st = status() or {}
        while time.time() < deadline and st.get('frameShown') != '1' and st.get('state') in ('launching', 'running'):
            time.sleep(1.0)
            st = status() or {}
        if st.get('state') not in ('launching', 'running'):
            print('guest not running:', ' '.join(f'{k}={v}' for k, v in st.items()))
        p = st.get('pid', '0')
        return int(p) if p.isdigit() and int(p) > 0 else pid()
    raise SystemExit('automation API missing in the installed Surface APK; select a candidate whose APK has '
                     'AutomationReceiver (no tile tapping: user rule 00)')


def inject(op, args):
    """INPUT broadcast; returns the result line, raises on refusal."""
    names = ['x', 'y'] if op == 'tap' else ['x', 'y', 'x2', 'y2']
    if op not in ('tap', 'swipe', 'scroll') or len(args) not in (len(names), len(names) + 1):
        raise SystemExit(f'inject {op}: need ' + ' '.join(n.upper() for n in names) + ' [MS]')
    extras = ' '.join(f'--ef {n} {float(v)}' for n, v in zip(names, args))
    if len(args) > len(names):
        extras += f' --ei ms {int(args[-1])}'
    r = auto('INPUT', f'--es op {op} {extras}')
    if r is None:
        raise SystemExit('automation API (INPUT) missing in the installed Surface APK')
    if r[0] != 0:
        raise SystemExit(f'inject refused ({r[0]}): {r[1]}')
    return r[1]


def pid():
    st = status()
    if st is not None and 'pid' in st:
        # The launcher knows its guest; pidof misses guests whose comm was renamed.
        p = st.get('pid', '0')
        return int(p) if p.isdigit() and int(p) > 0 and st.get('state') in ('launching', 'running') else None
    out = root('for p in $(pidof ioswine-loader); do case "$(tr "\\0" " " < /proc/$p/cmdline)" in '
               '*WebKitHelper*|*/usr/libexec/trustd*) ;; *) echo $p;; esac; done')
    ps = [l for l in out.split() if l.isdigit()]
    return int(ps[0]) if ps else None


SESSION_STOP = ('apk=$(pm path org.ioswine.surface | head -n 1); apk=${apk#package:}; '
                '"${apk%/base.apk}/lib/arm64/libioswine-storage.so" --session-stop')


def stop():
    # Deterministic: the Surface session helper stops the guest (same path as the
    # Stop button, restores SELinux), then the STOP broadcast. Never taps.
    # STOP first so the launcher's own state goes idle (otherwise the next
    # LAUNCH is refused with "Stop <App> first"); --session-stop as backstop.
    if auto('STOP') is not None:
        for _ in range(20):
            st = status() or {}
            if not pid() and st.get('state') in (None, 'idle'):
                return True
            time.sleep(0.5)
    root(SESSION_STOP, timeout=60)
    for _ in range(20):
        if not pid():
            break
        time.sleep(0.5)
    auto('STOP')
    for _ in range(30):
        if not pid():
            return True
        time.sleep(0.5)
    return False


def shot(out):
    root(f'screencap -p {D}/.shot.png; chmod 644 {D}/.shot.png')
    dev('pull', f'{D}/.shot.png', os.path.abspath(out))


def pull_log(out):
    name = root(f'ls -t {D}/runs | head -n 1').strip().splitlines()[-1]
    data = dev('root', f'cat {D}/runs/{name}', timeout=120, check=False)
    with open(out, 'w') as f:
        f.write(re.sub(r'\[exit \d+\]\s*$', '', data))
    return name


def run(app, outdir, steps):
    kinds = ('wait', 'shot', 'status', 'inject-tap', 'inject-swipe', 'inject-scroll')
    if any(s.partition(':')[0] not in kinds for s in steps):
        tap(0, 0)  # adb input steps: refuse before launching anything
    os.makedirs(outdir, exist_ok=True)
    t0 = time.time(); p = launch(app, wait=0.5)
    tl = open(os.path.join(outdir, 'timeline.txt'), 'w')
    tl.write(f'{time.time()-t0:.2f} launched pid={p}\n')
    for s in steps:
        kind, _, rest = s.partition(':')
        tl.write(f'{time.time()-t0:.2f} {s}\n'); tl.flush()
        if kind == 'wait': time.sleep(float(rest))
        elif kind == 'shot': shot(os.path.join(outdir, rest + '.png'))
        elif kind == 'status': tl.write(f'{time.time()-t0:.2f} {(auto("STATUS") or (0, "-"))[1]}\n')
        elif kind.startswith('inject-'): tl.write(f'{time.time()-t0:.2f} {inject(kind[7:], rest.split(":"))}\n')
        else: tap(0, 0)  # tap/swipe/text: refused (user rule 00)
        if pid() is None:
            tl.write(f'{time.time()-t0:.2f} GUEST EXITED\n'); break
    alive = pid() is not None
    stopped = stop()
    name = pull_log(os.path.join(outdir, 'run.log'))
    tl.write(f'{time.time()-t0:.2f} end alive_before_stop={alive} stopped={stopped} log={name}\n'); tl.close()
    print(f'{app}: alive={alive} stopped={stopped} log={name} out={outdir}')


def main(a):
    if not a: print(__doc__); return
    c = a[0]
    if c == 'launch': print('pid', launch(a[1], float(a[3]) if len(a) > 3 and a[2] == '--wait' else 8.0))
    elif c == 'stop': print('stopped', stop())
    elif c == 'status':
        r = auto('STATUS')
        print(r[1] if r else 'automation API missing')
    elif c == 'inject': print(inject(a[1], a[2:]) if len(a) > 1 else __doc__)
    elif c == 'shot': shot(a[1])
    elif c in ('tap', 'swipe', 'text'): tap(0, 0)
    elif c == 'log': print(pull_log(a[1]))
    elif c == 'dump':
        for n in nodes():
            if n['text'] or n['desc']: print(n['cx'], n['cy'], repr(n['text']), repr(n['desc'][:60]), n['pkg'])
    elif c == 'run': run(a[1], a[2], a[3:])
    else: print(__doc__)


if __name__ == '__main__':
    main(sys.argv[1:])
