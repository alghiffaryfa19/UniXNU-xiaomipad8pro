// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpComboPhy.h"
#include "DpStream.h"
#include "PianoUsbComboLease.h"
#include "PianoUsbcContract.h"

namespace pianodp {

struct DpBoardIo {
  DpMmioOps mmio;
  bool (*railsReady)(void *);
  bool (*voteMmcx)(void *, bool);
  bool (*gccLock)(void *);
  void (*gccUnlock)(void *);
};

// All callbacks run on the DP port worker. The register journal records only
// this client's changes and stops unwinding at the first unverified restore.
class DpSm8750 {
 public:
  DpSm8750(DpBoardIo io, PianoUsbComboLease &lease) : io_(io), lease_(lease) {}
  DpComboOps ops();
  bool startStream(DpLink, uint32_t pixelHz, const DpMsaTu &);
  bool stopStream();

 private:
  struct Change {
    uint64_t reg;
    uint32_t mask, saved;
    uint64_t rcg;
  };
  struct Journal {
    Change changes[20];
    unsigned count = 0;
  };

  DpBoardIo io_;
  PianoUsbComboLease &lease_;
  DpComboMode mode_ = DpComboMode::UsbOnly;
  bool flipped_ = false, pipePresent_ = false, inheritedUsb3_ = false, ownsDp_ = false;
  bool domainRaised_ = false, mmcxAttempted_ = false, dioTouched_ = false, dioBusHeld_ = false;
  Journal journals_[unsigned(DpResource::Count)]{};
  uint32_t enabled_ = 0;
  Journal pixel_{}, stream_{};
  bool pixelUpdate_ = false;

  bool claim(DpComboMode mode, bool flipped);
  void unclaim();
  bool acquire(DpResource resource, uint32_t hz);
  bool ready(DpResource resource) const;
  bool release(DpResource resource);
  bool qmpDomain(Journal &journal);
  bool qmpClocks(Journal &journal);
  bool dioBus(Journal &journal);
  bool auxClocks(Journal &journal);
  bool linkClocks(Journal &journal, uint32_t hz);
  bool readDio(uint8_t dev, uint8_t reg, uint8_t &value);
  bool writeDio(uint8_t dev, uint8_t reg, uint8_t value);
  bool dioCommand(unsigned opcode, unsigned flags, unsigned length, uint32_t data);
  bool stopDio();
  bool usbParked();
  bool pipeOnUtmi();
  bool usb3Ready() const;
  bool qmpOn() const;
  bool dispOn() const;
  bool auxClocked() const;
  bool pulseDpReset(Journal &journal, uint64_t reg, uint32_t mask);
  bool dioOn() const;
  bool wait(uint64_t reg, uint32_t mask, uint32_t value, unsigned attempts = 100) const;
  bool updateRcg(uint64_t cmd) const;
  bool set(Journal &journal, uint64_t reg, uint32_t mask, uint32_t value, uint64_t rcg = 0);
  bool restore(Journal &journal);
  bool accessible(uint64_t address) const;

  uint32_t read(uint64_t reg) const { return io_.mmio.read(reg); }
  void write(uint64_t reg, uint32_t val) const { io_.mmio.write(reg, val); }
  void delay(unsigned us) const { io_.mmio.delay(us); }
};

} // namespace pianodp
