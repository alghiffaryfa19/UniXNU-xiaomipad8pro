#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check kernel startup wiring and the host trace row's publication bounds."""
from pathlib import Path
import json
import re

package = Path(__file__).resolve().parents[1]
driver = (package / 'PianoDpu.cpp').read_text()
slices = (package / 'DpuSlices.cpp').read_text()
start = driver.split('bool PianoDpu::start(IOService *provider)', 1)[1].split('IOReturn PianoDpu::', 1)[0]
assert start.index('dpuSlicesReadArgs();') < start.index('kernel_thread_start(') < start.index('dpuSlicesStart(this);')
dp = (package.parent / 'PianoDp' / 'PianoDp.cpp').read_text()
dp_start = dp.split('bool PianoDp::start(IOService *provider)', 1)[1].split('void PianoDp::', 1)[0]
assert start.index('dpuSlicesReadArgs();') < start.index('dp::startDpScanout(') < start.index('kernel_thread_start(')
assert dp_start.index('pianodpd::streamProfile(') < dp_start.index('kernel_thread_start(')
manifest = package.parents[1] / 'tooling/k27/kext/NativeGopDisplay.json'
personalities = json.loads(manifest.read_text())['personalities']
assert set(personalities) == {'NativeGopDisplay', 'NativeGopDisplayExternal', 'NativeGopDisplayPhysicalDp', 'AppleParavirtGPU'}
wanted = slices.split('bool dpuSlicesWanted()\n{', 1)[1].split('}', 1)[0]
assert 'readSliceArgs(' not in wanted
read_args = slices.split('void readSliceArgs()\n{', 1)[1].split('}', 1)[0]
# The sanitized interaction suite tests the startup policy itself.
assert 'gA = readStartupArgs(PE_parse_boot_argn, PE_parse_boot_arg_str);' in read_args
assert 'return gA.wanted();' in wanted
panel_start = slices.split('void panelStart()\n{', 1)[1].split('\n}', 1)[0]
panel_wake = slices.split('bool panelWake()\n{', 1)[1].split('\n}', 1)[0]
assert 'gPanelOptions.videoOnly = gA.panelVideoOnly;' in panel_start
assert 'panel::panelOn(gIo, gPath, gPanelOptions, gEnginesStopped, gPanelFetch, trace)' in panel_wake
assert 'r.scanoutRestored && reread("the wake")' in panel_wake
flip = (package / 'DpuFlip.cpp').read_text()
panel_begin = flip.split('bool flipPanelBegin(bool requireShadow)', 1)[1].split('\n}', 1)[0]
assert panel_begin.index('IOLockLock(lock)') < panel_begin.index('!flipClearCursor()') < panel_begin.index('gPanelPaused = true')
for method, transaction in [('bool doSwitch(', 'refresh::switchTo('),
                            ('IOReturn doModeSwitch(', 'modes::switchRuntime('),
                            ('IdleOutcome doIdleSwitch(', 'modes::switchRuntime(')]:
    body = slices.split(method, 1)[1].split('\n}', 1)[0]
    assert body.index('IOLockLock(flipLock)') < body.index('!flipClearCursor()') < body.index(transaction)
gop = (package.parent / 'NativeGopDisplay' / 'NativeGopDisplay.cpp').read_text()
power = gop.split('void NativeGopDisplay::publishDisplayPower(bool on)', 1)[1].split('\n}', 1)[0]
assert power.index('PianoDpuCursorOp::displayOff') < power.index('darkIdleDark()')

publish = slices.split('void publishPanelTrace()\n{', 1)[1].split('\n}', 1)[0]
rows = publish.split('for (unsigned i = 0; i < count; ++i)', 1)[1]
assert 'if (panel::isHostTraceStep(s.step))' in rows
assert 'a.ctrl, b.ctrl, a.status, b.status, a.fifo, b.fifo, a.lane, b.lane, a.clk, b.clk' in rows
row_format = re.search(r'"(m5 %u host %s row=.*)"', rows).group(1).replace('%llu', '%d')
line_capacity = int(re.search(r'char line\[(\d+)\]', publish).group(1))
u32_max, u64_max = (1 << 32) - 1, (1 << 64) - 1
row = row_format % (u32_max, 'after-enable', u32_max, u64_max, *((u32_max,) * 10))
assert len(row) + 1 <= line_capacity  # One byte for NUL in the buffer or newline in OSData.
assert 'OSData::withCapacity((count + 6) * sizeof line)' in publish
assert 'setProperty("piano-dpu-panel-trace", dump)' in publish
print('PianoDpu startup: boot options, cursor retirement before timing/off changes and trace row bounds passed')
