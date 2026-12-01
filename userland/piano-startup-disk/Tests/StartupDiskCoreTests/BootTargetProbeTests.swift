// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
@testable import StartupDiskCore
import Testing

private func plist(_ entries: [String: Any]) throws -> CommandResult {
    let data = try PropertyListSerialization.data(fromPropertyList: entries, format: .xml, options: 0)
    return CommandResult(status: 0, output: String(decoding: data, as: UTF8.self))
}

private func listESP() throws -> CommandResult {
    try plist(["AllDisksAndPartitions": [
        ["Content": "GUID_partition_scheme", "Partitions": [
            ["Content": "EFI", "DeviceIdentifier": "disk2s37"],
            ["Content": "EFI", "DeviceIdentifier": "disk3;invalid"],
            ["Content": "Linux Filesystem", "DeviceIdentifier": "disk2s35"]
        ]],
        ["Content": "FDisk_partition_scheme", "Partitions": [
            ["Content": "EFI", "DeviceIdentifier": "disk45s2"]
        ]]
    ]])
}

private func write(_ text: String, _ relativePath: String, to esp: URL) throws {
    let url = esp.appendingPathComponent(relativePath)
    try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
    try text.write(to: url, atomically: true, encoding: .utf8)
}

@Test(arguments: 0..<8)
func discoversEverySubsetFromGPTAndESP(mask: Int) throws {
    let esp = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try FileManager.default.createDirectory(at: esp, withIntermediateDirectories: false)
    defer { try? FileManager.default.removeItem(at: esp) }
    let android = mask & 2 != 0 ? "true" : "false"
    try write(#"""
        version = 1
        [[entry]] # installed kernel
        id = "macos-27.3"
        type = "xnu"
        "path" = ".\\Payloads\\macos#1.kc" # relative to EFI/UniXNU
        [[entry.kext]]
        enabled = false
        [[entry]]
        type = 'action'
        action = 'android'
        enabled = \#(android)
        [[entry]]
        id = "ubuntu"
        path = '/EFI/BOOT/ubuntu-arm64.efi'
        """#, "EFI/UniXNU/unixnu.toml", to: esp)
    try write("kernel", "EFI/UniXNU/Payloads/macos#1.kc", to: esp)
    // A generic removable-media loader is shared by other systems.
    try write("generic", "EFI/BOOT/BOOTAA64.EFI", to: esp)
    // An empty loader stub does not establish an Ubuntu installation.
    try write("", "EFI/ubuntu/shimaa64.efi", to: esp)
    var expected: Set<StartupSystem> = []
    if mask & 1 != 0 {
        try write("ADT", "EFI/UniXNU/Payloads/macos#1.kc.adt", to: esp)
        expected.insert(.macOS)
    }
    if mask & 2 != 0 { expected.insert(.android) }
    if mask & 4 != 0 {
        try write("loader", "EFI/BOOT/ubuntu-arm64.efi", to: esp)
        expected.insert(.ubuntu)
    }
    let probe = InstalledBootTargetProbe(run: { command in
        #expect(command.executable == "/usr/sbin/diskutil")
        switch command.arguments {
        case ["list", "-plist", "internal", "physical"]:
            return try listESP()
        case ["info", "-plist", "disk2s37"]:
            return try plist(["MountPoint": esp.path])
        default:
            Issue.record("Unexpected disk command: \(command.arguments)")
            return CommandResult(status: 1, output: "")
        }
    }, nativeESP: { _ in nil })
    #expect(try probe.availableSystems() == expected)
}

@Test func mountsUnmountedESPReadOnlyAndFindsStandaloneUbuntu() throws {
    let probe = InstalledBootTargetProbe(run: { command in
        let arguments = command.arguments
        if arguments == ["list", "-plist", "internal", "physical"] { return try listESP() }
        if arguments == ["info", "-plist", "disk2s37"] { return try plist([:]) }
        if arguments.count == 5, Array(arguments.prefix(3)) == ["mount", "readOnly", "-mountPoint"],
           arguments[4] == "disk2s37" {
            let mount = URL(fileURLWithPath: arguments[3])
            try write("GRUB", "EFI/ubuntu/grubaa64.efi", to: mount)
            return CommandResult(status: 0, output: "")
        }
        if arguments.count == 2 && arguments[0] == "unmount" {
            let mount = URL(fileURLWithPath: arguments[1])
            let efi = mount.appendingPathComponent("EFI")
            #expect(FileManager.default.fileExists(atPath: efi.path))
            try FileManager.default.removeItem(at: efi)
            return CommandResult(status: 0, output: "")
        }
        Issue.record("Unexpected disk command: \(arguments)")
        return CommandResult(status: 1, output: "")
    }, nativeESP: { _ in nil })
    #expect(try probe.availableSystems() == [.ubuntu])
}

@Test func reportsDiskInventoryFailure() {
    let probe = InstalledBootTargetProbe(run: { _ in CommandResult(status: 1, output: "disk inventory failed") },
                                         nativeESP: { _ in nil })
    #expect(throws: BridgeError.diskProbeFailed("disk inventory failed")) { try probe.availableSystems() }
}

@Test func rejectsInvalidMountedESPInfo() throws {
    for mountPoint in ["/", "relative/path"] {
        let probe = InstalledBootTargetProbe(run: { command in
            switch command.arguments {
            case ["list", "-plist", "internal", "physical"]: return try listESP()
            case ["info", "-plist", "disk2s37"]: return try plist(["MountPoint": mountPoint])
            default:
                Issue.record("Unexpected disk command: \(command.arguments)")
                return CommandResult(status: 1, output: "")
            }
        }, nativeESP: { _ in nil })
        #expect(throws: BridgeError.diskProbeFailed("Invalid EFI mount point for disk2s37")) {
            try probe.availableSystems()
        }
    }
}

@Test func usesNativeUFSWhenTheTabletESPIsHiddenFromDiskArbitration() throws {
    let config = """
        version = 1
        [[entry]]
        type = "xnu"
        id = "macos"
        path = "Payloads/kernel"
        [[entry]]
        type = "action"
        action = "android"
        """
    let probe = InstalledBootTargetProbe(run: { command in
        Issue.record("Native ESP should be used before \(command.arguments)")
        return CommandResult(status: 1, output: "")
    }, nativeESP: { path in
        switch path {
        case nil:
            return Data(config.utf8)
        case "EFI/UniXNU/Payloads/kernel", "EFI/UniXNU/Payloads/kernel.adt", "EFI/ubuntu/grubaa64.efi":
            return Data([1])
        default:
            return Data([0])
        }
    })
    #expect(try probe.availableSystems() == [.macOS, .android, .ubuntu])
}

@Test func acceptsCompleteUniXNUMenuGrammar() throws {
    let config = #"""
    version = 1
    [boot]
    timeout = +3
    values = [ 0x1000, 0b11,
               # a comment in a multiline array
               { flag = true, key = [1_000, "a#b"] }, ]
    [["entry"]]
    "id" = "macos"
    type = 'xnu'
    path = "Payloads\\ker\u006Eel"
    [entry.chosen]
    bootargs = "args"
    [[entry.variable]]
    value = "test"
    [[entry]]
    type = 'action'
    action = 'android'
    enabled = false
    """#
    let bytes = Data([0xef, 0xbb, 0xbf] + Array(config.replacingOccurrences(of: "\n", with: "\r\n").utf8))
    let entries = try #require(StartupMenuConfig.entries(bytes))
    #expect(entries.count == 2)
    #expect(entries.first?.id == "macos")
    #expect(entries.first?.path == "Payloads\\kernel")
    #expect(entries.last?.enabled == false)
}

@Test func malformedMenusNeverDiscoverConfigTargets() throws {
    let probeable = """
    version = 1
    [[entry]]
    id = "macos"
    type = "xnu"
    path = "Payloads/kernel"
    """
    let invalid = [
        probeable + "\nenabled = false\nenabled = true",
        probeable + "\n" + #""enabled" = "true""#,
        probeable + "\n[[entry]\ntype = 'action'\naction = 'android'",
        probeable + "\n[boot]\nvalues = [1 2]",
        probeable + "\n[boot]\na = { x = 1, x = 2 }",
        probeable + "\n[boot]\nextra.value = true\n[boot.extra]",
        probeable + "\n[boot]\n[boot]",
        probeable + "\n#\u{0000} trailing bytes",
        probeable + "\n" + #"default = "\u0000""#,
        probeable + "\nvalues = " + String(repeating: "[", count: 80) + "0" + String(repeating: "]", count: 80),
        probeable.replacingOccurrences(of: "version = 1", with: "version = 2\nversion = 1"),
        probeable.replacingOccurrences(of: "version = 1", with: #"version = "1""#),
        probeable.replacingOccurrences(of: "version = 1", with: "version = 01"),
        probeable + "\n#" + String(repeating: "x", count: StartupMenuConfig.byteLimit)
    ].map { Data($0.utf8) } + [Data(probeable.utf8) + Data([0xff, 0xfe])]
    for data in invalid {
        #expect(StartupMenuConfig.entries(data) == nil)
        let probe = InstalledBootTargetProbe(run: { _ in
            Issue.record("A native ESP reply must not fall through to diskutil")
            return CommandResult(status: 1, output: "")
        }, nativeESP: { path in
            guard let path else { return data }
            #expect(path == "EFI/ubuntu/grubaa64.efi" || path == "EFI/ubuntu/shimaa64.efi")
            return Data([0])
        })
        #expect(try probe.availableSystems().isEmpty)
    }
}

@Test func rejectsMalformedNativePresenceReplies() throws {
    let path = "EFI/ubuntu/grubaa64.efi"
    for reply in [nil, Data(), Data([2]), Data([1, 0])] {
        let probe = InstalledBootTargetProbe(run: { _ in
            Issue.record("Unexpected diskutil fallback")
            return CommandResult(status: 1, output: "")
        }, nativeESP: { $0 == nil ? Data() : reply })
        #expect(throws: BridgeError.diskProbeFailed("Invalid native ESP reply for \(path)")) {
            try probe.availableSystems()
        }
    }
}

@Test func rejectsUnconfinedPayloadPaths() throws {
    let paths = ["../payload", "/EFI/../../payload", "fv:internal", "Payloads/\u{0000}kernel"]
    for path in paths {
        let config = """
        version = 1
        [[entry]]
        id = "macos"
        type = "xnu"
        path = '\(path)'
        """
        let probe = InstalledBootTargetProbe(run: { _ in CommandResult(status: 1, output: "") }, nativeESP: { path in
            guard let path else { return Data(config.utf8) }
            #expect(path.hasPrefix("EFI/ubuntu/"))
            return Data([0])
        })
        #expect(try probe.availableSystems().isEmpty)
    }
}

@Test func fuzzesMalformedMenuBytes() {
    let prefix = Data("version = 1\n[[entry]]\ntype = 'action'\naction = 'android'\n".utf8)
    var state: UInt64 = 0x21bc
    func byte() -> UInt8 {
        state = state &* 6_364_136_223_846_793_005 &+ 1
        return UInt8(truncatingIfNeeded: state >> 32)
    }
    for n in 0..<4000 {
        let suffix = Data((0..<(n % 128)).map { _ in byte() })
        _ = StartupMenuConfig.entries(prefix + suffix)
        #expect(StartupMenuConfig.entries(prefix + Data([0]) + suffix) == nil)
    }
}
