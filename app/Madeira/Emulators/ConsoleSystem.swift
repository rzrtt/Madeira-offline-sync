// SPDX-License-Identifier: GPL-3.0-or-later
// Madeira Converter Exception: see LICENSE-EXCEPTION.md
//
// The consoles Madeira plays once their emulator core is linked
// (docs/emulators/README.md): which ones are, and their folders.
//
// A core is linked when CI built its static library and the app force-loaded
// it (Emulators.xcconfig); otherwise EmulatorCores.c's weak stand-in answers
// NULL and that console does not exist for the app: no folder is created, no
// library entry is offered, nothing in the interface names it. With no core
// linked the app is exactly what it was before consoles.
//
// Folders, per console (<id> is nds, 3ds or switch):
//   Documents/consoles/<id>/games/   the player's game files (the Files app shows them)
//   Documents/consoles/<id>/         what the core keeps: saves, states/, and the
//                                    player's own BIOS, firmware and keys
//   Library/Caches/consoles/<id>/    what iOS may purge: shader and pipeline caches
// Madeira never downloads any of those files; the player copies them in.

import CoreGraphics
import Foundation

enum ConsoleSystem: String, CaseIterable, Identifiable {
    case nds
    case n3ds = "3ds"
    case nswitch = "switch"

    var id: String { rawValue }

    /// madeira_emu_system's value (madeira_emu.h).
    var code: Int32 {
        switch self {
        case .nds: return 1
        case .n3ds: return 2
        case .nswitch: return 3
        }
    }

    var name: String {
        switch self {
        case .nds: return "Nintendo DS"
        case .n3ds: return "Nintendo 3DS"
        case .nswitch: return "Nintendo Switch"
        }
    }

    /// The library's badge for its games.
    var shortName: String {
        switch self {
        case .nds: return "DS"
        case .n3ds: return "3DS"
        case .nswitch: return "Switch"
        }
    }

    var symbol: String {
        switch self {
        case .nds, .n3ds: return "rectangle.split.1x2"
        case .nswitch: return "gamecontroller"
        }
    }

    /// Two screens, the lower one the touch screen (madeira_emu.h: screen 1).
    var twoScreens: Bool { self != .nswitch }

    /// A screen's size before the core's first frame has said otherwise: the
    /// layout uses it until then.
    func nominalSize(screen: Int) -> CGSize {
        switch self {
        case .nds: return CGSize(width: 256, height: 192)
        case .n3ds: return screen == 0 ? CGSize(width: 400, height: 240) : CGSize(width: 320, height: 240)
        case .nswitch: return CGSize(width: 1280, height: 720)
        }
    }

    /// The JIT pool a session asks for when this console's game is the run's
    /// first console game (ConsoleJIT): melonDS's code cache is a few MB,
    /// Azahar's and Eden's recompilers (dynarmic) keep much larger ones. The
    /// pool is taken once per app run, so it is sized for the largest linked core.
    var poolMB: Int {
        switch self {
        case .nds: return 64
        case .n3ds: return 256
        case .nswitch: return 384  // Eden: 320-384 MB of dynarmic code caches (docs/emulators/eden.md)
        }
    }

    // MARK: The linked core (EmulatorHost.c)

    /// Its core is linked into this build and fits this host (ABI, system, entry points).
    var linked: Bool { madeira_console_linked(code) != 0 }
    static var linkedSystems: [ConsoleSystem] { allCases.filter(\.linked) }
    var coreName: String { String(cString: madeira_console_core_name(code)) }
    var coreVersion: String { String(cString: madeira_console_core_version(code)) }
    /// The game files its core opens: lowercase extensions without the dot.
    var extensions: [String] {
        (0..<madeira_console_extension_count(code)).compactMap { index in
            madeira_console_extension(code, index).map { String(cString: $0) }
        }
    }
    /// Frames come through video_frame (ConsoleScreen draws them); false: the
    /// core renders with Vulkan into ConsoleScreenHost's layer itself.
    var softwareVideo: Bool { madeira_console_software_video(code) != 0 }

    // MARK: Folders

    static var root: URL { LibraryModel.documents.appendingPathComponent("consoles", isDirectory: true) }
    var dataFolder: URL { Self.root.appendingPathComponent(rawValue, isDirectory: true) }
    var gamesFolder: URL { dataFolder.appendingPathComponent("games", isDirectory: true) }
    var statesFolder: URL { dataFolder.appendingPathComponent("states", isDirectory: true) }
    var cacheFolder: URL {
        FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask)[0]
            .appendingPathComponent("consoles", isDirectory: true)
            .appendingPathComponent(rawValue, isDirectory: true)
    }

    /// At app start (LibraryModel): the folders of every linked console, so its
    /// games folder is there in Files to copy games into. Nothing without a core.
    /// Only creates; never moves or removes anything.
    static func prepareFolders() {
        let systems = linkedSystems
        guard !systems.isEmpty else { return }
        let fm = FileManager.default
        for system in systems {
            for folder in [system.gamesFolder, system.statesFolder, system.cacheFolder] {
                do { try fm.createDirectory(at: folder, withIntermediateDirectories: true) } catch {
                    LogStore.shared.log("[console] could not create \(folder.lastPathComponent) for \(system.rawValue): "
                                        + error.localizedDescription, level: .error)
                }
            }
        }
        LogStore.shared.log("[console] cores: " + systems.map { "\($0.rawValue)=\($0.coreName) \($0.coreVersion)" }
            .joined(separator: ", "))
    }

    /// The game files in the games folder and its subfolders (a game kept in a
    /// folder of its own), by name. Read off the main thread: a folder of
    /// Switch dumps is large, but only names are read.
    func gameFiles() -> [URL] {
        let wanted = Set(extensions)
        guard !wanted.isEmpty, let walker = FileManager.default.enumerator(
            at: gamesFolder, includingPropertiesForKeys: [.isRegularFileKey],
            options: [.skipsHiddenFiles, .skipsPackageDescendants]) else { return [] }
        var found: [URL] = []
        for case let url as URL in walker where wanted.contains(url.pathExtension.lowercased()) {
            if (try? url.resourceValues(forKeys: [.isRegularFileKey]).isRegularFile) == true { found.append(url) }
            if found.count >= 2000 { break }
        }
        return found.sorted { $0.lastPathComponent.localizedStandardCompare($1.lastPathComponent) == .orderedAscending }
    }

    // MARK: Paths relative to Documents (LibraryEntry.consoleGame)

    /// "consoles/nds/games/Game.nds" for a file under Documents, nil elsewhere.
    static func documentsRelative(_ url: URL) -> String? {
        let base = LibraryModel.documents.resolvingSymlinksInPath().standardizedFileURL.path
        let path = url.resolvingSymlinksInPath().standardizedFileURL.path
        guard path.hasPrefix(base + "/") else { return nil }
        return String(path.dropFirst(base.count + 1))
    }

    /// The file a Documents-relative path names; nil for an empty path or one
    /// that climbs out of Documents.
    static func url(documentsRelative path: String) -> URL? {
        let parts = path.split(separator: "/").map(String.init)
        guard !parts.isEmpty, !parts.contains(".."), !path.hasPrefix("/") else { return nil }
        return parts.reduce(LibraryModel.documents) { $0.appendingPathComponent($1) }
    }
}

/// [console] lines in Madeira's log (LogStore), from Swift and from the C host
/// (EmulatorHost.c's lines carry the prefix already).
enum ConsoleLog {
    static func log(_ text: String, error: Bool = false) {
        LogStore.shared.log("[console] " + text, level: error ? .error : .info)
    }

    /// Once, before the first session: the C host's lines (cores' included) go to LogStore.
    static func connect() {
        guard !connected else { return }
        connected = true
        madeira_console_set_logger { level, line in
            guard let line else { return }
            LogStore.shared.log(String(cString: line), level: level >= 2 ? .error : .info)
        }
    }
    private static var connected = false
}
