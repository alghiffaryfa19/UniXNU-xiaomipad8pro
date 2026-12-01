// SPDX-License-Identifier: GPL-2.0-or-later
import CoreGraphics
import Foundation
import ImageIO
import Vision

func fail(_ reason: String) -> Never {
    FileHandle.standardError.write(Data((reason + "\n").utf8))
    exit(1)
}

guard CommandLine.arguments.count == 2 else {
    fail("Usage: swift verify-preview.swift PREVIEW.png")
}
let url = URL(fileURLWithPath: CommandLine.arguments[1])
guard let source = CGImageSourceCreateWithURL(url as CFURL, nil),
      CGImageSourceGetType(source) as String? == "public.png",
      let image = CGImageSourceCreateImageAtIndex(source, 0, nil),
      image.width == 1360, image.height.isMultiple(of: 2), image.height >= 900 else {
    fail("Expected a 2× Startup Disk PNG.")
}
let width = image.width
let height = image.height
let space = CGColorSpace(name: CGColorSpace.sRGB)!
let format = CGImageAlphaInfo.premultipliedLast.rawValue | CGBitmapInfo.byteOrder32Big.rawValue
guard let buffer = CGContext(data: nil, width: width, height: height, bitsPerComponent: 8,
                             bytesPerRow: width * 4, space: space, bitmapInfo: format),
      let data = buffer.data else {
    fail("Could not decode preview pixels.")
}
buffer.draw(image, in: CGRect(x: 0, y: 0, width: width, height: height))
let rgba = data.assumingMemoryBound(to: UInt8.self)
var yellow = 0
var nonOpaque = 0
for offset in stride(from: 0, to: width * height * 4, by: 4) {
    let (r, g, b, a) = (rgba[offset], rgba[offset + 1], rgba[offset + 2], rgba[offset + 3])
    if r == 255 && ((g == 214 && b == 10) || (g == 204 && b == 0)) { yellow += 1 }
    if a != 255 { nonOpaque += 1 }
}
guard yellow == 0 else { fail("Found \(yellow) yellow placeholder pixels.") }
guard nonOpaque == 0 else { fail("Startup Disk surface is missing.") }

typealias RGB = (r: Int, g: Int, b: Int)
func count(_ columns: Range<Int>, _ rows: Range<Int>, matching: (RGB) -> Bool) -> Int {
    var count = 0
    for y in rows {
        for x in columns {
            let offset = (y * width + x) * 4
            if matching((Int(rgba[offset]), Int(rgba[offset + 1]), Int(rgba[offset + 2]))) {
                count += 1
            }
        }
    }
    return count
}

let iconRows = 270..<434
let macOS = count(178..<338, iconRows) { $0.b > $0.r + 30 && $0.b > $0.g + 15 }
let hyperOS = count(600..<760, iconRows) { $0.g > $0.r + 20 && $0.g > $0.b + 10 }
let ubuntu = count(1022..<1182, iconRows) { $0.r > 90 && $0.r > $0.g + 25 && $0.g > $0.b + 15 }
guard min(macOS, hyperOS, ubuntu) > 1_000 else { fail("One or more volume icons are missing.") }
let restart = count(1105..<1295, (height - 126)..<(height - 63)) { $0.r < 25 && $0.g > 80 && $0.b > 220 }
guard restart > 1_000 else { fail("Restart button is missing.") }

let labels = VNRecognizeTextRequest()
labels.recognitionLanguages = ["en-US"]
labels.usesLanguageCorrection = false
do {
    // Host verification also runs where the Neural Engine is unavailable.
    for (stage, devices) in try labels.supportedComputeStageDevices {
        let cpu = devices.first { device in
            if case .cpu = device { return true }
            return false
        }
        if let cpu { labels.setComputeDevice(cpu, for: stage) }
    }
    try VNImageRequestHandler(cgImage: image).perform([labels])
} catch {
    fail("Could not read volume labels: \(error)")
}
let names = ["macOS", "HyperOS", "Ubuntu"]
for (index, name) in names.enumerated() {
    let found = (labels.results ?? []).contains { observation in
        let column = observation.boundingBox.midX * 3
        let row = (1 - observation.boundingBox.midY) * Double(height)
        return column >= Double(index) && column < Double(index + 1) && (445..<505).contains(row) &&
            observation.topCandidates(1).contains { $0.string.localizedCaseInsensitiveContains(name) }
    }
    guard found else { fail("Missing \(name) label in volume \(index + 1).") }
}
print("PASS: \(url.lastPathComponent) (\(width)×\(height), macOS, HyperOS, Ubuntu, zero yellow placeholder pixels)")
