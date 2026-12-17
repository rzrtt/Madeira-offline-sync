// SPDX-License-Identifier: GPL-3.0-or-later
// Madeira Converter Exception: see LICENSE-EXCEPTION.md
//
// A console game running, and Play's way to it (docs/emulators/README.md).
//
// Play on a console game takes a Windows game's steps up to JIT
// (ContentView.launchConsoleEntry: one session at a time; Play enables JIT
// first when it is off), then comes here instead of Wine:
//
//  1. LibraryModel.begin: the starting screen, the game's control profile and
//     the 0.5 s poll, which for a console game is LibraryModel.pollConsole;
//  2. off the main thread, ConsoleJIT: the app run's JIT pool, taken once
//     through the debugger as Wine's is (StikJITHelper.allocatePool); the
//     debugger detaches right after, as for Wine, and the network the JIT
//     shortcut changed is put back;
//  3. the core: EmulatorHost.c creates it on the game's paths and runs it on a
//     thread of its own, with the input thread beside it;
//  4. the picture (ConsoleScreen.swift), the sound (ConsoleAudio.swift) and the
//     on-screen controls (ConsoleControls.swift) follow the session; the core
//     pauses while the in-game menu is open or Madeira is not in front;
//  5. Quit asks the core to stop; once run() returned, the core is destroyed
//     off the main thread and LibraryModel.consoleEnded returns to the library.
//
// The pool stays for the app run, so another console game in the same run
// starts without the debugger. A Windows game after a console game needs a
// restart (LibraryModel.sessionsThisRun, MADEIRA_ONE_SESSION_PER_RUN), and a
// console game after a Windows game too: that pool is Wine's.

import Combine
import Foundation
import QuartzCore
import UIKit

enum ConsoleLaunch {
    /// A start is on its way (the pool or the core's create() still running).
    private(set) static var opening = false
    /// Quit came before the session existed: it ends as soon as the core is open.
    private(set) static var cancelled = false

    /// Why this game cannot start now; `restart`: a restart of Madeira would let it.
    static func blocker(_ entry: LibraryEntry) -> (message: String, restart: Bool)? {
        guard let system = entry.console else {
            return (L("This copy of Madeira does not know this game's console."), false)
        }
        guard system.linked else {
            return (String(format: L("This copy of Madeira has no %@ emulator."), system.name), false)
        }
        guard let file = entry.consoleGameURL, FileManager.default.fileExists(atPath: file.path) else {
            return (String(format: L("The game file is missing. Copy it back into Madeira › consoles › %@ › games with the Files app, or remove this game."),
                           system.rawValue), false)
        }
        // The pool is taken once per app run, and the debugger leaves right after. One
        // taken for Windows is Wine's.
        if StikJITHelper.poolTaken && !ConsoleJIT.ready { return (LibraryModel.restartMessage, true) }
        return nil
    }

    /// Play, with JIT on (ContentView.launchConsoleEntry). Main thread.
    static func start(_ entry: LibraryEntry) {
        let library = LibraryModel.shared
        guard !opening, ConsoleSession.current == nil, library.current == nil else {
            library.error = L("A session is already running."); return
        }
        if let held = blocker(entry) {
            ConsoleLog.log("play held: \(held.message)")
            if held.restart { library.restartNotice = held.message } else { library.error = held.message }
            return
        }
        guard let system = entry.console, let game = entry.consoleGameURL else { return }
        opening = true
        cancelled = false
        ConsoleLog.connect()
        LogStore.shared.startSessionLog(program: game.lastPathComponent)
        ConsoleLog.log("play \(entry.consoleGame ?? game.lastPathComponent) on \(system.name) with "
                       + "\(system.coreName) \(system.coreVersion) (\(system.softwareVideo ? "software" : "Vulkan") video)")
        library.begin(entry)
        // begin() shows a Windows game's surface; a console draws into its own.
        MetalHostView.shared.isHidden = true
        UIApplication.shared.isIdleTimerDisabled = true
        ConsoleControls.begin(entry, system: system)
        let layer = ConsoleScreenHost.shared.metalLayer
        let audio = ConsoleAudio()
        let request = Request(system: system, game: game.path, data: system.dataFolder.path,
                              cache: system.cacheFolder.path, config: entry.config)
        DispatchQueue.global(qos: .userInitiated).async {
            let opened = ConsoleLaunch.openCore(request, layer: layer, audio: audio)
            DispatchQueue.main.async { ConsoleLaunch.finishOpening(entry, request: request, opened: opened, audio: audio) }
        }
    }

    /// Quit before the session exists (the starting screen's Close session).
    static func cancel() {
        guard opening, !cancelled else { return }
        cancelled = true
        LibraryModel.shared.sessionMessage = L("Closing…")
        ConsoleLog.log("quit while the game was still starting")
    }

    private struct Request {
        var system: ConsoleSystem
        var game: String
        var data: String
        var cache: String
        var config: String?
    }

    private struct Opened {
        var console: OpaquePointer?
        var failure: String?
        var offerJIT = false
    }

    /// Off the main thread: the pool, then the core's create() and its threads.
    private static func openCore(_ request: Request, layer: CAMetalLayer, audio: ConsoleAudio) -> Opened {
        let taken = ConsoleJIT.take()
        guard let pool = taken.pool else { return Opened(console: nil, failure: taken.failure, offerJIT: taken.offerJIT) }
        let system = request.system
        guard let console = madeira_console_create(system.code, pool) else {
            return Opened(console: nil, failure: String(format: L("This copy of Madeira has no %@ emulator."), system.name))
        }
        if !system.softwareVideo {
            // The layer lives for the app's life (ConsoleScreenHost.shared): unretained is enough.
            madeira_console_set_metal_layer(console, Unmanaged.passUnretained(layer).toOpaque())
        }
        madeira_console_set_audio_rate(console, audio.start())
        var reason = [CChar](repeating: 0, count: 512)
        let size = reason.count
        let created = request.game.withCString { game in
            request.data.withCString { data in
                request.cache.withCString { cache in
                    withOptionalCString(request.config) { config in
                        madeira_console_open(console, game, data, cache, config, &reason, size)
                    }
                }
            }
        }
        guard created != 0 else {
            let why = reason.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
            madeira_console_destroy(console)
            return Opened(console: nil, failure: why.isEmpty ? L("The emulator could not start this game.") : why)
        }
        guard madeira_console_run(console) != 0 else {
            madeira_console_destroy(console)
            return Opened(console: nil, failure: L("The emulator's thread could not start."))
        }
        return Opened(console: console, failure: nil)
    }

    /// The game's emulator options as C text, or NULL for none.
    private static func withOptionalCString<R>(_ text: String?, _ body: (UnsafePointer<CChar>?) -> R) -> R {
        guard let text, !text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else { return body(nil) }
        return text.withCString { body($0) }
    }

    /// Main thread: the session runs, or Play ends with why it could not.
    private static func finishOpening(_ entry: LibraryEntry, request: Request, opened: Opened, audio: ConsoleAudio) {
        opening = false
        let library = LibraryModel.shared
        guard let console = opened.console else {
            audio.stop()
            ConsoleLog.log("not started: \(opened.failure ?? "no reason given")", error: true)
            library.launchFailed(opened.failure, offerJIT: opened.offerJIT)
            ConsoleControls.end()
            return
        }
        guard !cancelled, library.current == entry.id else {
            audio.stop()
            DispatchQueue.global(qos: .userInitiated).async {
                madeira_console_destroy(console)
                DispatchQueue.main.async {
                    library.consoleEnded(error: nil)
                    ConsoleControls.end()
                }
            }
            return
        }
        let session = ConsoleSession(entry: entry, system: request.system, console: console, audio: audio)
        ConsoleSession.current = session
        session.start()
    }
}

/// This app run's JIT pool for console cores (EmulatorHost.c's allocator over
/// StikJITHelper's pool). Taken at the first console game's Play, sized for the
/// largest linked core, kept until Madeira quits.
enum ConsoleJIT {
    private static let lock = NSLock()
    private static var pool: OpaquePointer?

    static var ready: Bool {
        lock.lock(); defer { lock.unlock() }
        return pool != nil
    }

    /// Off the main thread: the request suspends Madeira while the debugger maps the pool.
    static func take() -> (pool: OpaquePointer?, failure: String?, offerJIT: Bool) {
        lock.lock(); defer { lock.unlock() }
        if let pool { return (pool, nil, false) }
        let megabytes = ConsoleSystem.linkedSystems.map(\.poolMB).max() ?? 64
        ConsoleLog.log("Allocating \(megabytes)MB JIT pool (BRK will suspend process)...")
        let started = CFAbsoluteTimeGetCurrent()
        guard let region = StikJITHelper.allocatePool(poolSize: megabytes * 1024 * 1024) else {
            // The reason allocatePool recorded (no debugger, placement); the pool lines before it have the detail.
            let reason = StikJITHelper.poolFailure
            ConsoleLog.log("JIT pool allocation failed: \(reason ?? "no reason recorded")", error: true)
            return (nil, reason ?? L("The JIT memory could not be set up. Check the diagnostic log and JIT status."),
                    reason == StikJITHelper.noDebuggerMessage)
        }
        ConsoleLog.log("JIT pool: \(region.size >> 20) MB, RX \(region.rx), RW \(region.rw), "
                       + String(format: "%.2f s", CFAbsoluteTimeGetCurrent() - started))
        guard let made = madeira_jit_pool_create(region.rx, region.rw, region.size) else {
            ConsoleLog.log("the JIT pool's views are not 16 KB aligned: not used", error: true)
            return (nil, L("The JIT memory could not be set up. Check the diagnostic log and JIT status."), false)
        }
        // A split pool's holes are not pool memory (StikJITHelper.poolHole).
        if let hole = StikJITHelper.poolHole { madeira_jit_pool_exclude(made, hole.off, hole.end) }
        if let hole = StikJITHelper.poolHole2 { madeira_jit_pool_exclude(made, hole.off, hole.end) }
        pool = made
        // As the Windows path does right after its pool (ContentView, ml524): the debugger
        // leaves now, at a moment Madeira chooses, rather than mid-game when StikDebug's
        // CPU budget runs out. The pool's pages stay executable.
        let detach = CFAbsoluteTimeGetCurrent()
        StikJITHelper.detachDebugger()
        ConsoleLog.log(String(format: "debugger detached in %.0f ms", (CFAbsoluteTimeGetCurrent() - detach) * 1000))
        // The Madeira JIT shortcut's network changes are undone now that JIT is done.
        JITNetworkShortcut.restoreBlocking()
        ConsoleLog.log("JIT pool ready: \(madeira_jit_pool_capacity(made) >> 20) MB for console cores")
        return (made, nil, false)
    }
}

/// The running console game. Main thread, except where a comment says otherwise.
final class ConsoleSession {
    fileprivate(set) static var current: ConsoleSession?

    let entry: LibraryEntry
    let system: ConsoleSystem
    private let console: OpaquePointer
    private let audio: ConsoleAudio
    private var renderer: ConsoleRenderer?
    private var observers: [NSObjectProtocol] = []
    private var menuSink: AnyCancellable?
    private let started = Date()
    private var stopRequested: Date?
    private var ending = false
    private var menuOpen = false
    private var inactive = false
    private var paused = false
    private var firstFrame = false
    /// Save and load states run here, one at a time; the core is destroyed after them.
    private let stateQueue = DispatchQueue(label: "madeira.console-states", qos: .userInitiated)
    private let stateWork = DispatchGroup()

    fileprivate init(entry: LibraryEntry, system: ConsoleSystem, console: OpaquePointer, audio: ConsoleAudio) {
        self.entry = entry
        self.system = system
        self.console = console
        self.audio = audio
    }

    fileprivate func start() {
        audio.attach(console)
        if system.softwareVideo {
            let renderer = ConsoleRenderer(console: console, screens: system.twoScreens ? 2 : 1)
            renderer.start()
            self.renderer = renderer
        }
        let center = NotificationCenter.default
        observers.append(center.addObserver(forName: UIApplication.willResignActiveNotification, object: nil,
                                            queue: .main) { [weak self] _ in self?.setInactive(true) })
        observers.append(center.addObserver(forName: UIApplication.didBecomeActiveNotification, object: nil,
                                            queue: .main) { [weak self] _ in self?.setInactive(false) })
        // The in-game menu pauses the game; $menu publishes before the change.
        menuSink = LibraryModel.shared.$menu.sink { [weak self] open in
            DispatchQueue.main.async { self?.setMenuOpen(open) }
        }
        inactive = UIApplication.shared.applicationState != .active
        updatePause()
        // The first layout with the session: a Vulkan core hears its surface's size.
        ConsoleScreenHost.shared.superview?.setNeedsLayout()
        ConsoleLog.log("running")
    }

    // MARK: Polling (LibraryModel.pollConsole, every 0.5 s)

    /// The game is on screen: a software core's first frame, or a Vulkan core (whose
    /// frames are not seen here) running for 2 s.
    var showing: Bool {
        if system.softwareVideo { return madeira_console_frame_count(console) > 0 }
        return Date().timeIntervalSince(started) > 2
    }

    /// Quit was asked for this long ago, nil when not.
    var stopAge: TimeInterval? { stopRequested.map { Date().timeIntervalSince($0) } }

    func poll() {
        guard !ending else { return }
        if !firstFrame, madeira_console_frame_count(console) > 0 {
            firstFrame = true
            ConsoleLog.log(String(format: "first frame after %.1f s", Date().timeIntervalSince(started)))
        }
        var result: Int32 = 0
        if madeira_console_ended(console, &result) != 0 { end(result: result) }
    }

    // MARK: Stopping

    /// Quit (LibraryModel.requestQuit): run() returns, and the next poll ends the session.
    func stop() {
        guard stopRequested == nil, !ending else { return }
        stopRequested = Date()
        ConsoleLog.log("quit requested")
        // A paused core still has to see stop() through.
        madeira_console_pause(console, 0)
        madeira_console_stop(console)
    }

    private func end(result: Int32) {
        ending = true
        let asked = stopRequested != nil
        ConsoleLog.log("run() returned \(result)\(asked ? " after Quit" : "")", error: result != 0 && !asked)
        let failure: String? = result != 0 && !asked
            ? String(format: L("%@ stopped with an error (%d). The diagnostic log has the details."), system.coreName, result)
            : nil
        renderer?.stop()
        renderer = nil
        audio.detach()
        audio.stop()
        for observer in observers { NotificationCenter.default.removeObserver(observer) }
        observers = []
        menuSink = nil
        let console = self.console
        let work = stateWork
        DispatchQueue.global(qos: .userInitiated).async {
            // A save state in progress finishes first.
            work.wait()
            madeira_console_destroy(console)
            DispatchQueue.main.async {
                ConsoleSession.current = nil
                LibraryModel.shared.consoleEnded(error: failure)
                ConsoleControls.end()
            }
        }
    }

    // MARK: Pause

    private func setMenuOpen(_ open: Bool) {
        guard menuOpen != open else { return }
        menuOpen = open
        updatePause()
    }

    private func setInactive(_ value: Bool) {
        guard inactive != value else { return }
        inactive = value
        renderer?.setPaused(value)
        audio.setPaused(value)
        updatePause()
    }

    private func updatePause() {
        let next = (menuOpen || inactive) && stopRequested == nil && !ending
        guard next != paused else { return }
        paused = next
        madeira_console_pause(console, next ? 1 : 0)
    }

    // MARK: Input

    /// A finger on the touch screen at (x, y), 0...1 from its top left; nil: lifted.
    func touch(x: Double?, y: Double?) {
        guard !ending else { return }
        if let x, let y { madeira_console_set_touch(console, 1, Float(x), Float(y)) }
        else { madeira_console_set_touch(console, 0, 0, 0) }
    }

    /// The touch screen in `host`'s points: the layout's for software video, the
    /// core's own answer for a Vulkan core (touch_screen_rect); empty for none.
    func touchArea(in host: ConsoleScreenHost) -> CGRect {
        if system.softwareVideo { return host.touchArea }
        var rect: [Float] = [0, 0, 0, 0]
        guard madeira_console_touch_rect(console, &rect) != 0 else { return .zero }
        let width = host.bounds.width, height = host.bounds.height
        return CGRect(x: CGFloat(rect[0]) * width, y: CGFloat(rect[1]) * height,
                      width: CGFloat(rect[2]) * width, height: CGFloat(rect[3]) * height)
    }

    /// The Vulkan surface's new size in pixels (ConsoleTouchView).
    func surfaceResized(width: Int32, height: Int32) {
        guard !ending, !system.softwareVideo else { return }
        madeira_console_surface_resized(console, width, height)
    }

    // MARK: Save states

    static let stateSlots = 3

    /// Slot 1...3 of this game, in the console's data folder (data_dir/states/).
    func stateURL(_ slot: Int) -> URL {
        let game = entry.consoleGameURL?.lastPathComponent ?? entry.id.uuidString
        return system.statesFolder.appendingPathComponent("\(game).\(slot).state")
    }

    /// When the slot was last saved; nil for an empty slot.
    func stateDate(_ slot: Int) -> Date? {
        (try? stateURL(slot).resourceValues(forKeys: [.contentModificationDateKey]))?.contentModificationDate
    }

    func saveState(_ slot: Int, done: @escaping (Bool) -> Void) {
        stateCall(slot, save: true, done: done)
    }

    func loadState(_ slot: Int, done: @escaping (Bool) -> Void) {
        stateCall(slot, save: false, done: done)
    }

    private func stateCall(_ slot: Int, save: Bool, done: @escaping (Bool) -> Void) {
        guard !ending, stopRequested == nil else { done(false); return }
        let url = stateURL(slot), console = self.console, work = stateWork
        work.enter()
        stateQueue.async {
            if save {
                try? FileManager.default.createDirectory(at: url.deletingLastPathComponent(),
                                                         withIntermediateDirectories: true)
            }
            let ok = url.path.withCString { path in
                save ? madeira_console_save_state(console, path) : madeira_console_load_state(console, path)
            } != 0
            work.leave()
            DispatchQueue.main.async { done(ok) }
        }
    }
}
