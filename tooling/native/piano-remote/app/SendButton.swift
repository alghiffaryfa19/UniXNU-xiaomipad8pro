// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared send pipeline (SPEC §4 "SendButton"): every engine send runs on ONE serial
// background queue; the result is delivered back on the main actor. While a send is in
// flight the panel is disabled (`busy`), and failures alert with the engine's zh reason.

import SwiftUI

/// An engine send call that fills the err buffer; `op(&buf, cap)` returns 0 or -errno.
typealias PrSendOp = @Sendable (UnsafeMutablePointer<CChar>, Int) -> Int32

@MainActor
final class Sender: ObservableObject {
    static let shared = Sender()

    @Published var busy = false
    @Published var summary: String?     // "已发送: ..." shown briefly after a successful send
    @Published var errorText: String?   // alert text on failure (zh reason from the engine)
    @Published var driverReady = false

    private static let queue = DispatchQueue(label: "pr-remote-send", qos: .userInitiated)
    private var summaryTask: Task<Void, Never>?

    func refreshDriver() { driverReady = pr_driver_ready() != 0 }

    /// Open the PianoIR user client once (device build; -ENODEV when the service is absent).
    func openTx() {
        Sender.queue.async {
            pr_tx_open()
            Task { @MainActor in self.refreshDriver() }
        }
    }

    func send(_ op: @escaping PrSendOp) {
        guard !busy else { return }
        busy = true
        errorText = nil
        summary = nil
        Sender.queue.async {
            var buf = [CChar](repeating: 0, count: 256)
            let rc = op(&buf, 256)
            let msg = String(cString: buf)
            // Read the summary right here, on the serial queue: nothing else can be
            // sending concurrently, so pr_tx_last_summary() is still this send's.
            let summ = rc == 0 ? String(cString: pr_tx_last_summary()) : ""
            Task { @MainActor in self.finish(rc: rc, msg: msg, summ: summ) }
        }
    }

    private func finish(rc: Int32, msg: String, summ: String) {
        busy = false
        refreshDriver()   // the service may have appeared/vanished since the send
        if rc == 0 {
            summary = "已发送: " + summ
            summaryTask?.cancel()
            summaryTask = Task {
                try? await Task.sleep(nanoseconds: 2_500_000_000)
                if !Task.isCancelled { summary = nil }
            }
        } else {
            var text = msg.isEmpty ? "发送失败" : msg
            if rc == -1 {   // -EPERM from the kext
                text += "\n需要管理员权限：请用管理员账户运行"
            }
            errorText = text
        }
    }
}

// Per-view wrappers so every send goes through the serial queue (called from the UI,
// hence @MainActor: the queue hop happens inside Sender.send).
@MainActor
func prSendIrxKey(cat: Int, b: Int, m: Int, key: Int) {
    Sender.shared.send { err, cap in
        pr_send_irx_key(Int32(cat), Int32(b), Int32(m), Int32(key), err, cap)
    }
}

@MainActor
func prSendCmd(cat: Int, b: Int, m: Int, cmd: Int) {
    Sender.shared.send { err, cap in
        pr_send_cmd(Int32(cat), Int32(b), Int32(m), Int32(cmd), err, cap)
    }
}

@MainActor
func prSendAc(cat: Int, b: Int, m: Int, st: PrAcState, function: Int) {
    Sender.shared.send { err, cap in
        withUnsafePointer(to: st) {
            pr_send_ac(Int32(cat), Int32(b), Int32(m), $0, Int32(function), err, cap)
        }
    }
}

// Banner when the PianoIR service is absent (SPEC §4 driver-state line).
struct DriverBanner: View {
    @ObservedObject var sender: Sender
    var body: some View {
        Group {
            if !sender.driverReady {
                Text("未检测到 PianoIR 驱动（需以 piano-ir=1 启动后重试）")
                    .font(.callout)
                    .foregroundStyle(.white)
                    .frame(maxWidth: .infinity)
                    .padding(8)
                    .background(.red.opacity(0.85), in: RoundedRectangle(cornerRadius: 8))
                    .padding(.horizontal)
            }
        }
    }
}

// The "已发送: ..." line, shown briefly after each successful send.
struct SendToast: View {
    @ObservedObject var sender: Sender
    var body: some View {
        Group {
            if let s = sender.summary {
                Text(s)
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .frame(maxWidth: .infinity)
                    .padding(6)
                    .background(.regularMaterial, in: RoundedRectangle(cornerRadius: 6))
                    .padding(.horizontal)
            }
        }
    }
}

private struct SendAlertModifier: ViewModifier {
    @ObservedObject var sender: Sender
    func body(content: Content) -> some View {
        content.alert("发送失败", isPresented: Binding(
            get: { sender.errorText != nil },
            set: { if !$0 { sender.errorText = nil } }
        )) {
            Text(sender.errorText ?? "")
        }
    }
}

extension View {
    func sendAlert(_ sender: Sender) -> some View {
        modifier(SendAlertModifier(sender: sender))
    }
}
