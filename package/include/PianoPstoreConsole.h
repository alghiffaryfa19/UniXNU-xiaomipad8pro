// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// The k27 0055/0058 console pstore mailbox: SoC-fixed at the cvp carve-out (patch 0071's PRR_CVP_BASE), the
// whole region. Args governance 2026-12-01 (per-unit values off the command line): the address and size are
// the compiled default in the kernel (patch 0055) and in every kext reader; the arguments stay as overrides
// (pstore-console=0 turns the mirror off and the readers fall back to the message buffer).

namespace pianopstore {

constexpr uint64_t kConsoleBase = 0x9cb00000;
constexpr uint64_t kConsoleBytes = 0x700000;

}
