#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the RX thread's calls into the real IOBasicOutputQueue boundary."""
import re
from pathlib import Path

source = (Path(__file__).resolve().parents[1] / 'PianoUsbNet.cpp').read_text(encoding='utf-8')

# A synchronous restart can drain indefinitely on the RX thread. Reopening
# after a flush must also start at zero capacity so start() has no work to drain.
assert re.search(r'oqService\(net->fQueue,\s*IOBasicOutputQueue::kServiceAsync\);', source)
start = source.split('void PianoUsbNet::startTxQueue()', 1)[1].split('}', 1)[0]
assert re.search(r'oqStart\(fQueue\);\s*oqSetCapacity\(fQueue, kOutputPackets\);', start)
reset = source.split('void PianoUsbNet::resetTxQueue(uint64_t epoch)', 1)[1].split('IOReturn PianoUsbNet::serviceTxAction', 1)[0]
assert re.search(r'oqSetCapacity\(fQueue, 0\);\s*oqStop\(fQueue\);\s*oqFlush\(fQueue\);', reset)
assert reset.index('oqFlush(fQueue)') < reset.index('gTxGate.resetDone(epoch)')
service = source.split('IOReturn PianoUsbNet::serviceTxAction', 1)[1].split('UInt32 PianoUsbNet::sendFrame', 1)[0]
assert service.index('gTxGate.resetEpoch()') < service.index('net->resetTxQueue(epoch)') < service.index('!gTxGate.needsReset()')
print('PianoUsbNet TX: asynchronous service and queue admission ordered around start and flush')

# A stalled-queue reset can hold the RX thread off the byte ring across a
# down/up pair. Clear buffered RX at each boundary and serialize admission
# with the clear, including an OUT completion racing interface disable.
for start, end in [('IOReturn disable(', '// The thread that starts us'), ('void link(', 'void status(')]:
    boundary = source.split(start, 1)[1].split(end, 1)[0]
    for invalidation in ('gToHost.clear()', 'gFromHost.clear()', '++gRxEpoch'):
        assert boundary.index('IOLockLock(gNetLock)') < boundary.index(invalidation) < boundary.index('IOLockUnlock(gNetLock)')
rx = source.split('bool rxFrame(', 1)[1].split('}', 1)[0]
assert re.search(r'IOLockLock\(gNetLock\);\s+const bool ok = gLinkUp && gEnabled && gFromHost\.put\(src, length\);', rx)
print('PianoUsbNet RX: link-down and disable flush buffered frames under the admission lock')

# The carrier-down wait has no timeout. Every producer of work publishes its
# predicate under the same lock used to test it and enter the wait.
thread = source.split('void netThread(', 1)[1].split('const bool changed', 1)[0]
assert re.search(r'IOLockLock\(gNetLock\);\s*if \(!gFromHost.used\(\) && !gLinkChanged && '
                 r'!\(gNet && gTxGate.needsService\(\)\) && !first\)', thread)
assert 'IOLockUnlock' not in thread and 'IOLockSleep(gNetLock, &gFromHost, THREAD_UNINT)' in thread
link = source.split('void link(', 1)[1].split('void status(', 1)[0]
assert link.index('gLinkChanged = true') < link.index('IOLockWakeup(gNetLock, &gFromHost, false)') < link.index('IOLockUnlock')
done = source.split('void rxDone()', 1)[1].split('void link(', 1)[0]
assert re.search(r'IOLockLock\(gNetLock\);\s*IOLockWakeup\(gNetLock, &gFromHost, false\);\s*IOLockUnlock', done)
drain = source.split('unsigned txNext(', 1)[1].split('unsigned rxSpace(', 1)[0]
assert re.search(r'if \(n && gTxGate.afterDrain\(gToHost\)\) IOLockWakeup\(gNetLock, &gFromHost, false\);\s*IOLockUnlock', drain)
send = source.split('UInt32 PianoUsbNet::sendFrame(', 1)[1].split('void PianoUsbNet::deliver(', 1)[0]
assert send.index('pianonet::usbKick()') < send.index('return kIOReturnOutputStall') < send.index('freePacket(packet)')
assert send.index('freePacket(packet)') < send.rindex('pianonet::usbKick()') < send.index('return kIOReturnOutputSuccess')
print('PianoUsbNet wait: locked carrier, RX and TX-service predicates and wakes')
