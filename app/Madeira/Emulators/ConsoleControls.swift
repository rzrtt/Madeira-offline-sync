// SPDX-License-Identifier: GPL-3.0-or-later
// Madeira Converter Exception: see LICENSE-EXCEPTION.md
//
// A console session's on-screen controls (docs/emulators/README.md).
//
// They are TouchControlsModel's controls, drawn and edited by the same overlay
// as a Windows game's, and they feed player 1 through GamepadInput as a Windows
// game's touch controller does. EmulatorHost.c reads player 1 and maps it by
// position to the console's own buttons (madeira_console_map_pad), so a layout
// keeps the XInput names ("A", "LB", "Menu") and only the labels change:
// ControlAction.shownFaceLabel asks faceLabel while a console session runs. The
// face buttons read B (bottom), A (right), Y (left), X (top), as on the console.
//
// A console's screens are arranged differently in each orientation (a DS's two
// screens stacked in portrait, side by side in landscape), so the built-in
// layout is made for the screen at hand, again on every rotation. A layout the
// player edited (Edit controls in the session menu) is kept for the game and
// that orientation (LibraryEntry.consoleControls) and shown instead; Default
// controls in the menu forgets it.

import Combine
import SwiftUI
import UIKit

enum ConsoleControls {
    /// The console of the running session; nil outside one. The buttons' labels follow it.
    private(set) static var activeSystem: ConsoleSystem?
    /// The session's game, whose own layouts are read and written.
    private static var entryID: UUID?
    /// The layout on screen and the orientation it is for ("portrait", "landscape"),
    /// to tell an edit from it; `shownSize` is the size a built-in one was made for.
    private static var shown: [TouchControl] = []
    private static var shownKey = ""
    private static var shownSize = CGSize.zero
    private static var shownInsets = UIEdgeInsets.zero
    /// The game view's latest size and insets, for a layout put off by an edit.
    private static var viewSize = CGSize.zero
    private static var viewInsets = UIEdgeInsets.zero
    private static var editSink: AnyCancellable?

    // MARK: Session

    /// From the session's start (ConsoleLaunch), after LibraryModel.begin set up the
    /// game's control profile: what is not a console's comes off. Gesture zones turn
    /// touches into mouse and keys for Windows and would cover the touch screen; the
    /// named layouts (TouchControlPresets.swift) are Windows layouts, and with one
    /// active an edit here would be written into it. LibraryModel.finish puts both back.
    static func begin(_ entry: LibraryEntry, system: ConsoleSystem) {
        activeSystem = system
        entryID = entry.id
        shown = []; shownKey = ""; shownSize = .zero; viewSize = .zero
        let zones = GestureZonesModel.shared
        zones.selected = nil
        zones.zones = []
        let controls = TouchControlsModel.shared
        controls.selected = nil
        if ControlPresetsModel.enabled { controls.layoutID = nil }
        // An ended edit is the player's own layout for this orientation.
        editSink = controls.$editing.dropFirst().sink { editing in
            guard !editing else { return }
            // $editing publishes before the property changes.
            DispatchQueue.main.async { ConsoleControls.editEnded() }
        }
    }

    /// The session ended; LibraryModel.finish has restored the Windows controls.
    static func end() {
        editSink = nil
        activeSystem = nil
        entryID = nil
        shown = []; shownKey = ""; shownSize = .zero; viewSize = .zero
    }

    /// The game view's size or safe area changed (ConsoleScreenView): the layout for
    /// this orientation, the player's own or the built-in one made for this size.
    static func place(size: CGSize, insets: UIEdgeInsets) {
        guard let system = activeSystem, size.width > 0, size.height > 0 else { return }
        viewSize = size; viewInsets = insets
        let key = size.height > size.width ? "portrait" : "landscape"
        let own = ownLayout(key)
        // The same orientation keeps the player's layout as it is (positions are
        // fractions of the screen) and a built-in one unless the size changed.
        if key == shownKey, own != nil || (size == shownSize && insets == shownInsets) { return }
        // Not under the editor's hands: the edit ends first (editEnded places again).
        let controls = TouchControlsModel.shared
        guard !controls.editing else { return }
        let next = own ?? layout(system, size: size, insets: insets)
        shown = next; shownKey = key; shownSize = size; shownInsets = insets
        controls.selected = nil
        controls.controls = next
        ConsoleLog.log("controls: \(own != nil ? "own" : "built-in") \(key) layout, \(next.count) controls")
    }

    /// The menu's Default controls: the built-in layout for this orientation again.
    static func resetToDefault() {
        guard !shownKey.isEmpty else { return }
        store(nil, key: shownKey)
        let key = shownKey
        shownKey = ""
        place(size: viewSize, insets: viewInsets)
        ConsoleLog.log("controls: \(key) layout back to the built-in one")
    }

    /// The player edited the layout shown in this orientation.
    static var ownLayoutShown: Bool { !shownKey.isEmpty && ownLayout(shownKey) != nil }

    private static func ownLayout(_ key: String) -> [TouchControl]? {
        guard let id = entryID else { return nil }
        return LibraryModel.shared.entries.first { $0.id == id }?.consoleControls?[key]
    }

    private static func editEnded() {
        guard activeSystem != nil, !shownKey.isEmpty else { return }
        let now = TouchControlsModel.shared.controls
        if !same(now, shown) {
            shown = now
            store(now, key: shownKey)
            ConsoleLog.log("controls: own \(shownKey) layout kept, \(now.count) controls")
        }
        // The screen may have turned while the editor was open.
        place(size: viewSize, insets: viewInsets)
    }

    /// Equal but for the controls' identities (an edit that put everything back).
    private static func same(_ a: [TouchControl], _ b: [TouchControl]) -> Bool {
        a.count == b.count && zip(a, b).allSatisfy { x, y in
            x.action == y.action && x.padBinding == y.padBinding && x.locked == y.locked
                && abs(x.nx - y.nx) < 1e-6 && abs(x.ny - y.ny) < 1e-6 && abs(x.scale - y.scale) < 1e-6
        }
    }

    private static func store(_ layout: [TouchControl]?, key: String) {
        let library = LibraryModel.shared
        guard let id = entryID, var entry = library.entries.first(where: { $0.id == id }) else { return }
        var own = entry.consoleControls ?? [:]
        own[key] = layout
        entry.consoleControls = own.isEmpty ? nil : own
        library.save(entry)
    }

    // MARK: Labels

    /// A pad button's name on the console's controller, or nil to keep the usual one.
    static func faceLabel(_ pad: String) -> String? {
        guard let system = activeSystem else { return nil }
        switch pad {
        case "A": return "B"
        case "B": return "A"
        case "X": return "Y"
        case "Y": return "X"
        case "LB": return "L"
        case "RB": return "R"
        // A DS has no ZL/ZR: EmulatorHost.c makes the triggers L and R there.
        case "LT": return system == .nds ? "L" : "ZL"
        case "RT": return system == .nds ? "R" : "ZR"
        case "Menu": return system == .nswitch ? "+" : "START"
        case "View": return system == .nswitch ? "−" : "SELECT"
        case "Guide": return "HOME"
        default: return nil
        }
    }

    // MARK: Built-in layouts

    /// The console's controller for a screen of `size` points with these safe-area
    /// insets, using the editor's controller mappings:
    ///
    ///   L ZL                (landscape: top corners)                ZR R
    ///   D-pad above the stick (3DS, Switch)   face buttons above the right stick (Switch)
    ///   SELECT HOME START (bottom centre; a 3DS in landscape: above the face buttons)
    ///
    /// Portrait puts everything in a band along the bottom, below the screens; the
    /// shoulder buttons sit in a row above the D-pad and face buttons. A DS has no
    /// sticks, ZL/ZR or HOME; a 3DS's C-stick is a small stick in the face
    /// buttons' upper left corner, as on the New 3DS; a Switch adds L3/R3. Placed
    /// in points from the safe-area edges, then normalised, like the Xbox layout
    /// (ControlPresetLayout.xbox): `k` scales it up on a tablet. Right shoulders in
    /// landscape keep clear of the session's menu button (LibraryFloatingItem).
    static func layout(_ system: ConsoleSystem, size: CGSize, insets: UIEdgeInsets) -> [TouchControl] {
        let W = Double(size.width), H = Double(size.height)
        guard W > 0, H > 0 else { return [] }
        let portrait = H > W
        let k = min(max(min(W, H) / 400, 1.0), 1.3)
        let left = max(Double(insets.left), 16), right = max(Double(insets.right), 16)
        let top = max(Double(insets.top), 8), bottom = max(Double(insets.bottom), 12)
        var out: [TouchControl] = []
        func add(_ name: String, _ scale: Double, _ x: Double, _ y: Double) {
            var c = TouchControl()
            c.action = .pad(name)
            c.scale = scale
            c.nx = x / W
            c.ny = y / H
            out.append(c)
        }
        func d(_ scale: Double) -> Double { ControlPresetLayout.baseDiameter * scale }

        let sticks = system != .nds              // the 3DS circle pad, the Switch's left stick
        let rightStick = system == .nswitch
        let triggers = system != .nds            // ZL / ZR
        let home = system != .nds
        let stickScale = 1.3 * k, faceScale = 0.78 * k, dpadScale = 0.7 * k
        let systemScale = 0.75 * k, homeScale = 0.62 * k, clickScale = 0.62 * k, nubScale = 0.55 * k
        let gap = 12 * k
        // A row of four shoulder buttons has to fit a phone's width in portrait.
        let shoulders = triggers ? 4.0 : 2.0
        let fitW = (W - left - right - 16 * k - (triggers ? 16 * k : 0)) / shoulders
        let shoulderScale = min(0.88 * k, fitW / (ControlPresetLayout.baseDiameter * 1.6))

        let dp = d(dpadScale), arm = dp + 6 * k, dpadSpan = 2 * arm + dp
        let face = d(faceScale), o = face / 2 + 22 * k, faceSpan = 2 * o + face
        let stick = d(stickScale)
        let sh = d(shoulderScale), shW = sh * 1.6, shH = sh * 0.74
        let sys = d(systemScale), sysW = sys * 1.2, sysH = sys * 0.5
        let homeD = d(homeScale), click = d(clickScale)

        // The two columns: D-pad (and stick) on the left, face buttons (and stick) on the right.
        let leftW = max(dpadSpan, sticks ? stick : 0), rightW = max(faceSpan, rightStick ? stick : 0)
        let lx = left + 4 * k + leftW / 2, rx = W - right - 4 * k - rightW / 2

        // SELECT/START (with HOME between them): bottom centre, lifting the columns
        // above it where they would meet it. A 3DS in landscape has its touch screen
        // in the middle of the bottom edge: there the row goes above the face buttons.
        let half = home ? sysW / 2 + homeD / 2 + 8 * k : sysW / 2 + 6 * k
        let rowHalf = half + sysW / 2, rowH = max(sysH, home ? homeD : 0)
        let aboveFace = !portrait && system == .n3ds
        let floorY = H - bottom
        var sysY = floorY - rowH / 2 - 2 * k
        var columnsBottom = floorY
        if !aboveFace, lx + leftW / 2 + gap > W / 2 - rowHalf || rx - rightW / 2 - gap < W / 2 + rowHalf {
            columnsBottom = sysY - rowH / 2 - gap
        }

        // Left column: the stick lowest, where the thumb rests, as in the Xbox layout.
        var dpadY = columnsBottom - dpadSpan / 2
        if sticks {
            let y = columnsBottom - stick / 2
            add("LS", stickScale, lx, y)
            dpadY = y - stick / 2 - gap - dpadSpan / 2
            if system == .nswitch {
                add("L3", clickScale, lx + stick / 2 + 14 * k + click / 2, y + stick / 2 - click / 2)
            }
        }
        add("D↑", dpadScale, lx, dpadY - arm)
        add("D←", dpadScale, lx - arm, dpadY)
        add("D→", dpadScale, lx + arm, dpadY)
        add("D↓", dpadScale, lx, dpadY + arm)
        let leftTop = dpadY - dpadSpan / 2

        // Right column: the Switch's right stick lowest, the face buttons above.
        var faceY = columnsBottom - faceSpan / 2
        if rightStick {
            let y = columnsBottom - stick / 2
            add("RS", stickScale, rx, y)
            faceY = y - stick / 2 - gap - faceSpan / 2
            add("R3", clickScale, rx - stick / 2 - 14 * k - click / 2, y + stick / 2 - click / 2)
        }
        add("Y", faceScale, rx, faceY - o)
        add("X", faceScale, rx - o, faceY)
        add("B", faceScale, rx + o, faceY)
        add("A", faceScale, rx, faceY + o)
        // The 3DS C-stick: in the diamond's empty upper left corner.
        if system == .n3ds { add("RS", nubScale, rx - o, faceY - o) }
        var rightTop = faceY - faceSpan / 2

        var sysX = W / 2
        if aboveFace {
            sysY = rightTop - gap - rowH / 2
            sysX = min(rx, W - right - rowHalf)
            rightTop = sysY - rowH / 2
        }
        add("View", systemScale, sysX - half, sysY)
        add("Menu", systemScale, sysX + half, sysY)
        if home { add("Guide", homeScale, sysX, sysY) }

        // Shoulders: L outermost, ZL inboard of it (R and ZR mirrored).
        let shoulderY: Double
        var rightEdge = W - right
        if portrait {
            shoulderY = min(leftTop, rightTop) - gap - shH / 2
        } else {
            shoulderY = top + 6 * k + shH / 2
            let row = CGRect(x: rightEdge - (triggers ? 2 * shW + 8 * k : shW), y: shoulderY - shH / 2,
                             width: triggers ? 2 * shW + 8 * k : shW, height: shH)
            let menu = menuButtonZone(size: size, insets: insets)
            if row.intersects(menu) { rightEdge = Double(menu.minX) - 6 * k }
        }
        add("LB", shoulderScale, left + shW / 2, shoulderY)
        if triggers { add("LT", shoulderScale, left + shW * 1.5 + 8 * k, shoulderY) }
        add("RB", shoulderScale, rightEdge - shW / 2, shoulderY)
        if triggers { add("RT", shoulderScale, rightEdge - shW * 1.5 - 8 * k, shoulderY) }
        return out
    }

    /// Where the session's menu button is (LibraryFloatingItem: 48 points, at its
    /// stored position, kept inside the safe area), with a margin.
    static func menuButtonZone(size: CGSize, insets: UIEdgeInsets) -> CGRect {
        let defaults = UserDefaults.standard
        let nx = defaults.object(forKey: "madeiraLibraryMenuX") as? Double ?? 0.92
        let ny = defaults.object(forKey: "madeiraLibraryMenuY") as? Double ?? 0.12
        let W = Double(size.width), H = Double(size.height), side = 48.0
        let lowX = Double(insets.left) + side / 2 + 8, lowY = Double(insets.top) + side / 2 + 8
        let x = min(max(lowX, W * nx), max(lowX, W - Double(insets.right) - side / 2 - 8))
        let y = min(max(lowY, H * ny), max(lowY, H - Double(insets.bottom) - side / 2 - 8))
        return CGRect(x: x - side / 2 - 4, y: y - side / 2 - 4, width: side + 8, height: side + 8)
    }

    /// The controls' drawn frames in the overlay's points (TouchControlsModel's
    /// diameter and shape), for keeping the screens clear of them (ConsoleScreenLayout).
    static func frames(in size: CGSize) -> [CGRect] {
        let model = TouchControlsModel.shared
        guard model.visible else { return [] }
        return model.controls.map { c in
            let z = TouchControlsModel.size(c)
            return CGRect(x: CGFloat(c.nx) * size.width - z.width / 2, y: CGFloat(c.ny) * size.height - z.height / 2,
                          width: z.width, height: z.height)
        }
    }
}

extension ControlAction {
    /// The text the touch controls draw: padFaceLabel, or the running console's own
    /// button name (faceLabel). Kept out of ControlAction itself, whose layout core
    /// stays free of the emulator layer (tests/host/check-control-presets.py).
    var shownFaceLabel: String {
        if let name = padName, let console = ConsoleControls.faceLabel(name) { return console }
        return padFaceLabel
    }
}
