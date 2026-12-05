// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "UfsModel.h"

static void startQueryTest ()
{
  reset ();
  gRuntimeQueryEnabled = true;
  gSlotReserve = 4;
  m.descriptors[0] = { 4, 0, 0x12, 0x34 };
  m.descriptors[2] = { 4, 2, 0x56, 0x78 };
}

static void disabledAndUnavailable ()
{
  startQueryTest ();
  gRuntimeQueryEnabled = false;
  uint8_t byte = 0x55;
  uint32_t length = 99;
  const uint32_t initialFree = gSlotFree;
  assert (hostQueryReadDesc (0, 0, &byte, 1, &length) == kIOReturnNotReady);
  assert (!length && byte == 0x55 && !m.writes && !m.releases && !m.doorbells && gSlotFree == initialFree);

  gRuntimeQueryEnabled = true;
  assert (hostQueryReadDesc (0, 0, nullptr, 1, &length) == kIOReturnBadArgument);
  assert (hostQueryReadDesc (0, 0, &byte, 0, &length) == kIOReturnBadArgument);
  assert (hostQueryReadDesc (0, 0, &byte, 481, &length) == kIOReturnBadArgument);
  gHost.ready = false;
  assert (hostQueryReadDesc (0, 0, &byte, 1, &length) == kIOReturnNotReady);
  gHost.ready = true;
  gHost.poisoned = true;
  assert (hostQueryReadDesc (0, 0, &byte, 1, &length) == kIOReturnNotReady);
  assert (!length && byte == 0x55 && !m.writes && !m.releases && !m.doorbells && gSlotFree == initialFree);
  puts ("PASS: default-off, invalid inputs and unavailable transport leave the controller and slot pool untouched");
}

static void respectsAdmission ()
{
  startQueryTest ();
  uint8_t byte = 0x55;
  uint32_t length = 99;
  gHostHeld = true;
  assert (hostQueryReadDesc (0, 0, &byte, 1, &length) == kIOReturnBusy);
  gHostHeld = false;
  gShutdownStarted = true;
  assert (hostQueryReadDesc (0, 0, &byte, 1, &length) == kIOReturnBusy);
  gShutdownStarted = false;
  gHostPanic = true;
  assert (hostQueryReadDesc (0, 0, &byte, 1, &length) == kIOReturnBusy);
  gHostPanic = false;
  UfsSlotWaiter waiter = { nullptr, -1, false, false };
  gSlotWaitHead = gSlotWaitTail = &waiter;
  assert (hostQueryReadDesc (0, 0, &byte, 1, &length) == kIOReturnBusy && gSlotWaitHead == &waiter);
  gSlotWaitHead = gSlotWaitTail = nullptr;
  hostSlotLimitSet (gSlotReserve);
  assert (hostQueryReadDesc (0, 0, &byte, 1, &length) == kIOReturnBusy);
  assert (!length && byte == 0x55 && !m.writes && !m.releases && !m.doorbells && !gSlotTaken && !gPanicSlotBusy);
  puts ("PASS: a held, shutting-down or panicking host, queued block I/O and the slot reserve all refuse the query");
}

static void interleavesWithBlockIo ()
{
  startQueryTest ();
  bool pooled;
  const UfsSlot write = hostSlotTake (&pooled);
  assert (pooled);
  const uint8_t cdb[10] = { 0x2a, 0x08, 0, 0, 0, 7, 0, 0, 1, 0 };
  memset (write.data, 0x91, 4096);
  m.fault = Fault::StuckWithReply;
  uint64_t deadline;
  uint32_t scsi;
  assert (hostScsiIssue (write, 0, cdb, sizeof cdb, 1, 4096, 2000000, &deadline, &scsi) == kIOReturnSuccess);
  assert (gOutstanding == write.bit && reg (0x58) == write.bit);
  const auto payload = m.written;
  uint8_t savedCommand[kRspOffset];
  memcpy (savedCommand, write.ucd, sizeof savedCommand);

  m.fault = Fault::None;
  uint8_t output[] = { 0x55, 0x55, 0x55, 0x55 };
  uint32_t length = 99;
  assert (hostQueryReadDesc (2, 0xc4, output, 3, &length) == kIOReturnSuccess);
  assert (length == 3 && output[0] == 4 && output[1] == 2 && output[2] == 0x56 && output[3] == 0x55);
  assert (gOutstanding == write.bit && reg (0x58) == write.bit && gSlotsBusy == 1 && m.written == payload);
  assert (!memcmp (savedCommand, write.ucd, sizeof savedCommand));
  const UfsSlot query = ufsSlot (m.lastSlot);
  const auto *utrd = reinterpret_cast<const uint32_t *> (query.utrd);
  assert (query.bit != write.bit && query.ucd[0] == 0x16 && query.ucd[1] == 0 && query.ucd[2] == 0);
  assert (query.ucd[3] == query.entry && query.ucd[5] == 1 && query.ucd[12] == 1 && query.ucd[13] == 2 && query.ucd[14] == 0xc4);
  assert (query.ucd[18] == 0 && query.ucd[19] == 255 && !(utrd[0] & (3U << 25)) && !(utrd[7] & 0xffff));

  reg (0x58) &= ~write.bit;
  assert (hostScsiAwait (write, 0, 1, 4096, deadline, &scsi) == kIOReturnSuccess);
  hostSlotGive (write, pooled);
  uint8_t block[4096];
  assert (hostRead4k (0, 7, 1, block) == kIOReturnSuccess);
  assert ((m.events == std::vector<std::string> { "write", "read" }));
  assert ((m.queries == std::vector<std::string> { "r1:2" }) && m.doorbells == 3 && !gSlotTaken && !gOutstanding);
  puts ("PASS: a pooled READ DESCRIPTOR uses its own tag, no data PRDT and leaves an in-flight write and following block read intact");
}

static void validatesResponses ()
{
  startQueryTest ();
  uint8_t output[4] = { 0x55, 0x55, 0x55, 0x55 };
  uint32_t length = 99;
  const uint32_t initialFree = gSlotFree;
  m.queryRefused = 1;
  assert (hostQueryReadDesc (0, 0, output, sizeof output, &length) == kIOReturnError && !length);
  m.queryRefused = 0;
  m.descriptorEcho = true;
  assert (hostQueryReadDesc (0, 0, output, sizeof output, &length) == kIOReturnError && !length);
  m.descriptorEcho = false;
  m.descriptors[0][0] = 5;
  assert (hostQueryReadDesc (0, 0, output, sizeof output, &length) == kIOReturnError && !length);
  m.descriptors[0][0] = 4;
  m.fault = Fault::Query;
  assert (hostQueryReadDesc (0, 0, output, sizeof output, &length) == kIOReturnError && !length);
  assert (!gHost.poisoned && output[0] == 0x55 && gSlotFree == initialFree);
  m.fault = Fault::None;
  assert (hostQueryReadDesc (0, 0, output, sizeof output, nullptr) == kIOReturnSuccess && output[0] == 4);
  m.fault = Fault::Tag;
  assert (hostQueryReadDesc (0, 0, output, sizeof output, &length) == kIOReturnIOError && !length);
  assert (gHost.poisoned && gSlotFree == initialFree && !gSlotTaken);

  startQueryTest ();
  m.fault = Fault::StuckWithReply;
  assert (hostQueryReadDesc (0, 0, output, sizeof output, &length) == kIOReturnTimeout && !length);
  assert (gHost.poisoned && hostQueryReadDesc (0, 0, output, sizeof output, &length) == kIOReturnNotReady);
  assert (m.doorbells == 1 && gSlotFree == initialFree && !gSlotTaken);
  puts ("PASS: refused and malformed descriptors copy no data, slots are returned, and transport faults follow quarantine rules");
}

int main ()
{
  assert (!gRuntimeQueryEnabled);
  disabledAndUnavailable ();
  respectsAdmission ();
  interleavesWithBlockIo ();
  validatesResponses ();
}
