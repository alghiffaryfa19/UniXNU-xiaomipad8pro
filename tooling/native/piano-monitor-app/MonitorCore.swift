/* MonitorCore.swift - the PianoMonitor app's data side: the same sources and parsers as
 * tooling/native/piano-top (monitor_parse.h), the sampler and the fixture selftest.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026, Leo Zhang. All rights reserved.
 *
 * Sources (all world-readable, no root):
 *   sysctl machdep.piano_cpufreq_state  per-cluster MHz, skin_mC, charger_mw, soc_pct, batt_mC
 *   sysctl machdep.piano_gpu_state      GPU MHz/lvl/cap/why + deci-C temperatures
 *   sysctl machdep.piano_policy         human status text, shown as-is
 *   ioreg  AppleSmartBattery + parent PianoCharge dict: Voltage mV, InstantAmperage mA
 *          (negative = discharging), Temperature centi-C, PianoNetPowerMW mW (+ charging),
 *          InputMW, IBUS, VBUS, ChargePathName
 */
import Foundation
import AppKit
import CoreGraphics
import IOKit
import Observation
import os

struct Cluster {
  var id: Int
  var nowMhz: Double?
  var ceilMhz: Double?
  var perfcapMhz: Double?
  var limitMhz: Double?
}

struct GpuState {
  var have = false
  var mhz = 0.0
  var lvl = 0.0
  var capMhz = 0.0
  var why = ""
  var bind = ""
  var skinDC = 0.0, rawDC = 0.0, filtDC = 0.0, xoDC = 0.0
}

struct BatteryState {
  var voltageMv: Double?
  var instantMa: Double?        // negative = discharging
  var pct: Double?
  var tempCC: Double?           // centi-C
  var netMw: Double?            // PianoNetPowerMW, + charging
  var inputMw: Double?
  var ibusMa: Double?
  var vbusMv: Double?
  var external: Bool?
  var charging: Bool?
  var path: String?
  var watts: Double? {          // V x A, negative = discharging
    guard let v = voltageMv, let a = instantMa else { return nil }
    return v * a / 1e6
  }
  var packWatts: Double? { netMw.map { $0 / 1000 } ?? watts }
  var sysWatts: Double? {
    guard let pack = packWatts else { return nil }
    if let input = inputMw { return input / 1000.0 - pack }
    return external == false ? -pack : nil
  }

  private func format(_ value: Double?, _ pattern: String) -> String {
    value.map { String(format: pattern, $0) } ?? "-"
  }
  var signedPack: String {
    guard let w = packWatts else { return "-" }
    let sign = w < 0 ? "−" : w > 0 ? "+" : ""
    return sign + String(format: "%.1f W", abs(w))
  }
  var menuPower: String {
    guard let external else { return "-" }
    return (external ? "⚡" : "") + signedPack
  }
  var inputDetail: String {
    let w = format(inputMw.map { $0 / 1000 }, "%.1f W")
    return "\(w) · VBUS \(format(vbusMv, "%.0f mV")) · IBUS \(format(ibusMa, "%.0f mA")) · \(path ?? "-")"
  }
  var batteryDetail: String {
    let state = packWatts.map { $0 < 0 ? "discharging" : $0 > 0 ? "charging" : "idle" } ?? "-"
    let v = format(voltageMv.map { $0 / 1000 }, "%.3f V")
    return "\(signedPack) · \(v) · \(format(instantMa, "%+.0f mA")) · \(state) · \(format(pct, "%.0f%%"))"
  }
  var systemDetail: String { format(sysWatts, "%.1f W") }
}

struct Sample {
  var at = Date()
  var clusters: [Cluster] = []
  var skinMC: Double?
  var chargerMw: Double?
  var socPct: Double?
  var battMC: Double?
  var powerState: String?
  var gpu = GpuState()
  var qual607: Int = -1
  var keyboardLinkFailed = false
  var battery = BatteryState()
  var policy = ""
}

enum MonitorParse {
  /* key=value tokenizer; a bare "cN" selects the cluster; '|' sections are skipped over */
  static func cpufreqState(_ s: String) -> (clusters: [Cluster], skinMC: Double?, chargerMw: Double?,
                                            socPct: Double?, battMC: Double?, battValid: Bool,
                                            powerState: String?) {
    var clusters: [Int: Cluster] = [:]
    var cur = -1
    var skinMC: Double?, chargerMw: Double?, socPct: Double?, battMC: Double?
    var battValid = false
    var powerState: String?
    for tok in s.split(whereSeparator: { " \t\n|".contains($0) }) {
      if tok.count >= 2, tok.first == "c", let n = Int(tok.dropFirst()) {
        cur = n
        continue
      }
      guard let eq = tok.firstIndex(of: "=") else { continue }
      let key = tok[tok.startIndex..<eq]
      let val = tok[tok.index(after: eq)...]
      let num = Double(val)
      switch key {
      case "skin_mC": skinMC = num
      case "charger_mw": chargerMw = num
      case "soc_pct": socPct = num
      case "batt_mC": battMC = num
      case "batt_valid": battValid = val == "1"
      case "power_state": powerState = String(val)
      case "now_mhz", "ceil_mhz", "perfcap_mhz", "limit_mhz":
        guard cur >= 0, num != nil else { break }
        var c = clusters[cur] ?? Cluster(id: cur, nowMhz: nil, ceilMhz: nil, perfcapMhz: nil, limitMhz: nil)
        switch key {
        case "now_mhz": c.nowMhz = num
        case "ceil_mhz": c.ceilMhz = num
        case "perfcap_mhz": c.perfcapMhz = num
        default: c.limitMhz = num
        }
        clusters[cur] = c
      default: break
      }
    }
    let ids = clusters.keys.sorted()
    return (ids.map { clusters[$0]! }, skinMC, chargerMw, socPct, battMC, battValid, powerState)
  }

  static func gpuState(_ s: String) -> GpuState {
    var g = GpuState()
    let trimmed = s.trimmingCharacters(in: .whitespacesAndNewlines)
    g.have = trimmed.hasPrefix("at_")       // "none (the fullopp guard has not reported yet)"
    for tok in trimmed.split(whereSeparator: { " \t\n".contains($0) }) {
      guard let eq = tok.firstIndex(of: "=") else { continue }
      let key = tok[tok.startIndex..<eq]
      let val = tok[tok.index(after: eq)...]
      let num = Double(val)
      switch key {
      case "mhz": g.mhz = num ?? 0
      case "lvl": g.lvl = num ?? 0
      case "cap_mhz": g.capMhz = num ?? 0
      case "why": g.why = String(val)
      case "bind": g.bind = String(val)
      case "skin_dC": g.skinDC = num ?? 0
      case "raw_dC": g.rawDC = num ?? 0
      case "filt_dC": g.filtDC = num ?? 0
      case "xo_dC": g.xoDC = num ?? 0
      default: break
      }
    }
    return g
  }

  /* ioreg plaintext of the PianoPower subtree: the first "Key" = value wins */
  static func ioregBattery(_ s: String) -> BatteryState {
    var b = BatteryState()
    func value(_ key: String) -> String? {
      guard let r = s.range(of: "\"\(key)\"") else { return nil }
      var i = r.upperBound
      while i < s.endIndex, s[i] == " " { i = s.index(after: i) }
      guard i < s.endIndex, s[i] == "=" else { return nil }
      i = s.index(after: i)
      while i < s.endIndex, s[i] == " " { i = s.index(after: i) }
      let start = i
      if i < s.endIndex, s[i] == "\"" {                    // a quoted string value
        i = s.index(after: i)
        while i < s.endIndex, s[i] != "\"" { i = s.index(after: i) }
        if i < s.endIndex { i = s.index(after: i) }        // through the closing quote
      } else {
        while i < s.endIndex, !" ,}\n".contains(s[i]) { i = s.index(after: i) }
      }
      return String(s[start..<i])
    }
    func str(_ key: String) -> String? {
      guard let v = value(key) else { return nil }
      return v.hasPrefix("\"") ? String(v.dropFirst().dropLast()) : v
    }
    func num(_ key: String) -> Double? {
      guard let v = value(key) else { return nil }
      if let n = Int64(v) { return Double(n) }
      return UInt64(v).map { Double(Int64(bitPattern: $0)) }
    }
    func flag(_ key: String) -> Bool? {
      guard let v = value(key) else { return nil }
      if v == "Yes" { return true }
      if v == "No" { return false }
      return uInt(v) != nil ? Int(v) != 0 : nil
    }
    func uInt(_ v: String) -> UInt64? { UInt64(v) }
    b.voltageMv = num("Voltage")
    b.instantMa = num("InstantAmperage") ?? num("Amperage")
    b.tempCC = num("Temperature")
    b.netMw = num("PianoNetPowerMW")
    b.inputMw = num("InputMW")
    b.ibusMa = num("IBUS")
    b.vbusMv = num("VBUS")
    b.pct = num("CurrentCapacity")
    b.external = flag("ExternalConnected")
    b.charging = flag("IsCharging")
    b.path = str("ChargePathName") ?? str("PianoChargePathName")
    return b
  }
}

/* ---- the live sampler ------------------------------------------------------------------------- */

enum MonitorRead {
  static func sysctlString(_ name: String) -> String? {
    var len = 0
    if sysctlbyname(name, nil, &len, nil, 0) != 0 || len == 0 { return nil }
    var buf = [UInt8](repeating: 0, count: len)
    if sysctlbyname(name, &buf, &len, nil, 0) != 0 { return nil }
    return String(decoding: buf.prefix(while: { $0 != 0 }), as: UTF8.self)
  }
  static func sysctlInt(_ name: String) -> Int? {
    var v: Int32 = 0
    var len = MemoryLayout<Int32>.size
    guard sysctlbyname(name, &v, &len, nil, 0) == 0 else { return nil }
    return Int(v)
  }

  private static func dict(_ entry: io_registry_entry_t) -> [String: Any]? {
    var props: Unmanaged<CFMutableDictionary>?
    guard IORegistryEntryCreateCFProperties(entry, &props, kCFAllocatorDefault, 0) == kIOReturnSuccess,
          let d = props?.takeRetainedValue() as? [String: Any] else { return nil }
    return d
  }

  static func battery() -> BatteryState {
    var b = BatteryState()
    var it: io_iterator_t = 0
    guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"), &it) == kIOReturnSuccess else { return b }
    defer { IOObjectRelease(it) }
    let batt = IOIteratorNext(it)
    if batt == 0 { return b }
    defer { IOObjectRelease(batt) }
    if let d = dict(batt) {
      b.voltageMv = d["Voltage"] as? Double ?? (d["Voltage"] as? Int).map(Double.init)
      let inst = (d["InstantAmperage"] ?? d["Amperage"]) as? NSNumber
      b.instantMa = inst.map { Double($0.int64Value) }
      b.tempCC = d["Temperature"] as? Double ?? (d["Temperature"] as? Int).map(Double.init)
      b.netMw = (d["PianoNetPowerMW"] as? NSNumber).map { Double($0.int64Value) }
      b.pct = d["CurrentCapacity"] as? Double ?? (d["CurrentCapacity"] as? Int).map(Double.init)
      b.external = d["ExternalConnected"] as? Bool
      b.charging = d["IsCharging"] as? Bool
      b.path = d["PianoChargePathName"] as? String
    }
    var parent: io_registry_entry_t = 0
    guard IORegistryEntryGetParentEntry(batt, kIOServicePlane, &parent) == kIOReturnSuccess else { return b }
    defer { IOObjectRelease(parent) }
    if let pd = dict(parent), let charge = pd["PianoCharge"] as? [String: Any] {
      b.inputMw = charge["InputMW"] as? Double ?? (charge["InputMW"] as? Int).map(Double.init)
      b.ibusMa = charge["IBUS"] as? Double ?? (charge["IBUS"] as? Int).map(Double.init)
      b.vbusMv = charge["VBUS"] as? Double ?? (charge["VBUS"] as? Int).map(Double.init)
      if b.path == nil { b.path = charge["ChargePathName"] as? String }
    }
    return b
  }

  static func sample() -> Sample {
    var s = Sample()
    if let txt = sysctlString("machdep.piano_cpufreq_state") {
      let c = MonitorParse.cpufreqState(txt)
      s.clusters = c.clusters
      s.skinMC = c.skinMC
      s.chargerMw = c.chargerMw
      s.socPct = c.socPct
      s.battMC = c.battMC
      s.powerState = c.powerState
    }
    if let txt = sysctlString("machdep.piano_gpu_state") { s.gpu = MonitorParse.gpuState(txt) }
    if let txt = sysctlString("machdep.piano_policy") { s.policy = txt }
    s.qual607 = sysctlInt("machdep.piano_gpu_qual607") ?? -1
    let keyboard = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoKeyboard"))
    if keyboard != 0 {
      defer { IOObjectRelease(keyboard) }
      let link = IORegistryEntryCreateCFProperty(keyboard, "piano-keyboard-link" as CFString, kCFAllocatorDefault, 0)
      s.keyboardLinkFailed = link?.takeRetainedValue() as? String == "failed"
    }
    s.battery = battery()
    return s
  }
}

/* ---- the menu-bar label ----------------------------------------------------------------------- */

enum MenuLabel {
  static let fallback = "Piano"

  static func ghz(_ mhz: Double) -> String {
    mhz >= 1000 ? String(format: "%.1f GHz", mhz / 1000.0) : String(format: "%.0f MHz", mhz)
  }

  static func text(sample: Sample, cpuMhz: Double?, defaults: UserDefaults) -> String {
    func show(_ key: String) -> Bool {
      defaults.object(forKey: key) == nil || defaults.bool(forKey: key)
    }
    var parts: [String] = []
    if sample.keyboardLinkFailed { parts.append("⌨⚠") }
    if show("showCPU"), let cpuMhz {
      parts.append("CPU \(ghz(cpuMhz))")
    }
    if show("showGPU"), sample.gpu.have {
      parts.append("GPU \(ghz(sample.gpu.mhz))")
    }
    if show("showTemp"), let skin = sample.skinMC {
      parts.append(String(format: "%.0f°C", skin / 1000.0))
    }
    if show("showPower") { parts.append(sample.battery.menuPower) }
    return parts.isEmpty ? fallback : parts.joined(separator: " · ")
  }
}

/* ---- history + the model the views observe ---------------------------------------------------- */

struct MonitorSession {
  var displayAwake = true
  var active = true
  var locked = false

  static var current: Self {
    let session = CGSessionCopyCurrentDictionary() as? [String: Any]
    return Self(displayAwake: CGDisplayIsAsleep(CGMainDisplayID()) == 0,
                active: session?[kCGSessionOnConsoleKey as String] as? Bool ?? true,
                locked: session?["CGSSessionScreenIsLocked"] as? Bool ?? false)
  }
}

struct HistoryPoint {
  let time: ContinuousClock.Instant
  let cpuMhz: Double
  let gpuMhz: Double
  let skinC: Double
  let watts: Double?
}

@MainActor
@Observable
final class MonitorModel {
  static let historyDuration: Duration = .seconds(300)
  static let screenLocked = Notification.Name("com.apple.screenIsLocked")
  static let screenUnlocked = Notification.Name("com.apple.screenIsUnlocked")

  private(set) var labelText = MenuLabel.fallback
  private(set) var sample = Sample()
  private(set) var history: [HistoryPoint] = []
  // the OS switch's boot flag (read through the piano-power-settings daemon; machdep.piano_bootflag is root-only both ways)
  private(set) var bootFlag = -1
  private(set) var bootDaemon = false
  private(set) var chargeLimit = false
  private(set) var chargeLimitAvailable = false

  private let defaults: UserDefaults
  private let readSample: () -> Sample
  private let closedInterval: TimeInterval
  @ObservationIgnored private var session: MonitorSession
  @ObservationIgnored private var popoverOpen = false
  @ObservationIgnored private var timer: Timer?
  @ObservationIgnored private var observers: [(NotificationCenter, NSObjectProtocol)] = []

  var samplingInterval: TimeInterval? { timer?.timeInterval }

  init(defaults: UserDefaults = .standard, readSample: @escaping () -> Sample = MonitorRead.sample,
       session: MonitorSession = .current, workspace: NotificationCenter = NSWorkspace.shared.notificationCenter,
       lockNotifications: NotificationCenter = DistributedNotificationCenter.default()) {
    self.defaults = defaults
    self.readSample = readSample
    self.session = session
    let configured = defaults.double(forKey: "closedPollIntervalSeconds")
    closedInterval = configured.isFinite && configured >= 1 ? configured : 5

    observe(NSWorkspace.screensDidSleepNotification, in: workspace, field: \.displayAwake, value: false)
    observe(NSWorkspace.screensDidWakeNotification, in: workspace, field: \.displayAwake, value: true)
    observe(NSWorkspace.sessionDidResignActiveNotification, in: workspace, field: \.active, value: false)
    observe(NSWorkspace.sessionDidBecomeActiveNotification, in: workspace, field: \.active, value: true)
    observe(Self.screenLocked, in: lockNotifications, field: \.locked, value: true)
    observe(Self.screenUnlocked, in: lockNotifications, field: \.locked, value: false)
    updateTimer()
  }

  deinit {
    timer?.invalidate()
    for (center, observer) in observers { center.removeObserver(observer) }
  }

  private func observe(_ name: Notification.Name, in center: NotificationCenter,
                       field: WritableKeyPath<MonitorSession, Bool> & Sendable, value: Bool) {
    let observer = center.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
      MainActor.assumeIsolated {
        guard let self else { return }
        self.session[keyPath: field] = value
        self.updateTimer()
      }
    }
    observers.append((center, observer))
  }

  func setPopoverOpen(_ open: Bool) {
    guard popoverOpen != open else { return }
    popoverOpen = open
    updateTimer(sampleImmediately: open)
  }

  private func updateTimer(sampleImmediately: Bool = false) {
    let canSample = session.displayAwake && session.active && !session.locked
    guard canSample else {
      timer?.invalidate()
      timer = nil
      return
    }

    let wasPaused = timer == nil
    let interval = popoverOpen ? 1 : closedInterval
    if samplingInterval != interval {
      timer?.invalidate()
      let next = Timer(fire: Date(timeIntervalSinceNow: interval), interval: interval, repeats: true) { [weak self] _ in
        MainActor.assumeIsolated { self?.tick() }
      }
      next.tolerance = interval / 5
      timer = next
      RunLoop.main.add(next, forMode: .common)
    }
    if wasPaused || sampleImmediately {
      tick()
    }
  }

  // the boot flag, read once the popover opens (not every tick: the byte only changes on a request)
  func refreshBootFlag() {
    let r = BootFlagClient.read()
    bootDaemon = r.ok
    bootFlag = r.bootflag
    let c = BootFlagClient.readChargeLimit()
    chargeLimitAvailable = c.ok
    if c.ok { chargeLimit = c.on }
  }

  func setChargeLimit(_ on: Bool) {
    let r = BootFlagClient.setChargeLimit(on)
    if r.ok { chargeLimit = on }
  }

  private func tick() {
    let s = readSample()
    let cpuMhz = s.clusters.compactMap(\.nowMhz).max()
    let text = MenuLabel.text(sample: s, cpuMhz: cpuMhz, defaults: defaults)
    if labelText != text { labelText = text }
    sample = s
    let now = ContinuousClock.now
    let cutoff = now - Self.historyDuration
    let expired = history.prefix(while: { $0.time < cutoff }).count
    if expired > 0 { history.removeFirst(expired) }
    let last = history.last
    history.append(HistoryPoint(time: now, cpuMhz: cpuMhz ?? last?.cpuMhz ?? 0,
                                gpuMhz: s.gpu.have ? s.gpu.mhz : last?.gpuMhz ?? 0,
                                skinC: s.skinMC.map { $0 / 1000 } ?? last?.skinC ?? 0,
                                watts: s.battery.sysWatts))
  }
}

/* ---- the OS switch's boot flag (firmware/selector/bootflag.h) through the piano-power-settings daemon ---- */

struct BootFlagReply {
  var ok = false
  var error = ""
  var bootflag = -1        // machdep.piano_bootflag raw byte (-1 unreadable or daemon absent), or the byte after a successful write
  var bfstatus = 0         // the daemon's ps_bootflag_status for a write (0 = ok; also for a read)
}

enum BootFlagClient {
  static let service = "com.unixnu.piano.power-settings"

  static func request(op: String, value: String?) -> BootFlagReply {
    var r = BootFlagReply()
    let c = xpc_connection_create_mach_service(service, nil, 0)
    xpc_connection_set_event_handler(c) { _ in }
    xpc_connection_resume(c)
    let m = xpc_dictionary_create(nil, nil, 0)
    xpc_dictionary_set_string(m, "op", op)
    if let value = value { xpc_dictionary_set_string(m, "value", value) }
    let a = xpc_connection_send_message_with_reply_sync(c, m)
    if xpc_get_type(a) == XPC_TYPE_DICTIONARY {
      r.ok = xpc_dictionary_get_bool(a, "ok")
      if let e = xpc_dictionary_get_string(a, "error") { r.error = String(cString: e) }
      r.bootflag = xpc_dictionary_get_value(a, "bootflag") != nil ? Int(xpc_dictionary_get_int64(a, "bootflag")) : -1
      r.bfstatus = Int(xpc_dictionary_get_int64(a, "bfstatus"))
    } else if xpc_get_type(a) == XPC_TYPE_ERROR {
      r.ok = false
      r.error = a === XPC_ERROR_CONNECTION_INVALID
        ? "the piano-power-settings daemon is not running" : "the piano-power-settings daemon did not answer"
    }
    xpc_connection_cancel(c)
    return r
  }

  static func read() -> BootFlagReply { request(op: "bootflag", value: nil) }   // the daemon does the root-only byte read
  static func write(_ req: Int) -> BootFlagReply { request(op: "bootflag-set", value: String(req)) }   // a whitelisted request

  static func readChargeLimit() -> (ok: Bool, on: Bool) {
    let c = xpc_connection_create_mach_service(service, nil, 0)
    xpc_connection_set_event_handler(c) { _ in }
    xpc_connection_resume(c)
    let m = xpc_dictionary_create(nil, nil, 0)
    xpc_dictionary_set_string(m, "op", "get")
    let a = xpc_connection_send_message_with_reply_sync(c, m)
    var ok = false, on = false
    if xpc_get_type(a) == XPC_TYPE_DICTIONARY && xpc_dictionary_get_bool(a, "ok") {
      if let v = xpc_dictionary_get_string(a, "ChargeLimit") {
        ok = true
        on = String(cString: v) == "on"
      }
    }
    xpc_connection_cancel(c)
    return (ok, on)
  }

  static func setChargeLimit(_ on: Bool) -> (ok: Bool, error: String) {
    let c = xpc_connection_create_mach_service(service, nil, 0)
    xpc_connection_set_event_handler(c) { _ in }
    xpc_connection_resume(c)
    let m = xpc_dictionary_create(nil, nil, 0)
    xpc_dictionary_set_string(m, "op", "set")
    xpc_dictionary_set_string(m, "key", "ChargeLimit")
    xpc_dictionary_set_string(m, "value", on ? "on" : "off")
    let a = xpc_connection_send_message_with_reply_sync(c, m)
    var ok = false, err = ""
    if xpc_get_type(a) == XPC_TYPE_DICTIONARY {
      ok = xpc_dictionary_get_bool(a, "ok")
      if let e = xpc_dictionary_get_string(a, "error") { err = String(cString: e) }
    } else {
      err = "daemon did not answer"
    }
    xpc_connection_cancel(c)
    return (ok, err)
  }

  // the restart is the client's job (like piano-startup-disk): /sbin/shutdown -r now, no sudo, no sysctl
  static func shutdownNow() -> Int32 {
    let p = Process()
    p.executableURL = URL(fileURLWithPath: "/sbin/shutdown")
    p.arguments = ["-r", "now"]
    p.environment = ["PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "LANG": "C"]
    p.standardOutput = FileHandle.nullDevice
    p.standardError = FileHandle.nullDevice
    do { try p.run(); p.waitUntilExit(); return p.terminationStatus }
    catch { return -1 }
  }
}

// One "重启到 / Restart into" choice: a boot-flag request and its bilingual title.
struct BootChoice: Identifiable {
  let id: Int
  let req: Int
  let title: String
}

// The boot flag byte decoded into what starts next, mirroring bootflag.h (v2 encode, the v1 0xA0 family still honoured as input).
// once is a pending one-shot target or nil; def the persistent default. Android is HyperOS on this tablet.
enum BootFlag {
  static let macos = "macOS", android = "HyperOS", ubuntu = "Ubuntu"

  static func decode(_ byte: Int) -> (ours: Bool, once: String?, def: String) {
    if byte < 0 { return (false, nil, macos) }   // unreadable
    let v = byte & 0xFF
    if (v & 0xF0) == 0xE0 {   // v2 family: bits 1:0 ONCE, bits 3:2 DEFAULT (0 default macOS, 3 Windows reserved -> macOS)
      let of = v & 3, df = (v >> 2) & 3
      let once = of == 1 ? android : of == 2 ? macos : of == 3 ? ubuntu : nil
      return (true, once, df == 1 ? android : df == 2 ? ubuntu : macos)
    }
    if (v & 0xF8) == 0xA0 && (v & 3) != 3 {   // v1 family, ours (0xA3 / 0xA7 both ONCE bits: foreign)
      let once = (v & 1) != 0 ? android : (v & 2) != 0 ? macos : nil
      return (true, once, (v & 4) != 0 ? android : macos)
    }
    if v == 0 { return (true, nil, macos) }   // the baseline: nothing pending, default macOS
    return (false, nil, macos)                // another writer owns it
  }

  // once and default for each of the three systems, in display order; the request numbers are bootflag.h's (1..8)
  static let choices: [BootChoice] = [
    BootChoice(id: 0, req: 1, title: "重启到 HyperOS（一次） · Restart into HyperOS once"),
    BootChoice(id: 1, req: 4, title: "设为默认 HyperOS · Make HyperOS the default"),
    BootChoice(id: 2, req: 2, title: "重启到 macOS（一次） · Restart into macOS once"),
    BootChoice(id: 3, req: 5, title: "设为默认 macOS · Make macOS the default"),
    BootChoice(id: 4, req: 7, title: "重启到 Ubuntu（一次） · Restart into Ubuntu once"),
    BootChoice(id: 5, req: 8, title: "设为默认 Ubuntu · Make Ubuntu the default"),
  ]

  // the Chinese hint for a refused request (the monitor's error surface); the daemon's status enum values (ps_bootflag_status)
  static func errorText(_ status: Int) -> String {
    switch status {
    case 1: return "Windows（once-/default-Windows）为后续功能预留，暂未提供。"
    case 2: return "未知的启动标志请求（应为 1..8）。"
    case 3: return "需要在启动参数加 piano-bootflag-write=1（当前为 0，内核拒绝写入）。"
    case 4: return "启动标志由其他写入者占用，我们改不了。"
    case 5: return "启动标志写入失败。"
    case 6: return "读不到启动标志（PianoDwc3 未加载或版本过旧）。"
    default: return "启动请求未完成。"
    }
  }
}

/* ---- the selftest against the captured fixture files ------------------------------------------ */

enum MonitorSelfTest {
  @MainActor static func run(fixtures: String) -> Int {
    var fail = 0
    func read(_ name: String) -> String? {
      guard let d = FileManager.default.contents(atPath: fixtures + "/" + name) else { return nil }
      return String(decoding: d, as: UTF8.self)
    }
    func expect(_ ok: Bool, _ what: String) {
      print("\(ok ? "PASS" : "FAIL") \(what)")
      if !ok { fail += 1 }
    }

    if let txt = read("cpufreq-sample1.txt") {
      let c = MonitorParse.cpufreqState(txt)
      expect(c.clusters.count == 2, "cpufreq: two clusters")
      expect(c.clusters.first?.nowMhz == 1996, "cpufreq: c0 now 1996")
      expect(c.clusters.last?.nowMhz == 3072, "cpufreq: c1 now 3072")
      expect(c.clusters.first?.limitMhz == 3532, "cpufreq: c0 limit 3532")
      expect(c.skinMC == 42890, "cpufreq: skin 42890 mC")
      expect(c.chargerMw == 7086, "cpufreq: charger 7086 mW")
      expect(c.socPct == 60 && c.battMC == 40900 && c.battValid, "cpufreq: soc/batt_mC")
      expect(c.powerState == "ac-strong", "cpufreq: power_state ac-strong")
    } else { fail += 1; print("FAIL cpufreq fixture missing") }

    if let txt = read("gpu-sample1.txt") {
      let g = MonitorParse.gpuState(txt)
      expect(g.have && g.mhz == 222 && g.lvl == 2, "gpu: mhz 222 lvl 2")
      expect(g.capMhz == 1050 && g.why == "demand", "gpu: cap 1050 why demand")
      expect(g.rawDC == 722 && g.filtDC == 736, "gpu: deci-C temps")
    } else { fail += 1; print("FAIL gpu fixture missing") }

    if let txt = read("ireg-s1.txt") {
      let b = MonitorParse.ioregBattery(txt)
      expect(b.voltageMv == 3973, "ireg s1: voltage 3973")
      expect(b.instantMa == -1090, "ireg s1: instant -1090 (u64 wrap)")
      expect(b.inputMw == 7069 && b.ibusMa == 1494 && b.vbusMv == 4732, "ireg s1: PianoCharge keys")
      expect(b.path == "USB 5 V", "ireg s1: path USB 5 V")
      expect(b.tempCC == 4140, "ireg s1: temperature 41.40 C")
      expect(b.charging == false && b.external == true, "ireg s1: flags")
      expect(abs((b.watts ?? 0) + 4.33037) < 0.001, "ireg s1: watts -4.33")
      expect(abs((b.sysWatts ?? 0) - 11.39937) < 0.001, "ireg s1: sys ~11.40 W")
    } else { fail += 1; print("FAIL ireg-s1 fixture missing") }

    if let txt = read("ireg-s5.txt") {
      let b = MonitorParse.ioregBattery(txt)
      expect(b.inputMw == 8400 && b.netMw == 5200, "ireg s5: input 8400, net 5200 (+ charging)")
      expect(b.instantMa == 1182 && b.charging == true && b.pct == 70, "ireg s5: +1182 mA charging, 70 %")
      expect(abs((b.watts ?? 0) - 5.2008) < 0.001, "ireg s5: watts +5.20 (4400 mV x 1182 mA)")
      expect(abs((b.sysWatts ?? 0) - 3.2) < 0.001, "ireg s5: sys 8.4 in - 5.2 chg = 3.2 W")
    } else { fail += 1; print("FAIL ireg-s5 fixture missing") }

    let powerCases = [
      ("power-charging.txt", "⚡+31.2 W", "40.5 W · VBUS 9000 mV · IBUS 4500 mA · PD buck",
       "+31.2 W · 4.100 V · +7500 mA · charging · 65%", "9.3 W"),
      ("power-weak-charger.txt", "⚡−8.0 W", "0.4 W · VBUS 5000 mV · IBUS 80 mA · USB 5 V",
       "−8.0 W · 4.000 V · -2010 mA · discharging · 60%", "8.4 W"),
      ("power-on-battery.txt", "−8.4 W", "- · VBUS - · IBUS - · -",
       "−8.4 W · 4.000 V · -2100 mA · discharging · -", "8.4 W"),
      ("power-missing-input.txt", "⚡−7.9 W", "- · VBUS 5000 mV · IBUS 80 mA · -",
       "−7.9 W · - · - · discharging · -", "-"),
    ]
    let labelDefaults = UserDefaults(suiteName: "com.unixnu.piano-monitor.selftest.\(UUID())")!
    for (file, menu, input, battery, system) in powerCases {
      guard let txt = read(file) else { expect(false, "\(file) missing"); continue }
      let b = MonitorParse.ioregBattery(txt)
      expect(MenuLabel.text(sample: Sample(battery: b), cpuMhz: nil, defaults: labelDefaults) == menu, "\(file) menu \(menu)")
      expect(b.inputDetail == input, "\(file) input \(input)")
      expect(b.batteryDetail == battery, "\(file) battery \(battery)")
      expect(b.systemDetail == system, "\(file) system \(system)")
    }
    let partial = BatteryState(voltageMv: 4000, inputMw: 400, external: true)
    expect(partial.menuPower == "⚡-" && partial.sysWatts == nil, "missing current and net leave pack and system unknown")
    expect(BatteryState(netMw: -8000).sysWatts == nil, "unknown attachment cannot supply zero input")
    let idle = BatteryState(netMw: 0, inputMw: 0, external: true)
    expect(idle.menuPower == "⚡0.0 W" && idle.batteryDetail.contains("idle") && idle.systemDetail == "0.0 W",
           "measured zero power remains visible")

    if let txt = read("truncated-dtab.txt") {
      let c = MonitorParse.cpufreqState(txt)
      expect(c.clusters.first?.nowMhz == 2745 && c.clusters.first?.ceilMhz == 2745,
             "truncated: fields before the cut survive")
      expect(c.clusters.first?.perfcapMhz == nil, "truncated: the cut field is absent")
    } else { fail += 1; print("FAIL truncated fixture missing") }

    let none = MonitorParse.gpuState("none (the fullopp guard has not reported yet)")
    expect(!none.have, "gpu: the none line is have=false")

    let empty = MonitorParse.cpufreqState("")
    expect(empty.clusters.isEmpty && empty.skinMC == nil, "garbled: empty line parses to nothing")

    // the OS switch's boot flag decode (bootflag.h's baseline, v2 family, the v1 family still honoured, foreign bytes)
    expect(BootFlag.decode(0x00).ours && BootFlag.decode(0x00).once == nil && BootFlag.decode(0x00).def == BootFlag.macos,
           "bootflag: 0x00 baseline, default macOS, nothing pending")
    expect(BootFlag.decode(0xE1).once == BootFlag.android && BootFlag.decode(0xE1).def == BootFlag.macos,
           "bootflag: 0xE1 once Android, default macOS")
    expect(BootFlag.decode(0xE4).once == nil && BootFlag.decode(0xE4).def == BootFlag.android,
           "bootflag: 0xE4 default Android, no once")
    expect(BootFlag.decode(0xEA).once == BootFlag.macos && BootFlag.decode(0xEA).def == BootFlag.ubuntu,
           "bootflag: 0xEA once macOS, default Ubuntu")
    expect(BootFlag.decode(0xE3).once == BootFlag.ubuntu && BootFlag.decode(0xE3).def == BootFlag.macos,
           "bootflag: 0xE3 once Ubuntu")
    expect(BootFlag.decode(0xEF).once == BootFlag.ubuntu && BootFlag.decode(0xEF).def == BootFlag.macos,
           "bootflag: 0xEF Windows default reserved -> macOS")
    expect(BootFlag.decode(0xA5).ours && BootFlag.decode(0xA5).once == BootFlag.android && BootFlag.decode(0xA5).def == BootFlag.android,
           "bootflag: v1 0xA5 once+default Android still honoured")
    expect(!BootFlag.decode(0xA3).ours && !BootFlag.decode(0x55).ours && !BootFlag.decode(-1).ours,
           "bootflag: 0xA3 / 0x55 / -1 foreign or unreadable")
    expect(BootFlag.choices.count == 6 && BootFlag.choices.map(\.req) == [1, 4, 2, 5, 7, 8],
           "bootflag: the six Restart-into requests are 1,4,2,5,7,8")
    expect(BootFlag.errorText(3).contains("piano-bootflag-write=1") && BootFlag.errorText(1).contains("Windows"),
           "bootflag: the refused hints name piano-bootflag-write and the Windows reserved note")

    if let cpu = read("cpufreq-sample1.txt"), let gpu = read("gpu-sample1.txt"), let battery = read("ireg-s1.txt") {
      let c = MonitorParse.cpufreqState(cpu)
      testSampling(Sample(clusters: c.clusters, skinMC: c.skinMC,
                          gpu: MonitorParse.gpuState(gpu), battery: MonitorParse.ioregBattery(battery)),
                   expect: expect)
    }

    print(fail == 0 ? "selftest pass: 0 failures" : "SELFTEST FAIL: \(fail) failures")
    return fail
  }

  @MainActor private static func testSampling(_ initialSample: Sample, expect: (Bool, String) -> Void) {
    let suite = "com.unixnu.piano-monitor.selftest.\(UUID())"
    guard let defaults = UserDefaults(suiteName: suite) else {
      expect(false, "sampling: create test defaults")
      return
    }
    defer { defaults.removePersistentDomain(forName: suite) }
    let workspace = NotificationCenter()
    let lock = NotificationCenter()
    var reading = initialSample
    var reads = 0
    let model = MonitorModel(defaults: defaults, readSample: {
      reads += 1
      return reading
    }, session: MonitorSession(), workspace: workspace, lockNotifications: lock)
    let fullLabel = "CPU 3.1 GHz · GPU 222 MHz · 43°C · ⚡−4.3 W"
    expect(reads == 1 && model.labelText == fullLabel, "sampling: app starts with a label before opening any popover")
    expect(model.samplingInterval == 5, "sampling: default closed cadence is 5 s")

    var failedLink = initialSample
    failedLink.keyboardLinkFailed = true
    expect(MenuLabel.text(sample: failedLink, cpuMhz: 3100, defaults: defaults) == "⌨⚠ · " + fullLabel,
           "failed pogo link is visible with the popover closed")
    let labelChanged = OSAllocatedUnfairLock(initialState: false)
    withObservationTracking {
      _ = model.labelText
    } onChange: {
      labelChanged.withLock { $0 = true }
    }
    reading.clusters[1].nowMhz = 3080
    RunLoop.main.run(until: Date(timeIntervalSinceNow: 6.3))
    expect(reads >= 2 && model.sample.clusters[1].nowMhz == 3080,
           "sampling: closed timer reads a new sample with no popover")
    expect(!labelChanged.withLock { $0 } && model.labelText == fullLabel,
           "sampling: equal formatted label does not notify observers")

    let beforeOpen = reads
    model.setPopoverOpen(true)
    expect(reads == beforeOpen + 1 && model.samplingInterval == 1, "sampling: opening samples immediately and sets 1 s")
    reading.gpu = GpuState()
    RunLoop.main.run(until: Date(timeIntervalSinceNow: 1.6))
    let partialLabel = "CPU 3.1 GHz · 43°C · ⚡−4.3 W"
    expect(reads > beforeOpen + 1 && !model.sample.gpu.have, "sampling: open timer updates popover data")
    expect(labelChanged.withLock { $0 } && model.labelText == partialLabel,
           "sampling: missing GPU drops only the GPU segment and notifies observers")

    let beforeClose = reads
    model.setPopoverOpen(false)
    expect(reads == beforeClose && model.samplingInterval == 5, "sampling: closing returns to 5 s without an extra sample")
    model.setPopoverOpen(true)
    let beforeSleep = reads
    workspace.post(name: NSWorkspace.screensDidSleepNotification, object: nil)
    expect(model.samplingInterval == nil, "sampling: display sleep cancels the open timer")
    RunLoop.main.run(until: Date(timeIntervalSinceNow: 1.4))
    expect(reads == beforeSleep, "sampling: sleeping display reads no samples")
    model.setPopoverOpen(false)
    expect(model.samplingInterval == nil, "sampling: closing while asleep keeps polling paused")
    workspace.post(name: NSWorkspace.screensDidWakeNotification, object: nil)
    expect(reads == beforeSleep + 1 && model.samplingInterval == 5,
           "sampling: wake samples immediately at the closed cadence")
    workspace.post(name: NSWorkspace.screensDidWakeNotification, object: nil)
    expect(reads == beforeSleep + 1, "sampling: duplicate wake leaves the existing timer alone")

    lock.post(name: MonitorModel.screenLocked, object: nil)
    expect(model.samplingInterval == nil, "sampling: locking an awake display cancels polling")
    workspace.post(name: NSWorkspace.sessionDidResignActiveNotification, object: nil)
    lock.post(name: MonitorModel.screenUnlocked, object: nil)
    expect(reads == beforeSleep + 1 && model.samplingInterval == nil,
           "sampling: unlock while session is inactive keeps polling paused")
    reading = Sample()
    workspace.post(name: NSWorkspace.sessionDidBecomeActiveNotification, object: nil)
    expect(reads == beforeSleep + 2 && model.labelText == "-" && model.samplingInterval == 5,
           "sampling: active session resumes immediately and marks missing power")
    expect(model.history.last?.watts == nil, "sampling: a missing system reading leaves a gap in its graph")

    defaults.set(2.5, forKey: "closedPollIntervalSeconds")
    let beforeLockedLaunch = reads
    let lockedLaunch = MonitorModel(defaults: defaults, readSample: {
      reads += 1
      return initialSample
    }, session: MonitorSession(locked: true), workspace: NotificationCenter(), lockNotifications: lock)
    expect(reads == beforeLockedLaunch && lockedLaunch.samplingInterval == nil,
           "sampling: launch while locked neither samples nor schedules a timer")
    lock.post(name: MonitorModel.screenUnlocked, object: nil)
    expect(reads == beforeLockedLaunch + 1 && lockedLaunch.samplingInterval == 2.5 && lockedLaunch.labelText == fullLabel,
           "sampling: unlock samples immediately and honors the configured closed cadence")
  }
}
