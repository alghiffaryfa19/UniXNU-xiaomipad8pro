// SPDX-License-Identifier: BSD-2-Clause-Patent
// 我的遥控器 (SPEC §4 "Favourites"): persisted in UserDefaults as a JSON array of
// {cat, brandName}. NAMES are stored, not indexes — brand rows are re-resolved by name
// against the opened library so a rebuilt irlib never pins a stale index.

import Foundation

struct FavBrand: Codable, Hashable {
    var cat: Int
    var brandName: String
}

final class Favourites: ObservableObject {
    @Published var items: [FavBrand] = []
    private let defaultsKey = "PianoRemoteFavourites"

    init() { load() }

    private func load() {
        guard let data = UserDefaults.standard.data(forKey: defaultsKey),
              let list = try? JSONDecoder().decode([FavBrand].self, from: data) else { return }
        items = list
    }

    private func save() {
        if let data = try? JSONEncoder().encode(items) {
            UserDefaults.standard.set(data, forKey: defaultsKey)
        }
    }

    func contains(_ cat: Int, _ name: String) -> Bool {
        items.contains { $0.cat == cat && $0.brandName == name }
    }

    func toggle(_ cat: Int, _ name: String) {
        if contains(cat, name) {
            items.removeAll { $0.cat == cat && $0.brandName == name }
        } else {
            items.append(FavBrand(cat: cat, brandName: name))
        }
        save()
    }

    /// Re-resolve stored names to brand rows against the opened library.
    func resolvedRows(_ lib: EngineLibrary) -> [BrandRow] {
        var out: [BrandRow] = []
        for f in items {
            if let row = lib.brands(f.cat).first(where: { $0.title == f.brandName }) {
                out.append(row)
            }
        }
        return out
    }
}
