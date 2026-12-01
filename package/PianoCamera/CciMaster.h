// SPDX-License-Identifier: GPL-2.0-or-later
// CCI0 master 1 on piano: reset, timing, and polled command queues for the rear sensor and its focus actuator.
// No interrupt is attached. tests/camera_host.cpp models queue execution, both slave addresses, and recovery.
//
// The protocol, from the specification (CameraHw.h "CCI"; Linux's i2c-qcom-cci.c read as facts, nothing copied):
//   init    the IRQ mask (master 1's done/report/error bits, the reset and halt acknowledgements), the reset of the whole
//           controller (RESET_CMD, RST_DONE within 100 ms), then master 1's five timing words
//   write   queue 0: SET_PARAM (7-bit address << 4), WRITE (count << 4) followed by the bytes packed four to a word after the
//           command byte, REPORT with its IRQ bit; EXEC_WORD_CNT := CUR_WORD_CNT; QUEUE_START bit (2 m + q); Q0_REPORT
//   read    first a write of the register address (queue 0), then queue 1: SET_PARAM, READ (count << 4); QUEUE_START; RD_DONE;
//           READ_BUF_LEVEL words (count / 4 + 1) from READ_DATA: the first byte is the address, then the data
//   errors  any of master 1's error bits (NACK on either queue among them): HALT_REQ for master 1, its HALT_ACK, then master 1's
//           reset (RESET_CMD m1 mask) and RST_DONE; the transfer fails. The image sensor uses the legacy 100 ms waits.
//           Actuator writes advance the same queue and the master-local recovery in short phases from the frame worker.
#pragma once
#include <stdint.h>
#include "CameraHw.h"

namespace pianocamera {

enum class CciResult : uint8_t { ok, nack, error, timeout, resetTimeout, queueBusy, tooLong, notReady, badRead, pending };
inline const char *cciName(CciResult r)
{
  switch (r) {
  case CciResult::ok: return "ok";
  case CciResult::nack: return "no ack";
  case CciResult::error: return "bus error";
  case CciResult::timeout: return "queue timeout";
  case CciResult::resetTimeout: return "reset timeout";
  case CciResult::queueBusy: return "queue not empty";
  case CciResult::tooLong: return "transfer too long";
  case CciResult::notReady: return "not initialised";
  case CciResult::badRead: return "read count mismatch";
  case CciResult::pending: return "pending";
  }
  return "?";
}

struct CciIo {
  void *ctx = nullptr;
  uint32_t (*rd)(void *ctx, uint32_t off) = nullptr;                          // CCI0 + off
  void (*wr)(void *ctx, uint32_t off, uint32_t value, const char *what) = nullptr;
  void (*udelay)(void *ctx, unsigned us) = nullptr;
};

class CciMaster {
  enum class Transfer { sensor, auxiliary };

 public:
  explicit CciMaster(const CciIo &io) : io_(io) {}
  uint32_t version = 0, lastStatus = 0;
  unsigned transfers = 0, failures = 0, resets = 0;
  bool ready = false;

  CciResult init(const CciTiming &t)
  {
    version = io_.rd(io_.ctx, kCciHwVersion);
    const unsigned m = kCciMaster;
    io_.wr(io_.ctx, kCciIrqMask, cciRdDone(m) | cciQReport(m, 0) | cciQReport(m, 1) | kCciRstDone | cciHaltAck(m) | cciErrors(m),
           "CCI IRQ mask: master 1 done/report/error, reset and halt acknowledgements");
    clearIrq(0xffffffffu);
    io_.wr(io_.ctx, kCciResetCmd, kCciResetAll, "CCI RESET_CMD: the whole controller");
    if (!waitBits(kCciRstDone)) return CciResult::resetTimeout;
    clearIrq(lastStatus);
    io_.wr(io_.ctx, cciSclCtl(m), uint32_t(t.thigh) << 16 | t.tlow, "CCI M1 SCL_CTL: thigh, tlow");
    io_.wr(io_.ctx, cciSdaCtl0(m), uint32_t(t.tsuSto) << 16 | t.tsuSta, "CCI M1 SDA_CTL_0: tsu_sto, tsu_sta");
    io_.wr(io_.ctx, cciSdaCtl1(m), uint32_t(t.thdDat) << 16 | t.thdSta, "CCI M1 SDA_CTL_1: thd_dat, thd_sta");
    io_.wr(io_.ctx, cciSdaCtl2(m), t.tbuf, "CCI M1 SDA_CTL_2: tbuf");
    io_.wr(io_.ctx, cciMiscCtl(m), uint32_t(t.stretch) << 8 | uint32_t(t.trdhld) << 4 | t.tsp, "CCI M1 MISC_CTL: stretch, trdhld, tsp");
    ready = true;
    return CciResult::ok;
  }

  // Writes `count` (1..kCciMaxWrite) bytes to the device at 7-bit `address` (a register write is its address bytes, then the value).
  CciResult write(uint8_t address, const uint8_t *bytes, unsigned count) { return write(address, bytes, count, Transfer::sensor); }

  // Auxiliary device on the same wire as the image sensor. The frame worker
  // owns both queues and advances at most one phase per call, without waiting
  // for I2C, halt, or reset. Sensor transactions are excluded until idle.
  static constexpr unsigned kAuxPhaseUs = 2000;
  uint32_t auxStatus = 0, auxCount = 0, auxCmd = 0;
  bool auxPending() const { return phase_ != Phase::idle; }
  CciResult startAuxWrite(uint8_t address, const uint8_t *bytes, unsigned count, uint64_t now)
  {
    if (!ready) return CciResult::notReady;
    if (auxPending()) return CciResult::queueBusy;
    if (!count || count > kCciMaxWrite) return CciResult::tooLong;
    const uint32_t status = auxIrq();
    if (!queuesEmpty() || (status & cciErrors(kCciMaster))) return startAuxRecovery(CciResult::queueBusy, status, now);
    clearIrq(status);
    ++transfers;
    loadWrite(address, bytes, count);
    startQueue(0);
    phase_ = Phase::transfer;
    deadline_ = now + kAuxPhaseUs;
    return CciResult::pending;
  }
  CciResult pollAux(uint64_t now)
  {
    const unsigned m = kCciMaster;
    const uint32_t status = auxIrq();
    switch (phase_) {
    case Phase::idle: return CciResult::notReady;
    case Phase::transfer:
      if (status & cciErrors(m)) return startAuxRecovery(transferError(status), status, now);
      if ((status & cciQReport(m, 0)) && queuesEmpty()) {
        clearIrq(status);
        phase_ = Phase::idle;
        return CciResult::ok;
      }
      if (now >= deadline_) return startAuxRecovery(CciResult::timeout, status, now);
      break;
    case Phase::halt:
      if ((status & cciHaltAck(m)) || now >= deadline_) {
        clearIrq(status);
        io_.wr(io_.ctx, kCciResetCmd, kCciResetM1, "CCI RESET_CMD: master 1");
        phase_ = Phase::reset;
        deadline_ = now + kAuxPhaseUs;
      }
      break;
    case Phase::reset:
      if ((status & kCciRstDone) && queuesEmpty()) {
        clearIrq(status);
        phase_ = Phase::idle;
        return auxFailure_;
      }
      if (now >= deadline_) {
        clearIrq(status);
        phase_ = Phase::idle;
        ready = false;
        return CciResult::resetTimeout;
      }
      break;
    }
    return CciResult::pending;
  }

  // Reads `count` (1..kCciMaxRead) bytes at 7-bit `address` after writing the register address (regBytes 1 or 2, big-endian).
  CciResult readReg(uint8_t address, uint16_t reg, unsigned regBytes, uint8_t *out, unsigned count)
  {
    return readReg(address, reg, regBytes, out, count, Transfer::sensor);
  }
  // Only used after live frame delivery has stopped. Use the short auxiliary
  // deadlines for both queues and preserve the other master's IRQ status.
  CciResult readAuxReg(uint8_t address, uint8_t reg, uint8_t *out, unsigned count)
  {
    return readReg(address, reg, 1, out, count, Transfer::auxiliary);
  }

  // Restore the IRQ mask after the session has drained its transfers.
  void quiesce(uint32_t mask)
  {
    io_.wr(io_.ctx, kCciIrqMask, mask, "CCI IRQ mask: as found");
    clearIrq(io_.rd(io_.ctx, kCciIrqStatus));
    ready = false;
  }

 private:
  enum class Phase : uint8_t { idle, transfer, halt, reset };
  Phase phase_ = Phase::idle;
  uint64_t deadline_ = 0;
  CciResult auxFailure_ = CciResult::ok;

  CciResult write(uint8_t address, const uint8_t *bytes, unsigned count, Transfer transfer)
  {
    if (!ready) return CciResult::notReady;
    if (auxPending()) return CciResult::queueBusy;
    if (!count || count > kCciMaxWrite) return CciResult::tooLong;
    ++transfers;
    const unsigned m = kCciMaster, q = 0;
    if (io_.rd(io_.ctx, cciCurCount(m, q))) return fail(CciResult::queueBusy);
    loadWrite(address, bytes, count);
    return run(q, cciQReport(m, q), transfer);
  }
  CciResult readReg(uint8_t address, uint16_t reg, unsigned regBytes, uint8_t *out, unsigned count, Transfer transfer)
  {
    if (!count || count > kCciMaxRead || !regBytes || regBytes > 2) return CciResult::tooLong;
    const uint8_t a[2] = {uint8_t(regBytes == 2 ? reg >> 8 : reg), uint8_t(reg)};
    CciResult r = write(address, a, regBytes, transfer);
    if (r != CciResult::ok) return r;
    ++transfers;
    const unsigned m = kCciMaster, q = 1;
    if (io_.rd(io_.ctx, cciCurCount(m, q))) return fail(CciResult::queueBusy);
    load(q, kCciSetParam | uint32_t(address & 0x7f) << 4, "CCI M1 Q1: SET_PARAM address");
    load(q, kCciRead | count << 4, "CCI M1 Q1: READ count");
    r = run(q, cciRdDone(m), transfer);
    if (r != CciResult::ok) return r;
    const unsigned words = io_.rd(io_.ctx, cciReadLevel(m)), want = count / 4 + 1;
    if (words != want) {
      for (unsigned i = 0; i < words && i < 8; ++i) (void)io_.rd(io_.ctx, cciReadData(m));   // drain what is there
      return fail(CciResult::badRead);
    }
    unsigned at = 0;
    bool first = true;
    for (unsigned w = 0; w < words; ++w) {
      const uint32_t v = io_.rd(io_.ctx, cciReadData(m));
      for (unsigned b = 0; b < 4 && at < count; ++b) {
        if (first) {
          first = false;   // the address byte
          continue;
        }
        out[at++] = uint8_t(v >> (8 * b));
      }
    }
    return CciResult::ok;
  }

  void load(unsigned q, uint32_t word, const char *what) { io_.wr(io_.ctx, cciLoad(kCciMaster, q), word, what); }
  void loadWrite(uint8_t address, const uint8_t *bytes, unsigned count)
  {
    load(0, kCciSetParam | uint32_t(address & 0x7f) << 4, "CCI M1 Q0: SET_PARAM address");
    uint8_t packed[12] = {uint8_t(kCciWrite | count << 4)};
    for (unsigned i = 0; i < count; ++i) packed[1 + i] = bytes[i];
    for (unsigned i = 0; i < count + 1; i += 4)
      load(0, uint32_t(packed[i]) | uint32_t(packed[i + 1]) << 8 | uint32_t(packed[i + 2]) << 16 | uint32_t(packed[i + 3]) << 24,
           "CCI M1 Q0: WRITE command and data");
    load(0, kCciReport | kCciReportIrq, "CCI M1 Q0: REPORT");
  }
  uint32_t auxIrq()
  {
    const unsigned m = kCciMaster;
    return io_.rd(io_.ctx, kCciIrqStatus) & (cciErrors(m) | cciQReport(m, 0) | cciQReport(m, 1) | cciRdDone(m) |
                                            cciHaltAck(m) | kCciRstDone);
  }
  bool queuesEmpty()
  {
    return !io_.rd(io_.ctx, cciCurCount(kCciMaster, 0)) && !io_.rd(io_.ctx, cciCurCount(kCciMaster, 1));
  }
  CciResult startAuxRecovery(CciResult why, uint32_t status, uint64_t now)
  {
    const unsigned m = kCciMaster;
    auxStatus = status;
    auxCount = io_.rd(io_.ctx, cciCurCount(m, 0));
    auxCmd = io_.rd(io_.ctx, cciCurCmd(m, 0));
    auxFailure_ = fail(why);
    ++resets;
    clearIrq(status);
    io_.wr(io_.ctx, kCciHaltReq, 1u << m, "CCI HALT_REQ: master 1");
    phase_ = Phase::halt;
    deadline_ = now + kAuxPhaseUs;
    return CciResult::pending;
  }
  static CciResult transferError(uint32_t status)
  {
    const unsigned m = kCciMaster;
    if (status & (cciNack(m, 0) | cciNack(m, 1))) return CciResult::nack;
    return (status & cciErrors(m)) ? CciResult::error : CciResult::timeout;
  }
  void clearIrq(uint32_t bits)
  {
    io_.wr(io_.ctx, kCciIrqClear, bits, "CCI IRQ clear");
    io_.wr(io_.ctx, kCciIrqGlobalClear, 1, "CCI IRQ global clear");
  }
  // Polls the IRQ status for any of `bits` (or master 1's errors). lastStatus gets the word.
  bool waitBits(uint32_t bits, Transfer transfer = Transfer::sensor)
  {
    const unsigned timeoutUs = transfer == Transfer::auxiliary ? kAuxPhaseUs : kCciTimeoutMs * 1000;
    for (unsigned waited = 0;; waited += 10) {
      lastStatus = transfer == Transfer::auxiliary ? auxIrq() : io_.rd(io_.ctx, kCciIrqStatus);
      if (lastStatus & (bits | cciErrors(kCciMaster))) return (lastStatus & bits) && !(lastStatus & cciErrors(kCciMaster));
      if (waited >= timeoutUs) return false;
      io_.udelay(io_.ctx, 10);
    }
  }
  void startQueue(unsigned q)
  {
    const unsigned m = kCciMaster;
    io_.wr(io_.ctx, cciExecCount(m, q), io_.rd(io_.ctx, cciCurCount(m, q)), "CCI M1: EXEC_WORD_CNT := CUR_WORD_CNT");
    io_.wr(io_.ctx, kCciQueueStart, 1u << (2 * m + q), "CCI QUEUE_START");
  }
  CciResult run(unsigned q, uint32_t doneBit, Transfer transfer)
  {
    startQueue(q);
    const bool done = waitBits(doneBit, transfer);
    const uint32_t status = lastStatus;
    clearIrq(status);
    if (done) return CciResult::ok;
    const CciResult why = transferError(status);
    const bool reset = recover(transfer);
    if (transfer == Transfer::auxiliary && (!reset || !queuesEmpty())) ready = false;
    lastStatus = status;
    return fail(why);
  }
  // Master 1 halted, then reset (as Linux's interrupt handler and timeout path do).
  bool recover(Transfer transfer)
  {
    ++resets;
    const unsigned m = kCciMaster;
    io_.wr(io_.ctx, kCciHaltReq, 1u << m, "CCI HALT_REQ: master 1");
    waitBits(cciHaltAck(m), transfer);
    clearIrq(lastStatus);
    io_.wr(io_.ctx, kCciResetCmd, kCciResetM1, "CCI RESET_CMD: master 1");
    const bool reset = waitBits(kCciRstDone, transfer);
    clearIrq(lastStatus);
    return reset;
  }
  CciResult fail(CciResult r)
  {
    ++failures;
    return r;
  }

  CciIo io_;
};

}  // namespace pianocamera
