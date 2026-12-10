#!/usr/bin/env bash
# Print a ROBOLECTRIC_CP for PresenterPickerTest/PresenterUiTest from an offline
# Gradle cache (Robolectric 4.17 + dependencies, androidx.test monitor/core)
# and an installed SDK platform jar. Extracted AAR classes go to build/.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
cache=${GRADLE_CACHE:-$HOME/.gradle/caches/modules-2/files-2.1}
sdk=${ANDROID_SDK_ROOT:-$HOME/Android}
deps=$PWD/build/robolectric-deps
mkdir -p "$deps"
python3 - "$cache" "$deps" <<'PY'
import os, re, sys, zipfile
cache, deps = sys.argv[1:]
groups = ['org.robolectric', 'junit', 'org.hamcrest', 'com.google.guava', 'org.ow2.asm', 'org.bouncycastle',
          'org.conscrypt', 'com.ibm.icu', 'com.almworks.sqlite4java', 'javax.inject', 'javax.annotation',
          'com.google.auto.value', 'com.google.errorprone', 'org.jspecify', 'org.checkerframework',
          'androidx.test', 'androidx.tracing', 'androidx.annotation']
wanted_aar = {('androidx.test', 'monitor'), ('androidx.test', 'core'), ('androidx.tracing', 'tracing')}
def key(v):
    return [int(x) if x.isdigit() else -1 for x in re.split(r'[.\-]', v)]
best = {}
for g in groups:
    root = os.path.join(cache, g)
    if not os.path.isdir(root):
        continue
    for a in os.listdir(root):
        for v in os.listdir(os.path.join(root, a)):
            for h in os.listdir(os.path.join(root, a, v)):
                for f in os.listdir(os.path.join(root, a, v, h)):
                    p = os.path.join(root, a, v, h, f)
                    jar = f.endswith('.jar') and not f.endswith(('-sources.jar', '-javadoc.jar'))
                    aar = f.endswith('.aar') and (g, a) in wanted_aar
                    if (jar or aar) and ((g, a) not in best or key(v) > key(best[(g, a)][0])):
                        best[(g, a)] = (v, p)
out = []
for (g, a), (v, p) in sorted(best.items()):
    if p.endswith('.aar'):
        target = os.path.join(deps, f'{a}-{v}.jar')
        if os.path.exists(target):
            os.chmod(target, 0o644)
        with zipfile.ZipFile(p) as z, open(target, 'wb') as t:
            t.write(z.read('classes.jar'))
        p = target
    out.append(p)
print(':'.join(out), end='')
PY
printf ':%s\n' "$(ls "$sdk"/platforms/android-35/android.jar)"
