# Pad1 charging comparison with stock Android

The reference is the local `xiaomi_mca.c` and `sc8541_charger.c` under
`linux-sm8750-piano/drivers/power/supply/`. The capture is
`android-ref-20261120`. References to `all` and `kernel` refer to
`logcat/logcat-all.txt` and `logcat/logcat-kernel.txt` in that capture.
The source carries no verified module version.

| Stage | Android evidence | Pad1 host target |
| --- | --- | --- |
| 5 V PD | `mca.c:2050–2081,2461–2519` limits the fixed 5 V offer by the contract and 3 A. FCC follows ICL within JEITA. AICL enables before the input vote and reruns; `all:30133` starts the input limit at 100 mA. | Stock table and firmware AICL. Use the confirmed 5 V source budget up to 3 A with the existing connector, sag and board limits. |
| Adapter authentication | `mca.c:1688–1777,5466–5472` authenticates below 6 V. VDM order is 1, 2, 3, 4, 5, 7, 6. The capture reports verification followed by type 12 at `all:30212–30231`. | Authenticate at measured 5 V with the pump off. Pump admission requires this attachment's completed exchange, cleared VERIFY_PROCESS, PD_VERIFIED = 1 and real type 12. After a failed exchange and confirmed cleanup, the buck tries standard PPS 9 V, fixed 9 V and then 5 V. |
| 9 V buck | `mca.c:2234–2260,2348–2371` prefers fixed 9 V and limits current before the request. `mca.c:1923–1949,2461–2493` uses a fixed RDO bounded to 2.5 A with 1.6 A fallback, and FCC up to twice ICL, capped at 4 A for PD. | The buck image prefers fixed 9 V at 1.6 A. The pump image prefers the confirmed PPS buck row at up to 2.5 A after pump refusal or authentication failure. A 1.6 A input allows a 3.2 A battery-current vote before CV and thermal limits. Keep the acknowledged 500 mA transition barrier. |
| Attended direct charging | `mca.c:4141–4151,4182–4318,4653–4663` starts with SOC < 91%, minimum cell voltage ≥ 3450 mV, maximum ≤ 4550 mV, absolute cell current < 7000 mA, cell zone ≥ 8 °C and warmest cell < 55 °C, with verification idle. It selects an APDO at 2 × VBAT + 300 mV, programs BUSOCP, pauses buck input, requests PPS, enables the pump and opens in 40 mV steps. `all:30669,30744–30788` shows enable and FCC/ICL votes of 1000/500, 2000/1500, 3000/2000 and 4000/2500 mA. | Exercise the existing SC8541 and MCA session in host tests. Boot arming requires `piano-power-cp=1 piano-power-cp-auto=1`. Preserve the pump's hardware protection and acknowledged PPS before enable. |
| Battery current and taper | `mca.c:405,490–504,4157–4174,4639` caps the two cells at 12,400 mA. `all:30840,30862,102072` records 11,817, 11,894 and 12,125 mA. FFC CC rows are 12,400, 10,650, 9,040 and 7,230 mA. | Apply the stock combined current ceiling and FFC rows to the attended path, subject to advertised source power, per-cell current and SC8541 limits. |
| Thermal | `kernel:7234–7239` gives 4,520 mA at 8–13 °C, 7,232 mA at 13–18 °C, up to 12,400 mA in both 18–35 and 35–48 °C FFC rows, 4,520 mA at 48–55 °C and stop from 55 °C. `mca.c:413–417,4344–4353,4622–4643` derates pump bus current by 200 mA per poll from 120 °C to a 1 A floor, and stops at 125 °C. `all:102444–197890` records `wired_ctrl_limit` levels 0, 1, 1, 2, 2, 5, 5, 5, 4. | Replay the observed battery conditions and preserve the independent connector, board and die limits. The captured device tree supplies the wired current at each level. The pump uses the factory high-load virtual-skin trigger and clear temperatures. Local connector limits at 45 and 48 °C also cap the combined current. |

The capture's source summary contains battery state and charging history.
It does not include a source PDO payload. The PDO tests pair the Android
state transitions with the 5 V/3 A and 9 V/3 A source list observed in the Pad1
fallback trace. APDO boundary and capability cases use explicit fixture values.

The HAL temperature reads paired with those wired levels are 32.7, 32.6,
32.9, 33.1, 33.6, 34.2, 35.6, 36.1 and 34.6 °C. The host replay applies the
captured battery temperatures to the FFC/JEITA policy. They all permit the
plateau tier. At 48 °C the battery-current row drops to 4520 mA, stays there
through 46 °C on cooling, and stops at 55 °C on heating. Android's separate
wired levels may also depend on device thermal sensors and userspace votes.

The verified 6 A source budget bounds the requested combined battery current
to 12 A at a 2:1 conversion ratio. The aggregate stop threshold is 12.4 A and
admits the captured 12.125 A sample. The SC8541 target remains bounded by its
3800 mA bus limit. The 45 W plateau and the physical transitions still need
the attended test.
