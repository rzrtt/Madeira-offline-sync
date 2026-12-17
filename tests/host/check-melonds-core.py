#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""melonDS behind madeira_emu.h, built and run on this machine.

Static checks (always):
  - build/melonds-ios/build.sh pins melonDS by commit and SHA-256;
  - every config key the bridge reads is documented in docs/emulators/melonds.md;
  - build/melonds-ios/ci-job.yml keys its cache on every input of the build.

Runtime checks (skipped, with exit 0, when cmake, a C/C++ compiler, a clang
with the ARM target, or the network for the first source fetch is missing):
  - build.sh with MELONDS_TARGET=host builds melonDS's core and the bridge
    into libmelonds.a for this machine, the same way as for iOS, and fails
    unless madeira_emu_melonds is its only exported symbol;
  - build/melonds-ios/tests/make-testrom.py builds the test ROM;
  - build/melonds-ios/tests/harness.c drives the library through the
    contract: the core table; refusals (missing, tiny and DSi-only games, a
    broken bios7.bin); both screens and their colours; buttons; touch;
    pacing at 59.83 Hz; 48 kHz audio; pause; battery saves (written on
    pause, found by the next session, the old file kept as .bak before a
    size change); save states (round trip, bad files refused, no write-back
    of a state's save memory); stop and destroy.

Options: --sanitize builds and runs with AddressSanitizer and UBSan.
--jit (Linux) builds melonDS's ARM64 JIT in (patches/0003) and runs the
harness with a JIT pool like the app's, two views of the same pages, and
"jit = 1"; on an x86-64 machine it cross-compiles for aarch64 and runs under
qemu-aarch64, and skips (exit 0) without aarch64-linux-gnu-g++ or qemu.
The first run fetches melonDS (13 MB) and builds it in
build/melonds-ios/work (MELONDS_WORK overrides); later runs reuse it.
The iOS output folder build/melonds-ios/out is never touched.
"""
from pathlib import Path
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile

R = Path(__file__).resolve().parents[2]
HERE = R / 'build/melonds-ios'
ok = True


def check(what, cond):
    global ok
    print(('ok   ' if cond else 'FAIL ') + what)
    ok = ok and bool(cond)


def finish():
    print('PASS' if ok else 'FAIL')
    sys.exit(0 if ok else 1)


# ---- Static checks ----
build = (HERE / 'build.sh').read_text()
check('build.sh pins a melonDS commit',
      re.search(r'^MELONDS_COMMIT=[0-9a-f]{40}$', build, re.M) is not None)
check('build.sh pins the SHA-256 of that commit\'s source',
      re.search(r'^MELONDS_SHA256=[0-9a-f]{64}$', build, re.M) is not None)
check('build.sh checks exported symbols', 'must export only' in build)

bridge = (HERE / 'bridge/madeira_melonds.cpp').read_text()
doc = (R / 'docs/emulators/melonds.md').read_text()
keys = sorted(set(re.findall(r'key == "([a-z0-9_]+)"', bridge)))
check(f'the bridge reads config keys ({len(keys)})', len(keys) >= 8)
missing = [k for k in keys if f'`{k}`' not in doc]
check('docs/emulators/melonds.md documents every config key' + (f' (missing: {missing})' if missing else ''),
      not missing)

job = (HERE / 'ci-job.yml').read_text()
key_line = re.search(r'key: (plan19-\$\{\{ steps\.sdk\.outputs\.key \}\}-melonds-ios-.+)$', job, re.M)
check('ci-job.yml caches under a plan19 SDK key', key_line is not None)
for pattern in ['build/melonds-ios/build.sh', 'build/melonds-ios/bridge/**',
                'build/melonds-ios/patches/**', 'app/Madeira/Emulators/madeira_emu.h']:
    check(f'ci-job.yml cache key covers {pattern}', key_line is not None and f"'{pattern}'" in key_line[1])
check('ci-job.yml uploads native-melonds-<sdk key>', 'name: native-melonds-${{ steps.sdk.outputs.key }}' in job)

# ---- Runtime checks ----
sanitize = '--sanitize' in sys.argv[1:]
jit = '--jit' in sys.argv[1:]
cross = None          # GNU triple of a cross toolchain for the JIT build
runner = []           # how to start the harness (qemu-aarch64 for a cross build)
if jit:
    if sanitize or not sys.platform.startswith('linux'):
        print('SKIP runtime checks: --jit runs on Linux, without --sanitize')
        finish()
    if platform.machine() not in ('aarch64', 'arm64'):
        cross = 'aarch64-linux-gnu'
        tools = [f'{cross}-gcc', f'{cross}-g++', 'qemu-aarch64']
        if not all(shutil.which(t) for t in tools) or not Path(f'/usr/{cross}/lib').is_dir():
            print('SKIP runtime checks: --jit on this machine needs ' + ', '.join(tools))
            finish()
        # The cross toolchain's own libraries (libstdc++.so.6 and the loader)
        runner = ['qemu-aarch64', '-L', f'/usr/{cross}']
cmake = shutil.which('cmake')
cc = shutil.which('cc') or shutil.which('clang') or shutil.which('gcc')
cxx = shutil.which('c++') or shutil.which('clang++') or shutil.which('g++')
clang = os.environ.get('MELONDS_TEST_CLANG') or shutil.which('clang')
if not (cmake and cc and cxx):
    print('SKIP runtime checks: cmake and a C/C++ compiler are needed')
    finish()
if not clang:
    print('SKIP runtime checks: no clang to assemble the test ROM')
    finish()
with tempfile.TemporaryDirectory(prefix='melonds-probe-') as probe:
    src = Path(probe) / 'probe.s'
    src.write_text('    .arm\n    bx lr\n')
    arm = subprocess.run([clang, '--target=armv5te-none-eabi', '-c', str(src), '-o', str(src) + '.o'],
                         capture_output=True).returncode == 0
if not arm:
    print('SKIP runtime checks: this clang has no ARM target for the test ROM')
    finish()

work = Path(os.environ.get('MELONDS_WORK') or HERE / 'work')
out = work / ('out-host-san' if sanitize else 'out-host-jit' if jit else 'out-host')
env = dict(os.environ, MELONDS_TARGET='host', MELONDS_WORK=str(work), MELONDS_OUT=str(out))
env.pop('MELONDS_JIT', None)
env.pop('MELONDS_HOST_CROSS', None)
if jit:
    env['MELONDS_JIT'] = '1'
if cross:
    env['MELONDS_HOST_CROSS'] = cross
if sanitize:
    env['MELONDS_SANITIZE'] = 'address,undefined'
else:
    env.pop('MELONDS_SANITIZE', None)
print(f'building melonDS{" with its JIT" if jit else ""} for {cross or "this machine"} in {work} ...', flush=True)
result = subprocess.run(['bash', str(HERE / 'build.sh')], env=env, capture_output=True, text=True)
log = result.stdout + result.stderr
if result.returncode != 0:
    fetched = any(work.glob('melonDS-*.tar'))
    if not fetched and re.search(r'unable to access|Could not resolve|Failed to connect|returned error', log):
        print('SKIP runtime checks: the melonDS source could not be fetched')
        print(log[-2000:])
        finish()
    print(log[-6000:])
check('build.sh MELONDS_TARGET=host' + (' MELONDS_JIT=1' if jit else '') + ' builds libmelonds.a',
      result.returncode == 0)
if result.returncode != 0:
    finish()

lib = out / 'libmelonds.a'
nm = ['nm', '-gU'] if sys.platform == 'darwin' else [f'{cross}-nm' if cross else 'nm', '-g', '--defined-only']
exported = subprocess.run(nm + [str(lib)], capture_output=True, text=True).stdout
names = sorted({line.split()[-1] for line in exported.splitlines() if len(line.split()) >= 3})
check('libmelonds.a exports only madeira_emu_melonds', names in (['madeira_emu_melonds'], ['_madeira_emu_melonds']))
check('out/ carries the contract, the version and the licences',
      (out / 'madeira_emu.h').is_file() and (out / 'melonds.version').is_file()
      and (out / 'licenses/melonDS-LICENSE.txt').is_file())

with tempfile.TemporaryDirectory(prefix='melonds-check-') as tmp:
    tmp = Path(tmp)
    rom, dsionly = tmp / 'testrom.nds', tmp / 'dsionly.nds'
    for path, extra in [(rom, []), (dsionly, ['--unit-code', '3'])]:
        made = subprocess.run([sys.executable, '-I', str(HERE / 'tests/make-testrom.py'), str(path),
                               '--clang', clang, *extra], capture_output=True, text=True)
        check(f'make-testrom.py {path.name}', made.returncode == 0)
        if made.returncode != 0:
            print(made.stdout + made.stderr)
            finish()

    flags = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-g'] if sanitize else ['-O1']
    runtime = ['-lc++'] if sys.platform == 'darwin' else ['-lstdc++', '-lm', '-lpthread']
    harness = tmp / 'harness'
    built = subprocess.run([f'{cross}-gcc' if cross else cc, '-std=c11', '-D_POSIX_C_SOURCE=200809L',
                            '-Wall', '-Wextra', *flags,
                            '-I', str(R / 'app/Madeira/Emulators'), str(HERE / 'tests/harness.c'),
                            str(lib), *runtime, '-o', str(harness)], capture_output=True, text=True)
    check('harness.c compiles and links against libmelonds.a alone', built.returncode == 0)
    if built.returncode != 0:
        print(built.stdout + built.stderr)
        finish()
    (tmp / 'work').mkdir()
    run_env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1', UBSAN_OPTIONS='print_stacktrace=1')
    for name in ('MELONDS_TEST_SLOW', 'MELONDS_TEST_JIT', 'MELONDS_TEST_EMULATED'):
        run_env.pop(name, None)
    if sanitize or runner:
        run_env['MELONDS_TEST_SLOW'] = '1'
    if jit:
        run_env['MELONDS_TEST_JIT'] = '1'
    if runner:
        run_env['MELONDS_TEST_EMULATED'] = '1'
    try:
        ran = subprocess.run([*runner, str(harness), str(rom), str(dsionly), str(tmp / 'work')], env=run_env,
                             capture_output=True, text=True, timeout=900)
        output = ran.stdout + ran.stderr
        code = ran.returncode
    except subprocess.TimeoutExpired as e:
        output = (e.stdout or b'').decode(errors='replace') if isinstance(e.stdout, bytes) else (e.stdout or '')
        code = None
    for line in output.splitlines():
        if line.startswith(('ok ', 'FAIL', '     ', 'PASS')) or 'Sanitizer' in line or 'runtime error' in line:
            print('  ' + line)
    check('the harness passes' + (' under ASan and UBSan' if sanitize else '')
          + (' with the JIT' if jit else '') + (' under qemu-aarch64' if runner else ''), code == 0)
    if sanitize:
        check('no sanitizer report', 'Sanitizer' not in output and 'runtime error' not in output)
finish()
