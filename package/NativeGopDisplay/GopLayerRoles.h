// GopLayerRoles.h: IOMFB swap slots -> composition roles (layer 0 the desktop, layer 1 the cursor). Portable (tests/gop_host.cpp).
//
// QuartzCore 27.3 (CA::WindowServer::AppleDisplay::update_display_limits) reads IOMFBNumLayers.MaxNumLayers only as "> 1": it is
// the display's supports-detaching bit (reset_supports_detaching, Display+0x428 bit 9), and IOMFBDisplay::set_cursor_surface /
// finish_update hand the cursor to the swap as its own layer only with that bit. So a cursor plane needs MaxNumLayers=2, and
// with it CA may also detach other layers: 20261117-flash2242 swap 1952 cleared slot 0, put the fullscreen '&BGA' desktop on
// slot 1 and '420v' video on slot 2, and the fixed slot mapping showed black. This resolver keeps the roles fixed whatever slot
// CA picks: slot 0 when it holds a surface, else the first slot holding a panel-sized RGB surface, is the desktop; slot 1 is the
// cursor only while it holds something that is not such a desktop; slots 2 and 3 pass through (logged, not composited).
#pragma once
#include <stdint.h>
#include "GopCompose.h"

namespace gopcompose {

enum class SlotKind : uint8_t { none = 0, base = 1, cursor = 2, other = 3 };

// The role a surface arriving on `slot` can take. Slot 0 is always the desktop (the one-layer behaviour, unchanged).
inline SlotKind slotKind(unsigned slot, uint32_t format, uint64_t width, uint64_t height, uint64_t panelWidth, uint64_t panelHeight)
{
  if (slot == 0) return SlotKind::base;
  const bool rgb = baseFormat(format) || format == kFormatBGRALossless;
  if (rgb && width == panelWidth && height == panelHeight) return SlotKind::base;
  return slot == 1 ? SlotKind::cursor : SlotKind::other;
}

struct LayerRoles {
  static constexpr unsigned kNoSlot = kLayers;
  const void *raw[kLayers] = {};   // what CA has on each slot (identity only; references are taken on the resolved swap)
  SlotKind kind[kLayers] = {};
  unsigned baseSlot = 0;           // the slot the composed desktop came from last
  uint64_t promoted = 0;           // swaps whose desktop came from a slot other than 0

  // `in`: the swap as the family hands it (changed slots in mask). `kinds`: slotKind of each changed slot's surface.
  // Returns the swap in role form for Pipeline::swapJob.
  SwapLayers resolve(const SwapLayers &in, const SlotKind kinds[kLayers])
  {
    for (unsigned i = 0; i < kLayers; ++i)
      if (in.mask >> i & 1) {
        raw[i] = in.surface[i];
        kind[i] = raw[i] ? kinds[i] : SlotKind::none;
      }
    SwapLayers out;
    out.x1 = in.x1;
    out.y1 = in.y1;
    unsigned pick = kNoSlot;
    if (raw[0])
      pick = 0;
    else
      for (unsigned i = 1; i < kLayers && pick == kNoSlot; ++i)
        if (kind[i] == SlotKind::base) pick = i;
    if (pick != kNoSlot) {
      if (in.mask >> pick & 1) {   // a new desktop frame on its slot
        out.mask |= 1;
        out.surface[0] = raw[pick];
        if (pick == 0) {
          out.dirty = in.dirty;
          out.scaledWidth = in.scaledWidth;
          out.scaledHeight = in.scaledHeight;
        }   // else: the region and the scaler geometry are about slot 0: the frame is composed whole
        if (pick) ++promoted;
      }
      // The desktop moved to a slot this swap did not touch: keep the frame on the panel until that slot sends a new one
      // (never black, never a surface this driver holds no reference to).
      baseSlot = pick;
    } else if (in.mask >> baseSlot & 1) {   // the desktop's slot was cleared and no other slot holds one: layer 0 off
      out.mask |= 1;
      baseSlot = 0;
    }
    if (in.mask & 2) {
      out.mask |= 2;
      out.surface[1] = kind[1] == SlotKind::cursor ? raw[1] : nullptr;
    }
    for (unsigned i = 2; i < kLayers; ++i)
      if (in.mask >> i & 1) {
        out.mask |= 1u << i;
        out.surface[i] = in.surface[i];
      }
    return out;
  }
};

}  // namespace gopcompose
