// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

enum class UfsDirectReadMode { Off, Legacy, Fallback };

// The descriptor stays prepared across commands. A refusal returns false with the completed prefix for the bounce reader.
// A command that may still own pages returns true with held set. The caller must keep the descriptor and withhold completion.
template <class Ops, class Segments>
static bool ufsReadDirect (Ops &ops, Segments &segments, UfsDirectReadMode mode, uint64_t absolute, uint64_t bytes,
                           uint64_t block, uint64_t count, uint64_t dmaLimit, UfsWindowResult &result, bool &held)
{
  result = { kIOReturnSuccess, 0 };
  held = false;
  if (mode == UfsDirectReadMode::Off || !ufsWindowGeometry (absolute, bytes) || !count ||
      block >= bytes / 512 || count > bytes / 512 - block) return false;
  const uint64_t start = absolute + block * 512, length = count * 512;
  if (((start | length) & 4095) || !dmaLimit || !ops.prepare ()) return false;

  UfsPrd prd[kMaxPrds];
  const auto pieceBytes = [length] (uint64_t at) { return length - at < kXferMax ? length - at : kXferMax; };
  const bool legacy = mode == UfsDirectReadMode::Legacy;
  if (legacy) {
    // native-ufs-direct checks the whole request before issuing the first command.
    for (uint64_t at = 0; at < length; at += kXferMax) {
      if (!hostPrdsFromSegments (segments, at, pieceBytes (at), prd, dmaLimit)) {
        ops.complete ();
        return false;
      }
    }
  }

  bool fallback = false;
  while (result.done < length) {
    const uint64_t piece = pieceBytes (result.done);
    const unsigned prds = hostPrdsFromSegments (segments, result.done, piece, prd, dmaLimit);
    if (!prds) {
      fallback = !legacy;
      result.status = kIOReturnIOError;
      break;
    }
    ops.flush (prd, prds);
    bool live = false, issued = false;
    result.status = ops.read ((start + result.done) / 4096, static_cast<uint32_t> (piece / 4096), prd, prds, &live, &issued);
    if (live) {
      held = true;
      return true;
    }
    if (issued || legacy) ops.flush (prd, prds);
    if (result.status != kIOReturnSuccess) {
      fallback = !legacy && !issued;
      break;
    }
    result.done += piece;
    ops.account (piece);
  }
  ops.complete ();
  return !fallback;
}
