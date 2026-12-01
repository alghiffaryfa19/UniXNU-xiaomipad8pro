// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

public enum StartupSystem: String, CaseIterable, Identifiable, Sendable {
    case macOS, android = "Android", ubuntu = "Ubuntu"

    public var id: Self { self }
}

public enum StartupMode: String, CaseIterable, Identifiable, Sendable {
    case once, persistent

    public var id: Self { self }
}

public struct BootRequest: Equatable, Sendable {
    public let system: StartupSystem
    public let mode: StartupMode

    public init(system: StartupSystem, mode: StartupMode) {
        self.system = system
        self.mode = mode
    }

    var subcommand: String {
        let prefix = mode == .once ? "once" : "default"
        return "\(prefix)-\(system.rawValue.lowercased())"
    }
}

public struct BootFlagStatus: Equatable, Sendable {
    public let defaultSystem: StartupSystem
    public let nextOnce: StartupSystem?

    // The DEFAULT field value 3 is the reserved Windows code of bootflag.h v2; the app's Systems enum does not know Windows and
    // the selector boots macOS for such a byte until the Windows picker lands, so a reserved default (bytes 0xEC..0xEF) is
    // projected onto macOS - never onto Ubuntu or Android. The label the script prints is verified exactly, so a byte claimed
    // as a plain "macOS" default (without the reserved note) is an invalid status rather than a silent wrong claim.
    static let reservedWindowsLabel = "Windows (reserved, boots macOS)"

    fileprivate init(defaultSystem: StartupSystem, nextOnce: StartupSystem?) {
        self.defaultSystem = defaultSystem
        self.nextOnce = nextOnce
    }

    init(_ output: String) throws {
        let parts = output.trimmingCharacters(in: .whitespacesAndNewlines)
            .components(separatedBy: ", next boot once: ")
        let head = parts[0].components(separatedBy: ": default ")
        guard parts.count == 2, head.count == 2,
              let hex = head[0].wholeMatch(of: /flag 0x([0-9a-fA-F]{2})/)?.1,
              let byte = UInt8(hex, radix: 16),
              byte == 0 || byte & 0xf0 == 0xe0 || (byte & 0xf8 == 0xa0 && byte & 3 != 3) else {
            throw BridgeError.invalidStatus(output)
        }
        // The v2 fields of firmware/selector/bootflag.h: the ONCE field is bits 1:0 (the legacy 0xA0 family carries the same
        // values in bit 0 = Android and bit 1 = macOS, and 0xA3/0xA7 with both bits are foreign), the DEFAULT field is bits
        // 3:2 for the 0xE0 family and bit 2 = Android for the frozen legacy family.
        let once: StartupSystem? = switch byte & 3 {
        case 1: .android
        case 2: .macOS
        case 3: .ubuntu
        default: nil    // 0: no one-shot; the 0x00 baseline and the v2 bytes with the field none land here
        }
        let system: StartupSystem
        let label: String
        if byte != 0 && byte & 0xf0 == 0xe0 {
            switch (byte >> 2) & 3 {
            case 0: (system, label) = (.macOS, "macOS")
            case 1: (system, label) = (.android, "Android")
            case 2: (system, label) = (.ubuntu, "Ubuntu")
            default: (system, label) = (.macOS, Self.reservedWindowsLabel)   // reserved Windows, boots macOS today
            }
        } else {
            (system, label) = byte & 4 == 0 ? (.macOS, "macOS") : (.android, "Android")
        }
        guard head[1] == label, parts[1] == (once?.rawValue ?? "none") else {
            throw BridgeError.invalidStatus(output)
        }
        self.init(defaultSystem: system, nextOnce: once)
    }
}

public enum BridgeError: Error, Equatable, Sendable {
    case missingConfirmation
    case unsupportedSystem(StartupSystem)
    case systemNotDetected(StartupSystem)
    case pendingSystemNotDetected(StartupSystem)
    case requestNotVerified
    case diskProbeFailed(String)
    case launchFailed(String)
    case scriptFailed(Int32, String)
    case invalidStatus(String)
    case restartFailed(BootFlagStatus, String)
    case interrupted
}

public struct BridgeCommand: Equatable, Sendable {
    public let executable: String
    public let arguments: [String]
    public let environment: [String: String]
}

public struct CommandResult: Sendable {
    public let status: Int32
    public let output: String

    public init(status: Int32, output: String) {
        self.status = status
        self.output = output
    }
}

public struct BootFlagBridge: Sendable {
    public enum Mode: Equatable, Sendable {
        case dryRun(mockByte: UInt8)
        case live
    }

    public enum Outcome: Equatable, Sendable {
        case simulated(BootFlagStatus)
        case restartRequested(BootFlagStatus)
    }

    public typealias Runner = @Sendable (BridgeCommand) throws -> CommandResult

    private let script: URL
    public let mode: Mode
    private let run: Runner
    private let probe: any BootTargetProbing

    static let environment = ["PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "LANG": "C"]

    public init(script: URL, mode: Mode = .dryRun(mockByte: 0), probe: (any BootTargetProbing)? = nil,
                run: @escaping Runner = runProcess) {
        self.script = script
        self.mode = mode
        self.run = run
        self.probe = probe ?? (mode == .live ? InstalledBootTargetProbe() : PreviewBootTargetProbe())
    }

    private func flagCommand(_ subcommand: String) -> BridgeCommand {
        var arguments = [script.path]
        if case .dryRun(let mockByte) = mode {
            arguments += ["--dry-run", "--mock-byte", String(mockByte)]
        }
        arguments.append(subcommand)
        var environment = Self.environment
        environment["PIANO_BOOTFLAG_BACKEND"] = "sysctl"
        return BridgeCommand(executable: "/bin/sh", arguments: arguments, environment: environment)
    }

    private func read(_ command: BridgeCommand) throws -> BootFlagStatus {
        let result = try run(command)
        guard result.status == 0 else { throw BridgeError.scriptFailed(result.status, result.output) }
        return try BootFlagStatus(result.output)
    }

    public func status() throws -> BootFlagStatus {
        try read(flagCommand("show"))
    }

    public func supports(_ system: StartupSystem) -> Bool {
        // bootflag.sh v2 carries the Ubuntu one-shot and default (requests 7/8), so every system the app shows - including
        // Ubuntu - goes through the real boot flag request in live mode.
        _ = system
        return true
    }

    public func availableSystems() throws -> Set<StartupSystem> {
        try probe.availableSystems()
    }

    public func confirmAndRestart(_ request: BootRequest, confirmed: Bool) throws -> Outcome {
        guard confirmed else { throw BridgeError.missingConfirmation }
        guard supports(request.system) else { throw BridgeError.unsupportedSystem(request.system) }
        let installed = try availableSystems()
        guard installed.contains(request.system) else {
            throw BridgeError.systemNotDetected(request.system)
        }
        if mode == .live, request.mode == .persistent,
           let pending = try status().nextOnce, !installed.contains(pending) {
            throw BridgeError.pendingSystemNotDetected(pending)
        }
        let updated = try read(flagCommand(request.subcommand))
        let verified = request.mode == .once ? updated.nextOnce : updated.defaultSystem
        guard verified == request.system else { throw BridgeError.requestNotVerified }
        if case .dryRun = mode {
            return .simulated(updated)
        }
        if let pending = updated.nextOnce, !installed.contains(pending) {
            throw BridgeError.pendingSystemNotDetected(pending)
        }
        let command = BridgeCommand(executable: "/sbin/shutdown", arguments: ["-r", "now"],
                                    environment: Self.environment)
        let result: CommandResult
        do {
            result = try run(command)
        } catch BridgeError.launchFailed(let detail) {
            throw BridgeError.restartFailed(updated, detail)
        } catch {
            throw BridgeError.restartFailed(updated, String(describing: error))
        }
        guard result.status == 0 else {
            let detail = result.output.trimmingCharacters(in: .whitespacesAndNewlines)
            throw BridgeError.restartFailed(updated, detail.isEmpty ? "status \(result.status)" : detail)
        }
        return .restartRequested(updated)
    }

    public static func runProcess(_ command: BridgeCommand) throws -> CommandResult {
        let process = Process()
        let pipe = Pipe()
        process.executableURL = URL(fileURLWithPath: command.executable)
        process.arguments = command.arguments
        process.environment = command.environment
        process.standardOutput = pipe
        process.standardError = pipe
        process.standardInput = FileHandle.nullDevice
        do {
            try process.run()
        } catch {
            throw BridgeError.launchFailed(error.localizedDescription)
        }
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        guard process.terminationReason == .exit else { throw BridgeError.interrupted }
        return CommandResult(status: process.terminationStatus, output: String(decoding: data, as: UTF8.self))
    }
}
