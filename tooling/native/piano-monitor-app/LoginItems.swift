// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import ServiceManagement

enum LoginItems {
  static let commands = ["--run-agent", "--configure-login-items", "--revert-login-items", "--verify-login-items", "--login-status"]
  static let directory = Bundle.main.bundleURL.appendingPathComponent("Contents/Library/LaunchAgents")
  static let main = "main"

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
                                              appropriateFor: nil, create: true).appendingPathComponent("PianoMonitor")
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    let url = folder.appendingPathComponent("login-items-v1.plist")
    if command == "--verify-login-items" {
      let receipt = try PropertyListDecoder().decode(Receipt.self, from: Data(contentsOf: url))
      guard receipt.configured == desired else { throw Failure("installed login-item profile differs") }
      for name in desired {
        let status = service(name).status
        // The in-app toggle unregisters mainApp. A system-settings opt-out of a
        // bundled agent is represented by requiresApproval.
        guard status == .enabled || status == .requiresApproval || (name == main && status == .notRegistered) else {
          throw Failure("\(name) registration status \(status.rawValue)")
        }
      }
      return
    }
    guard command != "--revert-login-items" || desired.isEmpty else { throw Failure("unexpected revert arguments") }
    try configure(desired, receiptURL: url, removing: command == "--revert-login-items",
                  status: { service($0).status }, register: { try service($0).register() },
                  unregister: { try service($0).unregister() })
    if desired.contains(main) && SMAppService.mainApp.status == .enabled { print("main-enabled") }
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
