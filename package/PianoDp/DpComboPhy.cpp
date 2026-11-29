// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpComboPhy.h"
#include "UsbHostHw.h"

namespace pianodp {
namespace {

using pianousbhost::kQmp;
static_assert(piano_dp_qmp_dp_com == 0 && piano_dp_qmp_serdes == kQmpDpSerdes &&
              piano_dp_qmp_tx_a == kQmpDpTxA && piano_dp_qmp_tx_b == kQmpDpTxB &&
              piano_dp_qmp_dp_phy == kQmpDpPhy && piano_dp_qmp_vco_div == kDpPhyVcoDiv);
constexpr uint64_t kPhy = kQmp + kQmpDpPhy;
constexpr uint64_t kSerdes = kQmp + kQmpDpSerdes;
constexpr uint64_t kMode = kQmp + pianousbhost::kDpComPhyMode;
constexpr uint64_t kTypec = kQmp + pianousbhost::kDpComTypec;
constexpr uint64_t kReset = kQmp + pianousbhost::kDpComResetOvrd;
constexpr uint64_t kComPower = kQmp + pianousbhost::kDpComPowerDown;
constexpr uint64_t kComReset = kQmp + pianousbhost::kDpComSwReset;
constexpr uint64_t kSwi = kQmp + pianousbhost::kDpComSwi;
constexpr uint32_t kModeMask = 7; // USB3, DP and USB4 mode bits.
constexpr uint32_t kTypecMask = pianousbhost::kTypecPortSelectMux | pianousbhost::kTypecPortSelectVal;
constexpr uint32_t kResetMask = kOvrdDpReset | kOvrdDpResetMux;
constexpr uint32_t kUsbResetMask = kOvrdUsbReset | kOvrdUsbResetMux;
constexpr uint64_t kPipeCfg = pianohw::kQscratch + pianohw::kQsGeneralCfg;
constexpr uint32_t kPipeSelect = pianohw::kQsPipeUtmiClkSel | pianohw::kQsPipe3PhystatusSw;
constexpr uint32_t kPipeDisable = pianohw::kQsPipeUtmiClkDis;
constexpr uint32_t kPipeMask = kPipeSelect | kPipeDisable;
constexpr uint8_t kDioEnableReg = 4, kDioSelectReg = 5;
constexpr uint32_t kPhyAuxPower = kPdPwrdn | kPdAux | kPdPll | kPdClamp;
// SM8750 uses the v8 serdes/TX layout with the v4 DP PHY programming model.
constexpr uint32_t kSerdesBias = 0x0dc, kSerdesResetSm = 0x118;
constexpr uint32_t kPhyIrqMask = 0x54, kPhyLaneCtl01 = 0x78, kPhyLaneCtl23 = 0x9c;
constexpr uint32_t kTxBias = 0x54, kTxHighZ = 0x58, kTxPolarity = 0x5c, kTxCursorMux = 0x20;
constexpr uint64_t kTxBanks[] = {kQmp + kQmpDpTxA, kQmp + kQmpDpTxB};

constexpr uint32_t resourceBit(DpResource resource) { return 1u << unsigned(resource); }

template <typename T>
void program(const DpMmioOps &io, uint64_t base, const T &words)
{
  for (const auto &word : words) io.write(base + word.offset, word.value);
}

} // namespace

bool DpComboPhy::acquire(DpResource resource, const DpTrainingTicket *ticket, uint32_t hz)
{
  auto &io = ops_.mmio;
  if (ticket && !ticket->current()) return false;
  acquired_ |= resourceBit(resource);
  if (!ops_.acquire(io.context, resource, hz)) return false;
  for (unsigned i = 0; i <= 20; ++i) {
    if (ticket && !ticket->current()) return false;
    if (ops_.ready(io.context, resource)) return true;
    if (i != 20) io.delay(500);
  }
  return false;
}

bool DpComboPhy::release(DpResource resource)
{
  if (!(acquired_ & resourceBit(resource))) return true;
  if (!ops_.release(ops_.mmio.context, resource)) return false;
  acquired_ &= ~resourceBit(resource);
  return true;
}

bool DpComboPhy::route(uint8_t enable, uint8_t select, const DpTrainingTicket *ticket)
{
  auto &io = ops_.mmio;
  const uint8_t address = pianousbhost::kMuxAddress;
  uint8_t previous = 0;
  if (!ops_.readDio(io.context, address, kDioEnableReg, previous)) return false;
  if (ticket && !ticket->current()) return false;
  routeDirty_ = true;
  const uint8_t disabled = uint8_t(previous & ~kDioSbu);
  uint8_t actualEnable = 0, actualSelect = 0;
  if (!ops_.writeDio(io.context, address, kDioEnableReg, disabled) ||
      !ops_.readDio(io.context, address, kDioEnableReg, actualEnable) || actualEnable != disabled) return false;
  io.delay(35);
  if (ticket && !ticket->current()) return false;
  if (!ops_.writeDio(io.context, address, kDioSelectReg, select) ||
      !ops_.readDio(io.context, address, kDioSelectReg, actualSelect) || actualSelect != select ||
      (ticket && !ticket->current()) ||
      !ops_.writeDio(io.context, address, kDioEnableReg, enable)) return false;
  if (enable & kDioSbu) io.delay(15);
  return ops_.readDio(io.context, address, kDioEnableReg, actualEnable) && actualEnable == enable;
}

bool DpComboPhy::selectPipe(uint32_t bits, const DpTrainingTicket *ticket)
{
  auto &io = ops_.mmio;
  const auto readCfg = [&] {
    return ops_.ready(io.context, DpResource::UsbGlue) ? io.read(kPipeCfg) : UINT32_MAX;
  };
  uint32_t cfg = readCfg();
  if (cfg == UINT32_MAX) return false;
  if ((cfg & kPipeMask) == bits) return true;

  pipeDirty_ = true;
  io.write(kPipeCfg, cfg | kPipeDisable);
  io.delay(100);
  if (ticket && !ticket->current()) return false;
  cfg = readCfg();
  if (cfg == UINT32_MAX) return false;
  io.write(kPipeCfg, (cfg & ~kPipeSelect) | (bits & kPipeSelect));
  io.delay(100);
  if (ticket && !ticket->current()) return false;
  cfg = readCfg();
  if (cfg == UINT32_MAX) return false;
  io.write(kPipeCfg, (cfg & ~kPipeDisable) | (bits & kPipeDisable));
  cfg = readCfg();
  return cfg != UINT32_MAX && (cfg & kPipeMask) == bits;
}

// A lease covers begin through end, including rollback after a failed checkpoint.
bool DpComboPhy::begin(unsigned level, const PinInfo &pin, bool reversed, const DpTrainingTicket *ticket)
{
  auto &io = ops_.mmio;
  if (level <= 1 || !pin.supported || (ticket && !ticket->current()) || !io.valid() || !ops_.claim || !ops_.unclaim ||
      !ops_.acquire || !ops_.ready || !ops_.release || !ops_.readDio || !ops_.writeDio) return false;

  const auto mode = DpComboMode(pin.qmpMode);
  if (!ops_.claim(io.context, mode, reversed)) return false;
  claimed_ = true;
  requestedMode_ = mode;
  reversed_ = reversed;
  const bool four = mode == DpComboMode::Dp4LaneOnly;
  if ((four && !acquire(DpResource::UsbGlue, ticket)) ||
      !acquire(DpResource::QmpDomain, ticket) || !acquire(DpResource::QmpClocks, ticket) ||
      !acquire(DpResource::DioBus, ticket)) return false;

  savedMode_ = io.read(kMode);
  savedTypec_ = io.read(kTypec);
  savedReset_ = io.read(kReset);
  // The provider must hand over a USB-only or idle block. Refuse USB4 and an
  // existing DP route even if the provider granted the lease.
  if (savedMode_ == UINT32_MAX || savedTypec_ == UINT32_MAX || savedReset_ == UINT32_MAX ||
      (savedMode_ & kModeMask & ~pianousbhost::kPhyModeUsb3)) return false;
  if (four) {
    savedComPower_ = io.read(kComPower);
    savedComReset_ = io.read(kComReset);
    savedSwi_ = io.read(kSwi);
    if (savedComPower_ == UINT32_MAX || savedComReset_ == UINT32_MAX || savedSwi_ == UINT32_MAX) return false;
  }
  const uint8_t address = pianousbhost::kMuxAddress;
  if (!ops_.readDio(io.context, address, kDioEnableReg, savedDioEnable_) ||
      !ops_.readDio(io.context, address, kDioSelectReg, savedDioSelect_)) return false;

  if (!acquire(DpResource::AuxClocks, ticket) || (ticket && !ticket->current())) return false;
  if (four && (!ops_.pipePresent || ops_.pipePresent(io.context))) {
    if (!ops_.ready(io.context, DpResource::UsbGlue)) return false;
    const uint32_t cfg = io.read(kPipeCfg);
    if (cfg == UINT32_MAX) return false;
    savedPipe_ = cfg & kPipeMask;
    if (!selectPipe(kPipeSelect, ticket)) return false;
  }

  if (ticket && !ticket->current()) return false;
  comDirty_ = true;
  const uint32_t resetMask = kResetMask | (four ? kUsbResetMask : 0);
  if (four) io.update(kComPower, 1, 1);
  io.update(kReset, resetMask, resetMask);
  io.update(kTypec, kTypecMask, pianousbhost::kTypecPortSelectMux |
                               (reversed ? pianousbhost::kTypecPortSelectVal : 0));
  io.update(kMode, kModeMask, pin.qmpMode);
  io.update(kReset, kResetMask, 0);
  if (four) {
    io.update(kSwi, 3, 0);
    io.update(kComReset, 1, 0);
  }
  if ((io.read(kMode) & kModeMask) != pin.qmpMode ||
      (io.read(kTypec) & kTypecMask) != (pianousbhost::kTypecPortSelectMux | unsigned(reversed)) ||
      (io.read(kReset) & resetMask) != (four ? kUsbResetMask : 0)) return false;
  if (four) {
    const uint32_t power = io.read(kComPower);
    if (power == UINT32_MAX || !(power & 1) || (io.read(kComReset) & 1) || (io.read(kSwi) & 3)) return false;
  }
  if (ticket && !ticket->current()) return false;
  io.write(kPhy + kDpPhyPdCtl, kPhyAuxPower | kPdPsr);
  phyOn_ = true;
  io.write(kPhy + kDpPhyMode, reversed ? 0x4c : 0x5c);
  io.write(kSerdes + kSerdesBias, 0x17);
  program(io, kPhy, piano_dp_qmp_aux_dp_phy);
  io.write(kPhy + kPhyIrqMask, 0x1f);
  if (io.read(kPhy + kDpPhyPdCtl) != (kPhyAuxPower | kPdPsr) ||
      !route(dioRoute(pin, keepUsb2_).dioEnable, dioSelect(dioRoute(pin, keepUsb2_), reversed), ticket)) return false;

  __atomic_store_n(&mode_, uint8_t(mode), __ATOMIC_RELEASE);
  return true;
}

bool DpComboPhy::powerOff()
{
  auto &io = ops_.mmio;
  if (phyOn_ && !ops_.ready(io.context, DpResource::QmpClocks)) return false;
  if (link_.lanes) {
    for (uint64_t tx : kTxBanks) {
      io.write(tx + piano_dp_qmp_tx_swing, 0);
      io.write(tx + piano_dp_qmp_tx_pre_emphasis, 0);
    }
  }
  if (phyOn_) {
    io.write(kPhy + kDpPhyPdCtl, kPdPoweredOff);
    if (io.read(kPhy + kDpPhyPdCtl) != kPdPoweredOff) return false;
  }
  phyOn_ = false;
  link_ = {};
  return true;
}

bool DpComboPhy::end()
{
  auto &io = ops_.mmio;
  if (!release(DpResource::LinkClocks) || !powerOff()) return false;

  if (comDirty_) {
    if (!ops_.ready(io.context, DpResource::QmpClocks)) return false;
    const bool four = requestedMode_ == DpComboMode::Dp4LaneOnly;
    const uint32_t resetMask = kResetMask | (four ? kUsbResetMask : 0);
    io.update(kReset, resetMask, resetMask);
    io.update(kMode, kModeMask, savedMode_);
    io.update(kTypec, kTypecMask, savedTypec_);
    if (four) {
      io.update(kSwi, 3, savedSwi_);
      io.update(kComReset, 1, savedComReset_);
      io.update(kComPower, 1, savedComPower_);
    }
    io.update(kReset, resetMask, savedReset_);
    if (io.read(kMode) != savedMode_ || io.read(kTypec) != savedTypec_ || io.read(kReset) != savedReset_ ||
        (four && (io.read(kSwi) != savedSwi_ || io.read(kComReset) != savedComReset_ ||
                  io.read(kComPower) != savedComPower_))) return false;
    comDirty_ = false;
  }
  // Retain the claim and required clocks if a shared setting could not be restored.
  if (routeDirty_ && !route(savedDioEnable_, savedDioSelect_)) return false;
  routeDirty_ = false;
  if (pipeDirty_ && !selectPipe(savedPipe_)) return false;
  pipeDirty_ = false;

  if (!release(DpResource::AuxClocks) || !release(DpResource::DioBus) || !release(DpResource::QmpClocks) ||
      !release(DpResource::QmpDomain) || !release(DpResource::UsbGlue)) return false;
  if (claimed_) ops_.unclaim(io.context);
  claimed_ = false;
  __atomic_store_n(&mode_, uint8_t(DpComboMode::UsbOnly), __ATOMIC_RELEASE);
  __atomic_clear(&leased_, __ATOMIC_RELEASE);
  return true;
}

bool DpComboPhy::setPhy(DpLink link, DpDrive drive, const DpTrainingTicket *ticket)
{
  DpQmpPhySettings settings;
  if ((ticket && !ticket->current()) || !validDpLaneCount(link.lanes) || !lookupDpQmpPhy(link.rateKhz, drive, settings) ||
      link.lanes > (mode() == DpComboMode::Usb3PlusDp2Lane ? 2u : 4u)) return false;

  auto &io = ops_.mmio;
  if (link.rateKhz != link_.rateKhz || link.lanes != link_.lanes) {
    if (link_.lanes) {
      if (!release(DpResource::LinkClocks) || !powerOff()) return false;
    }

    const uint32_t pair = reversed_ ? kPdLane01 : kPdLane23;
    io.write(kPhy + kDpPhyPdCtl, kPhyAuxPower | (link.lanes == 4 ? kPdLane01 | kPdLane23 : pair));
    phyOn_ = true;
    io.write(kPhy + kDpPhyCfg1, 0x0f);
    io.write(kPhy + kPhyLaneCtl01, 5);
    io.write(kPhy + kPhyLaneCtl23, 5);
    io.write(kPhy + kDpPhyVcoDiv, settings.rate->vco_div);

    program(io, kSerdes, piano_dp_qmp_serdes_common);
    for (unsigned i = 0; i < settings.rate->serdes_count; ++i) {
      const auto &word = settings.rate->serdes[i];
      io.write(kSerdes + word.offset, word.value);
    }
    for (uint64_t tx : kTxBanks) program(io, tx, piano_dp_qmp_tx_shared);

    // Start the PLL, synchronize the DP PHY, then enable its lane drivers.
    constexpr uint8_t cfgStart[] = {0x01, 0x05, 0x01, 0x09};
    for (uint8_t cfg : cfgStart) io.write(kPhy + kDpPhyCfg, cfg);
    io.write(kSerdes + kSerdesResetSm, 0x20);
    if (!io.waitSet(kSerdes + kSerdesCReadyStatus, kCReady, 500, 20, ticket) ||
        !io.waitSet(kSerdes + kSerdesCmnStatus, kCmnFreqDone, 500, 20, ticket) ||
        !io.waitSet(kSerdes + kSerdesCmnStatus, kCmnPllLocked, 500, 20, ticket)) return false;

    io.write(kPhy + kDpPhyCfg, 0x19);
    if (!io.waitSet(kPhy + kDpPhyStatus, kPhyTsyncDone | kPhyReady, 500, 20, ticket)) return false;

    for (unsigned bank = 0; bank < 2; ++bank) {
      const bool active = link.lanes == 4 || bank == unsigned(!reversed_);
      const uint32_t bias = active ? (link.lanes == 1 ? 0x3e : 0x3f) : 0x15;
      const uint32_t highZ = active && link.lanes == 1 ? 0x13 : 0x10;
      io.write(kTxBanks[bank] + kTxHighZ, highZ);
      io.write(kTxBanks[bank] + kTxBias, bias);
    }
    io.write(kPhy + kDpPhyCfg, 0x18);
    io.delay(2000);
    if (ticket && !ticket->current()) return false;
    io.write(kPhy + kDpPhyCfg, 0x19);
    if (!io.waitSet(kPhy + kDpPhyStatus, kPhyReady, 500, 20, ticket)) return false;

    for (uint64_t tx : kTxBanks) io.write(tx + kTxPolarity, 0x0a);
    if (!acquire(DpResource::LinkClocks, ticket, settings.rate->link_clk_hz)) return false;
    link_ = link;
  }

  if (ticket && !ticket->current()) return false;
  for (uint64_t tx : kTxBanks) {
    io.write(tx + piano_dp_qmp_tx_swing, settings.swing | kTxCursorMux);
    io.write(tx + piano_dp_qmp_tx_pre_emphasis, settings.preemphasis | kTxCursorMux);
  }
  return true;
}

} // namespace pianodp
