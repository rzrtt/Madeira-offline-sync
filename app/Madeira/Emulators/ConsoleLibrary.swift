// SPDX-License-Identifier: GPL-3.0-or-later
// Madeira Converter Exception: see LICENSE-EXCEPTION.md
//
// Console games in the library (docs/emulators/README.md): the + menu's console
// entries, the list of a console's game files, a console game's details page
// and its in-game menu. A console game is a library entry like a Windows
// program, with two fields of its own (LibraryEntry.consoleSystem and
// consoleGame), so it shows, sorts, groups and is played as any library game.
// Nothing here appears unless a core is linked (ConsoleSystem.linkedSystems).

import SwiftUI
import UIKit

extension LibraryEntry {
    /// The console this entry's game is for; nil for a Windows program.
    var console: ConsoleSystem? { consoleSystem.flatMap(ConsoleSystem.init(rawValue:)) }

    /// The game file (consoleGame is relative to Documents).
    var consoleGameURL: URL? { consoleGame.flatMap { ConsoleSystem.url(documentsRelative: $0) } }

    /// A new entry for a game file in a console's games folder. `relativePath` holds
    /// the same Documents-relative path: it never names a file in drive_c, so the
    /// Windows-only work on entries (metadata scans, recommendations) passes it by.
    static func console(_ system: ConsoleSystem, file: URL) -> LibraryEntry? {
        guard let relative = ConsoleSystem.documentsRelative(file) else { return nil }
        var entry = LibraryEntry(title: file.deletingPathExtension().lastPathComponent, relativePath: relative, bits: 0)
        entry.consoleSystem = system.rawValue
        entry.consoleGame = relative
        // Most players have no controller with them: the console's buttons on screen.
        entry.touchControls = true
        if let bytes = (try? file.resourceValues(forKeys: [.fileSizeKey]))?.fileSize { entry.folderBytes = Int64(bytes) }
        return entry
    }
}

/// Which console's games the add sheet lists (nil: closed).
final class ConsoleLibrary: ObservableObject {
    static let shared = ConsoleLibrary()
    @Published var adding: ConsoleSystem?
}

/// The library's + once a core is linked: a Windows program as before, or a game
/// for each linked console.
struct ConsoleAddMenu: View {
    let windows: () -> Void
    var body: some View {
        Menu {
            Button(action: windows) { Label("Windows program", systemImage: "app.dashed") }
            ForEach(ConsoleSystem.linkedSystems) { system in
                Button { ConsoleLibrary.shared.adding = system } label: {
                    Label(String(format: L("%@ game"), system.name), systemImage: system.symbol)
                }
            }
        } label: { Label("Add a game", systemImage: "plus") }
    }
}

/// The add sheet (LibrarySheets): choosing a file adds it and opens its details page,
/// as the executable browser does.
struct ConsoleAddSheet: ViewModifier {
    @ObservedObject var model: LibraryModel
    @Binding var selected: LibraryEntry?
    @ObservedObject var consoles = ConsoleLibrary.shared
    func body(content: Content) -> some View {
        content.sheet(item: $consoles.adding) { system in
            NavigationStack {
                ConsoleGameBrowser(system: system) { entry in
                    model.save(entry)
                    consoles.adding = nil
                    selected = model.entries.first { $0.id == entry.id } ?? entry
                }
            }
        }
    }
}

/// A console's game files (its games folder and the folders in it), each added once.
struct ConsoleGameBrowser: View {
    let system: ConsoleSystem
    var select: (LibraryEntry) -> Void
    @Environment(\.dismiss) private var dismiss
    @ObservedObject private var model = LibraryModel.shared
    @State private var files: [URL] = []
    @State private var loaded = false

    var body: some View {
        List {
            Section {
                ForEach(files, id: \.path) { file in
                    let added = isAdded(file)
                    Button {
                        if let entry = LibraryEntry.console(system, file: file) { select(entry) }
                    } label: {
                        HStack {
                            Label(file.lastPathComponent, systemImage: "doc")
                            Spacer()
                            if added { Image(systemName: "checkmark").foregroundStyle(.secondary) }
                        }
                    }.disabled(added)
                }
                if loaded && files.isEmpty { Text("No games here yet.").foregroundStyle(.secondary) }
            } footer: {
                Text(String(format: L("Copy your own %@ game files (%@) into Madeira › consoles › %@ › games with the Files app. BIOS, firmware or keys the emulator asks for go in Madeira › consoles › %@."),
                            system.name, system.extensions.map { "." + $0 }.joined(separator: ", "),
                            system.rawValue, system.rawValue))
            }
        }
        .navigationTitle(String(format: L("%@ games"), system.name))
        .toolbar { ToolbarItem(placement: .cancellationAction) { Button("Done") { dismiss() } } }
        .task {
            let system = system
            files = await Task.detached(priority: .userInitiated) { system.gameFiles() }.value
            loaded = true
        }
    }

    private func isAdded(_ file: URL) -> Bool {
        guard let relative = ConsoleSystem.documentsRelative(file) else { return false }
        return model.entries.contains { $0.consoleGame == relative }
    }
}

/// LibraryDetail's Play look (LibraryPlayStyle is private to Library.swift).
private struct ConsolePlayStyle: ButtonStyle {
    var pending: Bool
    func makeBody(configuration: Configuration) -> some View {
        configuration.label.padding(.horizontal, 18).padding(.vertical, 10)
            .foregroundStyle(.white)
            .background(pending || configuration.isPressed ? Color(uiColor: .darkGray) : .accentColor,
                        in: RoundedRectangle(cornerRadius: 14))
            .scaleEffect(configuration.isPressed ? 0.955 : 1)
            .animation(.spring(response: 0.3, dampingFraction: 0.5), value: configuration.isPressed)
    }
}

/// A console game's details page (LibrarySheets): Play, its name, its controls,
/// the emulator and its options, Remove.
struct ConsoleGameDetail: View {
    @State var entry: LibraryEntry
    var play: (LibraryEntry) -> Void
    @Environment(\.dismiss) private var dismiss
    @ObservedObject private var model = LibraryModel.shared
    @State private var leaving = false
    @State private var remove = false
    @State private var error: String?

    var body: some View {
        let system = entry.console
        NavigationStack {
            Form {
                Section {
                    HStack(spacing: 20) {
                        LibraryArtwork(entry: entry).frame(width: 120, height: 180).clipShape(RoundedRectangle(cornerRadius: 14))
                        VStack(alignment: .leading, spacing: 12) {
                            Text(entry.title).font(.title2.bold())
                            LibraryBadges(entry: entry)
                            if let played = entry.lastPlayed {
                                Text("Last played \(played.formatted(.relative(presentation: .named)))").font(.subheadline).foregroundStyle(.secondary)
                            }
                            Button(action: start) {
                                HStack(spacing: 10) {
                                    // Enabling JIT can take seconds with nothing else on screen.
                                    if model.startingJIT == entry.id {
                                        ProgressView().tint(.white)
                                        Text("Starting JIT").fontWeight(.semibold)
                                    } else {
                                        Image(systemName: "play.fill"); Text("Play").fontWeight(.semibold)
                                    }
                                }.frame(minWidth: 100, minHeight: 30)
                            }
                            .buttonStyle(ConsolePlayStyle(pending: leaving)).disabled(leaving || system?.linked != true)
                        }
                    }.padding(.vertical, 24)
                }
                if let error { Section { Text(error).foregroundStyle(.red) } }
                Section {
                    TextField("Title", text: $entry.title)
                    Toggle("Touch controls", isOn: $entry.touchControls)
                    LabeledContent("Control opacity") {
                        Slider(value: Binding(get: { entry.controlOpacity ?? 0.7 }, set: { entry.controlOpacity = $0 }), in: 0.15...1)
                    }
                    LabeledContent("Control size") {
                        Slider(value: Binding(get: { entry.controlSize ?? 1 }, set: { entry.controlSize = $0 }), in: 0.5...2)
                    }
                    if entry.consoleControls != nil {
                        Button("Default controls", systemImage: "arrow.counterclockwise") { entry.consoleControls = nil }
                    }
                } header: { Text("Game") } footer: {
                    Text("Edit buttons from the in-game menu. Each orientation keeps its own layout.")
                }
                Section("Emulator") {
                    LabeledContent("Console", value: system?.name ?? (entry.consoleSystem ?? ""))
                    if let system, system.linked {
                        LabeledContent("Emulator", value: "\(system.coreName) \(system.coreVersion)")
                    } else {
                        Text("This copy of Madeira has no emulator for this console.").foregroundStyle(.secondary)
                    }
                    LabeledContent("Game file") {
                        Text(entry.consoleGame ?? "").font(.caption.monospaced()).textSelection(.enabled)
                    }
                }
                Section {
                    TextEditor(text: Binding(get: { entry.config ?? "" }, set: {
                        entry.config = $0.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty ? nil : $0
                    }))
                    .font(.body.monospaced()).frame(minHeight: 90)
                    .autocorrectionDisabled().textInputAutocapitalization(.never)
                } header: { Text("Emulator options") } footer: {
                    Text("One key = value per line, handed to the emulator when the game starts. Empty: its defaults.")
                }
                Section { Button("Remove from library", role: .destructive) { remove = true } }
            }
            .navigationTitle("Game details").navigationBarTitleDisplayMode(.inline)
            .toolbar { ToolbarItem(placement: .confirmationAction) { Button("Done") { model.save(entry); dismiss() } } }
        }
        .confirmationDialog("Remove this game from the library? The game file, its saves and states stay in Madeira › consoles.",
                            isPresented: $remove, titleVisibility: .visible) {
            Button("Remove", role: .destructive) { leaving = true; model.remove(entry.id); dismiss() }
        }
        .onDisappear { if !leaving { model.save(entry) } }
        .onReceive(LibraryController.shared.commands) { command in
            guard !leaving, !remove, command == "back" else { return }
            model.save(entry); dismiss()
        }
    }

    /// Play as LibraryDetail plays: the starting screen comes up at once, the entry is
    /// saved, and ContentView.launchLibraryEntry takes it from there.
    private func start() {
        guard !leaving else { return }
        if let held = ConsoleLaunch.blocker(entry), !held.restart { error = held.message; return }
        leaving = true
        model.prepare(entry)
        let profile = entry
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.12) {
            model.save(profile); play(profile)
        }
    }
}

/// The in-game menu of a console session (LibraryHUD shows it in place of a Windows
/// game's): the game is paused while it is open. Controls as for a Windows game,
/// three save state slots, Quit.
struct ConsoleSessionMenu: View {
    @ObservedObject private var model = LibraryModel.shared
    @ObservedObject private var controls = TouchControlsModel.shared
    @AppStorage(TouchControlStyle.key) private var controlStyle = "glass"
    @State private var dates: [Date?] = Array(repeating: nil, count: ConsoleSession.stateSlots)
    @State private var busy = false
    @State private var note: String?
    @State private var confirmLoad: Int?
    @State private var ownLayout = ConsoleControls.ownLayoutShown

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 18) {
                HStack {
                    Label("Paused", systemImage: "pause.circle.fill").font(.title2.bold())
                    Spacer()
                    Button("Done") { model.menu = false }.buttonStyle(.bordered)
                }
                if let session = ConsoleSession.current {
                    Text("\(session.entry.title) · \(session.system.name)").font(.subheadline).foregroundStyle(.secondary)
                }
                Toggle("Touch controls", isOn: $controls.visible)
                LabeledContent("Opacity") { Slider(value: $model.opacity, in: 0.15...1) }
                LabeledContent("Size") { Slider(value: $controls.sizeScale, in: 0.5...2) }
                LabeledContent("Button style") {
                    Picker("Button style", selection: $controlStyle) {
                        ForEach(TouchControlStyle.styles, id: \.id) { Text($0.name).tag($0.id) }
                    }.pickerStyle(.segmented).frame(maxWidth: 220)
                }
                Button("Edit controls", systemImage: "slider.horizontal.3") {
                    controls.visible = true; controls.editing = true; model.menu = false
                }
                if ownLayout {
                    Button("Default controls", systemImage: "arrow.counterclockwise") {
                        ConsoleControls.resetToDefault()
                        ownLayout = ConsoleControls.ownLayoutShown
                    }
                }
                Divider()
                Text("Save states").font(.headline)
                ForEach(1...ConsoleSession.stateSlots, id: \.self) { slot in
                    HStack(spacing: 10) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("Slot \(slot)")
                            Text(dates[slot - 1].map { $0.formatted(date: .abbreviated, time: .shortened) } ?? L("Empty"))
                                .font(.caption).foregroundStyle(.secondary)
                        }
                        Spacer()
                        Button("Save") { save(slot) }.buttonStyle(.bordered).disabled(busy)
                        Button("Load") { confirmLoad = slot }.buttonStyle(.bordered).disabled(busy || dates[slot - 1] == nil)
                    }
                }
                if let note { Text(note).font(.caption).foregroundStyle(.secondary) }
                Text("A state holds the whole game as it is now. The game's own saves are kept as well.")
                    .font(.caption).foregroundStyle(.secondary)
                Divider()
                // Red label and symbol; the menu's .primary style would otherwise win.
                Button(role: .destructive) { model.requestQuit() } label: {
                    Label("Quit game", systemImage: "stop.circle").foregroundStyle(.red)
                }.tint(.red)
                Text("Closes the game. Progress since the game's last save or a save state is lost.")
                    .font(.caption).foregroundStyle(.secondary)
                if model.forceCloseOffered {
                    Button(role: .destructive) {
                        LogStore.shared.log("[console] force close: the emulator did not stop; closing Madeira", level: .error)
                        exit(0)
                    } label: {
                        Label("Force close Madeira", systemImage: "xmark.octagon").foregroundStyle(.red)
                    }.tint(.red)
                    Text("The emulator did not stop. This closes Madeira at once.").font(.caption).foregroundStyle(.secondary)
                }
            }.frame(maxWidth: .infinity, alignment: .leading).padding(22)
                .foregroundStyle(.primary)
        }
        .scrollIndicators(.visible)
        .onAppear { refresh() }
        .confirmationDialog("Load this state? Progress since it was saved is lost.",
                            isPresented: Binding(get: { confirmLoad != nil }, set: { if !$0 { confirmLoad = nil } }),
                            titleVisibility: .visible) {
            Button("Load", role: .destructive) {
                if let slot = confirmLoad { load(slot) }
                confirmLoad = nil
            }
        }
    }

    private func refresh() {
        guard let session = ConsoleSession.current else { return }
        dates = (1...ConsoleSession.stateSlots).map { session.stateDate($0) }
        ownLayout = ConsoleControls.ownLayoutShown
    }

    private func save(_ slot: Int) {
        guard let session = ConsoleSession.current else { return }
        busy = true
        session.saveState(slot) { ok in
            busy = false
            note = ok ? String(format: L("Saved in slot %ld."), slot) : L("The emulator could not save a state.")
            ConsoleLog.log("state slot \(slot) saved: \(ok)", error: !ok)
            refresh()
        }
    }

    private func load(_ slot: Int) {
        guard let session = ConsoleSession.current else { return }
        busy = true
        session.loadState(slot) { ok in
            busy = false
            ConsoleLog.log("state slot \(slot) loaded: \(ok)", error: !ok)
            if ok { model.menu = false } else { note = L("The emulator could not load this state.") }
        }
    }
}
