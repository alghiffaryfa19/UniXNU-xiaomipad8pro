// SPDX-License-Identifier: BSD-2-Clause-Patent
// AC panel (SPEC §4 "AcView", cat 1 + flag bit0). Every change sends the FULL frame
// composed from the current state via pr_send_ac with the matching function code
// (0 power 1 mode 2 temp-up 3 temp-down 4 fan 5 swing — confirmed in pr_irx.c);
// power-off is just function 0 with the composed (power-off) state.

import SwiftUI

struct AcView: View {
    let id: ModelID
    @EnvironmentObject var sender: Sender

    @State private var powerOn = true
    @State private var mode = 0        // 0 cool 1 heat 2 auto 3 fan 4 dry
    @State private var temp = 26       // °C
    @State private var fan = 0         // 0 auto 1 low 2 mid 3 high
    @State private var swingOn = true
    // capability masks + temp index range from pr_ac_probe of the CURRENT mode
    @State private var modeMask: UInt32 = 0x1f
    @State private var fanMask: UInt32 = 0x0f
    @State private var swingMask: UInt32 = 0x03
    @State private var tminIdx = 0
    @State private var tmaxIdx = 14

    private static let modeNames = ["制冷", "制热", "自动", "送风", "除湿"]
    private static let fanNames = ["自动", "低速", "中速", "高速"]

    var body: some View {
        Form {
            Toggle("电源", isOn: $powerOn)
                .onChange(of: powerOn) { _, _ in send(function: 0) }

            Picker("模式", selection: $mode) {
                ForEach(0..<Self.modeNames.count, id: \.self) { i in
                    if (modeMask >> i) & 1 != 0 {
                        Text(Self.modeNames[i]).tag(i)
                    }
                }
            }
            .pickerStyle(.segmented)
            .onChange(of: mode) { _, new in
                probe(new)
                send(function: 1)
            }

            Stepper("温度：\(temp) °C", value: $temp, in: tempRange)
                .onChange(of: temp) { old, new in
                    send(function: new > old ? 2 : 3)
                }

            Picker("风速", selection: $fan) {
                ForEach(0..<Self.fanNames.count, id: \.self) { i in
                    if (fanMask >> i) & 1 != 0 {
                        Text(Self.fanNames[i]).tag(i)
                    }
                }
            }
            .pickerStyle(.segmented)
            .onChange(of: fan) { _, _ in send(function: 4) }

            if swingMask != 0 {
                Toggle("摆风", isOn: $swingOn)
                    .onChange(of: swingOn) { _, _ in send(function: 5) }
            }
        }
        .disabled(sender.busy)
        .onAppear { probe(mode) }
        .safeAreaInset(edge: .top) { DriverBanner(sender: sender) }
        .safeAreaInset(edge: .bottom) { SendToast(sender: sender) }
        .sendAlert(sender)
    }

    // probe's temp range is in 16-based indices (SPEC §2): 0 = 16 °C … 14 = 30 °C
    private var tempRange: ClosedRange<Int> { (tminIdx + 16)...(tmaxIdx + 16) }

    private func state() -> PrAcState {
        PrAcState(power: powerOn ? 0 : 1, mode: Int32(mode), temp: Int32(temp),
                  swing: swingOn ? 0 : 1, fan: Int32(fan))
    }

    private func send(function: Int) {
        prSendAc(cat: id.cat, b: id.brand, m: id.model, st: state(), function: function)
    }

    private func probe(_ newMode: Int) {
        var tmin: Int32 = 0, tmax: Int32 = 14
        var mmask: UInt32 = 0x1f, fmask: UInt32 = 0x0f, smask: UInt32 = 0x03
        guard pr_ac_probe(Int32(id.cat), Int32(id.brand), Int32(id.model), Int32(newMode),
                          &tmin, &tmax, &mmask, &fmask, &smask) == 0 else { return }
        tminIdx = Int(tmin)
        tmaxIdx = Int(tmax)
        modeMask = mmask
        fanMask = fmask
        swingMask = smask
        // clamp the UI into what this remote actually supports
        if (modeMask >> newMode) & 1 == 0 {
            mode = Self.modeNames.indices.first { (modeMask >> $0) & 1 != 0 } ?? newMode
        }
        if (fanMask >> fan) & 1 == 0 {
            fan = Self.fanNames.indices.first { (fanMask >> $0) & 1 != 0 } ?? fan
        }
        temp = min(max(temp, tminIdx + 16), tmaxIdx + 16)
    }
}
