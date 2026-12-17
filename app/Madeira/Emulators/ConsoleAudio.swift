// SPDX-License-Identifier: GPL-3.0-or-later
// Madeira Converter Exception: see LICENSE-EXCEPTION.md
//
// A console session's sound (docs/emulators/README.md).
//
// The core hands over 16-bit stereo at its own rate (host->audio: 32768 Hz for a
// DS, 32728 Hz for a 3DS, 48000 Hz for a Switch). EmulatorHost.c converts it to
// the output's rate into a ring buffer; here an AVAudioSourceNode pulls from that
// ring on the audio thread, through ConsoleAudioFeed, which hands out silence once
// the session is gone. The audio session is set up as a Windows game's is
// (WineProcessBridge.m): Playback, so the silent switch does not mute a game, and
// short IO slices. It is restarted after an interruption (a call, Siri) and after
// a route change stops the engine, and let go when the session ends, so music
// another app was playing may resume.

import AVFoundation
import Foundation
import os

final class ConsoleAudio {
    private let engine = AVAudioEngine()
    private let feed = ConsoleAudioFeed()
    private var source: AVAudioSourceNode?
    private var observers: [NSObjectProtocol] = []
    private let lock = NSLock()
    private var running = false
    private var paused = false

    /// Sets the session up and starts the engine (silence until attach); returns the
    /// rate the C host converts to. Any thread: the session's start calls it off the main thread.
    func start() -> Double {
        let session = AVAudioSession.sharedInstance()
        do {
            try session.setCategory(.playback, options: [])
            // A core delivers about a frame's sound (16 ms) at a time; 10 ms slices keep up with it.
            try? session.setPreferredIOBufferDuration(0.01)
            try session.setActive(true)
        } catch {
            ConsoleLog.log("audio session: \(error.localizedDescription)", error: true)
        }
        let rate = session.sampleRate > 0 ? session.sampleRate : 48000
        guard let format = AVAudioFormat(standardFormatWithSampleRate: rate, channels: 2) else {
            ConsoleLog.log("audio: no output format at \(Int(rate)) Hz", error: true)
            return rate
        }
        let feed = self.feed
        // The audio thread: no locks but the feed's, no allocation, no Swift objects made.
        let node = AVAudioSourceNode(format: format) { _, _, frameCount, bufferList -> OSStatus in
            let buffers = UnsafeMutableAudioBufferListPointer(bufferList)
            guard buffers.count >= 2, let left = buffers[0].mData?.assumingMemoryBound(to: Float.self),
                  let right = buffers[1].mData?.assumingMemoryBound(to: Float.self) else { return noErr }
            feed.pull(left: left, right: right, frames: frameCount)
            return noErr
        }
        lock.lock()
        engine.attach(node)
        engine.connect(node, to: engine.mainMixerNode, format: format)
        source = node
        engine.prepare()
        do {
            try engine.start()
            running = true
        } catch {
            ConsoleLog.log("audio engine did not start: \(error.localizedDescription)", error: true)
        }
        lock.unlock()
        ConsoleLog.log("audio: \(Int(rate)) Hz, \(String(format: "%.1f", session.ioBufferDuration * 1000)) ms slices")
        DispatchQueue.main.async { [weak self] in self?.observe() }
        return rate
    }

    /// The session's C side: from now on its ring is played.
    func attach(_ console: OpaquePointer) { feed.set(console) }
    /// Silence from now on; the C side may then be destroyed.
    func detach() { feed.set(nil) }

    /// Main thread: Madeira left the foreground, or came back.
    func setPaused(_ pause: Bool) {
        lock.lock(); defer { lock.unlock() }
        guard running, pause != paused else { return }
        paused = pause
        if pause { engine.pause() } else { restart(reason: "resumed") }
    }

    /// Main thread, at the session's end.
    func stop() {
        feed.set(nil)
        for observer in observers { NotificationCenter.default.removeObserver(observer) }
        observers = []
        lock.lock()
        let wasRunning = running
        running = false
        engine.stop()
        if let source { engine.detach(source) }
        source = nil
        lock.unlock()
        // The game's sound is over: another app's music may play again.
        if wasRunning {
            DispatchQueue.global(qos: .utility).async {
                try? AVAudioSession.sharedInstance().setActive(false, options: [.notifyOthersOnDeactivation])
            }
        }
    }

    private func observe() {
        guard observers.isEmpty else { return }
        let center = NotificationCenter.default
        observers.append(center.addObserver(forName: AVAudioSession.interruptionNotification, object: nil,
                                            queue: .main) { [weak self] note in
            let ended = (note.userInfo?[AVAudioSessionInterruptionTypeKey] as? UInt)
                .flatMap(AVAudioSession.InterruptionType.init) == .ended
            guard ended, let self else { return }
            try? AVAudioSession.sharedInstance().setActive(true)
            self.lock.lock(); defer { self.lock.unlock() }
            if self.running && !self.paused { self.restart(reason: "after an interruption") }
        })
        // A route change (headphones, AirPlay) can stop the engine; the mixer converts
        // to a new output rate, so the source keeps its format.
        observers.append(center.addObserver(forName: .AVAudioEngineConfigurationChange, object: engine,
                                            queue: .main) { [weak self] _ in
            guard let self else { return }
            self.lock.lock(); defer { self.lock.unlock() }
            if self.running && !self.paused { self.restart(reason: "after a route change") }
        })
    }

    /// With `lock` held.
    private func restart(reason: String) {
        guard !engine.isRunning else { return }
        do {
            try engine.start()
            ConsoleLog.log("audio engine started again \(reason)")
        } catch {
            ConsoleLog.log("audio engine did not start again \(reason): \(error.localizedDescription)", error: true)
        }
    }
}

/// What the audio thread plays from: the session's C side while it lives, silence
/// otherwise. The lock is held only for one pull, so taking the session away waits
/// at most for the pull in progress.
final class ConsoleAudioFeed {
    private let lock: UnsafeMutablePointer<os_unfair_lock>
    private var console: OpaquePointer?

    init() {
        lock = UnsafeMutablePointer<os_unfair_lock>.allocate(capacity: 1)
        lock.initialize(to: os_unfair_lock())
    }
    deinit {
        lock.deinitialize(count: 1)
        lock.deallocate()
    }

    func set(_ console: OpaquePointer?) {
        os_unfair_lock_lock(lock)
        self.console = console
        os_unfair_lock_unlock(lock)
    }

    /// The audio thread. madeira_console_audio_pull plays silence for a NULL session.
    func pull(left: UnsafeMutablePointer<Float>, right: UnsafeMutablePointer<Float>, frames: AVAudioFrameCount) {
        os_unfair_lock_lock(lock)
        madeira_console_audio_pull(console, left, right, frames)
        os_unfair_lock_unlock(lock)
    }
}
