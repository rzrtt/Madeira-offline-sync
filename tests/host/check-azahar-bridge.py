#!/usr/bin/env python3
"""Check Madeira's Azahar bridge against the emulator contract: the core table's field order,
the single export, no page-protection calls and documented config keys. Compiles and runs
the bridge's Azahar-free helpers with the host C++ compiler. With AZAHAR_BUILD set to a
configured Azahar build tree that includes the bridge (compile_commands.json), the bridge
itself is also syntax-checked against Azahar's headers."""
from pathlib import Path
import json
import os
import re
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
bridge_dir = root / 'build/azahar-ios/bridge'
bridge = (bridge_dir / 'azahar_bridge.cpp').read_text()
header = (root / 'app/Madeira/Emulators/madeira_emu.h').read_text()
docs = (root / 'docs/emulators/azahar.md').read_text()

# The positional core table follows madeira_emu_core field by field.
body = re.search(r'typedef struct \{\n((?:(?!\} madeira_emu_start;).)*?)\} madeira_emu_core;',
                 header, re.S)[1]
body = re.sub(r'/\*.*?\*/', '', body, flags=re.S)
fields = [m[0] or m[1] for m in re.findall(r'\(\*(\w+)\)\(|(\w+)(?:\[\d+\])?;', body)]
assert fields[:6] == ['abi', 'system', 'name', 'version', 'extensions', 'software_video'], fields
table = re.search(r'const madeira_emu_core kCore = \{(.*?)\};', bridge, re.S)[1]
values = [v.strip() for v in table.split(',') if v.strip()]
expected = ['MADEIRA_EMU_ABI', 'MADEIRA_EMU_SYSTEM_3DS', '"Azahar"', 'MADEIRA_AZAHAR_VERSION',
            'kExtensions', 'MADEIRA_AZAHAR_SOFTWARE_VIDEO != 0']
expected += ['&' + ''.join(part.capitalize() for part in name.split('_')) for name in fields[6:]]
assert values == expected, (values, expected)
print(f'PASS core table matches the {len(fields)} contract fields in order')

# One C symbol leaves the core; everything else is in namespace MadeiraAzahar.
exports = re.findall(r'extern "C"[^\n]*', bridge)
assert exports == ['extern "C" __attribute__((visibility("default"))) const madeira_emu_core* '
                   'madeira_emu_azahar(void) {'], exports
code = re.sub(r'//[^\n]*', '', bridge)
for word in ['MAP_JIT', 'mprotect', 'pthread_jit_write_protect_np', 'vm_protect', 'PROT_EXEC',
             'mmap(']:
    assert word not in code, word
assert 'oaknut::host_code_memory = {&emu, &JitAllocate, &JitRelease, &JitInvalidate};' in bridge
assert 'emu.host.jit_alloc(' in bridge and 'emu.host.jit_invalidate(' in bridge
print('PASS only madeira_emu_azahar exported; executable memory only from host->jit_alloc')

# Every config key the bridge reads is documented.
keys = set(re.findall(r'config\.Get(?:Bool|Int)?\("(\w+)"', bridge))
assert len(keys) >= 15, keys
missing = sorted(key for key in keys if f'| `{key}` |' not in docs)
assert not missing, missing
print(f'PASS {len(keys)} config keys documented in docs/emulators/azahar.md')

# The helpers behave as the bridge relies on.
test = r'''
#include "azahar_bridge_util.h"
#include <cassert>
#include <cstdio>
using namespace MadeiraAzahar;
int main() {
    const Config c = ParseConfig("# comment\n; also\n CPU_JIT = off \nresolution=3\nresolution = 12\n"
                                 "cpu_clock = fast\nregion=usa\nbroken line\n = x\nempty =\n");
    assert(!c.GetBool("cpu_jit", true) && c.GetBool("shader_jit", true));
    assert(c.GetInt("resolution", 2, 1, 10) == 10 && c.GetInt("cpu_clock", 100, 5, 400) == 100);
    assert(c.Get("region", "auto") == "usa" && c.Get("empty", "x").empty());
    assert(c.Get("layout", "default") == "default" && c.values.size() == 5);
    assert(ParseConfig(nullptr).values.empty() && ParseConfig("a = yes").GetBool("a", false));
    assert(ParseConfig("a = maybe").GetBool("a", true) && !ParseConfig("a = 0").GetBool("a", true));
    const std::size_t MiB = 1024 * 1024;
    assert(NextJitSize(32 * MiB, 2 * MiB) == 16 * MiB && NextJitSize(3 * MiB, 2 * MiB) == 2 * MiB);
    assert(NextJitSize(2 * MiB, 2 * MiB) == 0 && NextJitSize(MiB, 2 * MiB) == 0);
    const std::uint8_t rgba[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    std::uint8_t bgrx[8] = {};
    RgbaToBgrx(rgba, bgrx, 2);
    assert(bgrx[0] == 3 && bgrx[1] == 2 && bgrx[2] == 1 && bgrx[3] == 0xff && bgrx[4] == 7);
    float r[4];
    assert(NormalizeRect(40, 240, 360, 480, 400, 480, r));
    assert(r[0] == 0.1f && r[1] == 0.5f && r[2] == 0.8f && r[3] == 0.5f);
    assert(!NormalizeRect(10, 0, 10, 5, 100, 100, r) && !NormalizeRect(0, 0, 1, 1, 0, 1, r));
    float x = 3, y = 4;
    ClampToUnitCircle(x, y);
    assert(x > 0.599f && x < 0.601f && y > 0.799f && y < 0.801f);
    x = 0.5f, y = -0.5f;
    ClampToUnitCircle(x, y);
    assert(x == 0.5f && y == -0.5f);
    x = std::nanf(""), y = 1;
    ClampToUnitCircle(x, y);
    assert(x == 0 && y == 0);
    assert(ClampTouch(-1) == 0 && ClampTouch(1) < 1 && ClampTouch(0.5f) == 0.5f);
    assert(ClampTouch(std::nanf("")) == 0);
    assert(WithTrailingSlash("/a") == "/a/" && WithTrailingSlash("/a/") == "/a/");
    std::puts("helpers ok");
}
'''
with tempfile.TemporaryDirectory(prefix='madeira-azahar-') as folder:
    source, program = Path(folder) / 'test.cpp', Path(folder) / 'test'
    source.write_text(test)
    compiler = os.environ.get('CXX', 'c++')
    subprocess.run([compiler, '-std=c++20', '-Wall', '-Wextra', '-Werror', '-I', str(bridge_dir),
                    str(source), '-o', str(program)], check=True)
    subprocess.run([str(program)], check=True, capture_output=True)
print('PASS bridge helpers: config parsing, JIT pool retries, pixels, touch and sticks')

# Optional: the bridge against Azahar's headers, with the definitions of a configured tree.
build = os.environ.get('AZAHAR_BUILD')
if build:
    commands = json.loads((Path(build) / 'compile_commands.json').read_text())
    entry = next(e for e in commands if e['file'].endswith('azahar_bridge.cpp'))
    argv = shlex.split(entry['command'])
    out = argv.index('-o')
    argv = argv[:out] + argv[out + 2:] + ['-fsyntax-only']
    subprocess.run(argv, cwd=entry['directory'], check=True)
    print(f'PASS bridge compiles against the Azahar tree configured in {build}')
