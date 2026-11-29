// SPDX-License-Identifier: BSD-2-Clause-Patent
// Single-slot completion policy. Port supplies ordered MMIO, invalidate-only
// descriptor reads, a monotonic deadline and bounded pacing. No resubmission.
enum class UfsTransferEnd { Completed, Fatal, Timeout };
struct UfsTransferPoll {
  uint32_t polls = 0, doorbellSeen = 0, interruptSeen = 0, ocs = 15;
};
static constexpr uint32_t kUfsFatalStatus = 0x71880U;
// UniXNU-piano 2026-11-29 (ufs-ahit, RootRecover.h): two IS bits the controller never sets (31, 30 are reserved in UFSHCI 4.0) that a
// port's interrupt() may add to what it read: the link is broken by the auto-hibernate / UIC error rule (Broken), or a link recovery
// took this command's doorbell away and it must be rung again (Requeue). Both end the poll as Fatal does; never written to IE.
static constexpr uint32_t kUfsSyntheticBroken = 1U << 31, kUfsSyntheticRequeue = 1U << 30;
static constexpr uint32_t kUfsSyntheticStatus = kUfsSyntheticBroken | kUfsSyntheticRequeue;

template <class Port>
static UfsTransferEnd pollUfsTransfer(Port &port, UfsTransferPoll &state)
{
  for (;;) {
    ++state.polls;
    uint32_t doorbell = port.doorbell();
    state.doorbellSeen |= doorbell;
    state.interruptSeen |= port.interrupt();
    if (state.interruptSeen & (kUfsFatalStatus | kUfsSyntheticStatus)) return UfsTransferEnd::Fatal;
    if (!(doorbell & 1)) {
      state.ocs = port.completedOcs();
      // A zero doorbell alone does not prove that this command was accepted.
      // Also allow a completion so fast that software never observes DB=1.
      if (state.ocs != 15) return UfsTransferEnd::Completed;
    }
    if (port.expired()) return UfsTransferEnd::Timeout;
    port.delay();
  }
}
