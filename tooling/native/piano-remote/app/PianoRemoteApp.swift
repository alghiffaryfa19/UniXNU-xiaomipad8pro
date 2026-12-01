// SPDX-License-Identifier: BSD-2-Clause-Patent
// App entry (SPEC §4 "PianoRemoteApp"): WindowGroup + NavigationStack, simple push flow,
// and the About page (per-category counts, source pins, licence note, PianoIR state).
// PianoRemoteSelfTest=1 runs a headless check instead of the UI (no NSApplication.run).

import SwiftUI

@main
struct PianoRemoteApp: App {
    @StateObject private var lib = EngineLibrary()
    @StateObject private var favs = Favourites()
    @StateObject private var sender = Sender.shared

    init() {
        if ProcessInfo.processInfo.environment["PianoRemoteSelfTest"] != nil {
            exit(Self.runSelfTest())
        }
    }

    var body: some Scene {
        WindowGroup("Piano 遥控器") {
            NavigationStack { HomeView() }
                .environmentObject(lib)
                .environmentObject(favs)
                .environmentObject(sender)
                .frame(minWidth: 420, minHeight: 480)
        }
    }

    // MARK: - Headless self-test (tests/run-app-host.sh)

    static func runSelfTest() -> Int32 {
        let path = (Bundle.main.resourcePath ?? "") + "/irlib.bin"
        var err = [CChar](repeating: 0, count: 256)
        let rc = path.withCString { pr_open($0, &err, 256) }
        if rc != 0 {
            print("selftest: 加载失败：\(String(cString: err))（\(path)）")
            return 1
        }
        let n = Int(pr_category_count())
        print("selftest: categories=\(n)")
        for i in 0..<n {
            print("  cat \(pr_category_id(Int32(i))) \(String(cString: pr_category_name(Int32(i))))")
        }
        // Gree AC probe line: brand matched by 格力 / GREE, first irext model, cool mode.
        var found = false
        outer: for i in 0..<n where pr_category_id(Int32(i)) == 1 {
            for b in 0..<Int(pr_brand_count(1)) {
                let zh = String(cString: pr_brand_name(1, Int32(b)))
                let en = String(cString: pr_brand_en(1, Int32(b)))
                if zh.contains("格力") || en.uppercased().contains("GREE") {
                    for m in 0..<Int(pr_model_count(1, Int32(b))) where pr_model_kind(1, Int32(b), Int32(m)) == 1 {
                        var tmin: Int32 = 0, tmax: Int32 = 0
                        var mmask: UInt32 = 0, fmask: UInt32 = 0, smask: UInt32 = 0
                        let pr = pr_ac_probe(1, Int32(b), Int32(m), 0, &tmin, &tmax, &mmask, &fmask, &smask)
                        print("selftest: gree ac probe: rc=\(pr) tmin=\(tmin) tmax=\(tmax) "
                              + "mode_mask=0x\(String(mmask, radix: 16)) fan_mask=0x\(String(fmask, radix: 16)) "
                              + "swing_mask=0x\(String(smask, radix: 16))（\(zh)）")
                        found = true
                        break outer
                    }
                }
            }
        }
        if !found { print("selftest: 未找到格力 AC 品牌") }
        print("selftest: driver_ready=\(pr_driver_ready())")
        pr_close()
        if n < 3 {
            print("selftest: 分类数不足（\(n) < 3）")
            return 1
        }
        return 0
    }
}

// MARK: - About page

struct AboutView: View {
    @EnvironmentObject var lib: EngineLibrary
    @EnvironmentObject var sender: Sender

    var body: some View {
        List {
            Section("库内容") {
                ForEach(lib.categories(), id: \.id) { c in
                    let brands = lib.brands(c.id).count
                    let models = lib.brands(c.id).reduce(0) { $0 + lib.modelCount(c.id, $1.index) }
                    LabeledContent(c.name, value: "\(brands) 个品牌 / \(models) 个遥控器")
                }
            }
            Section("数据来源（2026-12-01 固定版本）") {
                Text("IRext 解码器：github.com/irext/core @ 471f9688a6639dab16b74c7be26e02a3dbd359b2")
                Text("IRext 二进制：irext-binaries_20260929.zip（数据快照 20260929）")
                Text("IRext sqlite：irext_db_20260929_sqlite3.db")
                Text("Flipper-IRDB：github.com/Lucaslhm/Flipper-IRDB @ d126fb1b6f1e114c52b4a8c19839ea65e3a9c24d")
            }
            Section("许可") {
                Text("IRext：MIT；Flipper-IRDB：CC0-1.0。完整许可文本见应用包内 Resources/LICENCES.txt。")
            }
            Section("PianoIR") {
                Text(sender.driverReady
                     ? "已检测到 PianoIR 驱动"
                     : "未检测到 PianoIR 驱动（需以 piano-ir=1 启动后重试）")
                    .foregroundStyle(sender.driverReady ? .green : .secondary)
            }
        }
        .navigationTitle("关于")
        .onAppear { sender.refreshDriver() }
    }
}
