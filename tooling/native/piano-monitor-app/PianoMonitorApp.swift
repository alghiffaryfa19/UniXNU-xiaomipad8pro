/* PianoMonitorApp.swift - the menu-bar monitor: label, popover with sparklines, launch at login.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026, Leo Zhang. All rights reserved.
 *
 * The data side is MonitorCore.swift (the same parsers and sources as piano-top). The app is
 * LSUIElement (no Dock icon) and reads kernel metrics through sysctls and the IORegistry.
 */
import AppKit
import SwiftUI
import ServiceManagement

@main
struct PianoMonitorMain {
  @MainActor static func main() {
    var fixtures = ""
    var args = Array(CommandLine.arguments.dropFirst())
    if let at = args.firstIndex(of: "--selftest") {
      args.remove(at: at)
      if let at = args.firstIndex(of: "--fixtures"), at + 1 < args.count { fixtures = args[at + 1] }
      let fail = MonitorSelfTest.run(fixtures: fixtures)
      exit(fail == 0 ? 0 : 1)
    }
    if let command = args.first, LoginItems.commands.contains(command) {
      do { try LoginItems.run(command, arguments: Array(args.dropFirst())) }
      catch { fputs("Piano Monitor: \(error)\n", stderr); exit(1) }
      return
    }
    PianoMonitorApp.main()
  }
}

struct PianoMonitorApp: App {
  @State private var model = MonitorModel()

  var body: some Scene {
    MenuBarExtra {
      PopoverView(model: model)
        .background(PopoverVisibility(model: model))
        .onAppear { model.refreshBootFlag() }
    } label: {
      Text(model.labelText)
    }
    .menuBarExtraStyle(.window)
  }
}

// MenuBarExtra can retain its SwiftUI content when it orders the popover window out.
private struct PopoverVisibility: NSViewRepresentable {
  let model: MonitorModel

  func makeNSView(context: Context) -> WindowObserver { WindowObserver(model: model) }
  func updateNSView(_ nsView: WindowObserver, context: Context) {}

  final class WindowObserver: NSView {
    private weak var model: MonitorModel?

    init(model: MonitorModel) {
      self.model = model
      super.init(frame: .zero)
    }

    required init?(coder: NSCoder) { nil }

    override func viewDidMoveToWindow() {
      super.viewDidMoveToWindow()
      let center = NotificationCenter.default
      let name = NSWindow.didChangeOcclusionStateNotification
      center.removeObserver(self, name: name, object: nil)
      if let window {
        center.addObserver(self, selector: #selector(visibilityChanged), name: name, object: window)
      }
      visibilityChanged()
    }

    @objc private func visibilityChanged() {
      // AppKit can call viewDidMoveToWindow while SwiftUI is updating the view.
      DispatchQueue.main.async {
        self.model?.setPopoverOpen(self.window?.occlusionState.contains(.visible) == true)
      }
    }
  }
}

/* ---- the popover -------------------------------------------------------------------------------- */

struct PopoverView: View {
  let model: MonitorModel
  @AppStorage("showCPU") private var showCPU = true
  @AppStorage("showGPU") private var showGPU = true
  @AppStorage("showTemp") private var showTemp = true
  @AppStorage("showPower") private var showPower = true

  var body: some View {
    VStack(alignment: .leading, spacing: 10) {
      Text("PianoMonitor").font(.headline)
      if model.sample.keyboardLinkFailed {
        Label("键盘连接失败 / keyboard link failed", systemImage: "exclamationmark.triangle")
      }
      if model.sample.clusters.isEmpty && !model.sample.gpu.have {
        Text("no piano data on this machine")
          .font(.caption).foregroundStyle(.secondary)
      }
      Section {
        if showCPU {
          Row(title: "CPU",
              value: model.sample.clusters.isEmpty
                ? "n/a"
                : model.sample.clusters.map { "c\($0.id) \(MenuLabel.ghz($0.nowMhz ?? 0))" }
                  .joined(separator: "  "),
              history: model.history, metric: \.cpuMhz, unit: "MHz")
          if let ps = model.sample.powerState {
            Text("power_state \(ps)").font(.caption2).foregroundStyle(.secondary)
          }
        }
        if showGPU {
          Row(title: "GPU",
              value: model.sample.gpu.have
                ? String(format: "%.0f MHz  L%.0f  cap %.0f  %@", model.sample.gpu.mhz,
                         model.sample.gpu.lvl, model.sample.gpu.capMhz,
                         model.sample.gpu.why.isEmpty ? "-" : model.sample.gpu.why)
                : "n/a",
              history: model.history, metric: \.gpuMhz, unit: "MHz")
        }
        if showTemp {
          let skin = model.sample.skinMC.map { $0 / 1000.0 }
          let gpuRaw = model.sample.gpu.have ? model.sample.gpu.rawDC / 10.0 : nil
          let batt = model.sample.battMC.map { $0 / 1000.0 }
          Row(title: "Temps",
              value: String(format: "skin %@  GPU %@  batt %@",
                            tempStr(skin), tempStr(gpuRaw), tempStr(batt)),
              history: model.history, metric: \.skinC, unit: "°C")
        }
        if showPower {
          let b = model.sample.battery
          Row(title: "Power",
              value: String(format: "%@  in %@  sys ~%@",
                            battStr(b), inputStr(b), sysStr(b)),
              history: model.history, metric: \.watts, unit: "W")
          let detail = powerDetailStr(b)
          if !detail.isEmpty { Text(detail).font(.system(size: 10, design: .monospaced)).foregroundStyle(.secondary) }
          if let path = b.path { Text("充电通路 / path: \(path)").font(.caption2).foregroundStyle(.secondary) }
          if model.chargeLimitAvailable {
            Toggle("80% 充电上限与旁路 / 80% Charge Limit", isOn: Binding(
              get: { model.chargeLimit },
              set: { model.setChargeLimit($0) }
            ))
            .font(.caption)
          }
        }
      }
      Divider()
      HStack {
        Toggle("Launch at login", isOn: Binding(
          get: { SMAppService.mainApp.status == .enabled },
          set: { on in
            do { if on { try SMAppService.mainApp.register() } else { try SMAppService.mainApp.unregister() } }
            catch {}
          }))
        Spacer()
        Text("1 Hz").font(.caption).foregroundStyle(.secondary)
      }
      if !model.sample.policy.isEmpty {
        Divider()
        Text(model.sample.policy)
          .font(.system(size: 9, design: .monospaced))
          .foregroundStyle(.secondary)
          .frame(maxHeight: 88, alignment: .top)
          .fixedSize(horizontal: false, vertical: true)
      }
      Divider()
      BootFlagSection(model: model)
    }
    .padding(12)
    .frame(width: 340)
  }

  private func tempStr(_ v: Double?) -> String { v.map { String(format: "%.1f°C", $0) } ?? "-" }
  private func battStr(_ b: BatteryState) -> String {
    guard let w = b.watts else { return "batt -" }
    let tag = b.charging == true ? "chg" : (b.external == true ? "" : "disch")
    return String(format: "batt %.1f W %@  %@", w, tag, b.pct.map { String(format: "%.0f%%", $0) } ?? "-")
  }
  private func inputStr(_ b: BatteryState) -> String {
    guard b.inputMw != nil || b.vbusMv != nil else { return "-" }
    var parts: [String] = []
    if let mw = b.inputMw { parts.append(String(format: "%.1f W", mw / 1000.0)) }
    if let vbus = b.vbusMv { parts.append(String(format: "%.2fV", vbus / 1000.0)) }
    if let ibus = b.ibusMa { parts.append(String(format: "%.0fmA", ibus)) }
    return parts.joined(separator: " ")
  }
  private func powerDetailStr(_ b: BatteryState) -> String {
    var parts: [String] = []
    if let mv = b.voltageMv { parts.append(String(format: "电芯 %.3fV", mv / 1000.0)) }
    if let ma = b.instantMa { parts.append(String(format: "电池 %+.0fmA", ma)) }
    if let net = b.netMw { parts.append(String(format: "净功率 %+.1fW", net / 1000.0)) }
    return parts.joined(separator: " · ")
  }
  private func sysStr(_ b: BatteryState) -> String {
    b.sysWatts.map { String(format: "%.1f W", abs($0)) } ?? "-"
  }
}

struct Row: View {
  let title: String
  let value: String
  let history: [HistoryPoint]
  let metric: KeyPath<HistoryPoint, Double>
  let unit: String

  var body: some View {
    VStack(alignment: .leading, spacing: 2) {
      HStack {
        Text(title).font(.caption).bold()
        Spacer()
        Text(value).font(.system(size: 11, design: .monospaced))
      }
      Sparkline(history: history, metric: metric)
        .frame(height: 28)
        .background(.quinary, in: RoundedRectangle(cornerRadius: 4))
      Text("5 min · \(unit)").font(.caption2).foregroundStyle(.secondary)
    }
  }
}

/* the 5-minute sparkline: a polyline over the history ring, autoscaled */
struct Sparkline: View {
  let history: [HistoryPoint]
  let metric: KeyPath<HistoryPoint, Double>

  var body: some View {
    Canvas { ctx, size in
      guard history.count >= 2, let last = history.last else { return }
      let values = history.map { $0[keyPath: metric] }
      var lo = values.min() ?? 0, hi = values.max() ?? 1
      if hi - lo < 0.001 { lo -= 0.5; hi += 0.5 }
      let range = hi - lo
      let duration = MonitorModel.historyDuration
      let start = last.time - duration
      var path = Path()
      for (i, point) in history.enumerated() {
        let x = size.width * CGFloat(start.duration(to: point.time) / duration)
        let y = size.height * (1 - CGFloat((values[i] - lo) / range)) * 0.9 + size.height * 0.05
        let p = CGPoint(x: x, y: y)
        if i == 0 { path.move(to: p) } else { path.addLine(to: p) }
      }
      ctx.stroke(path, with: .color(.accentColor), style: StrokeStyle(lineWidth: 1.2, lineJoin: .round))
    }
  }
}

/* ---- the OS switch's "重启到 / Restart into" section ------------------------------------------------ */

struct BootFlagSection: View {
  let model: MonitorModel
  @State private var pending: BootChoice?
  @State private var errorText: String?

  private var decoded: (ours: Bool, once: String?, def: String) { BootFlag.decode(model.bootFlag) }

  var body: some View {
    VStack(alignment: .leading, spacing: 6) {
      Text("重启到 / Restart into").font(.caption).bold()
      if !model.bootDaemon {
        Text("piano-power-settings 守护进程未运行，暂时改不了启动系统 · the daemon is not running")
          .font(.caption2).foregroundStyle(.secondary)
      } else if !decoded.ours {
        Text("启动标志不可用（PianoDwc3 未加载或被其他写入者占用）· boot flag unavailable")
          .font(.caption2).foregroundStyle(.secondary)
      } else {
        Text("默认 \(decoded.def)；待启动一次：\(decoded.once ?? "无")")
          .font(.caption2).foregroundStyle(.secondary)
      }
      ForEach(BootFlag.choices) { c in
        Button(c.title) { pending = c }
          .disabled(!model.bootDaemon)   // degrade: no click-time failure when the daemon is absent
      }
    }
    .alert("重新启动？ / Restart?", isPresented: Binding(
      get: { pending != nil }, set: { if !$0 { pending = nil } })) {
      Button("取消 / Cancel", role: .cancel) { pending = nil }
      Button("立即重启 / Restart now") { if let c = pending { send(c) } }
    } message: {
      Text(pending.map { "\($0.title)\n将写入启动标志并立即重启。" } ?? "")
    }
    .alert("启动请求被拒绝 / The restart request was refused", isPresented: Binding(
      get: { errorText != nil }, set: { if !$0 { errorText = nil } })) {
      Button("好 / OK") { errorText = nil }
    } message: {
      Text(errorText ?? "")
    }
  }

  // confirm -> the boot-flag request through the daemon (never a sysctl here); on success the restart is the client's job
  private func send(_ choice: BootChoice) {
    pending = nil
    let r = BootFlagClient.write(choice.req)
    if r.ok && r.bfstatus == 0 {
      let rc = BootFlagClient.shutdownNow()   // the flag reached the byte: restart now (the client's job)
      if rc != 0 { errorText = "启动磁盘已保存，但未能重新启动 (shutdown status \(rc))。" }
    } else {
      errorText = r.ok ? BootFlag.errorText(r.bfstatus) : r.error   // the exact hint, or why the daemon could not be reached
    }
  }
}
