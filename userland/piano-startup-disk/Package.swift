// swift-tools-version: 6.0
// SPDX-License-Identifier: GPL-2.0-or-later
import PackageDescription

let package = Package(
    name: "PianoStartupDisk",
    platforms: [.macOS(.v14)],
    products: [.executable(name: "PianoStartupDisk", targets: ["PianoStartupDisk"])],
    targets: [
        .target(name: "StartupDiskCore"),
        .executableTarget(name: "PianoStartupDisk", dependencies: ["StartupDiskCore"],
                          resources: [.process("Resources")]),
        .testTarget(name: "StartupDiskCoreTests", dependencies: ["StartupDiskCore"])
    ]
)
