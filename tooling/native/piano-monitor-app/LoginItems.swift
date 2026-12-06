// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import CryptoKit
import ServiceManagement

enum LoginItems {
  static let commands = ["--run-agent", "--configure-login-items", "--revert-login-items", "--verify-login-items", "--login-status"]
  static let directory = Bundle.main.bundleURL.appendingPathComponent("Contents/Library/LaunchAgents")
  static let main = "main"
  static let snap = "com.unixnu.piano-snap.plist"

  struct Failure: Error, CustomStringConvertible {
    let description: String
    init(_ message: String) { description = message }
  }

  // Journal each operation before and after the SM call. Replaying a partial install must
  // neither acquire a pre-existing item nor undo a later change in System Settings.
  struct Receipt: Codable {
    var configured: Set<String> = []
    var added: Set<String> = []
  }

  static func run(_ command: String, arguments: [String]) throws {
    if command == "--run-agent" {
      // Only execute an exact command declared in this app's sealed plists.
      let jobs = try FileManager.default.contentsOfDirectory(at: directory, includingPropertiesForKeys: nil)
      for job in jobs where job.pathExtension == "plist" {
        let plist = try PropertyListSerialization.propertyList(from: Data(contentsOf: job), format: nil) as? [String: Any]
        if let argv = plist?["ProgramArguments"] as? [String], argv == ["PianoMonitor", command] + arguments,
           let executable = arguments.first, executable.hasPrefix("/") {
          let pointers = arguments.map { strdup($0) } + [nil]
          defer { for pointer in pointers { free(pointer) } }
          execv(executable, pointers)
          throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO)
        }
      }
      throw Failure("unknown session command")
    }
    guard getuid() >= 501 else { throw Failure("requires a login account") }
    let files = try FileManager.default.contentsOfDirectory(atPath: directory.path)
    let available = Set(files.filter { $0.hasSuffix(".plist") }).union([main])
    let desired = Set(arguments)
    guard desired.isSubset(of: available) else { throw Failure("unknown login item") }
    func service(_ name: String) -> SMAppService { name == main ? .mainApp : .agent(plistName: name) }
    if command == "--login-status" {
      for name in available.sorted() { print("\(name) status=\(service(name).status.rawValue)") }
      return
    }
    let folder = try FileManager.default.url(for: .applicationSupportDirectory, in: .userDomainMask,
                                              appropriateFor: nil, create: false).appendingPathComponent("PianoMonitor")
    let url = folder.appendingPathComponent("login-items-v1.plist")
    if command == "--verify-login-items" {
      let receipt = try PropertyListDecoder().decode(Receipt.self, from: Data(contentsOf: url))
      guard receipt.configured == desired else { throw Failure("installed login-item profile differs") }
      for name in desired {
        let status = service(name).status
        // Old releases could unregister mainApp from the menu-bar toggle.
        // Honor that choice, along with approval still pending in System Settings.
        guard status == .enabled || status == .requiresApproval || (name == main && status == .notRegistered) else {
          throw Failure("\(name) registration status \(status.rawValue)")
        }
      }
      if desired.contains(snap) && FileManager.default.fileExists(atPath: legacySnap.path) {
        throw Failure("legacy PianoSnap LaunchAgent still present")
      }
      return
    }
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    guard command != "--revert-login-items" || desired.isEmpty else { throw Failure("unexpected revert arguments") }
    try reconcile(desired: desired, available: available,
                  migrate: { try migrateSnap(folder: folder, retire: $0) },
                  configure: {
                    try configure(desired, receiptURL: url, removing: command == "--revert-login-items",
                                  status: { service($0).status }, register: { try service($0).register() },
                                  unregister: { try service($0).unregister() })
                  })
    if desired.contains(main) && SMAppService.mainApp.status == .enabled { print("main-enabled") }
  }

  // Retire the legacy PianoSnap agent before registering the bundled KeepAlive one, so
  // the two never run together; a failed retirement leaves the bundled agent unregistered.
  // A revert unregisters the bundled agent first, then restores the legacy one.
  static func reconcile(desired: Set<String>, available: Set<String>, migrate: (Bool) throws -> Void,
                        configure: () throws -> Void) throws {
    let managed = available.contains(snap)
    if managed && desired.contains(snap) { try migrate(true) }
    try configure()
    if managed && !desired.contains(snap) { try migrate(false) }
  }

  static var legacySnap: URL {
    FileManager.default.homeDirectoryForCurrentUser
      .appendingPathComponent("Library/LaunchAgents/com.unixnu.pianosnap.plist")
  }

  // The old harness ran a user LaunchAgent outside the installer receipt.
  // Archive the exact released plist as this user, the same context that owned it.
  static func migrateSnap(folder: URL, retire: Bool) throws {
    let files = FileManager.default
    let legacy = legacySnap
    let backup = folder.appendingPathComponent(legacy.lastPathComponent)
    let uid = getuid()
    let domain = "gui/\(uid)"
    let target = domain + "/com.unixnu.pianosnap"
    func launchctl(_ args: String...) throws -> Int32 {
      let process = Process()
      process.executableURL = URL(fileURLWithPath: "/bin/launchctl")
      process.arguments = args
      process.standardOutput = FileHandle.nullDevice
      process.standardError = FileHandle.nullDevice
      try process.run()
      process.waitUntilExit()
      return process.terminationStatus
    }
    if retire, files.fileExists(atPath: legacy.path) {
      let digest = SHA256.hash(data: try Data(contentsOf: legacy)).map { String(format: "%02x", $0) }.joined()
      guard digest == "c1f154624530108a583e0ad4b8390194ee7c91d330debfd40b2db7680477be04",
            try legacy.resourceValues(forKeys: [.isRegularFileKey]).isRegularFile == true,
            !files.fileExists(atPath: backup.path) else {
        throw Failure("legacy PianoSnap LaunchAgent differs from the shipped copy")
      }
      if try launchctl("print", target) == 0 && launchctl("bootout", target) != 0 {
        throw Failure("could not stop the legacy PianoSnap LaunchAgent")
      }
      try files.moveItem(at: legacy, to: backup)
    } else if !retire, files.fileExists(atPath: backup.path) {
      if !files.fileExists(atPath: legacy.path) { try files.copyItem(at: backup, to: legacy) }
      guard try Data(contentsOf: legacy) == Data(contentsOf: backup) else {
        throw Failure("legacy PianoSnap LaunchAgent path is occupied")
      }
      if try launchctl("print", target) != 0 && launchctl("bootstrap", domain, legacy.path) != 0 {
        throw Failure("could not restore the legacy PianoSnap LaunchAgent")
      }
      try files.removeItem(at: backup)
    }
  }

  static func configure(_ desired: Set<String>, receiptURL url: URL, removing: Bool,
                        status: (String) -> SMAppService.Status, register: (String) throws -> Void,
                        unregister: (String) throws -> Void) throws {
    var receipt = try FileManager.default.fileExists(atPath: url.path)
      ? PropertyListDecoder().decode(Receipt.self, from: Data(contentsOf: url)) : Receipt()
    func save() throws { try PropertyListEncoder().encode(receipt).write(to: url, options: .atomic) }
    for name in receipt.configured.union(receipt.added).subtracting(desired).sorted() {
      if receipt.added.contains(name), status(name) != .notRegistered {
        try unregister(name)
      }
      receipt.added.remove(name)
      receipt.configured.remove(name)
      try save()
    }
    for name in desired.subtracting(receipt.configured).sorted() {
      if status(name) == .notRegistered {
        receipt.added.insert(name)
        try save()
        do { try register(name) }
        catch { if status(name) != .requiresApproval && status(name) != .enabled { throw error } }
      }
      guard status(name) == .enabled || status(name) == .requiresApproval else {
        throw Failure("\(name) registration status \(status(name).rawValue)")
      }
      receipt.configured.insert(name)
      try save()
    }
    if removing {
      if FileManager.default.fileExists(atPath: url.path) { try FileManager.default.removeItem(at: url) }
    } else if !FileManager.default.fileExists(atPath: url.path) {
      try save()  // A deliberately empty initial profile is also a completed installation.
    }
  }
}
