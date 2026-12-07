// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang. The readable xHCI DMA pointers only.
// xHCI 5.4.5, Table 5-24: CRCR[63:6] always reads as zero, even after
// successful command DMA. Keep its raw status for diagnostics, never use it
// as an address. This does not establish Apple's command-ring DMA completion.
#pragma once
#include "XhciHost.h"
#include "SmmuIdentity.h"

namespace pianousbhost {
struct AppleDmaReadback {
  uint64_t dcbaap, crcr, erstba, erdp;
  uint32_t slots, segments;
  const char *failure(const Xhci &x) const
  {
    if (!slots || slots > x.maxSlots || !identityRange(dcbaap & ~0x3full, uint64_t(slots + 1) * 8)) return "apple-dma-dcbaap";
    if (!segments || segments > hcsErstMax(x.cap[2]) || !identityRange(erstba & ~0x3full, uint64_t(segments) * 16))
      return "apple-dma-erstba";
    if (!identityRange(erdp & ~0xfull, 16)) return "apple-dma-erdp";
    return nullptr;
  }
};
template <class Hal> AppleDmaReadback appleDmaReadback(Hal &h, const Xhci &x)
{
  const XhciAt at = xhciAt(x);
  return {rd64(h, at.op + kOpDcbaap), rd64(h, at.op + kOpCrcr),
          rd64(h, at.rt + kRtIr0 + kIrErstba), rd64(h, at.rt + kRtIr0 + kIrErdp),
          h.rd(at.op + kOpConfig) & 0xffu, h.rd(at.rt + kRtIr0 + kIrErstsz) & 0xffffu};
}
}  // namespace pianousbhost
