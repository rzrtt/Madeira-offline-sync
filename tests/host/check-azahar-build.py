#!/usr/bin/env python3
"""Check the Azahar (3DS) core's build recipe: source pins, the deployment target, the
patch list, the staged licences and the proposed CI job. No Azahar source needed; with
AZAHAR_SRC set to an unpacked, unpatched Azahar 2127.1.1 tree, every patch is also
dry-run against it."""
from pathlib import Path
import os
import re
import subprocess

root = Path(__file__).resolve().parents[2]
here = root / 'build/azahar-ios'
build = (here / 'build.sh').read_text()


def setting(name):
    match = re.search(rf'^{name}=(\S+)$', build, re.M)
    assert match, name
    return match[1]


# Pins: release tarball, its SHA-256 and the commit its GIT-COMMIT must name.
version, commit, sha = setting('VERSION'), setting('COMMIT'), setting('SHA256')
assert re.fullmatch(r'\d+\.\d+\.\d+', version), version
assert re.fullmatch(r'[0-9a-f]{40}', commit), commit
assert re.fullmatch(r'[0-9a-f]{64}', sha), sha
assert setting('URL') == ('"https://github.com/azahar-emu/azahar/releases/download/$VERSION/'
                          'azahar-unified-source-$VERSION.tar.xz"')
assert '"$(sha256 "$TARBALL" | cut -d\' \' -f1)" != "$SHA256"' in build
assert '"$(tr -d \'[:space:]\' < "$SRC/GIT-COMMIT")" != "$COMMIT"' in build
for doc in [here / 'README.md', root / 'docs/emulators/azahar.md']:
    text = doc.read_text()
    assert version in text and commit in text and sha in text, doc
print(f'PASS Azahar {version} pinned by SHA-256 and commit, named in both documents')

# The core is built for the Madeira app target's deployment target.
project = (root / 'app/Madeira.xcodeproj/project.pbxproj').read_text()


def entry(identifier):
    start = re.search(rf'^\t\t{identifier} /\*[^*]*\*/ = \{{', project, re.M)
    assert start, identifier
    depth, end = 1, start.end()
    while depth:
        depth += (project[end] == '{') - (project[end] == '}')
        end += 1
    return project[start.end():end]


def configurations(list_id):
    names = re.search(r'buildConfigurations = \((.*?)\);', entry(list_id), re.S)[1]
    found = {}
    for identifier, name in re.findall(r'([0-9A-F]{8,24}) /\* (\w+) \*/', names):
        value = re.search(r'IPHONEOS_DEPLOYMENT_TARGET = ([\d.]+);', entry(identifier))
        found[name] = value[1] if value else None
    return found


targets = re.findall(r'buildConfigurationList = ([0-9A-F]+) /\* Build configuration list for '
                     r'PBXNativeTarget "Madeira" \*/', project)
assert len(targets) == 1, targets
project_list = re.search(r'buildConfigurationList = ([0-9A-F]+) /\* Build configuration list for '
                         r'PBXProject "Madeira" \*/', project)[1]
inherited = configurations(project_list)
app = {name: value or inherited[name] for name, value in configurations(targets[0]).items()}
assert set(app.values()) == {setting('DEPLOYMENT_TARGET')}, (app, setting('DEPLOYMENT_TARGET'))
assert '-DCMAKE_OSX_DEPLOYMENT_TARGET="$DEPLOYMENT_TARGET"' in build
assert build.count('-miphoneos-version-min="$DEPLOYMENT_TARGET"') == 2
print(f'PASS core built for iOS {setting("DEPLOYMENT_TARGET")}, the app target\'s deployment target')

# Only the bridge entry point leaves the library; JIT memory is the host's.
for needle in ['-Wl,-exported_symbol,_madeira_emu_azahar', '"$GLOBALS" != "_madeira_emu_azahar"',
               'mprotect|pthread_jit_write_protect_np|vm_protect|mach_vm_protect',
               '-Wl,-undefined,error', 'externals/dynarmic/externals/oaknut',
               '-DENABLE_QT=OFF', '-DENABLE_SDL2=OFF', '-DENABLE_WEB_SERVICE=OFF',
               '-DENABLE_OPENAL=OFF', '-DENABLE_CUBEB=OFF', '-DENABLE_BUILTIN_KEYBLOB=OFF',
               '-DENABLE_VULKAN=ON', '-DUSE_SYSTEM_MOLTENVK=ON', '-DMADEIRA_AZAHAR=1',
               '-DMADEIRA_BRIDGE_DIR="$HERE/bridge"']:
    assert needle in build, needle
assert 'toolchains/azahar' in build and '/out/' in (here / '.gitignore').read_text()
print('PASS build exports one symbol, refuses page-protection calls and keeps frontends out')

# Every patch is documented, applied by build.sh and confined to the source tree.
patches = sorted(path.name for path in (here / 'patches').glob('*.patch'))
readme = (here / 'patches/README.md').read_text()
documented = re.findall(r'^- `(\d{4}-[\w.-]+\.patch)`', readme, re.M)
assert patches == documented, (patches, documented)
assert [name[:4] for name in patches] == [f'{n:04d}' for n in range(1, len(patches) + 1)]
assert 'for p in "$HERE"/patches/[0-9]*.patch; do' in build
for name in patches:
    text = (here / 'patches' / name).read_text()
    paths = re.findall(r'^(?:---|\+\+\+) (\S+)', text, re.M)
    assert paths and all(re.fullmatch(r'[ab]/[\w./+-]+', p) and '..' not in p for p in paths), name
    added = '\n'.join(line for line in text.splitlines() if line.startswith('+'))
    for word in ['MAP_JIT', 'pthread_jit_write_protect_np(', 'mprotect(', 'vm_protect(']:
        assert word not in added, (name, word)
print(f'PASS {len(patches)} patches documented in order, confined to a/ b/ paths, no new W^X calls')

# Licence texts staged with the library.
licences = [line.split() for line in (here / 'licenses.txt').read_text().splitlines()
            if line.strip() and not line.startswith('#')]
assert all(len(fields) == 2 for fields in licences), licences
names = [fields[0] for fields in licences]
assert len(names) == len(set(names)) and {'azahar-LICENSE.txt', 'dynarmic-LICENSE.txt',
                                          'oaknut-LICENSE', 'libressl-COPYING'} <= set(names)
assert 'done < "$HERE/licenses.txt"' in build
print(f'PASS {len(licences)} licence texts mapped for out/licenses')

# The proposed CI job: exact cache key, artifact for the app job, no restore-keys.
job = (here / 'ci-job.yml').read_text()
assert 'restore-keys' not in job
assert 'runs-on: xcode-27' in job and 'run: bash tools/build/ci-input-key.sh' in job
assert ('run: echo "key=azahar-ios-${{ hashFiles(\'build/azahar-ios/**\', '
        '\'app/Madeira/Emulators/madeira_emu.h\') }}" >> "$GITHUB_OUTPUT"') in job
assert 'key: plan19-${{ steps.sdk.outputs.key }}-${{ steps.key.outputs.key }}' in job
assert 'key: plan19-${{ steps.sdk.outputs.key }}-${{ needs.azahar.outputs.key }}' in job
assert 'name: native-azahar-${{ steps.sdk.outputs.key }}' in job
assert 'name: native-azahar-${{ needs.plan.outputs.sdk }}' in job
assert job.count('path: build/azahar-ios/out') == 4 and 'retention-days: 1' in job
assert 'if: steps.cache.outputs.cache-hit != \'true\'' in job
print('PASS CI job caches build/azahar-ios/out under an exact input key and hands it to the app')

# Optional: dry-run every patch against an unpacked, unpatched source tree.
source = os.environ.get('AZAHAR_SRC')
if source:
    tree = Path(source)
    assert (tree / 'GIT-COMMIT').read_text().strip() == commit
    for name in patches:
        subprocess.run(['patch', '-d', str(tree), '-p1', '--dry-run', '--forward', '--silent',
                        '-i', str(here / 'patches' / name)], check=True)
    print(f'PASS all patches apply to {tree}')
