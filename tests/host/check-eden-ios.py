#!/usr/bin/env python3
"""Eden for iOS (build/eden-ios): the parts that can be checked without a Mac.

The bridge exports one C symbol, madeira_emu_eden, and that is the only name
in the export list the relocatable link uses. Its core table names every field
of madeira_emu_core in the header's order. build.sh targets the app's
deployment target, and the Eden pin (commit and content SHA-256) is the same
in build.sh, the README, the bridge's version text and the study. Every patch
is a git diff with a description, offered under Eden's licence, and listed in
the README. The proposed CI job keys on every build input and uses no
restore-keys. The bridge's helpers (config lines, keys, buttons, JIT request
sizes, touch rectangle, mixing) are compiled and run on the host.
"""
from pathlib import Path
import re, shutil, subprocess, sys, tempfile

root = Path(__file__).resolve().parents[2]
here = root / 'build/eden-ios'
bridge = (here / 'bridge/eden_bridge.cpp').read_text()
header = (root / 'app/Madeira/Emulators/madeira_emu.h').read_text()
build = (here / 'build.sh').read_text()
readme = (here / 'README.md').read_text()
study = (root / 'docs/emulators/eden.md').read_text()
job = (here / 'ci-job.yml').read_text()
ok = True


def check(what, cond):
    global ok
    print(('ok   ' if cond else 'FAIL ') + what)
    ok &= bool(cond)


# Exports: one extern "C" function, one name in the list.
externs = re.findall(r'extern "C"[^\n]*?(\w+)\(void\)', bridge)
check('the bridge defines exactly one C function, madeira_emu_eden', externs == ['madeira_emu_eden'])
check('the export list names only _madeira_emu_eden',
      (here / 'bridge/exported_symbols.txt').read_text().split() == ['_madeira_emu_eden'])
check('build.sh links with that list and checks the exports',
      'exported_symbols_list,"$HERE/bridge/exported_symbols.txt"' in build
      and '"_madeira_emu_eden "' in build)

# The core table against the header.
struct = re.search(r'typedef struct \{\s*uint32_t abi;(.*?)\} madeira_emu_core;', header, re.S)[0]
fields = re.findall(r'^\s+(?:[\w\s\*]+?[\s\*]|[\w\s\*]*\(\*)(\w+)\)?(?:\(|;|\[)', struct, re.M)
table = re.search(r'const madeira_emu_core kCore = \{(.*?)\};', bridge, re.S)[1]
named = re.findall(r'^\s+\.(\w+) =', table, re.M)
check(f'kCore names all {len(fields)} madeira_emu_core fields in order', fields and named == fields)
check('the core is the Switch core, drawn through the Metal layer',
      '.system = MADEIRA_EMU_SYSTEM_SWITCH' in table and '.software_video = false' in table)

# Deployment target, pins.
# The app target's deployment target: its own setting, else the project's.
pbx = (root / 'app/Madeira.xcodeproj/project.pbxproj').read_text()
configs = {cid: (name, body) for cid, name, body in re.findall(
    r'\n\t\t(\w+) /\* (\w+) \*/ = \{\n\t\t\tisa = XCBuildConfiguration;(.*?)\n\t\t\};', pbx, re.S)}
lists = dict(re.findall(r'/\* Build configuration list for (\w+ "[^"]+") \*/ = \{[^}]*?'
                        r'buildConfigurations = \((.*?)\);', pbx, re.S))


def deployment_targets(owner):
    found = {}
    for cid in re.findall(r'(\w+) /\*', lists[owner]):
        name, body = configs[cid]
        value = re.search(r'IPHONEOS_DEPLOYMENT_TARGET = ([\d.]+);', body)
        found[name] = value[1] if value else None
    return found


project, target = deployment_targets('PBXProject "Madeira"'), deployment_targets('PBXNativeTarget "Madeira"')
effective = {target[name] or project.get(name) for name in target}
ios_min = re.search(r'^IOS_MIN="([\d.]+)"', build, re.M)[1]
check(f'build.sh targets iOS {ios_min}, the app target\'s deployment target',
      effective == {ios_min})
commit = re.search(r'^EDEN_COMMIT="([0-9a-f]+)"', build, re.M)[1]
content = re.search(r'^EDEN_CONTENT_SHA256="([0-9a-f]+)"', build, re.M)[1]
check('the pin is a full commit and a SHA-256', len(commit) == 40 and len(content) == 64)
check('README and study carry the same pin',
      all(commit in text and content in text for text in (readme, study)))
check('the bridge reports the pinned commit', f'"Eden {commit[:7]} (' in bridge)
check('the source comes from Eden\'s GitHub mirror over HTTPS',
      'EDEN_REPO="https://github.com/eden-emulator/mirror.git"' in build)

# Patches.
patches = sorted(p.name for p in (here / 'patches').glob('*.patch'))
listed = re.findall(r'^- `(\d{4}-[\w.-]+\.patch)`', readme, re.M)
check(f'the README lists the {len(patches)} patches in order', patches and listed == patches)
for name in patches:
    text = (here / 'patches' / name).read_text()
    head, _, diff = text.partition('\n---\n')
    check(f'{name}: subject, licence line and a git diff',
          head.startswith('Subject: [PATCH] ') and "Offered under Eden's licence" in head
          and diff.startswith('diff --git ') and '\n@@ ' in diff)

# CI job.
key = re.search(r'run: echo "key=eden-ios-\$\{\{ hashFiles\(([^)]*)\) \}\}"', job)
inputs = re.findall(r"'([^']+)'", key[1]) if key else []
check('the CI key covers build.sh, the patches, the bridge and the contract',
      {'build/eden-ios/build.sh', 'build/eden-ios/patches/**', 'build/eden-ios/bridge/**',
       'app/Madeira/Emulators/madeira_emu.h'} <= set(inputs))
check('the CI job uses exact keys and runs on the Xcode runner',
      'restore-keys' not in job and 'runs-on: xcode-27' in job
      and 'key: plan19-${{ steps.sdk.outputs.key }}-${{ steps.key.outputs.key }}' in job)

# The bridge helpers, on the host.
test = r'''
#include "eden_bridge_util.h"
#include <cmath>
#include <cstdio>
using namespace MadeiraEden;
static int failures = 0;
#define EXPECT(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)
int main() {
    auto e = ParseConfig("# comment\n  a = 1 \n;x\nnoeq\n = v\nresolution_setup=3\r\nb=\n");
    EXPECT(e.size() == 3);
    EXPECT(e[0].first == "a" && e[0].second == "1");
    EXPECT(e[1].first == "resolution_setup" && e[1].second == "3");
    EXPECT(e[2].first == "b" && e[2].second.empty());
    EXPECT(ParseConfig(nullptr).empty());
    EXPECT(ParseBool(" Yes", false) && !ParseBool("off", true) && ParseBool("maybe", true));
    EXPECT(ParseLong("64", 1, 8, 128) == 64 && ParseLong("4", 64, 8, 128) == 64);
    EXPECT(ParseLong("12x", 64, 8, 128) == 64 && ParseLong("", 64, 8, 128) == 64);
    EXPECT(NeedsKeys("/g/Game.NSP") && NeedsKeys("a.xci") && NeedsKeys("b.nca"));
    EXPECT(!NeedsKeys("hb.nro") && !NeedsKeys("x.nso") && !NeedsKeys("dir.nsp/file"));
    std::uint32_t seen = 0;
    for (const auto& b : kButtons) {
        EXPECT((seen & b.madeira) == 0);
        seen |= b.madeira;
        EXPECT(b.eden >= 0 && b.eden <= 19);
    }
    EXPECT(seen == ((1u << 18) - 1));  // A .. CAPTURE; LID is DS only
    EXPECT(ClampAxis(2.0f) == 1.0f && ClampAxis(-3.0f) == -1.0f && ClampAxis(NAN) == 0.0f);
    constexpr std::size_t KiB = 1024, MiB = 1024 * KiB;
    EXPECT(JitRequestSize(128 * MiB, 64 * MiB) == 64 * MiB);
    EXPECT(JitRequestSize(1, 64 * MiB) == 16 * KiB);
    EXPECT(JitRequestSize(20 * KiB, 64 * MiB) == 32 * KiB);
    for (std::size_t first : {64 * MiB, 48 * KiB, 16 * KiB, 9 * MiB + 16 * KiB, 128 * MiB}) {
        const std::size_t smallest = std::min<std::size_t>(first, 8 * MiB);
        std::size_t want = first, steps = 0;
        while (want != smallest && steps < 64) {
            const std::size_t next = NextJitRequest(want, smallest);
            EXPECT(next < want && next >= smallest && next % (16 * KiB) == 0);
            want = next;
            ++steps;
        }
        EXPECT(want == smallest && steps < 16);
    }
    EXPECT(NextJitRequest(64 * MiB, 8 * MiB) == 32 * MiB);
    float r[4];
    EXPECT(NormalizedScreenRect(2000, 1000, 500, 100, 1500, 900, r));
    EXPECT(std::fabs(r[0] - 0.25f) < 1e-6f && std::fabs(r[1] - 0.1f) < 1e-6f);
    EXPECT(std::fabs(r[2] - 0.5f) < 1e-6f && std::fabs(r[3] - 0.8f) < 1e-6f);
    EXPECT(!NormalizedScreenRect(0, 1000, 0, 0, 1, 1, r) && !NormalizedScreenRect(10, 10, 5, 0, 5, 1, r));
    std::int16_t out[3] = {30000, -30000, 5}, in[3] = {10000, -10000, -7};
    MixSaturating(out, in, 3);
    EXPECT(out[0] == 32767 && out[1] == -32768 && out[2] == -2);
    return failures;
}
'''
cxx = shutil.which('c++') or shutil.which('clang++') or shutil.which('g++')
if cxx is None:
    check('a host C++ compiler is available', False)
else:
    with tempfile.TemporaryDirectory() as tmp:
        source, binary = Path(tmp) / 'util.cpp', Path(tmp) / 'util'
        source.write_text(test)
        built = subprocess.run([cxx, '-std=c++20', '-Wall', '-Wextra', '-Werror',
                                '-I', str(here / 'bridge'), '-I', str(root / 'app/Madeira/Emulators'),
                                str(source), '-o', str(binary)], capture_output=True, text=True)
        check('the bridge helpers compile on the host', built.returncode == 0)
        if built.returncode:
            print(built.stderr)
        else:
            ran = subprocess.run([str(binary)], capture_output=True, text=True)
            print(ran.stdout, end='')
            check('the bridge helpers behave', ran.returncode == 0)

if not ok:
    sys.exit(1)
print('PASS: Eden for iOS: exports, core table, pins, patches, CI key and bridge helpers')
