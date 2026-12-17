#!/usr/bin/env python3
"""Console emulator cores, app side (docs/emulators/README.md).

Checks by source what the Linux host cannot build: the Xcode project carries
the Emulators files in the app target only, with the linker variables of
Emulators.xcconfig as the base of the app's Debug and Release builds; the
bridging header imports the C host; LibraryEntry's console fields are optional
(older library files decode); a console game takes its own way at every point
where a Windows game's would start Wine, and nothing about consoles shows
without a linked core. The headers are compiled as Objective-C, as the bridging
header includes them.
"""
from pathlib import Path
import re, subprocess, tempfile

root = Path(__file__).resolve().parents[2]
app = root / 'app/Madeira'
emu = app / 'Emulators'
project = (root / 'app/Madeira.xcodeproj/project.pbxproj').read_text()
library = (app / 'Library.swift').read_text()
content = (app / 'ContentView.swift').read_text()
bridging = (app / 'Madeira-Bridging-Header.h').read_text()
failures = 0


def check(condition, label):
    global failures
    print(('PASS: ' if condition else 'FAIL: ') + label)
    if not condition:
        failures += 1


def block(source, head, end='\n    }\n'):
    start = source.index(head)
    return source[start:source.index(end, start) + len(end)]


# ------------------------------------------------------------------ project
sources = ['EmulatorHost.c', 'EmulatorCores.c', 'ConsoleSystem.swift', 'ConsoleControls.swift',
           'ConsoleScreen.swift', 'ConsoleAudio.swift', 'ConsoleSession.swift', 'ConsoleLibrary.swift']
headers = ['madeira_emu.h', 'EmulatorHost.h']
on_disk = sorted(p.name for p in emu.iterdir() if p.suffix in ('.c', '.h', '.swift', '.m', '.xcconfig'))
check(on_disk == sorted(sources + headers + ['Emulators.xcconfig']),
      f'Emulators/ holds the files the project lists ({", ".join(on_disk)})')
app_sources = block(project, 'A3000002 /* Sources */ = {', '\n\t\t};\n')
group = block(project, 'A4000002 /* Madeira */ = {', '\n\t\t};\n')
for name in sources + headers + ['Emulators.xcconfig']:
    ref = re.search(r'(\w+) /\* Emulators/%s \*/ = \{isa = PBXFileReference; [^}]*path = "Emulators/%s"; sourceTree = "<group>"; \};'
                    % (re.escape(name), re.escape(name)), project)
    check(ref is not None and f'{ref.group(1)} /* Emulators/{name} */,' in group,
          f'{name}: a file reference in the app group')
for name in sources:
    built = re.findall(r'(\w+) /\* Emulators/%s in Sources \*/ = \{isa = PBXBuildFile;' % re.escape(name), project)
    check(len(built) == 1 and project.count(f'/* Emulators/{name} in Sources */') == 2
          and f'{built[0]} /* Emulators/{name} in Sources */,' in app_sources,
          f'{name}: compiled in the app target only')
for name in headers + ['Emulators.xcconfig']:
    check(f'/* Emulators/{name} in Sources */' not in project, f'{name}: not compiled')
ids = re.findall(r'^\t\t([0-9A-F]{8}|[0-9A-F]{24}) /\*', project, re.M)
dupes = sorted({i for i in ids if ids.count(i) > 1})
check(not dupes, 'every object in the project has its own ID' + (f' (twice: {dupes[:5]})' if dupes else ''))
xcconfig_ref = re.search(r'(\w+) /\* Emulators/Emulators.xcconfig \*/ = \{isa = PBXFileReference', project).group(1)
bases = re.findall(r'\t\t(\w+) /\* (\w+) \*/ = \{\n\t\t\tisa = XCBuildConfiguration;\n\t\t\tbaseConfigurationReference = (\w+)', project)
check(sorted((b[0], b[1]) for b in bases if b[2] == xcconfig_ref) == [('A8000003', 'Debug'), ('A8000004', 'Release')]
      and len(bases) == 2, "Emulators.xcconfig is the base of the app target's Debug and Release only")
check(project.count('"OTHER_LDFLAGS[sdk=iphoneos*]" = ("$(inherited)", "$(MADEIRA_VULKAN_LDFLAGS)");') == 2,
      "the app's own device linker flags still start with $(inherited)")
xcconfig = (emu / 'Emulators.xcconfig').read_text()
for core in ('MELONDS', 'AZAHAR', 'EDEN'):
    check(re.search(rf'^MADEIRA_EMU_{core}_LDFLAGS =\s*$', xcconfig, re.M) is not None
          and f'$(MADEIRA_EMU_{core}_LDFLAGS)' in xcconfig, f'{core}: empty unless CI passes its library')
check(re.search(r'^OTHER_LDFLAGS = \$\(inherited\) \$\(MADEIRA_EMU_LDFLAGS\)$', xcconfig, re.M) is not None,
      'the cores add to the linker flags, never replace them')
for word in ('PRODUCT_BUNDLE_IDENTIFIER', 'CODE_SIGN', 'ENTITLEMENTS', 'DEVELOPMENT_TEAM'):
    check(word not in xcconfig, f'Emulators.xcconfig leaves {word} alone')
check('#include "Emulators/madeira_emu.h"' in bridging and '#include "Emulators/EmulatorHost.h"' in bridging,
      'the bridging header imports the contract and the C host')

# The headers as the bridging header sees them: Objective-C, warnings as errors.
with tempfile.TemporaryDirectory() as tmp:
    unit = Path(tmp) / 'bridge.m'
    unit.write_text('#include "Emulators/madeira_emu.h"\n#include "Emulators/EmulatorHost.h"\n'
                    'const madeira_emu_core *(*probe)(void) = madeira_emu_melonds;\n')
    for compiler in ('clang', 'cc'):
        try:
            result = subprocess.run([compiler, '-fsyntax-only', '-x', 'objective-c', '-std=gnu11', '-Wall', '-Wextra',
                                     '-Werror', '-I', str(app), str(unit)], capture_output=True, text=True)
        except FileNotFoundError:
            continue
        check(result.returncode == 0, f'the headers compile as Objective-C ({compiler}) {result.stderr.strip()[:300]}')
        break

# ------------------------------------------------------------------ library entry
entry = block(library, 'struct LibraryEntry: Codable, Identifiable {', '\n}\n')
for field in ('var consoleSystem: String?\n', 'var consoleGame: String?\n', 'var consoleControls: [String: [TouchControl]]?\n'):
    check(field in entry, f'LibraryEntry.{field.split(":")[0][4:]} is optional, so older library files decode')
check('CodingKeys' not in entry, 'LibraryEntry keeps its synthesized coding (unknown keys ignored, new ones optional)')

# ------------------------------------------------------------------ the Windows paths
save = block(library, '    func save(_ entry: LibraryEntry, metadata: Bool = false', '\n    }\n')
check('if entry.consoleSystem == nil { GameRecommendations.prepare(&entry, new: isNew) }' in save,
      "saving a console game writes no Windows recommendations")
apply_all = block(library, '    private func applyRecommendations() {')
check('for i in next.indices where next[i].consoleSystem == nil {' in apply_all, 'nor does the start-up pass')
poll = block(library, '    private func poll() {')
check(poll.index('if activeEntry?.consoleSystem != nil { pollConsole(); return }') < poll.index('wine_process_is_running()'),
      "a console session's poll never reads Wine's state")
quit_ = block(library, '    func requestQuit() {')
check(quit_.index('if activeEntry?.consoleSystem != nil {') < quit_.index('winios_post_key(0x12, 1)'),
      'Quit stops a console core instead of sending Alt+F4')
check('ConsoleSystem.prepareFolders()' in block(library, '    private init() {\n        refreshFlag()'),
      'the folders of linked cores are made at start')
check('(model.activeEntry?.consoleSystem != nil ? AnyView(ConsoleSessionMenu())' in library,
      'a console session has its own in-game menu')
toolbar = library[library.index('// With a console core linked (Emulators/)'):]
toolbar = toolbar[:toolbar.index('\n        }\n')]
check('if ConsoleSystem.linkedSystems.isEmpty {\n                Button { browser = true } label: { Label("Add executable", systemImage: "plus") }' in toolbar,
      'with no core linked the + is the executable browser, as before')
launch = block(content, '    private func launchLibraryEntry(_ entry: LibraryEntry) {')
check(launch.split('\n')[2].strip() == 'if entry.consoleSystem != nil { launchConsoleEntry(entry); return }',
      'Play on a console game branches off before anything Windows-specific')
console_launch = block(content, '    private func launchConsoleEntry(_ entry: LibraryEntry) {')
check('guard jitReadyForLaunch(inLibrary: true, entry: entry.id, then: { ConsoleLaunch.start(entry) }) else { return }' in console_launch
      and 'library.current == nil' in console_launch and 'runWineFullSequence' not in console_launch,
      'a console game needs JIT and a free session, and never starts Wine')
session_body = content.split('private var sessionBody:', 1)[1].split('private var portraitBody:', 1)[0]
check('if library.activeEntry?.consoleSystem != nil { ConsoleScreenView() } else { MadeiraMetalView() }' in session_body
      and '.persistentSystemOverlays(.hidden)' in session_body, "a console session's game view replaces Wine's surface")

# ------------------------------------------------------------------ nothing without a core
system = (emu / 'ConsoleSystem.swift').read_text()
prepare = block(system, '    static func prepareFolders() {')
check('guard !systems.isEmpty else { return }' in prepare and 'linkedSystems' in prepare
      and 'removeItem' not in system and 'moveItem' not in system, 'folders only for linked cores; nothing is moved or removed')
menu = (emu / 'ConsoleLibrary.swift').read_text()
check('ForEach(ConsoleSystem.linkedSystems)' in menu, 'the + menu lists linked consoles only')
for name in sources:
    text = (emu / name).read_text()
    check(not re.search(r'MadeiraConfig\.(get|flag)|UserDefaults\.standard\.set', text),
          f'{name}: no new madeira.cfg keys or settings')

print('check-emulator-app: ' + ('PASS' if failures == 0 else f'{failures} FAILED'))
raise SystemExit(1 if failures else 0)
