// SPDX-License-Identifier: GPL-2.0-or-later
import AppKit
import StartupDiskCore
import SwiftUI

private extension StartupSystem {
    var displayName: String { self == .android ? "HyperOS" : rawValue }
}

@MainActor
final class StartupDiskModel: ObservableObject {
    @Published var selected: StartupSystem?
    @Published var mode: StartupMode = .once
    @Published var confirmation: BootRequest?
    @Published private(set) var status: BootFlagStatus?
    @Published private(set) var systems: [StartupSystem]
    @Published private(set) var notice: Notice?
    @Published private(set) var busy = false

    struct Notice {
        let icon: String
        let text: String
    }

    let bridge: BootFlagBridge
    private let launchIssue: String?

    init(bridge: BootFlagBridge, launchIssue: String? = nil, initialStatus: BootFlagStatus? = nil,
         initialSystems: Set<StartupSystem> = []) {
        self.bridge = bridge
        self.launchIssue = launchIssue
        status = initialStatus
        systems = StartupSystem.allCases.filter(initialSystems.contains)
        selected = preferredSelection
        if let launchIssue {
            notice = Notice(icon: "exclamationmark.circle", text: launchIssue)
        }
    }

    var simulated: Bool {
        if case .dryRun = bridge.mode { return true }
        return false
    }

    var canContinue: Bool {
        guard let selected else { return false }
        return status != nil && !busy && launchIssue == nil && systems.contains(selected) && bridge.supports(selected)
    }

    private var preferredSelection: StartupSystem? {
        if let system = status?.defaultSystem, systems.contains(system), bridge.supports(system) { return system }
        return systems.first(where: bridge.supports)
    }

    func loadStatus() async {
        guard !busy else { return }
        busy = true
        defer { busy = false }
        let bridge = bridge
        let detected: Set<StartupSystem>
        do {
            detected = try await Task.detached { try bridge.availableSystems() }.value
        } catch {
            status = nil
            systems = []
            selected = nil
            present(error)
            return
        }
        systems = StartupSystem.allCases.filter(detected.contains)
        if let selected, !detected.contains(selected) { self.selected = nil }
        do {
            if launchIssue == nil {
                status = try await Task.detached { try bridge.status() }.value
                notice = nil
            }
        } catch {
            status = nil
            present(error)
        }
        if selected == nil { selected = preferredSelection }
    }

    func confirm(_ request: BootRequest) async {
        guard canContinue, systems.contains(request.system) else { return }
        busy = true
        notice = nil
        defer { busy = false }
        let bridge = bridge
        do {
            let outcome = try await Task.detached { try bridge.confirmAndRestart(request, confirmed: true) }.value
            switch outcome {
            case .simulated(let projected):
                let next = projected.nextOnce ?? projected.defaultSystem
                notice = Notice(icon: "checkmark.circle",
                                text: "预览完成。下次启动：\(next.displayName) · 默认：\(projected.defaultSystem.displayName)")
            case .restartRequested(let updated):
                status = updated
                notice = Notice(icon: "checkmark.circle", text: "启动磁盘已更新，正在重新启动。")
            }
        } catch {
            present(error)
        }
    }

    private func present(_ error: Error) {
        let text: String
        switch error as? BridgeError {
        case .unsupportedSystem(let system):
            text = "\(system.displayName) 需要启动支持。"
        case .systemNotDetected(let system):
            systems.removeAll { $0 == system }
            if selected == system { selected = preferredSelection }
            text = "磁盘上找不到 \(system.displayName) 的启动文件。"
        case .pendingSystemNotDetected(let system):
            status = nil
            text = "待执行的 \(system.displayName) 单次启动不可用。请重新读取并选择可用系统进行单次启动。"
        case .diskProbeFailed:
            systems = []
            selected = nil
            text = "无法读取启动分区。请重新读取。"
        case .restartFailed(let updated, let detail):
            status = updated
            text = "启动磁盘已保存，但未能重新启动。\(detail)"
        case .scriptFailed(4, _):
            text = "更改被系统拒绝。请检查管理员权限和 piano-bootflag-write=1。"
        case .scriptFailed(5, _), .requestNotVerified:
            status = nil
            text = "无法确认启动磁盘是否保存。请重新读取状态。"
        case .scriptFailed(let code, let detail):
            if code == 2 || code == 3 { status = nil }
            let message = detail.trimmingCharacters(in: .whitespacesAndNewlines)
            text = message.isEmpty ? "启动磁盘工具退出，状态码 \(code)。" : message
        case .invalidStatus(let detail):
            status = nil
            text = "无法识别启动磁盘状态。\(detail.trimmingCharacters(in: .whitespacesAndNewlines))"
        case .launchFailed(let detail):
            text = "无法运行启动磁盘工具。\(detail)"
        default:
            text = "操作未完成。请重新读取状态。"
            status = nil
        }
        notice = Notice(icon: "exclamationmark.circle", text: text)
    }

    var canReload: Bool { !busy && launchIssue == nil }
}

struct StartupDiskView: View {
    @ObservedObject var model: StartupDiskModel
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    private let cardShape = RoundedRectangle(cornerRadius: 18, style: .continuous)

    var body: some View {
        VStack(alignment: .leading, spacing: 23) {
            VStack(alignment: .leading, spacing: 6) {
                Text("启动磁盘")
                    .font(.system(size: 27, weight: .semibold))
                    .accessibilityAddTraits(.isHeader)
                    .accessibilityIdentifier("startup-disk-title")
                Text("选择要用于启动平板的系统")
                    .font(.system(size: 14))
                    .foregroundStyle(.secondary)
            }
            HStack(spacing: 13) {
                if model.systems.isEmpty {
                    Text(model.busy ? "正在查找启动磁盘…" : "未检测到可用的启动系统")
                        .foregroundStyle(.secondary)
                        .frame(maxWidth: .infinity, minHeight: 177)
                }
                ForEach(model.systems, content: volume)
            }
            VStack(alignment: .leading, spacing: 12) {
                Text("启动方式").font(.system(size: 13, weight: .semibold))
                modeSelector
                HStack(spacing: 6) {
                    if let status = model.status {
                        Text(model.systems.contains(status.defaultSystem)
                             ? "默认启动：\(status.defaultSystem.displayName)" : "默认启动目标不可用")
                        if let once = status.nextOnce {
                            Text("·").accessibilityHidden(true)
                            Text(model.systems.contains(once)
                                 ? "待启动一次：\(once.displayName)" : "单次启动目标不可用")
                        }
                    } else if model.busy {
                        Text("正在读取…")
                    } else {
                        Text("启动磁盘状态不可用")
                    }
                    if model.canReload {
                        Button("重新读取") { Task { await model.loadStatus() } }
                            .buttonStyle(.link)
                    }
                }
                .font(.system(size: 12))
                .foregroundStyle(.secondary)
            }
            .padding(17)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(Color(nsColor: .controlBackgroundColor), in: cardShape)
            .overlay { cardShape.strokeBorder(Color.primary.opacity(0.09)) }

            footer
        }
        .padding(30)
        .frame(width: 680, alignment: .leading)
        .background(Color(nsColor: .windowBackgroundColor))
        .alert("重新启动？", isPresented: Binding(
            get: { model.confirmation != nil },
            set: { if !$0 { model.confirmation = nil } }
        ), presenting: model.confirmation) { request in
            Button("取消", role: .cancel) {}
            Button(model.simulated ? "运行预览" : "重新启动") {
                Task { await model.confirm(request) }
            }
        } message: { request in
            let system = request.system.displayName
            if model.simulated {
                Text("预览将模拟切换到 \(system)。此 Mac 不会重新启动。")
            } else if request.mode == .once {
                Text("本次重启将进入 \(system)。之后仍使用当前的默认启动系统。")
            } else if let pending = model.status?.nextOnce {
                if model.systems.contains(pending) {
                    Text("将 \(system) 设为默认。已安排的 \(pending.displayName) 单次启动仍会优先执行。")
                } else {
                    Text("将 \(system) 设为默认。已有的单次启动请求仍会优先执行。")
                }
            } else {
                Text("将 \(system) 设为默认启动系统并重新启动。")
            }
        }
    }

    private var modeSelector: some View {
        let track = RoundedRectangle(cornerRadius: 9)
        return HStack(spacing: 0) {
            ForEach(StartupMode.allCases) { mode in
                let selected = mode == model.mode
                Button {
                    model.mode = mode
                } label: {
                    Text(mode == .once ? "仅下次重启切换" : "设为默认启动系统")
                        .font(.system(size: 13, weight: selected ? .semibold : .medium))
                        .frame(maxWidth: .infinity)
                        .frame(height: 28)
                        .background {
                            if selected {
                                RoundedRectangle(cornerRadius: 7)
                                    .fill(Color(nsColor: .controlBackgroundColor))
                                    .shadow(color: .black.opacity(0.12), radius: 1.5, y: 1)
                            }
                        }
                        .contentShape(.rect)
                }
                .buttonStyle(.plain)
                .accessibilityAddTraits(selected ? .isSelected : [])
            }
        }
        .padding(2)
        .background(Color.primary.opacity(0.07), in: track)
        .overlay { track.strokeBorder(Color.primary.opacity(0.06)) }
        .accessibilityElement(children: .contain)
        .accessibilityLabel("启动方式")
        .disabled(model.busy)
    }

    private func volume(_ system: StartupSystem) -> some View {
        let selected = model.selected == system
        let supported = model.bridge.supports(system)
        return Button {
            withAnimation(reduceMotion ? nil : .easeInOut(duration: 0.15)) { model.selected = system }
        } label: {
            VStack(spacing: 7) {
                VolumeIcon(system: system)
                    .padding(.bottom, 5)
                Text(system.displayName)
                    .font(.system(size: 16, weight: .semibold))
                Text(volumeSubtitle(system, supported: supported))
                    .font(.system(size: 12))
                    .foregroundStyle(.secondary)
            }
            .frame(maxWidth: .infinity)
            .frame(height: 177)
            .background {
                cardShape.fill(Color(nsColor: .controlBackgroundColor))
                    .overlay { cardShape.fill(Color.accentColor.opacity(selected ? 0.065 : 0)) }
            }
            .overlay {
                cardShape.strokeBorder(selected ? Color.accentColor.opacity(0.85) : Color.primary.opacity(0.11),
                                       lineWidth: selected ? 1.5 : 1)
            }
            .overlay(alignment: .topTrailing) {
                Image(systemName: selected ? "checkmark.circle.fill" : "circle")
                    .font(.system(size: 16, weight: .medium))
                    .foregroundStyle(selected ? Color.accentColor : Color.secondary.opacity(0.45))
                    .padding(13)
                    .accessibilityHidden(true)
            }
            .contentShape(cardShape)
        }
        .buttonStyle(.plain)
        .disabled(model.busy || !supported)
        .accessibilityAddTraits(selected ? .isSelected : [])
    }

    private func volumeSubtitle(_ system: StartupSystem, supported: Bool) -> String {
        if !supported { return "需要 Ubuntu 启动支持" }
        if system == .macOS { return "当前系统" }
        return model.mode == .once ? "下次重启切换" : "设为默认"
    }

    private var footer: some View {
        HStack(alignment: .center, spacing: 20) {
            VStack(alignment: .leading, spacing: 5) {
                if model.simulated {
                    Label("测试模式 · 模拟启动", systemImage: "shield.lefthalf.filled")
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(.secondary)
                }
                if let notice = model.notice {
                    Label(notice.text, systemImage: notice.icon)
                        .font(.system(size: 12))
                        .foregroundStyle(.secondary)
                        .textSelection(.enabled)
                }
            }
            Spacer()
            Button(model.simulated ? "预览重启…" : "重新启动…") {
                if let selected = model.selected {
                    model.confirmation = BootRequest(system: selected, mode: model.mode)
                }
            }
            .buttonStyle(RestartButtonStyle())
            .keyboardShortcut(.defaultAction)
            .disabled(!model.canContinue)
        }
        .frame(minHeight: 34)
    }
}

private struct RestartButtonStyle: ButtonStyle {
    @Environment(\.isEnabled) private var isEnabled

    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .font(.system(size: 13, weight: .semibold))
            .foregroundStyle(isEnabled ? .white : Color.secondary)
            .padding(.horizontal, 17)
            .frame(height: 32)
            .background {
                Capsule()
                    .fill(isEnabled ? Color.accentColor : Color.primary.opacity(0.08))
            }
            .overlay {
                Capsule().strokeBorder(.white.opacity(0.18), lineWidth: 0.5)
            }
            .contentShape(Capsule())
            .opacity(configuration.isPressed ? 0.78 : 1)
    }
}

private struct VolumeIcon: View {
    let system: StartupSystem

    private static let bundle = Bundle.main.url(forResource: "PianoStartupDisk_PianoStartupDisk", withExtension: "bundle")
        .flatMap(Bundle.init(url:))

    var body: some View {
        let name = "icon-\(system.rawValue.lowercased())"
        Group {
            if let url = Self.bundle?.url(forResource: name, withExtension: "png"),
               let image = NSImage(contentsOf: url) {
                Image(nsImage: image)
                    .resizable()
                    .interpolation(.high)
                    .shadow(color: .black.opacity(0.16), radius: 4, y: 3)
            } else {
                Image(systemName: "internaldrive")
                    .font(.system(size: 42))
                    .foregroundStyle(.secondary)
            }
        }
        .frame(width: 92, height: 92)
        .accessibilityHidden(true)
    }
}
