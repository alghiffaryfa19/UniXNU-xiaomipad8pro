// SPDX-License-Identifier: GPL-2.0-or-later
import AppKit
import StartupDiskCore
import SwiftUI

@main
@MainActor
struct PianoStartupDisk {
    static func main() {
        let args = Array(CommandLine.arguments.dropFirst())
        let script = Bundle.main.url(forResource: "bootflag", withExtension: "sh")
        let unavailable = URL(fileURLWithPath: "/nonexistent/piano-startup-disk/bootflag.sh")

        if args.count == 2 && args[0] == "--preview" {
            guard let script else { fail("Preview requires the built application bundle.") }
            NSApplication.shared.setActivationPolicy(.accessory)
            exportPreview(script: script, output: URL(fileURLWithPath: args[1]))
            return
        }

        let live = args == ["--live"]
        guard args.isEmpty || args == ["--dry-run"] || live else {
            fail("Usage: PianoStartupDisk [--dry-run | --live | --preview OUTPUT.png]")
        }
        let app = NSApplication.shared
        let bridge = BootFlagBridge(script: script ?? unavailable, mode: live ? .live : .dryRun(mockByte: 0),
                                    probe: InstalledBootTargetProbe())
        let launchIssue: String?
        if script == nil {
            launchIssue = "缺少 bootflag.sh。请运行完整的 Piano Startup Disk.app。"
        } else if live && geteuid() != 0 {
            launchIssue = "实际切换需要管理员执行环境。请以测试模式打开，或由管理员启动。"
        } else {
            launchIssue = nil
        }

        app.setActivationPolicy(.regular)
        let delegate = StartupDiskDelegate(model: StartupDiskModel(bridge: bridge, launchIssue: launchIssue))
        app.delegate = delegate
        withExtendedLifetime(delegate) { app.run() }
    }

    static func fail(_ message: String) -> Never {
        FileHandle.standardError.write(Data((message + "\n").utf8))
        exit(1)
    }

    static func exportPreview(script: URL, output: URL) {
        let bridge = BootFlagBridge(script: script)
        do {
            let model = StartupDiskModel(bridge: bridge, initialStatus: try bridge.status(),
                                         initialSystems: try bridge.availableSystems())
            model.selected = .android
            let hosting = NSHostingController(rootView: StartupDiskView(model: model)
                .accentColor(Color(nsColor: .systemBlue)))
            let view = hosting.view
            let size = view.fittingSize
            let window = NSWindow(contentRect: NSRect(origin: .zero, size: size), styleMask: .borderless,
                                  backing: .buffered, defer: false)
            window.appearance = NSAppearance(named: .aqua)
            window.contentViewController = hosting
            window.setContentSize(size)
            view.layoutSubtreeIfNeeded()
            guard let bitmap = NSBitmapImageRep(bitmapDataPlanes: nil,
                                                pixelsWide: Int(size.width * 2),
                                                pixelsHigh: Int(size.height * 2),
                                                bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
                                                colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0) else {
                fail("Could not render Startup Disk.")
            }
            bitmap.size = size
            withExtendedLifetime(window) {
                view.displayIfNeeded()
                view.cacheDisplay(in: view.bounds, to: bitmap)
            }
            guard let data = bitmap.representation(using: .png, properties: [:]) else {
                fail("Could not encode Startup Disk.")
            }
            try data.write(to: output, options: .atomic)
            print(output.path)
        } catch {
            fail("Could not export Startup Disk: \(error)")
        }
    }
}

@MainActor
private final class StartupDiskDelegate: NSObject, NSApplicationDelegate {
    private let model: StartupDiskModel
    private var window: NSWindow?

    init(model: StartupDiskModel) {
        self.model = model
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        let menu = NSMenu()
        let appMenuItem = NSMenuItem()
        let appMenu = NSMenu()
        appMenu.addItem(withTitle: "退出启动磁盘", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        appMenuItem.submenu = appMenu
        menu.addItem(appMenuItem)
        NSApp.mainMenu = menu

        let hosting = NSHostingController(rootView: StartupDiskView(model: model))
        let window = NSWindow(contentRect: NSRect(origin: .zero, size: hosting.view.fittingSize),
                              styleMask: [.titled, .closable, .miniaturizable],
                              backing: .buffered, defer: false)
        window.title = "启动磁盘 · Startup Disk"
        window.titleVisibility = .hidden
        window.titlebarAppearsTransparent = true
        window.isRestorable = false
        window.contentViewController = hosting
        window.center()
        window.makeKeyAndOrderFront(nil)
        NSApp.activate()
        self.window = window
        Task { await model.loadStatus() }
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
}
