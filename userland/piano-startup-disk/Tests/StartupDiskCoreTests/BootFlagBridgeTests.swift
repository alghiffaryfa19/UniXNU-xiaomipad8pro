// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
@testable import StartupDiskCore
import Testing

private let script = (0..<5).reduce(URL(fileURLWithPath: #filePath)) { path, _ in
    path.deletingLastPathComponent()
}.appendingPathComponent("tooling/switch/bootflag.sh")

private let androidOnce = BootRequest(system: .android, mode: .once)
private let ubuntuOnce = BootRequest(system: .ubuntu, mode: .once)
private let ubuntuDefault = BootRequest(system: .ubuntu, mode: .persistent)
private let successOutput = "flag 0xe1: default macOS, next boot once: Android\n"

private struct FixedBootTargets: BootTargetProbing {
    let systems: Set<StartupSystem>

    func availableSystems() -> Set<StartupSystem> { systems }
}

private final class ScriptedRunner: @unchecked Sendable {
    private let lock = NSLock()
    private var seen: [BridgeCommand] = []
    private var results: [Result<CommandResult, BridgeError>]

    init(_ results: Result<CommandResult, BridgeError>...) { self.results = results }

    var commands: [BridgeCommand] { lock.withLock { seen } }

    func run(_ command: BridgeCommand) throws -> CommandResult {
        try lock.withLock {
            seen.append(command)
            guard !results.isEmpty else { throw BridgeError.launchFailed("unexpected command") }
            return try results.removeFirst().get()
        }
    }
}

@Test func statusParsingCoversBothFamiliesAndTheReservedWindowsDefault() throws {
    let cases: [(String, StartupSystem, StartupSystem?)] = [
        ("flag 0x00: default macOS, next boot once: none", .macOS, nil),
        ("flag 0xe1: default macOS, next boot once: Android", .macOS, .android),
        ("flag 0xe3: default macOS, next boot once: Ubuntu", .macOS, .ubuntu),
        ("flag 0xe8: default Ubuntu, next boot once: none", .ubuntu, nil),
        ("flag 0xe9: default Ubuntu, next boot once: Android", .ubuntu, .android),
        ("flag 0xea: default Ubuntu, next boot once: macOS", .ubuntu, .macOS),
        ("flag 0xe4: default Android, next boot once: none", .android, nil),
        // the frozen legacy 0xA0 family keeps its v1 meaning byte for byte
        ("flag 0xa1: default macOS, next boot once: Android", .macOS, .android),
        ("flag 0xa4: default Android, next boot once: none", .android, nil),
        ("flag 0xa6: default Android, next boot once: macOS", .android, .macOS),
        // the reserved Windows default boots macOS until the picker lands: never a wrong Ubuntu/Android claim
        ("flag 0xec: default Windows (reserved, boots macOS), next boot once: none", .macOS, nil),
        ("flag 0xee: default Windows (reserved, boots macOS), next boot once: macOS", .macOS, .macOS)
    ]
    for (output, defaultSystem, once) in cases {
        let status = try BootFlagStatus(output)
        #expect(status.defaultSystem == defaultSystem)
        #expect(status.nextOnce == once)
    }
}

@Test func statusParsingRefusesForeignBytesAndMismatchedText() {
    let outputs = [
        "flag 0x5c: default macOS, next boot once: none",   // foreign byte
        "flag 0xb1: default macOS, next boot once: none",   // foreign byte
        "flag 0xa3: default macOS, next boot once: Android", // legacy both-ONCE-bits byte stays foreign
        "flag 0xe8: default Android, next boot once: none",  // byte is an Ubuntu default, text claims Android
        "flag 0xe3: default macOS, next boot once: Android", // byte is an Ubuntu one-shot, text claims Android
        "flag 0xec: default Windows, next boot once: none",  // the reserved label must carry the macOS fallback note
        "flag 0x@@: default macOS, next boot once: none"     // not a byte at all
    ]
    for output in outputs {
        #expect(throws: BridgeError.invalidStatus(output)) {
            try BootFlagStatus(output)
        }
    }
}

@Test func commandGenerationAndConfirmation() throws {
    let cases: [(BootRequest, String, String)] = [
        (.init(system: .android, mode: .once), "once-android", "flag 0xe5: default Android, next boot once: Android"),
        (.init(system: .macOS, mode: .once), "once-macos", "flag 0xe6: default Android, next boot once: macOS"),
        (.init(system: .android, mode: .persistent), "default-android", "flag 0xe5: default Android, next boot once: Android"),
        (.init(system: .macOS, mode: .persistent), "default-macos", "flag 0xe1: default macOS, next boot once: Android"),
        (.init(system: .ubuntu, mode: .once), "once-ubuntu", "flag 0xe7: default Android, next boot once: Ubuntu"),
        (.init(system: .ubuntu, mode: .persistent), "default-ubuntu", "flag 0xe9: default Ubuntu, next boot once: Android")
    ]
    for (request, name, output) in cases {
        let runner = ScriptedRunner(.success(.init(status: 0, output: output)))
        let bridge = BootFlagBridge(script: script, mode: .dryRun(mockByte: 165), run: runner.run)
        #expect(throws: BridgeError.missingConfirmation) {
            try bridge.confirmAndRestart(request, confirmed: false)
        }
        #expect(runner.commands.isEmpty)
        _ = try bridge.confirmAndRestart(request, confirmed: true)
        #expect(runner.commands.count == 1)
        let command = try #require(runner.commands.first)
        #expect(command.executable == "/bin/sh")
        #expect(command.arguments == [script.path, "--dry-run", "--mock-byte", "165", name])
        #expect(command.environment == ["PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "LANG": "C",
                                        "PIANO_BOOTFLAG_BACKEND": "sysctl"])
    }
}

@Test func scriptDryRunPreservesPendingOneShotInDefaultMode() throws {
    let bridge = BootFlagBridge(script: script, mode: .dryRun(mockByte: 162))
    let initial = try bridge.status()
    #expect(initial.defaultSystem == .macOS)
    #expect(initial.nextOnce == .macOS)
    let request = BootRequest(system: .android, mode: .persistent)
    guard case .simulated(let projected) = try bridge.confirmAndRestart(request, confirmed: true) else {
        Issue.record("Dry-run did not return a simulation")
        return
    }
    #expect(projected.defaultSystem == .android)
    #expect(projected.nextOnce == .macOS)
    #expect(try bridge.status() == initial)
}

@Test func scriptDryRunRefusesForeignBytes() {
    for byte: UInt8 in [92, 177, 163] {  // foreign 0x5c, foreign 0xb1, legacy 0xa3 (both ONCE bits)
        let bridge = BootFlagBridge(script: script, mode: .dryRun(mockByte: byte))
        do {
            _ = try bridge.confirmAndRestart(androidOnce, confirmed: true)
            Issue.record("Dry-run accepted a foreign byte \(byte)")
        } catch BridgeError.scriptFailed(let code, let output) {
            #expect(code == 3)
            #expect(output.contains("refused"))
        } catch {
            Issue.record("Unexpected error for byte \(byte): \(error)")
        }
    }
}

@Test func ubuntuDryRunProjectsThroughTheRealScriptCodec() throws {
    // the script itself computes the Ubuntu projections: on a default-Android byte with an Android one-shot (0xa5)
    let bridge = BootFlagBridge(script: script, mode: .dryRun(mockByte: 165))
    let initial = try bridge.status()
    #expect(initial.defaultSystem == .android)
    #expect(initial.nextOnce == .android)
    #expect(bridge.supports(.ubuntu))
    for mode in StartupMode.allCases {
        let request = BootRequest(system: .ubuntu, mode: mode)
        guard case .simulated(let projected) = try bridge.confirmAndRestart(request, confirmed: true) else {
            Issue.record("Expected an Ubuntu projection")
            return
        }
        #expect(projected.defaultSystem == (mode == .persistent ? .ubuntu : .android))
        #expect(projected.nextOnce == (mode == .once ? .ubuntu : .android))
        #expect(try bridge.status() == initial)
    }
}

@Test func ubuntuDryRunMintsTheRequestThroughTheRunner() throws {
    let onceRunner = ScriptedRunner(.success(.init(status: 0, output: "flag 0xe3: default macOS, next boot once: Ubuntu\n")))
    let bridge = BootFlagBridge(script: script, mode: .dryRun(mockByte: 232), run: onceRunner.run)
    guard case .simulated(let projected) = try bridge.confirmAndRestart(ubuntuOnce, confirmed: true) else {
        Issue.record("Expected a dry-run simulation")
        return
    }
    #expect(projected.defaultSystem == .macOS)
    #expect(projected.nextOnce == .ubuntu)
    #expect(onceRunner.commands.map(\.arguments) == [[script.path, "--dry-run", "--mock-byte", "232", "once-ubuntu"]])

    let defaultRunner = ScriptedRunner(.success(.init(status: 0, output: "flag 0xe8: default Ubuntu, next boot once: none\n")))
    let defaultBridge = BootFlagBridge(script: script, mode: .dryRun(mockByte: 0), run: defaultRunner.run)
    guard case .simulated(let projected) = try defaultBridge.confirmAndRestart(ubuntuDefault, confirmed: true) else {
        Issue.record("Expected a dry-run simulation")
        return
    }
    #expect(projected.defaultSystem == .ubuntu)
    #expect(projected.nextOnce == nil)
    #expect(defaultRunner.commands.map(\.arguments) == [[script.path, "--dry-run", "--mock-byte", "0", "default-ubuntu"]])
}

@Test func liveUbuntuIsSupportedAndUsesTheRealRequest() throws {
    let flows: [(BootRequest, String, String)] = [
        (ubuntuOnce, "once-ubuntu", "flag 0xe3: default macOS, next boot once: Ubuntu"),
        (ubuntuDefault, "default-ubuntu", "flag 0xe8: default Ubuntu, next boot once: none")
    ]
    for (request, subcommand, written) in flows {
        // a persistent request reads the status first (the pending one-shot gate); a once request writes straight away
        let runner = request.mode == .persistent
            ? ScriptedRunner(.success(.init(status: 0, output: "flag 0x00: default macOS, next boot once: none\n")),
                             .success(.init(status: 0, output: written)),
                             .success(.init(status: 0, output: "")))
            : ScriptedRunner(.success(.init(status: 0, output: written)),
                             .success(.init(status: 0, output: "")))
        let bridge = BootFlagBridge(script: script, mode: .live,
                                    probe: FixedBootTargets(systems: [.macOS, .android, .ubuntu]), run: runner.run)
        #expect(bridge.supports(.ubuntu))
        guard case .restartRequested(let updated) = try bridge.confirmAndRestart(request, confirmed: true) else {
            Issue.record("Expected restart after the Ubuntu read-back")
            return
        }
        if request.mode == .once {
            #expect(updated.nextOnce == .ubuntu)
        } else {
            #expect(updated.defaultSystem == .ubuntu)
        }
        #expect(runner.commands.map(\.arguments) == (request.mode == .persistent
            ? [[script.path, "show"], [script.path, subcommand], ["-r", "now"]]
            : [[script.path, subcommand], ["-r", "now"]]))
        #expect(runner.commands.map(\.executable) == (request.mode == .persistent
            ? ["/bin/sh", "/bin/sh", "/sbin/shutdown"]
            : ["/bin/sh", "/sbin/shutdown"]))
        #expect(runner.commands.last?.environment["PIANO_BOOTFLAG_BACKEND"] == nil)
    }
}

@Test func liveMissingUbuntuTargetIsStillRejected() throws {
    let runner = ScriptedRunner()
    let bridge = BootFlagBridge(script: script, mode: .live, probe: FixedBootTargets(systems: [.macOS, .android]),
                                run: runner.run)
    #expect(bridge.supports(.ubuntu))  // support is codec-level; detection is separate
    #expect(throws: BridgeError.systemNotDetected(.ubuntu)) {
        try bridge.confirmAndRestart(ubuntuOnce, confirmed: true)
    }
    #expect(runner.commands.isEmpty)
}

@Test func liveWritesAndRebootsInOrderOnlyAfterConfirmation() throws {
    let runner = ScriptedRunner(.success(.init(status: 0, output: successOutput)),
                                .success(.init(status: 0, output: successOutput)),
                                .success(.init(status: 0, output: "")))
    let bridge = BootFlagBridge(script: script, mode: .live, probe: FixedBootTargets(systems: [.macOS, .android, .ubuntu]), run: runner.run)
    _ = try bridge.status()
    #expect(throws: BridgeError.missingConfirmation) {
        try bridge.confirmAndRestart(androidOnce, confirmed: false)
    }
    #expect(runner.commands.map(\.arguments) == [[script.path, "show"]])
    guard case .restartRequested(let written) = try bridge.confirmAndRestart(androidOnce, confirmed: true) else {
        Issue.record("Expected restart after read-back")
        return
    }
    #expect(written.nextOnce == .android)
    #expect(runner.commands.map(\.arguments) == [[script.path, "show"], [script.path, "once-android"], ["-r", "now"]])
    #expect(runner.commands.map(\.executable) == ["/bin/sh", "/bin/sh", "/sbin/shutdown"])
    #expect(runner.commands.last?.environment["PIANO_BOOTFLAG_BACKEND"] == nil)
}

@Test func backendErrorsBlockRestart() {
    let results: [(Result<CommandResult, BridgeError>, BridgeError)] = [
        (.failure(.launchFailed("missing executable")), .launchFailed("missing executable")),
        (.success(.init(status: 2, output: "read failed")), .scriptFailed(2, "read failed")),
        (.success(.init(status: 3, output: "foreign byte")), .scriptFailed(3, "foreign byte")),
        (.success(.init(status: 4, output: "gate off")), .scriptFailed(4, "gate off")),
        (.success(.init(status: 5, output: "verification failed")), .scriptFailed(5, "verification failed")),
        (.success(.init(status: 0, output: "flag 0x@@: default macOS, next boot once: Android")),
                  .invalidStatus("flag 0x@@: default macOS, next boot once: Android")),
        (.success(.init(status: 0, output: "flag 0xa1: default Android, next boot once: Android")),
                  .invalidStatus("flag 0xa1: default Android, next boot once: Android")),
        (.success(.init(status: 0, output: "flag 0xa3: default macOS, next boot once: Android")),
                  .invalidStatus("flag 0xa3: default macOS, next boot once: Android")),
        (.success(.init(status: 0, output: "flag 0xb1: default macOS, next boot once: Android")),
                  .invalidStatus("flag 0xb1: default macOS, next boot once: Android")),
        (.success(.init(status: 0, output: "flag 0xe1: default Android, next boot once: Android")),
                  .invalidStatus("flag 0xe1: default Android, next boot once: Android")),
        (.success(.init(status: 0, output: "flag 0xe3: default macOS, next boot once: Android")),
                  .invalidStatus("flag 0xe3: default macOS, next boot once: Android")),
        (.success(.init(status: 0, output: "flag 0xec: default Windows, next boot once: none")),
                  .invalidStatus("flag 0xec: default Windows, next boot once: none")),
        (.success(.init(status: 0, output: "flag 0xa2: default macOS, next boot once: macOS")), .requestNotVerified),
        (.success(.init(status: 0, output: "flag 0xe8: default Ubuntu, next boot once: none")), .requestNotVerified)
    ]
    for (result, expected) in results {
        let runner = ScriptedRunner(result)
        let bridge = BootFlagBridge(script: script, mode: .live, probe: FixedBootTargets(systems: [.macOS, .android, .ubuntu]), run: runner.run)
        #expect(throws: expected) {
            try bridge.confirmAndRestart(androidOnce, confirmed: true)
        }
        #expect(runner.commands.count == 1)
    }
}

@Test func missingPendingBootBlocksPersistentRestart() throws {
    let inventories: [Set<StartupSystem>] = [[.macOS], [.macOS, .ubuntu]]
    for installed in inventories {
        let runner = ScriptedRunner(.success(.init(status: 0, output: successOutput)))
        let bridge = BootFlagBridge(script: script, mode: .live, probe: FixedBootTargets(systems: installed), run: runner.run)
        #expect(throws: BridgeError.pendingSystemNotDetected(.android)) {
            try bridge.confirmAndRestart(.init(system: .macOS, mode: .persistent), confirmed: true)
        }
        #expect(runner.commands.map(\.arguments) == [[script.path, "show"]])
    }
}

@Test func persistentRestartPreservesAnInstalledPendingBoot() throws {
    let written = "flag 0xe5: default Android, next boot once: Android"
    let runner = ScriptedRunner(.success(.init(status: 0, output: successOutput)),
                                .success(.init(status: 0, output: written)),
                                .success(.init(status: 0, output: "")))
    let bridge = BootFlagBridge(script: script, mode: .live, probe: FixedBootTargets(systems: [.macOS, .android]), run: runner.run)
    let request = BootRequest(system: .android, mode: .persistent)
    guard case .restartRequested(let status) = try bridge.confirmAndRestart(request, confirmed: true) else {
        Issue.record("Expected restart after verified persistent update")
        return
    }
    #expect(status.defaultSystem == .android && status.nextOnce == .android)
    #expect(runner.commands.map(\.arguments) == [[script.path, "show"], [script.path, "default-android"], ["-r", "now"]])
}

@Test func restartFailureReportsTheVerifiedWrite() throws {
    let runner = ScriptedRunner(.success(.init(status: 0, output: successOutput)),
                                .success(.init(status: 1, output: "restart rejected\n")))
    let bridge = BootFlagBridge(script: script, mode: .live, probe: FixedBootTargets(systems: [.macOS, .android, .ubuntu]), run: runner.run)
    do {
        _ = try bridge.confirmAndRestart(androidOnce, confirmed: true)
        Issue.record("Restart should have failed")
    } catch BridgeError.restartFailed(let written, let detail) {
        #expect(written.nextOnce == .android)
        #expect(detail == "restart rejected")
    }
    #expect(runner.commands.count == 2)
}

@Test func liveMissingTargetIsRejectedBeforeAnyBackendCall() throws {
    let runner = ScriptedRunner()
    let bridge = BootFlagBridge(script: script, mode: .live, probe: FixedBootTargets(systems: [.macOS]),
                                run: runner.run)
    #expect(try bridge.availableSystems() == [.macOS])
    #expect(throws: BridgeError.systemNotDetected(.android)) {
        try bridge.confirmAndRestart(androidOnce, confirmed: true)
    }
    #expect(runner.commands.isEmpty)
}
