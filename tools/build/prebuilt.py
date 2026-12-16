#!/usr/bin/env python3
"""Name, list and check the prebuilt components that let another Mac build only the app.

The app job of .github/workflows/build.yml restores LLVM, FEX, the i386 DLLs,
the runtime components and the native libraries from its caches. At the end of
the job tools/build/publish-prebuilt.sh packs those outputs into a GitHub
release, and tools/build/build-with-prebuilt.sh (codemagic.yaml) fetches them to
build the app elsewhere (docs/building-elsewhere.md).

A release is named after the source inputs of the components it holds: the
app job's cache keys evaluated against the committed tree, and the runtime
components' declared inputs. The build environment (SDK, compiler) is left out:
the release records the runtime SDK key its components were built with, and the
app build verifies the runtime components against it.

  prebuilt.py tag                 release tag for this checkout's component inputs
  prebuilt.py fingerprint         the inputs behind the tag, as JSON
  prebuilt.py files               NUL-separated paths to pack (run after a build)
  prebuilt.py manifest DIR PART…  write DIR/manifest.json for the packed parts
  prebuilt.py check MANIFEST      fail unless MANIFEST was built from these inputs
  prebuilt.py get MANIFEST FIELD  print one field of MANIFEST
"""
import fnmatch
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
WORKFLOW = ROOT / '.github/workflows/build.yml'
FORMAT = 1

# What the app job restores before tools/build-ipa.sh, as its cache paths say.
# toolchains/llvm-mingw-* is left out: tools/build/setup-llvm-mingw.sh downloads
# and checks it itself.
PATHS = [
    'toolchains/llvm-ios-build/.madeira-cache.sha256',
    'toolchains/llvm-ios-build/lib/*.a',
    'toolchains/llvm-ios-build/include',
    'toolchains/llvm-project/llvm/include',
    'FEX/build-ios',
    'app/Madeira/i386-windows',
    '.runtime-cache/dock',
    '.runtime-cache/windows',
    '.runtime-cache/moltenvk',
    '.runtime-cache/zink',
    '.runtime-cache/mesa-d3d12',
    '.runtime-cache/vulkan-pe',
    '.runtime-cache/kosmickrisp',
    'toolchains/gnutls-ios',
    'build/gnutls-ios/obj/*.done',
    'toolchains/ffmpeg-ios',
    'build/ffmpeg/obj',
    'build/freetype-ios/build',
    'research/freetype',
    'app/Madeira/libmadeira_rppairing.a',
    'app/Madeira/legal/LICENSES-rppairing-crates.txt',
    'wine/build-macos',
    'wine/build-arm64ec',
    'app/Madeira/libdxmt_combined.a',
    'build/dxmt-ios/shader-headers',
]
EXCLUDE = ['FEX/build-ios/*.o']  # the FEX cache keeps no object files

# The app job's cache keys for these components (one key line each).
NATIVE = {
    'llvm': '-llvm-ios-',
    'fex': 'needs.plan.outputs.fex',
    'i386': 'needs.plan.outputs.i386',
    'gnutls': '-gnutls-',
    'ffmpeg': '-ffmpeg-',
    'freetype': '-freetype-',
    'rppairing': '-rppairing-',
    'wine-host': '-wine-host-',
    'dxmt': '-dxmt-ios-',
}


def git(*args):
    return subprocess.check_output(['git', '-C', str(ROOT), *args], text=True)


def committed_tree():
    """Path -> object id of every blob and submodule pin in HEAD."""
    tree = {}
    for entry in git('ls-tree', '-r', '-z', 'HEAD').split('\0'):
        if entry:
            meta, path = entry.split('\t', 1)
            tree[path] = meta.split()[2]
    return tree


def digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True).encode()).hexdigest()


def glob_regex(pattern):
    """GitHub's hashFiles globs: ** crosses directories, * and ? do not."""
    out, i = '', 0
    while i < len(pattern):
        if pattern.startswith('**/', i):
            out, i = out + '(?:.*/)?', i + 3
        elif pattern.startswith('**', i):
            out, i = out + '.*', i + 2
        elif pattern[i] == '*':
            out, i = out + '[^/]*', i + 1
        elif pattern[i] == '?':
            out, i = out + '[^/]', i + 1
        else:
            out, i = out + re.escape(pattern[i]), i + 1
    return re.compile(out + r'\Z')


def hash_files(tree, patterns):
    regexes = [glob_regex(p) for p in patterns]

    def matches(path):
        # A matched directory brings its files, as in hashFiles.
        parts = path.split('/')
        return any(r.match('/'.join(parts[:n])) for r in regexes for n in range(1, len(parts) + 1))

    return digest(sorted((p, sha) for p, sha in tree.items() if matches(p)))


def workflow_jobs():
    text = WORKFLOW.read_text()
    parts = re.split(r'^  ([a-z0-9_-]+):\n', text.split('jobs:\n', 1)[1], flags=re.M)
    return dict(zip(parts[1::2], parts[2::2]))


def evaluate(text, tree, jobs):
    """Evaluate a cache key expression against the committed tree."""
    def pin(path):
        if path not in tree:
            raise ValueError(f'not in HEAD: {path}')
        return tree[path]

    text = re.sub(r'\$\(git rev-parse HEAD:([^)]+)\)', lambda m: pin(m[1]), text)
    text = re.sub(r'\$\{\{\s*hashFiles\((.*?)\)\s*\}\}',
                  lambda m: hash_files(tree, re.findall(r"'([^']+)'", m[1])), text)

    def variable(match):
        name = match[1]
        if name in ('runner.os', 'runner.arch') or name.startswith('steps.sdk.outputs.'):
            return '<' + name + '>'  # the build environment, recorded in the manifest
        if name in ('steps.pins.outputs.wine', 'steps.pins.outputs.dxmt'):
            return pin(name.rsplit('.', 1)[1])
        if name in ('needs.plan.outputs.fex', 'needs.plan.outputs.i386'):
            component = name.rsplit('.', 1)[1]
            recipe = re.search(rf'echo "{component}=([^"\n]+)"', jobs['plan'])
            if not recipe:
                raise ValueError(f'the plan job has no {component} key')
            return evaluate(recipe[1], tree, jobs)
        raise ValueError(f'unknown input in a cache key: {name} (update tools/build/prebuilt.py)')

    text = re.sub(r'\$\{\{\s*([\w.-]+)\s*\}\}', variable, text)
    if '${{' in text or '$(' in text:
        raise ValueError(f'unevaluated cache key: {text}')
    return text


def native_inputs(tree):
    jobs = workflow_jobs()
    keys = re.findall(r'^          key: (.+)$', jobs['app'], re.M)
    result = {}
    for name, marker in NATIVE.items():
        found = [k for k in keys if marker in k.split('${{ hashFiles', 1)[0]]
        if len(found) != 1:
            raise ValueError(f'expected one {name} cache key in the app job, found {len(found)}')
        result[name] = evaluate(found[0], tree, jobs)
    return result


def runtime_inputs(tree):
    """runtime-components.py's input_key without the SDK, from the committed tree."""
    contract_text = (ROOT / 'tools/build/runtime-components.json').read_text()
    contract = json.loads(contract_text)
    result = {}
    for name, spec in contract.items():
        inputs = {p: sha for p, sha in tree.items() if p != 'tools/build/runtime-components.json'
                  and any(fnmatch.fnmatchcase(p, pattern) for pattern in spec['inputs'])}
        pins = {p: tree[p] for p in spec['pins']}
        extra = {}
        if name == 'windows':
            extra['prebuilt'] = {p: tree['app/Madeira/' + p] for p in spec['prebuilt']}
            extra['farm'] = sorted(p for p in tree if p.startswith(
                ('app/Madeira/arm64ec-windows/', 'app/Madeira/aarch64-windows/')))
        result[name] = digest([spec, inputs, pins, extra])
    return result


def fingerprint():
    tree = committed_tree()
    return {'format': FORMAT, 'native': native_inputs(tree), 'runtime': runtime_inputs(tree)}


def tag(value=None):
    return 'prebuilt-' + digest(value or fingerprint())[:16]


def files():
    """Every directory, file and link under PATHS, parents first."""
    selected = []
    for pattern in PATHS:
        matches = sorted(ROOT.glob(pattern))
        if not matches:
            raise ValueError(f'nothing to pack at {pattern}')
        for top in matches:
            selected.append(top)
            if top.is_dir() and not top.is_symlink():
                for folder, dirs, names in os.walk(top):
                    dirs.sort()
                    base = Path(folder)
                    selected += [base / d for d in dirs]
                    selected += [base / n for n in sorted(names)]
    paths = [p.relative_to(ROOT).as_posix() for p in selected]
    return [p for p in dict.fromkeys(paths) if not any(fnmatch.fnmatchcase(p, e) for e in EXCLUDE)]


def xcode_version():
    if os.environ.get('PREBUILT_XCODE'):
        return os.environ['PREBUILT_XCODE'].split('\n')
    try:
        return subprocess.check_output(['xcodebuild', '-version'], text=True).split('\n')
    except OSError:
        return ['unknown']


def manifest(folder, parts):
    folder = Path(folder)
    value = fingerprint()
    sdk = os.environ['MADEIRA_RUNTIME_SDK']
    runtime_keys = subprocess.check_output(
        [sys.executable, str(ROOT / 'tools/build/runtime-components.py'), 'key', 'all'], text=True)
    # Packed elsewhere (the Linux export job), the outputs keep the macOS
    # workspace they were built in.
    workspace = os.environ.get('PREBUILT_WORKSPACE') or str(ROOT)
    data = {
        'format': FORMAT,
        'tag': tag(value),
        'fingerprint': value,
        'sdk': sdk,
        'runtime_keys': runtime_keys.split(),
        'fex_key': os.environ.get('PREBUILT_FEX_KEY', ''),
        'i386_key': os.environ.get('PREBUILT_I386_KEY', ''),
        'xcode': xcode_version(),
        'commit': os.environ.get('PREBUILT_TARGET') or git('rev-parse', 'HEAD').strip(),
        'built_commit': git('rev-parse', 'HEAD').strip(),
        'tree': git('rev-parse', 'HEAD^{tree}').strip(),
        'workspace': workspace,
        'run': os.environ.get('GITHUB_SERVER_URL', '') and '{}/{}/actions/runs/{}'.format(
            os.environ['GITHUB_SERVER_URL'], os.environ['GITHUB_REPOSITORY'], os.environ['GITHUB_RUN_ID']),
        'parts': [{'name': Path(p).name, 'size': Path(p).stat().st_size} for p in parts],
    }
    (folder / 'manifest.json').write_text(json.dumps(data, indent=2, sort_keys=True) + '\n')


def check(path):
    data = json.loads(Path(path).read_text())
    if data.get('format') != FORMAT:
        raise SystemExit(f'ERROR: {path}: prebuilt format {data.get("format")}, this checkout reads {FORMAT}')
    here = fingerprint()
    theirs = data.get('fingerprint', {})
    changed = [f'{kind}/{name}' for kind in ('native', 'runtime')
               for name in sorted(set(here[kind]) | set(theirs.get(kind, {})))
               if here[kind].get(name) != theirs.get(kind, {}).get(name)]
    if changed:
        raise SystemExit('ERROR: the prebuilt components were built from other sources: '
                         + ', '.join(changed))
    print(f'Prebuilt components {data["tag"]} match this checkout (built by {data.get("run") or "?"})')


def main(args):
    if args == ['tag']:
        print(tag())
    elif args == ['fingerprint']:
        print(json.dumps(fingerprint(), indent=2, sort_keys=True))
    elif args == ['files']:
        sys.stdout.write(''.join(p + '\0' for p in files()))
    elif len(args) >= 3 and args[0] == 'manifest':
        manifest(args[1], args[2:])
    elif len(args) == 2 and args[0] == 'check':
        check(args[1])
    elif len(args) == 3 and args[0] == 'get':
        value = json.loads(Path(args[1]).read_text())[args[2]]
        print(value if isinstance(value, str) else '\n'.join(
            v['name'] if isinstance(v, dict) else str(v) for v in value))
    else:
        raise SystemExit(__doc__)


if __name__ == '__main__':
    try:
        main(sys.argv[1:])
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        raise SystemExit(f'ERROR: {error}')
