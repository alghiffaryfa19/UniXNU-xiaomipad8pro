// SPDX-License-Identifier: BSD-2-Clause-Patent
// Navigation + remote layouts (SPEC §4 "RemoteViews"): the simple push flow (categories →
// brands → models → remote), the irext key layout built from pr_key_count/pr_key_name
// matched BY zh label string, the flipper command grid, and the "试下一个代码" bar.

import SwiftUI

// MARK: - Home (categories + 我的遥控器 on top)

struct HomeView: View {
    @EnvironmentObject var lib: EngineLibrary
    @EnvironmentObject var favs: Favourites
    @EnvironmentObject var sender: Sender

    var body: some View {
        List {
            Section("我的遥控器") {
                ForEach(favs.resolvedRows(lib)) { row in
                    NavigationLink(value: row.id) { Text(row.title) }
                }
            }
            Section("分类") {
                ForEach(lib.categories(), id: \.id) { c in
                    NavigationLink(value: CatID(cat: c.id)) {
                        LabeledContent(c.name, value: "\(lib.brands(c.id).count) 个品牌")
                    }
                }
            }
        }
        .safeAreaInset(edge: .top) { DriverBanner(sender: sender) }
        .navigationDestination(for: CatID.self) { BrandListView(cat: $0.cat) }
        .navigationDestination(for: BrandID.self) { BrandView(id: $0) }
        .navigationDestination(for: ModelID.self) { ModelView(id: $0) }
        .navigationTitle("Piano 遥控器")
        .toolbar {
            ToolbarItem(placement: .automatic) {
                NavigationLink("关于") { AboutView() }
            }
        }
        .onAppear {
            lib.openFromBundle()
            sender.openTx()
            sender.refreshDriver()
        }
        .sendAlert(sender)
        .alert("库加载失败", isPresented: Binding(
            get: { !lib.opened && !lib.openError.isEmpty },
            set: { if !$0 { lib.openError = "" } }
        )) {
            Text(lib.openError)
        }
    }
}

// MARK: - Brands of a category (search + star)

struct BrandListView: View {
    let cat: Int
    @EnvironmentObject var lib: EngineLibrary
    @EnvironmentObject var favs: Favourites

    @State private var query = ""

    var body: some View {
        List {
            ForEach(lib.filterBrands(cat, query)) { row in
                NavigationLink(value: row.id) {
                    HStack {
                        VStack(alignment: .leading) {
                            Text(row.title)
                            if !row.en.isEmpty && row.en != row.title {
                                Text(row.en).font(.caption).foregroundStyle(.secondary)
                            }
                        }
                        Spacer()
                        Button {
                            favs.toggle(row.cat, row.title)
                        } label: {
                            Image(systemName: favs.contains(row.cat, row.title) ? "star.fill" : "star")
                        }
                        .buttonStyle(.borderless)
                    }
                    .contentShape(Rectangle())
                }
            }
        }
        .searchable(text: $query, prompt: "搜索品牌")
        .navigationTitle(lib.categoryName(cat))
    }
}

// MARK: - Models of a brand + code stepper

struct BrandView: View {
    let id: BrandID
    @EnvironmentObject var lib: EngineLibrary
    @EnvironmentObject var sender: Sender

    var body: some View {
        List {
            ForEach(0..<lib.modelCount(id.cat, id.brand), id: \.self) { m in
                let mid = ModelID(cat: id.cat, brand: id.brand, model: m)
                NavigationLink(value: mid) {
                    VStack(alignment: .leading) {
                        Text(lib.modelName(mid))
                        Text(kindLabel(mid)).font(.caption).foregroundStyle(.secondary)
                    }
                }
            }
        }
        .safeAreaInset(edge: .top) { DriverBanner(sender: sender) }
        .safeAreaInset(edge: .bottom) { CodeStepperBar(id: id) }
        .navigationTitle(lib.brandTitle(id))
        .sendAlert(sender)
    }

    private func kindLabel(_ mid: ModelID) -> String {
        if lib.modelKind(mid) == 2 { return "flipper 代码库" }
        return (lib.modelFlags(mid) & 1) != 0 ? "irext（空调）" : "irext"
    }
}

/// Walks the brand's model index 0..count-1, sending the power key (label 电源) on each
/// press; shows 当前 N/M + the model name.
struct CodeStepperBar: View {
    let id: BrandID
    @EnvironmentObject var lib: EngineLibrary
    @EnvironmentObject var sender: Sender

    @State private var cur = 0

    var body: some View {
        let count = lib.modelCount(id.cat, id.brand)
        let mid = ModelID(cat: id.cat, brand: id.brand, model: min(cur, max(count - 1, 0)))
        VStack(spacing: 6) {
            Text("当前 \(cur + 1)/\(count) · \(lib.modelName(mid))")
                .font(.footnote)
                .foregroundStyle(.secondary)
            Button("试下一个代码") {
                tryPower()
                cur = count > 0 ? (cur + 1) % count : 0
            }
            .disabled(sender.busy || count == 0)
        }
        .padding()
        .background(.bar)
    }

    private func tryPower() {
        let mid = ModelID(cat: id.cat, brand: id.brand, model: cur)
        if lib.modelKind(mid) == 1 {
            if let key = lib.keyLabels(id.cat).first(where: { $0.0 == "电源" })?.1 {
                prSendIrxKey(cat: id.cat, b: id.brand, m: cur, key: key)
            }
        } else {
            // flipper model: send the command that reads as power, when the file has one
            let n = Int(pr_cmd_count(Int32(id.cat), Int32(id.brand), Int32(cur)))
            for c in 0..<n {
                let name = String(cString: pr_cmd_name(Int32(id.cat), Int32(id.brand), Int32(cur), Int32(c)))
                if name == "电源" || name.lowercased().contains("power") {
                    prSendCmd(cat: id.cat, b: id.brand, m: cur, cmd: c)
                    return
                }
            }
        }
    }
}

// MARK: - Model dispatch

struct ModelView: View {
    let id: ModelID
    @EnvironmentObject var lib: EngineLibrary

    var body: some View {
        Group {
            if id.cat == 1 && (lib.modelFlags(id) & 1) != 0 {
                AcView(id: id)
            } else if lib.modelKind(id) == 2 {
                FlipperGridView(id: id)
            } else {
                KeyPadView(id: id)
            }
        }
        .navigationTitle(lib.modelName(id))
    }
}

// MARK: - irext key layout

struct KeyPadView: View {
    let id: ModelID
    @EnvironmentObject var lib: EngineLibrary
    @EnvironmentObject var sender: Sender

    // The fixed layout's slots, matched BY zh label string; everything else goes to 更多.
    private static let fixedLabels: Set<String> = [
        "电源", "上", "下", "左", "右", "OK",
        "音量+", "音量-", "静音", "菜单", "返回", "主页", "信号源", "设置",
    ]

    private var keyIndex: [String: Int] {
        Dictionary(lib.keyLabels(id.cat), uniquingKeysWith: { _, new in new })
    }

    var body: some View {
        ScrollView {
            VStack(spacing: 14) {
                keyButton("电源", prominent: true)

                HStack(spacing: 10) {
                    keyButton("音量+")
                    keyButton("音量-")
                    keyButton("静音")
                }

                // d-pad: 上/下/左/右 + OK in a plus shape (missing labels simply drop out)
                LazyVGrid(columns: Array(repeating: GridItem(.flexible(), spacing: 8), count: 3), spacing: 8) {
                    ForEach(0..<9, id: \.self) { slot in
                        let label = Self.dpadSlots[slot]
                        if label.isEmpty {
                            Color.clear.frame(height: 40)
                        } else {
                            keyButton(label)
                        }
                    }
                }

                HStack(spacing: 10) {
                    keyButton("菜单")
                    keyButton("返回")
                    keyButton("主页")
                    keyButton("信号源")
                    keyButton("设置")
                }

                let extras = lib.keyLabels(id.cat).filter { !Self.fixedLabels.contains($0.0) }
                if !extras.isEmpty {
                    Text("更多")
                        .font(.headline)
                        .frame(maxWidth: .infinity, alignment: .leading)
                    LazyVGrid(columns: [GridItem(.adaptive(minimum: 72), spacing: 8)], spacing: 8) {
                        ForEach(extras, id: \.1) { label, key in
                            Button(label) {
                                prSendIrxKey(cat: id.cat, b: id.brand, m: id.model, key: key)
                            }
                            .buttonStyle(.bordered)
                        }
                    }
                }
            }
            .padding()
        }
        .disabled(sender.busy)
        .safeAreaInset(edge: .top) { DriverBanner(sender: sender) }
        .safeAreaInset(edge: .bottom) { SendToast(sender: sender) }
        .sendAlert(sender)
    }

    private static let dpadSlots = ["", "上", "", "左", "OK", "右", "", "下", ""]

    @ViewBuilder
    private func keyButton(_ label: String, prominent: Bool = false) -> some View {
        if let k = keyIndex[label] {
            if prominent {
                Button(label) {
                    prSendIrxKey(cat: id.cat, b: id.brand, m: id.model, key: k)
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.large)
                .frame(maxWidth: 220, minHeight: 56)
            } else {
                Button(label) {
                    prSendIrxKey(cat: id.cat, b: id.brand, m: id.model, key: k)
                }
                .buttonStyle(.bordered)
                .frame(maxWidth: .infinity, minHeight: 40)
            }
        }
    }
}

// MARK: - flipper command grid

struct FlipperGridView: View {
    let id: ModelID
    @EnvironmentObject var sender: Sender

    // Dry-run encodes decide which commands are sendable; proto-0 (未知协议) is disabled.
    @State private var valid: [Bool] = []

    private var count: Int {
        Int(pr_cmd_count(Int32(id.cat), Int32(id.brand), Int32(id.model)))
    }

    var body: some View {
        ScrollView {
            LazyVGrid(columns: [GridItem(.adaptive(minimum: 96), spacing: 10)], spacing: 10) {
                ForEach(0..<count, id: \.self) { c in
                    let ok = c < valid.count ? valid[c] : true
                    VStack(spacing: 2) {
                        Button(String(cString: pr_cmd_name(Int32(id.cat), Int32(id.brand), Int32(id.model), Int32(c)))) {
                            prSendCmd(cat: id.cat, b: id.brand, m: id.model, cmd: c)
                        }
                        .buttonStyle(.bordered)
                        .frame(maxWidth: .infinity)
                        .disabled(!ok || sender.busy)
                        if !ok {
                            Text("未知协议").font(.caption2).foregroundStyle(.orange)
                        }
                    }
                }
            }
            .padding()
        }
        .safeAreaInset(edge: .top) { DriverBanner(sender: sender) }
        .safeAreaInset(edge: .bottom) { SendToast(sender: sender) }
        .sendAlert(sender)
        .onAppear { recomputeValid() }
    }

    private func recomputeValid() {
        var buf = [UInt32](repeating: 0, count: 1024)
        var out = [Bool](repeating: true, count: count)
        for c in 0..<count {
            out[c] = pr_encode_cmd(Int32(id.cat), Int32(id.brand), Int32(id.model), Int32(c), &buf, 1024) >= 0
        }
        valid = out
    }
}
