import SwiftUI
import AppKit
import MetalKit

// Interactive Metal View capturing mouse, smooth Trackpad scroll, and keyboard events at 120Hz
final class RemoteMetalView: MTKView {
    weak var client: OssMacClient?
    private var trackingArea: NSTrackingArea?

    override var acceptsFirstResponder: Bool { true }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let ta = trackingArea { removeTrackingArea(ta) }
        trackingArea = NSTrackingArea(
            rect: bounds,
            options: [.activeInKeyWindow, .mouseMoved, .inVisibleRect],
            owner: self, userInfo: nil
        )
        if let ta = trackingArea { addTrackingArea(ta) }
    }

    private func sendMousePos(_ event: NSEvent) {
        let p = convert(event.locationInWindow, from: nil)
        guard bounds.width > 1, bounds.height > 1 else { return }
        let nx = Double(p.x / bounds.width)
        let ny = Double(1.0 - (p.y / bounds.height)) // Flip AppKit bottom-left Y -> Windows top-left Y
        client?.sendMouseAbsNormX(nx, normY: ny)
    }

    override func mouseMoved(with event: NSEvent) { sendMousePos(event) }
    override func mouseDragged(with event: NSEvent) { sendMousePos(event) }
    override func rightMouseDragged(with event: NSEvent) { sendMousePos(event) }

    override func mouseDown(with event: NSEvent) { sendMousePos(event); client?.sendMouseButton(1, down: true) }
    override func mouseUp(with event: NSEvent) { sendMousePos(event); client?.sendMouseButton(1, down: false) }
    override func rightMouseDown(with event: NSEvent) { sendMousePos(event); client?.sendMouseButton(2, down: true) }
    override func rightMouseUp(with event: NSEvent) { sendMousePos(event); client?.sendMouseButton(2, down: false) }
    override func otherMouseDown(with event: NSEvent) { sendMousePos(event); client?.sendMouseButton(3, down: true) }
    override func otherMouseUp(with event: NSEvent) { sendMousePos(event); client?.sendMouseButton(3, down: false) }

    override func scrollWheel(with event: NSEvent) {
        // Scale MBP Trackpad precise deltas cleanly to Windows WHEEL_DELTA (120)
        let scale: CGFloat = event.hasPreciseScrollingDeltas ? 4.0 : 40.0
        let dy = Int32(event.scrollingDeltaY * scale)
        let dx = Int32(-event.scrollingDeltaX * scale)
        client?.sendMouseWheelDeltaY(dy, deltaX: dx)
    }

    override func keyDown(with event: NSEvent) {
        client?.sendMacKeyCode(event.keyCode, down: true)
    }
    override func keyUp(with event: NSEvent) {
        client?.sendMacKeyCode(event.keyCode, down: false)
    }
    override func flagsChanged(with event: NSEvent) {
        let flags = event.modifierFlags
        let k = event.keyCode
        let isDown: Bool
        switch k {
        case 55, 54: isDown = flags.contains(.command)
        case 56, 60: isDown = flags.contains(.shift)
        case 58, 61: isDown = flags.contains(.option)
        case 59, 62: isDown = flags.contains(.control)
        default: return
        }
        client?.sendMacKeyCode(k, down: isDown)
    }
}

final class ViewerWindowController: NSWindowController {
    let metalView = RemoteMetalView()
    let client: OssMacClient

    init(client: OssMacClient, title: String) {
        self.client = client
        let win = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 1440, height: 900),
            styleMask: [.titled, .closable, .miniaturizable, .resizable],
            backing: .buffered, defer: false
        )
        win.title = title
        win.center()
        metalView.client = client
        win.contentView = metalView
        super.init(window: win)
    }

    required init?(coder: NSCoder) { fatalError() }
}

final class LauncherState: ObservableObject {
    @Published var hostIP: String = UserDefaults.standard.string(forKey: "oss_host_ip") ?? "192.168.1.100"
    @Published var hostPort: String = "19770"
    @Published var resIndex: Int = 0
    @Published var fpsIndex: Int = 2      // 120 FPS (MBP14 ProMotion)
    @Published var bitrateIndex: Int = 2  // 70 Mbps (optimal for 100Mbps LAN) or 150 Mbps for Gigabit
    @Published var ssModeIndex: Int = 1   // Dynamic Match / SuperScreen
    @Published var encoderPresetIndex: Int = 1 // 0: Speed, 1: Balanced (120Hz crisp text), 2: Quality
    @Published var enableHoloSplit: Bool = false
    @Published var enableAudio: Bool = true
    @Published var officeKeymap: Bool = true
    @Published var discoveredHosts: [OssDiscoveredHost] = []
    @Published var logs: String = "等待局域网自动发现 Windows 被控端，或手动输入 IP 连接...\n"

    let client = OssMacClient()
    var viewerWC: ViewerWindowController?

    let resolutions: [(label: String, w: UInt32, h: UInt32)] = [
        ("3024 x 1890 (MBP14 避刘海 1:1 Retina)", 3024, 1890),
        ("3024 x 1964 (MBP14 全屏含刘海)", 3024, 1964),
        ("2560 x 1600 (16:10 高性能)", 2560, 1600),
        ("1920 x 1200 (16:10 极致流畅)", 1920, 1200),
        ("3840 x 2160 (4K 原生)", 3840, 2160),
    ]
    let fpsOptions: [UInt32] = [60, 90, 120]
    let bitrateOptions: [(label: String, mbps: UInt32)] = [
        ("30 Mbps (轻办公)", 30),
        ("50 Mbps (均衡)", 50),
        ("70 Mbps (百兆网口推荐)", 70),
        ("80 Mbps (高画质)", 80),
        ("100 Mbps (千兆流畅)", 100),
        ("150 Mbps (千兆极清)", 150),
    ]

    init() {
        client.onHostDiscovered = { [weak self] h in
            guard let self else { return }
            if !self.discoveredHosts.contains(where: { $0.ip == h.ip }) {
                self.discoveredHosts.append(h)
                self.logs += "[发现] \(h.hostName) (\(h.ip)) — \(h.gpuName)\n"
            }
        }
        client.onLog = { [weak self] line in
            self?.logs += line + "\n"
        }
        client.onStatsUpdate = { [weak self] st in
            guard let self, let win = self.viewerWC?.window else { return }
            win.title = String(
                format: "OpenSuperScreen [%ux%u %@] %.1f FPS | %.1f Mbps | VT %.2f + Pres %.2f = %.2fms | HoloSplit: %.1f%% | FEC: %llu",
                st.width, st.height, st.codecName, st.fps, st.mbps,
                st.vtCallbackMs, st.metalPresentMs, st.recvToGlassMs,
                st.losslessCoveragePct, st.fecRecovered
            )
        }
        client.startLanDiscovery()
    }

    func connect() {
        UserDefaults.standard.set(hostIP, forKey: "oss_host_ip")
        client.officeKeymap = officeKeymap
        client.encoderPreset = UInt8(encoderPresetIndex)
        client.enableHoloSplit = enableHoloSplit
        let wc = ViewerWindowController(client: client, title: "OpenSuperScreen — Connecting to \(hostIP)...")
        self.viewerWC = wc
        wc.showWindow(nil)
        wc.window?.makeFirstResponder(wc.metalView)

        let res = resolutions[resIndex]
        let fps = fpsOptions[fpsIndex]
        let br  = bitrateOptions[bitrateIndex].mbps
        let ceilMbps: UInt32 = (br > 75) ? max(88, br + 35) : 88
        let port = UInt16(hostPort) ?? 19770

        _ = client.connect(
            toHost: hostIP,
            port: port,
            width: res.w,
            height: res.h,
            fps: fps,
            bitrateMbps: br,
            linkCeilingMbps: ceilMbps,
            preferHevc: true,
            superScreenMode: UInt8(ssModeIndex),
            enableAudio: enableAudio,
            metalView: wc.metalView
        )
    }
}

struct ContentView: View {
    @StateObject var state = LauncherState()

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("OpenSuperScreen — MBP14 M1 Pro (120Hz ProMotion + Metal)")
                .font(.headline)

            if !state.discoveredHosts.isEmpty {
                HStack {
                    Text("已发现局域网主机:").font(.subheadline)
                    ForEach(state.discoveredHosts, id: \.ip) { h in
                        Button("\(h.hostName) (\(h.ip))") {
                            state.hostIP = h.ip
                            state.hostPort = "\(h.port)"
                        }
                    }
                }
            }

            Form {
                HStack {
                    TextField("Windows 被控端 IP", text: $state.hostIP)
                    TextField("端口", text: $state.hostPort).frame(width: 72)
                }
                Picker("目标分辨率 (16:10 超级屏)", selection: $state.resIndex) {
                    ForEach(0..<state.resolutions.count, id: \.self) { i in
                        Text(state.resolutions[i].label).tag(i)
                    }
                }
                Picker("目标帧率", selection: $state.fpsIndex) {
                    ForEach(0..<state.fpsOptions.count, id: \.self) { i in
                        Text("\(state.fpsOptions[i]) FPS").tag(i)
                    }
                }
                Picker("视频码率 (百兆网口已启用 88Mbps 硬限速 Pacer)", selection: $state.bitrateIndex) {
                    ForEach(0..<state.bitrateOptions.count, id: \.self) { i in
                        Text(state.bitrateOptions[i].label).tag(i)
                    }
                }
                Picker("超级屏模式", selection: $state.ssModeIndex) {
                    Text("关闭 (采集对端当前屏)").tag(0)
                    Text("动态匹配分辨率/高刷 (断连还原)").tag(1)
                    Text("虚拟显示器热插拔 (MttVDD)").tag(2)
                }
                Picker("编码档位 (Windows GPU 硬编)", selection: $state.encoderPresetIndex) {
                    Text("速度优先 (极限帧率)").tag(0)
                    Text("均衡 120Hz (清晰低延迟)").tag(1)
                    Text("质量优先").tag(2)
                }
                Toggle("实验性: HoloSplit 静止瓦片无损补清", isOn: $state.enableHoloSplit)
                Toggle("开启 48kHz 无损零延迟音频 (1.5 Mbps)", isOn: $state.enableAudio)
                Toggle("办公键位映射 (Mac ⌘ Command → Win Ctrl)", isOn: $state.officeKeymap)
            }

            HStack {
                Button("连接 Windows 被控端") { state.connect() }
                    .keyboardShortcut(.defaultAction)
                Button("断开") { state.client.disconnect() }
            }

            ScrollView {
                Text(state.logs)
                    .font(.system(size: 11, design: .monospaced))
                    .frame(maxWidth: .infinity, alignment: .leading)
            }
            .frame(height: 110)
            .background(Color.black.opacity(0.06))
            .cornerRadius(6)
        }
        .padding(16)
        .frame(width: 540, height: 470)
    }
}

@main
struct OpenSuperScreenMacApp: App {
    var body: some Scene {
        WindowGroup { ContentView() }
            .windowResizability(.contentSize)
    }
}
