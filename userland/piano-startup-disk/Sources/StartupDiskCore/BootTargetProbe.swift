// SPDX-License-Identifier: GPL-2.0-or-later
import Darwin
import Foundation

public protocol BootTargetProbing: Sendable {
    func availableSystems() throws -> Set<StartupSystem>
}

public struct InstalledBootTargetProbe: BootTargetProbing {
    typealias NativeESPReader = @Sendable (_ path: String?) throws -> Data?

    private let run: BootFlagBridge.Runner
    private let nativeESP: NativeESPReader

    public init() {
        self.init(run: BootFlagBridge.runProcess, nativeESP: Self.readNativeESP)
    }

    init(run: @escaping BootFlagBridge.Runner, nativeESP: @escaping NativeESPReader) {
        self.run = run
        self.nativeESP = nativeESP
    }

    public func availableSystems() throws -> Set<StartupSystem> {
        if let config = try nativeESP(nil) {
            return try Self.probeFiles(config: config) { path in
                let reply = try nativeESP(path)
                if reply == Data([1]) { return true }
                if reply == Data([0]) { return false }
                throw BridgeError.diskProbeFailed("Invalid native ESP reply for \(path)")
            }
        }

        let listing = try diskutil(["list", "-plist", "internal", "physical"])
        guard let disks = plist(listing.output)?["AllDisksAndPartitions"] as? [[String: Any]], listing.status == 0 else {
            throw BridgeError.diskProbeFailed(listing.output)
        }

        var systems: Set<StartupSystem> = []
        for disk in disks where disk["Content"] as? String == "GUID_partition_scheme" {
            for partition in disk["Partitions"] as? [[String: Any]] ?? [] {
                guard let content = partition["Content"] as? String,
                      content == "EFI" || content.uppercased() == "C12A7328-F81F-11D2-BA4B-00A0C93EC93B",
                      let id = partition["DeviceIdentifier"] as? String,
                      id.wholeMatch(of: /disk[0-9]+s[0-9]+/) != nil else { continue }
                systems.formUnion(try probeESP(id))
            }
        }
        return systems
    }

    private static func readNativeESP(_ path: String?) throws -> Data? {
        var buffer = Data(count: path == nil ? StartupMenuConfig.byteLimit : 1)
        var size = buffer.count
        let result = buffer.withUnsafeMutableBytes { (bytes: UnsafeMutableRawBufferPointer) in
            if let path {
                return path.withCString { input in
                    sysctlbyname("machdep.piano_startup_esp", bytes.baseAddress, &size,
                                 UnsafeMutableRawPointer(mutating: input), path.utf8.count + 1)
                }
            }
            return sysctlbyname("machdep.piano_startup_esp", bytes.baseAddress, &size, nil, 0)
        }
        if result == 0, size <= buffer.count { return buffer.prefix(size) }
        if result == 0 { throw BridgeError.diskProbeFailed("Invalid native ESP reply size") }
        let error = errno
        if error == ENOENT { return nil }
        throw BridgeError.diskProbeFailed(String(cString: strerror(error)))
    }

    private func diskutil(_ arguments: [String]) throws -> CommandResult {
        try run(BridgeCommand(executable: "/usr/sbin/diskutil", arguments: arguments,
                              environment: BootFlagBridge.environment))
    }

    private func plist(_ output: String) -> [String: Any]? {
        (try? PropertyListSerialization.propertyList(from: Data(output.utf8), options: [], format: nil))
            as? [String: Any]
    }

    private func probeESP(_ id: String) throws -> Set<StartupSystem> {
        let info = try diskutil(["info", "-plist", id])
        guard info.status == 0, let partition = plist(info.output) else {
            throw BridgeError.diskProbeFailed("Could not read EFI partition \(id): \(info.output)")
        }
        if let value = partition["MountPoint"] {
            guard let mountPoint = value as? String else {
                throw BridgeError.diskProbeFailed("Invalid EFI mount point for \(id)")
            }
            if !mountPoint.isEmpty {
                guard mountPoint.hasPrefix("/"), mountPoint != "/", !mountPoint.utf8.contains(0) else {
                    throw BridgeError.diskProbeFailed("Invalid EFI mount point for \(id)")
                }
                return Self.probeFiles(at: URL(fileURLWithPath: mountPoint, isDirectory: true))
            }
        }

        let mount = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString, isDirectory: true)
        try FileManager.default.createDirectory(at: mount, withIntermediateDirectories: false,
                                                attributes: [.posixPermissions: 0o700])
        // rmdir only removes an empty directory, including if unmount fails.
        defer { _ = rmdir(mount.path) }
        let result = try diskutil(["mount", "readOnly", "-mountPoint", mount.path, id])
        guard result.status == 0 else { throw BridgeError.diskProbeFailed(result.output) }
        let systems = Self.probeFiles(at: mount)
        let unmount = try diskutil(["unmount", mount.path])
        guard unmount.status == 0 else { throw BridgeError.diskProbeFailed(unmount.output) }
        return systems
    }

    private static func probeFiles(at esp: URL) -> Set<StartupSystem> {
        let root = esp.resolvingSymlinksInPath()
        func file(_ path: String) -> URL? {
            let url = root.appendingPathComponent(path).resolvingSymlinksInPath()
            guard url.path.hasPrefix(root.path + "/"), hasFile(url) else { return nil }
            return url
        }
        var config: Data?
        if let url = file("EFI/UniXNU/unixnu.toml"), let handle = try? FileHandle(forReadingFrom: url) {
            defer { try? handle.close() }
            config = try? handle.read(upToCount: StartupMenuConfig.byteLimit + 1)
        }
        return probeFiles(config: config) { file($0) != nil }
    }

    private static func probeFiles(config: Data?, hasFile: (String) throws -> Bool) rethrows -> Set<StartupSystem> {
        var systems: Set<StartupSystem> = []
        if let config, let entries = StartupMenuConfig.entries(config) {
            for entry in entries where entry.enabled {
                if entry.type == "action" && entry.action == "android" {
                    systems.insert(.android)
                } else if let path = entry.path, let payload = payloadPath(path) {
                    if entry.type == "xnu", entry.id == "macos" || entry.id.hasPrefix("macos-"),
                       let name = payload.split(separator: "/").last, name.utf8.count <= 251,
                       try hasFile(payload), try hasFile(payload + ".adt") {
                        systems.insert(.macOS)
                    } else if entry.id == "ubuntu", entry.type == "efi" || entry.type == "linux", try hasFile(payload) {
                        systems.insert(.ubuntu)
                    }
                }
            }
        }
        if !systems.contains(.ubuntu),
           try ["grubaa64.efi", "shimaa64.efi"].contains(where: { try hasFile("EFI/ubuntu/\($0)") }) {
            systems.insert(.ubuntu)
        }
        return systems
    }

    private static func hasFile(_ url: URL) -> Bool {
        guard let info = try? url.resourceValues(forKeys: [.isRegularFileKey, .fileSizeKey]) else { return false }
        return info.isRegularFile == true && (info.fileSize ?? 0) > 0
    }

    private static func payloadPath(_ path: String) -> String? {
        let normalized = path.replacingOccurrences(of: "\\", with: "/")
        let parts = normalized.split(separator: "/").filter { $0 != "." }
        guard !parts.isEmpty, parts.allSatisfy({ $0 != ".." && $0.utf8.count <= 255 }), !normalized.hasPrefix("fv:"),
              normalized.utf8.count < 1000, normalized.utf8.allSatisfy({ $0 >= 32 && $0 < 127 }) else { return nil }
        let base = normalized.hasPrefix("/") ? "" : "EFI/UniXNU/"
        return base + parts.joined(separator: "/")
    }
}

struct PreviewBootTargetProbe: BootTargetProbing {
    func availableSystems() -> Set<StartupSystem> { Set(StartupSystem.allCases) }
}
