// SPDX-License-Identifier: BSD-2-Clause-Patent
// Engine bridge (SPEC §4 "Library"): categories / brands / models / search. The loaded
// irlib image is read-only after pr_open, so these reads stay on the main thread while
// sends run on the serial send queue. Brand order is the converter's (zh brands first) —
// we trust the engine's order here and only filter.

import SwiftUI

struct CatID: Hashable { let cat: Int }
struct BrandID: Hashable { let cat: Int; let brand: Int }
struct ModelID: Hashable { let cat: Int; let brand: Int; let model: Int }

struct BrandRow: Identifiable, Hashable {
    let cat: Int
    let index: Int
    let zh: String
    let en: String
    let py: String
    var id: BrandID { BrandID(cat: cat, brand: index) }
    var title: String { zh.isEmpty ? en : zh }
}

final class EngineLibrary: ObservableObject {
    @Published var opened = false
    @Published var openError = ""

    /// pr_open(Bundle.main resourcePath + "/irlib.bin"), called on appear, once.
    func openFromBundle() {
        guard !opened else { return }
        let path = (Bundle.main.resourcePath ?? "") + "/irlib.bin"
        path.withCString { cPath in
            var err = [CChar](repeating: 0, count: 256)
            let rc = pr_open(cPath, &err, 256)
            if rc == 0 {
                opened = true
            } else {
                openError = String(cString: err)
            }
        }
    }

    func categories() -> [(id: Int, name: String)] {
        guard opened else { return [] }
        var out: [(Int, String)] = []
        for i in 0..<Int(pr_category_count()) {
            out.append((Int(pr_category_id(Int32(i))), String(cString: pr_category_name(Int32(i)))))
        }
        return out
    }

    func categoryName(_ cat: Int) -> String {
        categories().first { $0.id == cat }?.name ?? ""
    }

    func brands(_ cat: Int) -> [BrandRow] {
        guard opened else { return [] }
        var out: [BrandRow] = []
        for i in 0..<Int(pr_brand_count(Int32(cat))) {
            out.append(BrandRow(
                cat: cat, index: i,
                zh: String(cString: pr_brand_name(Int32(cat), Int32(i))),
                en: String(cString: pr_brand_en(Int32(cat), Int32(i))),
                py: String(cString: pr_brand_py(Int32(cat), Int32(i)))))
        }
        return out
    }

    func brandTitle(_ id: BrandID) -> String {
        brands(id.cat).first { $0.index == id.brand }?.title ?? ""
    }

    // Search: zh substring, en substring case-insensitive, pinyin prefix or substring
    // (lowercase). Case-insensitive matching is not needed for zh.
    func matches(_ row: BrandRow, _ query: String) -> Bool {
        if query.isEmpty { return true }
        if row.zh.contains(query) { return true }
        let q = query.lowercased()
        if !row.en.isEmpty && row.en.lowercased().contains(q) { return true }
        if !row.py.isEmpty && (row.py.hasPrefix(q) || row.py.contains(q)) { return true }
        return false
    }

    func filterBrands(_ cat: Int, _ query: String) -> [BrandRow] {
        brands(cat).filter { matches($0, query) }
    }

    func modelCount(_ cat: Int, _ b: Int) -> Int {
        Int(pr_model_count(Int32(cat), Int32(b)))
    }

    func modelName(_ id: ModelID) -> String {
        String(cString: pr_model_name(Int32(id.cat), Int32(id.brand), Int32(id.model)))
    }

    func modelKind(_ id: ModelID) -> Int {
        Int(pr_model_kind(Int32(id.cat), Int32(id.brand), Int32(id.model)))
    }

    func modelFlags(_ id: ModelID) -> Int {
        Int(pr_model_flags(Int32(id.cat), Int32(id.brand), Int32(id.model)))
    }

    // Category key set: (zh label, engine key index) in engine order.
    func keyLabels(_ cat: Int) -> [(String, Int)] {
        var out: [(String, Int)] = []
        for k in 0..<Int(pr_key_count(Int32(cat))) {
            out.append((String(cString: pr_key_name(Int32(cat), Int32(k))), k))
        }
        return out
    }
}
