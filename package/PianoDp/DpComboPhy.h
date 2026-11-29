// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpLinkRegs.h"
#include "DpPort.h"
#include "DpQmpPhy.h"

namespace pianodp {

enum class DpComboMode : uint8_t { UsbOnly = 1, Dp4LaneOnly = 2, Usb3PlusDp2Lane = 3 };
enum class DpResource : uint8_t { UsbGlue, QmpDomain, QmpClocks, DioBus, AuxClocks, LinkClocks, Count };

struct DpComboOps {
  DpMmioOps mmio;
  // Reserve the board port, verify USB ownership and keep the exclusion until
  // unclaim. In D/F the provider pins the existing USB3 PHY state.
  bool (*claim)(void *, DpComboMode, bool reversed);
  void (*unclaim)(void *);
  // release() is called even after a partial acquire. It returns false when
  // restoration cannot be verified. The arbiter then retains the claim.
  // QmpClocks covers DP_COM and the DP PHY. UsbGlue covers the DWC3 QSCRATCH
  // gate. AuxClocks covers the display domain, AHB and AUX. LinkClocks covers
  // LINK and LINK_INTF.
  // LinkClocks gets the QMP link clock rate in Hz, all other resources get 0.
  bool (*acquire)(void *, DpResource, uint32_t);
  bool (*ready)(void *, DpResource);
  bool (*release)(void *, DpResource);
  bool (*readDio)(void *, uint8_t address, uint8_t reg, uint8_t &value);
  bool (*writeDio)(void *, uint8_t address, uint8_t reg, uint8_t value);
  // A powered-off USB controller needs no UTMI PIPE switch.
  bool (*pipePresent)(void *) = nullptr;
};

class DpAuxEngine;

// One arbiter per combo PHY. The engine's worker serializes operations within
// its lease. The atomic lease excludes a second engine, even during callbacks.
class DpComboPhy {
 public:
  explicit DpComboPhy(DpComboOps ops) : ops_(ops) {}
  DpComboPhy(const DpComboPhy &) = delete;
  DpComboPhy &operator=(const DpComboPhy &) = delete;

  DpComboMode mode() const { return DpComboMode(__atomic_load_n(&mode_, __ATOMIC_ACQUIRE)); }
  // The DIO4485 route of the next begin() in pin C/E (DpPort.h dioRoute). Set from the port worker between leases.
  void keepUsb2(bool on) { keepUsb2_ = on; }
  bool keepsUsb2() const { return keepUsb2_; }

 private:
  friend class DpAuxEngine;
  DpComboOps ops_;
  bool leased_ = false;
  uint8_t mode_ = uint8_t(DpComboMode::UsbOnly);
  bool claimed_ = false, reversed_ = false, phyOn_ = false, keepUsb2_ = false;
  bool routeDirty_ = false, pipeDirty_ = false, comDirty_ = false;
  uint8_t savedDioEnable_ = 0, savedDioSelect_ = 0;
  uint32_t acquired_ = 0, savedPipe_ = 0, savedMode_ = 0, savedTypec_ = 0, savedReset_ = 0;
  uint32_t savedComPower_ = 0, savedComReset_ = 0, savedSwi_ = 0;
  DpComboMode requestedMode_ = DpComboMode::UsbOnly;
  DpLink link_{};

  bool begin(unsigned level, const PinInfo &pin, bool reversed, const DpTrainingTicket *ticket);
  bool end();
  bool acquire(DpResource resource, const DpTrainingTicket *ticket, uint32_t hz = 0);
  bool release(DpResource resource);
  bool route(uint8_t enable, uint8_t select, const DpTrainingTicket *ticket = nullptr);
  bool selectPipe(uint32_t bits, const DpTrainingTicket *ticket = nullptr);
  bool powerOff();
  bool setPhy(DpLink link, DpDrive drive, const DpTrainingTicket *ticket);
};

} // namespace pianodp
