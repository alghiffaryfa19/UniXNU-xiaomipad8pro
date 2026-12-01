// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

// The UniXNU v1 menu uses strings, booleans, integers, arrays and tables.
// Parse the complete document before using any entry to probe an ESP path.
struct StartupMenuConfig {
    static let byteLimit = 65_536

    struct Entry {
        let id, type: String
        let path, action: String?
        let enabled: Bool
    }

    static func entries(_ data: Data) -> [Entry]? {
        guard data.count <= byteLimit, let source = String(data: data, encoding: .utf8) else { return nil }
        var parser = Parser(bytes: Array(source.utf8))
        return try? parser.parse()
    }

    private enum Value {
        case string(String), integer(Int64), boolean(Bool), other
        case table(Table), tableArray([Table])
    }

    private final class Table {
        let defined: Bool
        var members: [String: Value] = [:]

        init(defined: Bool = false) { self.defined = defined }
    }

    private enum Invalid: Error { case syntax }

    private struct Parser {
        let bytes: [UInt8]
        var at = 0
        var next: UInt8? { at < bytes.count ? bytes[at] : nil }

        mutating func take(_ byte: UInt8) -> Bool {
            guard next == byte else { return false }
            at += 1
            return true
        }

        mutating func whitespace(multiline: Bool = false) throws {
            while let byte = next {
                if byte == 32 || byte == 9 { at += 1 }
                else if multiline && byte == 35 { try comment() }
                else if multiline && take(10) { continue }
                else if multiline && take(13) {
                    guard take(10) else { throw Invalid.syntax }
                } else { break }
            }
        }

        mutating func comment() throws {
            guard take(35) else { return }
            while let byte = next, byte != 10, byte != 13 {
                guard byte == 9 || byte >= 32 && byte != 127 else { throw Invalid.syntax }
                at += 1
            }
        }

        mutating func string() throws -> String {
            let quote = bytes[at]
            at += 1
            var result: [UInt8] = []
            while let byte = next {
                at += 1
                if byte == quote { return String(decoding: result, as: UTF8.self) }
                guard byte == 9 || byte >= 32 && byte != 127 else { throw Invalid.syntax }
                if byte != 92 || quote == 39 { result.append(byte); continue }
                guard let escape = next else { throw Invalid.syntax }
                at += 1
                switch escape {
                case 34, 92: result.append(escape)
                case 110: result.append(10)
                case 114: result.append(13)
                case 116: result.append(9)
                case 117, 85:
                    let digits = escape == 117 ? 4 : 8
                    guard digits <= bytes.count - at,
                          let code = UInt32(String(decoding: bytes[at..<(at + digits)], as: UTF8.self), radix: 16),
                          let scalar = Unicode.Scalar(code), code != 0,
                          bytes[at..<(at + digits)].allSatisfy(Self.isHex) else { throw Invalid.syntax }
                    at += digits
                    // The firmware menu parser maps non-ASCII Unicode escapes to '?'.
                    result.append(code < 128 ? UInt8(scalar.value) : 63)
                default: throw Invalid.syntax
                }
            }
            throw Invalid.syntax
        }

        static func isHex(_ c: UInt8) -> Bool {
            (48...57).contains(c) || (65...70).contains(c) || (97...102).contains(c)
        }

        static func isBare(_ c: UInt8) -> Bool {
            isHex(c) || (71...90).contains(c) || (103...122).contains(c) || c == 95 || c == 45
        }

        mutating func keyPath() throws -> [String] {
            var path: [String] = []
            repeat {
                try whitespace()
                if next == 34 || next == 39 {
                    path.append(try string())
                } else {
                    let start = at
                    while let byte = next, Self.isBare(byte) { at += 1 }
                    guard at > start else { throw Invalid.syntax }
                    path.append(String(decoding: bytes[start..<at], as: UTF8.self))
                }
                guard path.count <= 16 else { throw Invalid.syntax }
                try whitespace()
            } while take(46)
            return path
        }

        mutating func value(depth: Int) throws -> Value {
            guard depth < 16 else { throw Invalid.syntax }
            try whitespace()
            if next == 34 || next == 39 { return .string(try string()) }
            if take(91) {
                try whitespace(multiline: true)
                while !take(93) {
                    _ = try value(depth: depth + 1)
                    try whitespace(multiline: true)
                    if take(93) { break }
                    guard take(44) else { throw Invalid.syntax }
                    try whitespace(multiline: true)
                }
                return .other
            }
            if take(123) {
                let inline = Table(defined: true)
                try whitespace()
                if !take(125) {
                    repeat {
                        try assignment(inline, depth: depth + 1)
                        try whitespace()
                    } while take(44)
                    guard take(125) else { throw Invalid.syntax }
                }
                return .other
            }

            let start = at
            if !take(43) { _ = take(45) }
            while let byte = next, Self.isBare(byte) { at += 1 }
            let token = String(decoding: bytes[start..<at], as: UTF8.self)
            if token == "true" || token == "false" { return .boolean(token == "true") }
            guard let number = Self.integer(token) else { throw Invalid.syntax }
            return .integer(number)
        }

        static func integer(_ token: String) -> Int64? {
            let signed = token.first == "-" || token.first == "+"
            var digits = signed ? token.dropFirst() : token[...]
            var radix = 10
            if !signed {
                for (prefix, base) in [("0x", 16), ("0o", 8), ("0b", 2)] where digits.hasPrefix(prefix) {
                    digits = digits.dropFirst(2)
                    radix = base
                    break
                }
            }
            let parts = digits.split(separator: "_", omittingEmptySubsequences: false)
            guard !digits.isEmpty, parts.allSatisfy({ !$0.isEmpty && $0.utf8.allSatisfy(isHex) }),
                  radix != 10 || digits.first != "0" || digits.count == 1 else { return nil }
            return Int64((token.first == "-" ? "-" : "") + parts.joined(), radix: radix)
        }

        func parent(of path: [String], from root: Table, defining: Bool = false) throws -> Table {
            var table = root
            for key in path.dropLast() {
                switch table.members[key] {
                case .table(let child):
                    table = child
                case .tableArray(let entries):
                    guard let last = entries.last else { throw Invalid.syntax }
                    table = last
                case nil:
                    let child = Table(defined: defining)
                    table.members[key] = .table(child)
                    table = child
                default: throw Invalid.syntax
                }
            }
            return table
        }

        mutating func assignment(_ table: Table, depth: Int) throws {
            let path = try keyPath()
            let owner = try parent(of: path, from: table, defining: true)
            let key = path[path.count - 1]
            guard owner.members[key] == nil, take(61) else { throw Invalid.syntax }
            owner.members[key] = try value(depth: depth)
        }

        mutating func header(_ root: Table) throws -> Table {
            let array = take(91)
            let path = try keyPath()
            guard take(93), !array || take(93) else { throw Invalid.syntax }
            let owner = try parent(of: path, from: root)
            let key = path[path.count - 1]
            let table = Table(defined: true)
            switch (array, owner.members[key]) {
            case (true, nil): owner.members[key] = .tableArray([table])
            case (true, .tableArray(var tables)):
                // Remove the old value before appending so each entry does not copy the array.
                owner.members[key] = nil
                tables.append(table)
                owner.members[key] = .tableArray(tables)
            case (false, nil): owner.members[key] = .table(table)
            case (false, .table(let implicit)) where !implicit.defined:
                table.members = implicit.members
                owner.members[key] = .table(table)
            default: throw Invalid.syntax
            }
            return table
        }

        mutating func parse() throws -> [Entry] {
            if bytes.starts(with: [0xef, 0xbb, 0xbf]) { at = 3 }
            let root = Table(defined: true)
            var current = root
            try whitespace(multiline: true)
            while next != nil {
                if take(91) { current = try header(root) }
                else { try assignment(current, depth: 0) }
                try whitespace()
                try comment()
                if take(13) {
                    guard take(10) else { throw Invalid.syntax }
                } else if next != nil && !take(10) {
                    throw Invalid.syntax
                }
                try whitespace(multiline: true)
            }

            guard case .integer(1) = root.members["version"] else { throw Invalid.syntax }
            guard let value = root.members["entry"] else { return [] }
            guard case .tableArray(let entries) = value else { throw Invalid.syntax }
            return try entries.map { table in
                func field(_ key: String) throws -> String? {
                    guard let value = table.members[key] else { return nil }
                    guard case .string(let text) = value else { throw Invalid.syntax }
                    return text
                }
                let enabled: Bool
                if let value = table.members["enabled"] {
                    guard case .boolean(let flag) = value else { throw Invalid.syntax }
                    enabled = flag
                } else { enabled = true }
                return try Entry(id: field("id") ?? "", type: field("type") ?? "efi", path: field("path"),
                                 action: field("action"), enabled: enabled)
            }
        }
    }
}
