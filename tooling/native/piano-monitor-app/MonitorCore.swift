/* MonitorCore.swift - the PianoMonitor app's data side: the same sources and parsers as
 * tooling/native/piano-top (monitor_parse.h), the 1 Hz sampler and the fixture selftest.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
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
import IOKit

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
  var sysWatts: Double? {       // charger input minus the packs' flow: PianoNetPowerMW (+ charging)
                                // when published, else V x A. Charging: input - charge power
                                // (pad1: 8.4 - 5.2 = 3.2 W); discharging: the discharge power (+ input)
    guard let w = watts else { return nil }
    let pack = netMw.map { $0 / 1000.0 } ?? w
    if let input = inputMw { return input / 1000.0 - pack }
    return -pack
  }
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
      guard let v = value(key), let u = UInt64(v) else { return nil }
      return Double(Int64(bitPattern: u))    // the u64 wrap is the driver's signed number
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
      let inst = d["InstantAmperage"] ?? d["Amperage"]
      if let n = inst as? Int { b.instantMa = Double(n) }
      if let n = inst as? Double { b.instantMa = n }
      b.tempCC = d["Temperature"] as? Double ?? (d["Temperature"] as? Int).map(Double.init)
      b.netMw = d["PianoNetPowerMW"] as? Double ?? (d["PianoNetPowerMW"] as? Int).map(Double.init)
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
    s.battery = battery()
    return s
  }
}

/* ---- history + the model the views observe ---------------------------------------------------- */

final class MonitorModel: ObservableObject {
  static let capacity = 300                       // 5 minutes at 1 Hz
  @Published var sample = Sample()
  @Published var cpuHist: [Double] = []           // the busiest cluster's MHz
  @Published var gpuHist: [Double] = []
  @Published var tempHist: [Double] = []          // the skin, C
  @Published var powerHist: [Double] = []         // the system estimate, W (absolute)
  @Published var cpuMhz: Double = 0
  @Published var gpuMhz: Double = 0
  @Published var skinC: Double = 0
  @Published var watts: Double = 0

  private func push(_ list: inout [Double], _ v: Double?) {
    list.append(v ?? list.last ?? 0)
    if list.count > MonitorModel.capacity { list.removeFirst(list.count - MonitorModel.capacity) }
  }

  func tick() {
    let s = MonitorRead.sample()
    sample = s
    cpuMhz = s.clusters.compactMap(\.nowMhz).max() ?? 0
    gpuMhz = s.gpu.have ? s.gpu.mhz : 0
    skinC = (s.skinMC ?? 0) / 1000.0
    watts = abs(s.battery.sysWatts ?? 0)
    push(&cpuHist, s.clusters.compactMap(\.nowMhz).max())
    push(&gpuHist, s.gpu.have ? s.gpu.mhz : nil)
    push(&tempHist, s.skinMC.map { $0 / 1000.0 })
    push(&powerHist, s.battery.sysWatts.map(abs))
  }
}

/* ---- the selftest against the captured fixture files ------------------------------------------ */

enum MonitorSelfTest {
  static func run(fixtures: String) -> Int {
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

    print(fail == 0 ? "selftest pass: 0 failures" : "SELFTEST FAIL: \(fail) failures")
    return fail
  }
}
