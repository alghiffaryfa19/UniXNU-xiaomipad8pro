#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Wave 2 Category A+B qualification ESP boot-args profile (owner directive 2026-12-02: "put
everything Category B can test on one line, so it can go default"): the M2 deep-sleep profile
(tooling/k273/m2-sleep-args.py) plus the six Category A daily flags (tooling/k273/daily-cat-a-args.py)
plus every Category B boot argument the 2026-12-02 audits call one-live-test-away, qualified in ONE boot.

  cat-b-wave2-args.py [--out DIR]     print the profile and its checks (with --out: also write files)

Stacking (a plain function of the two lower profiles; nothing here re-decides their audits):
  1. the M2 line: the installed c17 base, the governed-defaults prune and the nine stage-2 deep-sleep
     tokens (piano-sleep-state=3 piano-sleep-rpmh=1 piano-llcc-island-live=1 piano-gpu-suspend=1
     piano-gpu-sleep-ddr=1 piano-wcn-sleep-release=1 piano-sleep-usb=0 piano-dark-idle=15
     piano-sleep-sched=1) - m2-sleep-args.py build();
  2. the Category A flags (daily-cat-a-args.py CAT_A_FLAGS: piano-usbhost=4 piano-dp=2
     native-gop-display-frame-info=1 piano-keyboard-auth=1 piano-wifi-join-current=1
     piano-wifi-avail-retry=1), a name already present wins (the A/B override rule, unduplicated);
  3. the Wave 2 Category B set below. piano-policy-lid-sleep-ac is REPLACED (the M2 line carries the
     installed =0; the reader package/PianoPolicy/PianoPolicy.cpp:133 takes 0/1, 1 = the AC clamshell
     opt-in) so the line never carries the name twice.

The Wave 2 Category B set (every reader verified in this checkout; exact spelling and value range):
  piano-gpu-irq=1                  GPU IRQ 332 hardware fence wake (PianoA830Board.cpp, 0/1; the S8
                                    self-test keeps 332 only when the fence interrupt works and fails
                                    safe back to polled fences)
  piano-usb-irq=1                   the USB gadget's SPI 133 interrupt (PianoDwc3.cpp:181, 0/1; falls
                                    back to polling by itself)
  piano-video-enc=1                 the VT encoder opt-in chain - strict tokens, =1 only, duplicates
  piano-video-vt-enc=1                refused, order enforced (VideoEncode.h:22-47, PianoVideo.cpp:187-
  piano-video-enc-hevc=1              190). machdep.piano_video_enc_10bit stays 0 (compiled default; the
                                    10-bit lane is its own later run). E1 is suppressed with vt-enc=1.
  data-store-large-io=1             1 MiB direct-I/O stages (NativeRamBlock.cpp:897, ==1) - the UFS
                                    REA's Quick Win #1
  piano-policy-powerkey-action=1    short power-key press = display sleep, not system sleep
                                    (PianoPolicy.cpp:135, ==1; the installed plist default, now pinned)
  piano-policy-lid-sleep-ac=1       clamshell close sleeps on AC too (PianoPolicy.cpp:133, 0/1; the
                                    kLidSleepNow opt-in of k27 0064; replaces the installed =0)
  piano-audio-duplex-hold=1         the LPASS duplex-hold votes, mask 1 (PianoAudio.cpp:126, 0/1/3)
  piano-bt-esco-hci=1               the HFP voice path (PianoBluetooth.cpp, 0/1): the legacy synchronous set-up sent as the
                                    enhanced command with HCI data paths 00/00 (HciH4.h H4SyncEnhancer) and the coalesced rx
                                    SCO packet of exactly 2 x rx-len re-framed as two rx-len packets (HciH4.h H4ScoSplitter);
                                    the 2026-11-30 call shipped 120 B at ~133/s while bluetoothd expects 60 B at ~266/s and
                                    the uplink take was 96 % zeros with the splitter off. The code is merged since a25d7f2c;
                                    this is the daily switch, plus piano-bt-wbs=1's opt-in wideband detection beside it.
  piano-dpu-smmu=3                  the DPU SMMU also walks the boot loader's splash translation
                                    (PianoDpu.cpp:79, 0..3, compiled default 2; absent from the
                                    installed line, so a clean add - no =2/=3 duplicate)
  piano-wifi-cal=1                  cold-boot WLAN calibration (PianoWifi.cpp:431, ==1)
  piano-thermal-sleep-mask=1        a system sleep also masks the thermal threshold interrupts
                                    (PianoThermal.cpp:198, 0/1)
  piano-cpuidle=1                   the idle loop's ret through PSCI CPU_SUSPEND (patches/k27 0061, 1..3;
                                    the reference retention state 0x00000004; REQUIRED with the -pd
                                    token: 0061's piano_cpuidle_init reads piano-cpuidle-pd only after
                                    its piano-cpuidle gate - without it the pd token is dead)
  piano-cpuidle-pd=0                ret NOT as a PSCI power-down (patches/k27 0061: ==1 sets StateType
                                    bit 30; 0 is also the compiled default). Pinned explicit =0 since
                                    2026-12-07 (REA-early-boot-freeze): pd=1's warm-reset return path
                                    intermittently left CPU 4 without interrupts at <=2 s uptime on both
                                    pads. Kept as a token rather than dropped so the A/B reads off the ESP
  native-ufs-suspend=1              UFS joins the power tree, Hibern8 at the sleep (NativeUfs.cpp:4285,
                                    ==1; completes the M2 sleep stack with wcn-release/sleep-usb=0)
  piano-sensors-persist=1           the sensor pack's read-only snapshot across attach
                                    (PianoSensors.cpp:118, ==1)

Deliberately NOT on the line:
  piano-power-health=1              the 80/75 % charge cap: OWNER-1720 removed the cap for the daily
                                    (docs/BACKLOG-hardware.md B4a/B4c) and the reader itself pins the
                                    rule (PianoPower.cpp:139, "the owner rule: it never does"). Opt-in
                                    per charge-qualification run only, never a daily/wave token.
  machdep.piano_gpu_fence_event / _ext_inflight, machdep.piano_data_zero_copy=2,
  native-gop-display-late-boost     live sysctls (or later tokens) of the perf-booster promotion order;
                                    this profile ships their boot-side enabler (piano-gpu-irq=1) only.
  piano-sleep-* and the other M2 pins   the M2 profile owns them; nothing is re-touched here.

The noted interaction (the video-encode REA's gate 17): piano-video-vt-enc=1 holds no PM hook - an
encode session ACTIVE across the M2 ladder's ss3 faults (HFI/deadline timeout) and poisons the lease
for the boot. Screen recording and calls hold display assertions, so the common path never sleeps; the
lid/power-key case is the open live check. native-ufs-suspend=1 does not change that (the VPU rail is
the boot reservation); the live script probes an encode session across one suspend cycle.

Budgets (boot_args.fit, k27 0066): the loader line <= 999 B, the merged boot-args (line + 1 space +
the ADT tail) < 4095 B (PIANO_BOOT_ARGS_SIZE - 1); this profile targets <= 3050 B (the M2 2561 plus
the ~450 B of additions).
"""
import argparse
import importlib.util
import json
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
D = HERE.parents[1]
sys.path.insert(0, str(D / 'tooling/adt'))
import boot_args  # noqa: E402   fit(), line_max(), MERGED_MAX: the split and the budgets


def _load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


daily_cat_a = _load('daily_cat_a_args', HERE / 'daily-cat-a-args.py')
m2_sleep = _load('m2_sleep_args', HERE / 'm2-sleep-args.py')

CHECKER = D / 'tooling/k27/check-args-defaults.py'

# The Wave 2 Category B set: every name NEW on the line except piano-policy-lid-sleep-ac (REPLACES).
CAT_B_WAVE2 = (
    'piano-gpu-irq=1', 'piano-usb-irq=1',
    'piano-video-enc=1', 'piano-video-vt-enc=1', 'piano-video-enc-hevc=1',
    'data-store-large-io=1',
    'piano-policy-powerkey-action=1', 'piano-policy-lid-sleep-ac=1',
    'piano-audio-duplex-hold=1', 'piano-bt-esco-hci=1', 'piano-dpu-smmu=3', 'piano-wifi-cal=1',
    'piano-thermal-sleep-mask=1', 'piano-cpuidle=1', 'piano-cpuidle-pd=0', 'native-ufs-suspend=1',
    'piano-sensors-persist=1',
)
# The names this profile re-values on the M2 line (name -> (installed value, wave-2 value)); the
# replaces keep the line single-valued (no =0 and =1 of one name anywhere).
REPLACES = {'piano-policy-lid-sleep-ac': ('0', '1')}
# Never on this line (the OWNER-1720 aggressive-charging rule: the 80/75 % cap stays opt-in).
FORBIDDEN = ('piano-power-health', 'piano-power-health-stop', 'piano-power-health-resume')
MERGED_MAX = boot_args.MERGED_MAX       # 4095
TARGET = 3050                           # the M2 2561 + the additions


def name_of(arg):
    return arg.split('=', 1)[0]


def wave2_adds():
    """The CAT_B_WAVE2 tokens the builder takes as --arg (the adds; a REPLACES name is a --drop-arg)."""
    return [x for x in CAT_B_WAVE2 if name_of(x) not in REPLACES]


def build():
    """(merged line, loader line, tail text, record) for the Wave 2 profile, or SystemExit when any
    gate refuses: the M2 stack, the replaces, the cat-a merge, the cat-b adds, 0 duplicates, 0
    forbidden tokens, and the fit budgets."""
    m2_line, m2_loader, m2_tail, m2_record = m2_sleep.build()
    words = m2_line.split()
    for name, (was, value) in REPLACES.items():
        token, wanted = f'{name}={was}', f'{name}={value}'
        if token in words:
            words[words.index(token)] = wanted
        elif wanted in words:
            pass                                   # idempotent: already the wave-2 value
        else:
            raise SystemExit(f'{name} is on the M2 line as neither ={was} nor ={value}: not replaced')
    replaced_names = set(REPLACES)

    merged = daily_cat_a.merge(words)              # the six CAT_A flags, a present name wins
    present = {name_of(x) for x in merged}
    adds = [x for x in CAT_B_WAVE2 if name_of(x) not in present and name_of(x) not in replaced_names]
    merged += adds

    names = [name_of(x) for x in merged]
    dups = sorted(n for n in set(names) if names.count(n) > 1)
    if dups:
        raise SystemExit(f'the Wave 2 line carries a duplicate name: {dups}')
    bad = [n for n in FORBIDDEN if n in set(names)]
    if bad:
        raise SystemExit(f'forbidden on the Wave 2 line (OWNER-1720): {bad}')
    for token in CAT_B_WAVE2:
        if name_of(token) not in set(names):
            raise SystemExit(f'{token} did not make the line')
    if len(set(names)) != len(names) or len(names) != len(merged):
        raise SystemExit('the Wave 2 line is not one word per token')

    kept_loader, tail = boot_args.fit(merged, 'macos', force=True)
    loader, tail_text = ' '.join(kept_loader), ' '.join(tail)
    loader_bytes, tail_bytes = len(loader.encode()), len(tail_text.encode())
    merged_bytes = loader_bytes + 1 + tail_bytes
    if loader_bytes > boot_args.line_max(kept_loader):
        raise SystemExit(f'the loader line is {loader_bytes} bytes; the budget is {boot_args.line_max(kept_loader)}')
    if loader_bytes > 999:
        raise SystemExit(f'the loader line is {loader_bytes} bytes; the profile takes <= 999')
    if merged_bytes >= MERGED_MAX:
        raise SystemExit(f'the merged boot-args are {merged_bytes} bytes; the kernel takes {MERGED_MAX}')
    if merged_bytes > TARGET:
        raise SystemExit(f'the merged boot-args are {merged_bytes} bytes; this profile targets <= {TARGET}')

    record = {
        'status': 'HOST_PROFILE_NOT_DEVICE_TESTED', 'kind': 'cat-b-wave2-args',
        'about': 'the M2 deep-sleep profile + the six Category A daily flags + the Wave 2 Category B '
                 'set, qualified in one boot; piano-policy-lid-sleep-ac 0 -> 1 is the one replace',
        'stacks': ['tooling/k273/m2-sleep-args.py', 'tooling/k273/daily-cat-a-args.py'],
        'm2_merged_bytes': m2_record['merged_bytes'],
        'cat_a': list(daily_cat_a.CAT_A_FLAGS),
        'cat_b_wave2': list(CAT_B_WAVE2),
        'replaces': {k: {'from': v[0], 'to': v[1]} for k, v in REPLACES.items()},
        'adds': adds, 'line_bytes': loader_bytes, 'tail_bytes': tail_bytes, 'merged_bytes': merged_bytes,
        'tokens': len(merged),
        'budgets': {'merged_max': MERGED_MAX, 'target': TARGET, 'loader_max': 999,
                    'line_max': boot_args.line_max(kept_loader)},
        'notes': ['piano-video-vt-enc=1 + native-ufs-suspend=1 / the M2 ss3 ladder: an encode session '
                  'active across a system sleep faults and poisons the lease for the boot; the live '
                  'script probes one suspend cycle with a session open',
                  'machdep.piano_video_enc_10bit stays 0 (the 10-bit lane is a later, separate run)',
                  'piano-power-health stays off (OWNER-1720): the 80/75 % cap is opt-in per run, never '
                  'a daily/wave token'],
        'builder': {'--drop-args-file': 'tooling/k273/m2-sleep-drop.txt',
                    '--drop-arg': sorted(REPLACES), '--cat-a': True,
                    '--arg': wave2_adds(), '--split': True},
    }
    return ' '.join(merged), loader, tail_text, record


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--out', type=Path, metavar='DIR', help='write cat-b-wave2.line, .tail and .json there')
    a = p.parse_args()
    line, loader, tail_text, record = build()
    print(f'line  ({len(loader.encode()):4d} B): {loader}')
    print(f'tail  ({len(tail_text.encode()):4d} B): {tail_text}')
    print(f'merged: {record["merged_bytes"]} B of {MERGED_MAX} (target <= {TARGET}), {record["tokens"]} tokens, '
          f'{len(record["adds"])} wave-2 adds + {len(REPLACES)} replace on the M2 stack')
    if a.out:
        a.out.mkdir(parents=True, exist_ok=True)
        (a.out / 'cat-b-wave2.line').write_text(loader + '\n')
        (a.out / 'cat-b-wave2.tail').write_text(tail_text + '\n')
        (a.out / 'cat-b-wave2.json').write_text(json.dumps(record, indent=1) + '\n')
        print(f'written: {a.out}/cat-b-wave2.line, cat-b-wave2.tail, cat-b-wave2.json')


if __name__ == '__main__':
    main()
