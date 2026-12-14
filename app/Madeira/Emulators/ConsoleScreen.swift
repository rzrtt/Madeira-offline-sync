// SPDX-License-Identifier: GPL-3.0-or-later
// Madeira Converter Exception: see LICENSE-EXCEPTION.md
//
// A console session's picture and touch screen (docs/emulators/README.md).
//
// ConsoleScreenView is the game view in the session's SwiftUI body (ContentView
// .sessionBody). It holds ConsoleScreenHost, whose CAMetalLayer the picture is
// drawn into, and takes the touches that land on the console's touch screen.
//
//  - A software core (melonDS) hands over frames (host->video_frame, kept in
//    EmulatorHost.c's mailboxes). ConsoleRenderer draws the newest ones at the
//    display's rate, each screen a BGRA8 texture scaled into its place:
//    ConsoleScreenLayout stacks a DS's screens in portrait and puts them side by
//    side in landscape; a 3DS's 400x240 screen sits over its 320x240 one.
//  - A Vulkan core (Azahar, Eden) renders into the same layer itself, through
//    MoltenVK (host->metal_layer); the host view is then the core's surface, and
//    the core hears of a new size through surface_resized and says where its
//    touch screen is through touch_screen_rect.
//
// The layer is one for the app's life, as MetalHostView's is for Wine: a core
// creates its Vulkan surface on it once, so a view rebuilt by SwiftUI (rotation)
// only re-parents it. Where the on-screen controls are matters: in portrait the
// screens sit above the controls' band, and in landscape a layout that keeps the
// touch screen clear of the controls wins when it costs little of the picture.

import Combine
import Metal
import QuartzCore
import SwiftUI
import UIKit

/// The layer a console session draws into, for the app's life.
final class ConsoleScreenHost: UIView {
    static let shared = ConsoleScreenHost(frame: CGRect(x: 0, y: 0, width: 320, height: 480))

    override class var layerClass: AnyClass { CAMetalLayer.self }
    var metalLayer: CAMetalLayer { layer as! CAMetalLayer }
    let device = MTLCreateSystemDefaultDevice()

    /// Each screen's place in this view's points (software video), from ConsoleScreenLayout.
    var screens: [CGRect] = []
    /// The touch screen in this view's points (software video); a Vulkan core's is asked for.
    var touchArea = CGRect.zero
    /// Grows with every layout change, so the renderer draws the screens in their new places.
    var layoutVersion = 0

    override init(frame: CGRect) {
        super.init(frame: frame)
        isUserInteractionEnabled = false    // touches go to ConsoleTouchView, which holds this view
        backgroundColor = .black
        isOpaque = true
        contentScaleFactor = UIScreen.main.scale
        metalLayer.device = device
        metalLayer.pixelFormat = .bgra8Unorm
        metalLayer.framebufferOnly = true
        metalLayer.isOpaque = true
    }
    required init?(coder: NSCoder) { fatalError("init(coder:) has not been implemented") }
}

/// Where a console's screens go in the game view.
struct ConsoleScreenLayout: Equatable {
    /// ConsoleScreenHost's frame in the game view: the whole view for software video,
    /// the picture's own rect for a Vulkan core (which lays its screens out inside it).
    var surface = CGRect.zero
    /// Each screen in the host's points (software video).
    var screens: [CGRect] = []
    /// The touch screen in the host's points (software video).
    var touch = CGRect.zero

    /// The screens as the console shows them, in its pixels, and their bounding size:
    /// a DS's two 256x192 screens stacked (portrait) or side by side (landscape), a
    /// 3DS's 400x240 screen over its 320x240 one, a Switch's one 1280x720 screen.
    static func arrangement(_ system: ConsoleSystem, portrait: Bool) -> (shapes: [CGRect], size: CGSize) {
        let top = system.nominalSize(screen: 0)
        guard system.twoScreens else { return ([CGRect(origin: .zero, size: top)], top) }
        let bottom = system.nominalSize(screen: 1)
        if system == .nds && !portrait {
            let height = max(top.height, bottom.height)
            return ([CGRect(x: 0, y: (height - top.height) / 2, width: top.width, height: top.height),
                     CGRect(x: top.width, y: (height - bottom.height) / 2, width: bottom.width, height: bottom.height)],
                    CGSize(width: top.width + bottom.width, height: height))
        }
        let width = max(top.width, bottom.width)
        return ([CGRect(x: (width - top.width) / 2, y: 0, width: top.width, height: top.height),
                 CGRect(x: (width - bottom.width) / 2, y: top.height, width: bottom.width, height: bottom.height)],
                CGSize(width: width, height: top.height + bottom.height))
    }

    /// `bounds`: the game view; `insets`: its safe area; `controls`: the on-screen
    /// controls' frames in the same points (none while they are hidden).
    static func make(_ system: ConsoleSystem, software: Bool, bounds: CGRect, insets: UIEdgeInsets,
                     controls: [CGRect]) -> ConsoleScreenLayout {
        let portrait = bounds.height > bounds.width
        let (shapes, size) = arrangement(system, portrait: portrait)
        // The screens may use the bottom edge too: the home indicator fades out in a session.
        let safe = CGRect(x: bounds.minX + insets.left, y: bounds.minY + insets.top,
                          width: max(0, bounds.width - insets.left - insets.right),
                          height: max(0, bounds.height - insets.top))
        let picture = place(shapes: shapes, size: size, safe: safe, portrait: portrait, controls: controls)
        var layout = ConsoleScreenLayout()
        guard software else {
            layout.surface = picture.integral
            return layout
        }
        layout.surface = bounds
        let scale = size.width > 0 ? picture.width / size.width : 0
        layout.screens = shapes.map { shape in
            CGRect(x: picture.minX - bounds.minX + shape.minX * scale, y: picture.minY - bounds.minY + shape.minY * scale,
                   width: shape.width * scale, height: shape.height * scale)
        }
        layout.touch = layout.screens.count > 1 ? layout.screens[1] : layout.screens.first ?? .zero
        return layout
    }

    /// The picture's rect. Portrait: as large as fits above the controls' band,
    /// along the top. Landscape: as large as fits, centred; for two screens, the
    /// candidate that keeps the screens (the touch screen above all) clearest of
    /// the controls, among those at least three quarters the largest picture's scale.
    private static func place(shapes: [CGRect], size: CGSize, safe: CGRect, portrait: Bool,
                              controls: [CGRect]) -> CGRect {
        let full = fit(size, in: safe, top: portrait) ?? safe
        // The controls in the lower half form the band along the bottom.
        let low = controls.filter { $0.midY > safe.midY }
        var above: CGRect?
        if let band = low.map({ $0.minY }).min() {
            above = CGRect(x: safe.minX, y: safe.minY, width: safe.width, height: band - 8 - safe.minY)
        }
        if portrait {
            if let above, let picture = fit(size, in: above, top: true) { return picture }
            return full
        }
        guard shapes.count > 1 else { return full }
        var candidates: [CGRect] = [full]
        if let picture = fit(size, in: safe, top: true) { candidates.append(picture) }
        if let above, let picture = fit(size, in: above, top: false) { candidates.append(picture) }
        let lefts = controls.filter { $0.midX < safe.midX }.map { $0.maxX }
        let rights = controls.filter { $0.midX >= safe.midX }.map { $0.minX }
        if let leftEdge = lefts.max(), let rightEdge = rights.min() {
            let between = CGRect(x: leftEdge + 8, y: safe.minY, width: rightEdge - leftEdge - 16, height: safe.height)
            if let picture = fit(size, in: between, top: false) { candidates.append(picture) }
        }
        var best = full
        var bestScore = -Double.infinity
        for picture in candidates where picture.width >= full.width * 0.75 {
            let scale = picture.width / size.width
            let touch = shapes[1]
            let touchRect = CGRect(x: picture.minX + touch.minX * scale, y: picture.minY + touch.minY * scale,
                                   width: touch.width * scale, height: touch.height * scale)
            let covered = controls.reduce(0.0) { $0 + area($1.intersection(picture)) }
            let touchCovered = controls.reduce(0.0) { $0 + area($1.intersection(touchRect)) }
            let score = area(picture) - 4 * covered - 8 * touchCovered
            if score > bestScore { best = picture; bestScore = score }
        }
        return best
    }

    private static func fit(_ size: CGSize, in area: CGRect, top: Bool) -> CGRect? {
        guard area.width > 1, area.height > 1, size.width > 0, size.height > 0 else { return nil }
        let scale = min(area.width / size.width, area.height / size.height)
        let width = size.width * scale, height = size.height * scale
        return CGRect(x: area.minX + (area.width - width) / 2, y: top ? area.minY : area.minY + (area.height - height) / 2,
                      width: width, height: height)
    }

    private static func area(_ rect: CGRect) -> Double {
        rect.isNull || rect.isEmpty ? 0 : Double(rect.width * rect.height)
    }
}

/// The game view of a console session (ContentView.sessionBody).
struct ConsoleScreenView: UIViewRepresentable {
    func makeUIView(context: Context) -> ConsoleTouchView { ConsoleTouchView(frame: .zero) }
    func updateUIView(_ view: ConsoleTouchView, context: Context) { view.setNeedsLayout() }
    static func dismantleUIView(_ view: ConsoleTouchView, coordinator: ()) { view.releaseFinger() }
}

/// Holds ConsoleScreenHost, lays the screens out and takes the touch screen's
/// touches. Touches outside the on-screen controls come here (ControlsWindow
/// passes them through); one finger at a time is the console's stylus.
final class ConsoleTouchView: UIView {
    private var finger: UITouch?
    /// The touch screen in the host's points while the finger is down.
    private var fingerArea = CGRect.zero
    private var sinks: [AnyCancellable] = []
    private var layout = ConsoleScreenLayout()
    private var surfacePixels = CGSize.zero

    override init(frame: CGRect) {
        super.init(frame: frame)
        isMultipleTouchEnabled = true
        backgroundColor = .black
        // The controls decide where the screens fit (ConsoleScreenLayout); a change
        // is laid out on the next turn, once the model holds it.
        let controls = TouchControlsModel.shared
        sinks.append(controls.$controls.sink { [weak self] _ in self?.relayoutSoon() })
        sinks.append(controls.$visible.sink { [weak self] _ in self?.relayoutSoon() })
        sinks.append(controls.$sizeScale.sink { [weak self] _ in self?.relayoutSoon() })
        sinks.append(controls.$editing.sink { [weak self] _ in self?.relayoutSoon() })
        NotificationCenter.default.addObserver(self, selector: #selector(resigned),
                                               name: UIApplication.willResignActiveNotification, object: nil)
    }
    required init?(coder: NSCoder) { fatalError("init(coder:) has not been implemented") }
    deinit { NotificationCenter.default.removeObserver(self) }

    private func relayoutSoon() {
        DispatchQueue.main.async { [weak self] in self?.setNeedsLayout() }
    }

    override func didMoveToWindow() {
        super.didMoveToWindow()
        guard window != nil else { releaseFinger(); return }
        let host = ConsoleScreenHost.shared
        if host.superview !== self { addSubview(host) }
        setNeedsLayout()
    }

    override func layoutSubviews() {
        super.layoutSubviews()
        guard let window, bounds.width > 0, bounds.height > 0 else { return }
        let insets = window.safeAreaInsets
        // The controls for this orientation first: the screens make room for them.
        ConsoleControls.place(size: window.bounds.size, insets: insets)
        guard let system = ConsoleControls.activeSystem else { return }
        let controls = ConsoleControls.frames(in: window.bounds.size).map { convert($0, from: nil) }
        let next = ConsoleScreenLayout.make(system, software: system.softwareVideo, bounds: bounds,
                                            insets: insets, controls: controls)
        let host = ConsoleScreenHost.shared
        if host.frame != next.surface { host.frame = next.surface }
        if next != layout {
            layout = next
            host.screens = next.screens
            host.touchArea = next.touch
            host.layoutVersion += 1
        }
        // A Vulkan core sizes its swapchain to the layer: tell it when that changed.
        let pixels = CGSize(width: (host.bounds.width * host.contentScaleFactor).rounded(),
                            height: (host.bounds.height * host.contentScaleFactor).rounded())
        if !system.softwareVideo, pixels != surfacePixels, pixels.width > 0, pixels.height > 0 {
            surfacePixels = pixels
            ConsoleSession.current?.surfaceResized(width: Int32(pixels.width), height: Int32(pixels.height))
        }
    }

    // MARK: Touch screen

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard finger == nil, let session = ConsoleSession.current else { return }
        let host = ConsoleScreenHost.shared
        let area = session.touchArea(in: host)
        guard area.width > 0, area.height > 0 else { return }
        for touch in touches where area.contains(touch.location(in: host)) {
            finger = touch
            fingerArea = area
            send(touch)
            break
        }
    }
    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
        if let finger, touches.contains(finger) { send(finger) }
    }
    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) { lift(touches) }
    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) { lift(touches) }

    private func send(_ touch: UITouch) {
        let point = touch.location(in: ConsoleScreenHost.shared)
        // EmulatorHost.c clamps: a finger dragged past the edge stays on it.
        ConsoleSession.current?.touch(x: Double((point.x - fingerArea.minX) / fingerArea.width),
                                      y: Double((point.y - fingerArea.minY) / fingerArea.height))
    }
    private func lift(_ touches: Set<UITouch>) {
        guard let finger, touches.contains(finger) else { return }
        releaseFinger()
    }
    func releaseFinger() {
        guard finger != nil else { return }
        finger = nil
        ConsoleSession.current?.touch(x: nil, y: nil)
    }
    @objc private func resigned() { releaseFinger() }
}

/// Draws a software core's frames into ConsoleScreenHost's layer at the display's
/// rate (up to 60 Hz), on the main thread: the newest frame of each screen is copied
/// into that screen's texture (EmulatorHost.c keeps it untorn until the next take),
/// then both are drawn into their places. Nothing is drawn when nothing changed.
final class ConsoleRenderer: NSObject {
    private let console: OpaquePointer
    private let host: ConsoleScreenHost
    private var link: CADisplayLink?
    private let queue: MTLCommandQueue?
    private var pipeline: MTLRenderPipelineState?
    private var sampler: MTLSamplerState?
    private var textures: [MTLTexture?]
    private var seqs: [UInt64]
    private var last: MTLCommandBuffer?
    private var drawnVersion = -1
    private var drawnSize = CGSize.zero

    private static let shader = """
    #include <metal_stdlib>
    using namespace metal;
    struct ConsoleVertex { float4 position [[position]]; float2 uv; };
    vertex ConsoleVertex console_vertex(uint vid [[vertex_id]], constant float4 &rect [[buffer(0)]]) {
        float2 corner = float2(float(vid & 1u), float(vid >> 1u));
        ConsoleVertex v;
        v.position = float4(mix(rect.xy, rect.zw, corner), 0.0, 1.0);
        v.uv = corner;
        return v;
    }
    fragment float4 console_fragment(ConsoleVertex v [[stage_in]], texture2d<float> frame [[texture(0)]],
                                     sampler smp [[sampler(0)]]) {
        return float4(frame.sample(smp, v.uv).rgb, 1.0);
    }
    """

    init(console: OpaquePointer, screens: Int) {
        self.console = console
        textures = Array(repeating: nil, count: screens)
        seqs = Array(repeating: 0, count: screens)
        let host = ConsoleScreenHost.shared
        self.host = host
        queue = host.device?.makeCommandQueue()
        super.init()
        guard let device = host.device else { ConsoleLog.log("no Metal device: nothing can be drawn", error: true); return }
        do {
            let library = try device.makeLibrary(source: Self.shader, options: nil)
            let descriptor = MTLRenderPipelineDescriptor()
            descriptor.vertexFunction = library.makeFunction(name: "console_vertex")
            descriptor.fragmentFunction = library.makeFunction(name: "console_fragment")
            descriptor.colorAttachments[0].pixelFormat = .bgra8Unorm
            pipeline = try device.makeRenderPipelineState(descriptor: descriptor)
        } catch {
            ConsoleLog.log("the screen shader did not build: \(error.localizedDescription)", error: true)
        }
        // Smooth scaling: a DS screen is magnified by a fraction on most displays.
        let sampling = MTLSamplerDescriptor()
        sampling.minFilter = .linear
        sampling.magFilter = .linear
        sampling.sAddressMode = .clampToEdge
        sampling.tAddressMode = .clampToEdge
        sampler = device.makeSamplerState(descriptor: sampling)
    }

    func start() {
        guard link == nil else { return }
        let link = CADisplayLink(target: self, selector: #selector(tick(_:)))
        link.preferredFrameRateRange = CAFrameRateRange(minimum: 30, maximum: 60, preferred: 60)
        link.add(to: .main, forMode: .common)
        self.link = link
        drawnVersion = -1    // a first, black frame clears what an earlier session left
    }

    /// The display link holds its target: stop() breaks that before the session goes.
    func stop() {
        link?.invalidate()
        link = nil
        last?.waitUntilCompleted()
        last = nil
    }

    /// While Madeira is in the background nothing may be drawn.
    func setPaused(_ paused: Bool) { link?.isPaused = paused }

    @objc private func tick(_ link: CADisplayLink) {
        var changed = false
        for screen in textures.indices {
            var frame = madeira_console_frame()
            guard madeira_console_take_frame(console, Int32(screen), &frame) != 0, frame.seq != seqs[screen],
                  let pixels = frame.pixels, frame.width > 0, frame.height > 0 else { continue }
            seqs[screen] = frame.seq
            upload(screen, pixels: pixels, width: Int(frame.width), height: Int(frame.height), stride: frame.stride)
            changed = true
        }
        let size = CGSize(width: (host.bounds.width * host.contentScaleFactor).rounded(),
                          height: (host.bounds.height * host.contentScaleFactor).rounded())
        guard size.width > 0, size.height > 0 else { return }
        if size != drawnSize {
            host.metalLayer.drawableSize = size
            drawnSize = size
            changed = true
        }
        if host.layoutVersion != drawnVersion { changed = true }
        if changed { draw() }
    }

    private func upload(_ screen: Int, pixels: UnsafeRawPointer, width: Int, height: Int, stride: Int) {
        guard let device = host.device else { return }
        if textures[screen].map({ $0.width != width || $0.height != height }) ?? true {
            let descriptor = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: width,
                                                                      height: height, mipmapped: false)
            descriptor.usage = .shaderRead
            descriptor.storageMode = .shared
            textures[screen] = device.makeTexture(descriptor: descriptor)
        }
        // The frame before may still be reading this texture; it has had a display
        // refresh to finish, so this rarely waits.
        last?.waitUntilCompleted()
        textures[screen]?.replace(region: MTLRegionMake2D(0, 0, width, height), mipmapLevel: 0,
                                  withBytes: pixels, bytesPerRow: stride)
    }

    private func draw() {
        guard let queue, let pipeline, let drawable = host.metalLayer.nextDrawable(),
              let buffer = queue.makeCommandBuffer() else { return }
        let pass = MTLRenderPassDescriptor()
        pass.colorAttachments[0].texture = drawable.texture
        pass.colorAttachments[0].loadAction = .clear
        pass.colorAttachments[0].clearColor = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 1)
        pass.colorAttachments[0].storeAction = .store
        guard let encoder = buffer.makeRenderCommandEncoder(descriptor: pass) else { return }
        encoder.setRenderPipelineState(pipeline)
        encoder.setFragmentSamplerState(sampler, index: 0)
        let width = Double(host.bounds.width), height = Double(host.bounds.height)
        for (screen, rect) in host.screens.enumerated() where screen < textures.count {
            guard let texture = textures[screen], width > 0, height > 0 else { continue }
            // The rect in normalized device coordinates: x left to right, y up.
            var corners = SIMD4<Float>(Float(Double(rect.minX) / width * 2 - 1), Float(1 - Double(rect.minY) / height * 2),
                                       Float(Double(rect.maxX) / width * 2 - 1), Float(1 - Double(rect.maxY) / height * 2))
            encoder.setVertexBytes(&corners, length: MemoryLayout<SIMD4<Float>>.stride, index: 0)
            encoder.setFragmentTexture(texture, index: 0)
            encoder.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
        }
        encoder.endEncoding()
        buffer.present(drawable)
        buffer.commit()
        last = buffer
        drawnVersion = host.layoutVersion
    }
}
