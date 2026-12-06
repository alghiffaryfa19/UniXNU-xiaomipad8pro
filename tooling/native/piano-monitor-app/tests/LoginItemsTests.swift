// SPDX-License-Identifier: BSD-2-Clause-Patent
import Foundation
import ServiceManagement

@main struct LoginItemsTests {
  static func main() throws {
    let folder = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: folder) }
    let url = folder.appendingPathComponent("receipt")
    var states: [String: SMAppService.Status] = ["prior": .enabled, "blocked": .requiresApproval]
    var calls: [String] = []
    var fail = true
    let wanted: Set<String> = ["agent", "main", "prior", "retry", "blocked"]
    func configure(_ items: Set<String>, removing: Bool = false) throws {
      try LoginItems.configure(items, receiptURL: url, removing: removing, status: { states[$0] ?? .notRegistered },
        register: { name in
          calls.append("add " + name)
          if name == "retry" && fail { throw LoginItems.Failure("simulated error") }
          states[name] = .enabled
        }, unregister: { name in
          calls.append("remove " + name)
          states[name] = .notRegistered
        })
    }
    do { try configure(wanted); fatalError("accepted failed registration") } catch is LoginItems.Failure {}
    precondition(calls == ["add agent", "add main", "add retry"])
    fail = false
    try configure(wanted)
    precondition(calls == ["add agent", "add main", "add retry", "add retry"])
    calls = []
    states["main"] = .notRegistered  // owner turned off the app
    states["agent"] = .requiresApproval
    try configure(wanted)
    try configure(wanted)
    precondition(calls.isEmpty)
    try configure(wanted.subtracting(["retry"]))
    precondition(calls == ["remove retry"])
    try configure([], removing: true)
    precondition(states["prior"] == .enabled && states["blocked"] == .requiresApproval)
    precondition(states["agent"] == .notRegistered && calls == ["remove retry", "remove agent"])
    precondition(!FileManager.default.fileExists(atPath: url.path))
    try configure([], removing: true)
    precondition(calls.count == 2)
    try configure([])
    precondition(try! PropertyListDecoder().decode(LoginItems.Receipt.self, from: Data(contentsOf: url)).configured.isEmpty)
    // PianoSnap migration order: the legacy agent is retired before the bundled
    // KeepAlive agent is registered, and a failed retirement registers nothing.
    let snap = LoginItems.snap
    let available: Set<String> = [LoginItems.main, snap]
    var events: [String] = []
    var running: Set<String> = ["legacy-snap"]
    var maxSnaps = running.count
    func reconcile(_ desired: Set<String>, retireFails: Bool = false) throws {
      try LoginItems.reconcile(desired: desired, available: available, migrate: { retire in
        events.append(retire ? "retire" : "restore")
        if retire && retireFails { throw LoginItems.Failure("legacy PianoSnap LaunchAgent differs from the shipped copy") }
        if retire { running.remove("legacy-snap") } else { running.insert("legacy-snap") }
        maxSnaps = max(maxSnaps, running.count)
      }, configure: {
        events.append("configure")
        if desired.contains(snap) { running.insert("bundled-snap") } else { running.remove("bundled-snap") }
        maxSnaps = max(maxSnaps, running.count)
      })
    }
    do { try reconcile([LoginItems.main, snap], retireFails: true); fatalError("accepted a failed retirement") }
    catch is LoginItems.Failure {}
    precondition(events == ["retire"] && running == ["legacy-snap"] && maxSnaps == 1)
    events = []
    try reconcile([LoginItems.main, snap])
    precondition(events == ["retire", "configure"] && running == ["bundled-snap"] && maxSnaps == 1)
    events = []
    try reconcile([LoginItems.main])
    precondition(events == ["configure", "restore"] && running == ["legacy-snap"] && maxSnaps == 1)
    events = []
    try LoginItems.reconcile(desired: [LoginItems.main], available: [LoginItems.main],
                             migrate: { _ in events.append("migrate") }, configure: { events.append("configure") })
    precondition(events == ["configure"])
    print("4 PianoSnap migration-order checks passed (failed retirement registers nothing, retire before register, revert restores after unregister, no snap unit)")
    print("9 login-item checks passed (journal, retry, partial replay, owner opt-out, profile change, rollback, prior state, replay, empty profile)")
  }
}
