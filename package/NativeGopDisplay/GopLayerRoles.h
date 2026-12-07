// GopLayerRoles.h: IOMFB swap slots -> composition roles (layer 0 the desktop, layer 1 the cursor). Portable (tests/gop_host.cpp).
//
// QuartzCore 27.3 (CA::WindowServer::AppleDisplay::update_display_limits) reads IOMFBNumLayers.MaxNumLayers only as "> 1": it is
// the display's supports-detaching bit (reset_supports_detaching, Display+0x428 bit 9), and IOMFBDisplay::set_cursor_surface /
// finish_update hand the cursor to the swap as its own layer only with that bit. So a cursor plane needs MaxNumLayers=2, and
// with it CA may also detach other layers: 20261117-flash2242 swap 1952 cleared slot 0, put the fullscreen '&BGA' desktop on
// slot 1 and '420v' video on slot 2, and the fixed slot mapping showed black. This resolver keeps the roles fixed whatever slot
// CA picks: a panel-sized RGB surface is the desktop and a DMA4-sized BGRA glyph is the cursor, independent of slot order;
// slots 2 and 3 pass through as well so their surfaces stay referenced. Detached YUV is refused by the published capability
// contract (NativeGopDisplay.cpp), not silently treated as one of these roles.
#pragma once
#include <stdint.h>
#include "GopCompose.h"

namespace gopcompose {

enum class SlotKind : uint8_t { none = 0, base = 1, cursor = 2, other = 3 };

// The role a surface can take. Slot numbers carry ordering, not role evidence: the panel-sized RGB surface is the desktop and a
// DMA4-sized BGRA glyph is the cursor, in either slot order. Other formats/sizes are not silently drawn as either role.
inline SlotKind slotKind(unsigned slot, uint32_t format, uint64_t width, uint64_t height, uint64_t panelWidth, uint64_t panelHeight)
{
  (void)slot;
  const bool rgb = baseFormat(format) || format == kFormatBGRALossless;
  if (rgb && width == panelWidth && height == panelHeight) return SlotKind::base;
  if (format == kFormatBGRA && width <= 128 && height <= 128) return SlotKind::cursor;
  return SlotKind::other;
}

inline unsigned cursorKindSlot(const SlotKind kinds[kLayers])
{
  unsigned pick = kLayers;
  for (unsigned i = 0; i < kLayers; ++i)
    if (kinds[i] == SlotKind::cursor) pick = i;   // CA's later slot is the upper glyph when more than one is present
  return pick;
}

// The family's per-slot ready bits in role form: layer 0's bit is the desktop's slot's, layer 1's the cursor slot's.
inline uint32_t roleReadySlots(uint32_t ready, unsigned baseSlot, unsigned cursorSlot = 1)
{
  return (baseSlot < kLayers ? (ready >> baseSlot & 1u) : 0u) |
         (cursorSlot < kLayers ? ((ready >> cursorSlot & 1u) << 1) : 0u);
}

// The direct-scanout slot state transition used by program_hardware_gated. Keeping it here lets the host test drive the same
// active/ready state as production instead of reimplementing the loop with a different mask rule.
inline uint8_t trackDirectSlots(const SwapLayers &view, uint32_t ready, bool roleMapped, uint8_t &active, uint8_t &readyActive)
{
  const uint8_t changes = uint8_t(view.mask & (roleMapped ? 3u : 0xffu));
  if (roleMapped) {
    active &= 3u;
    readyActive &= 3u;
  }
  active &= ~changes;
  readyActive = uint8_t((readyActive & ~changes) | (ready & changes));
  const unsigned count = roleMapped ? 2 : kLayers;
  for (unsigned i = 0; i < count; ++i)
    if (view.surface[i]) active |= 1u << i;
  return changes;
}

struct LayerRoles {
  static constexpr unsigned kNoSlot = kLayers;
  static constexpr uint8_t kReady = 0x80;   // per-slot fence readiness rides above the two-bit SlotKind, keeping this object 5 bytes
  SlotKind kind[kLayers] = {};     // low bits: what CA has on each slot (none: empty); kReady: its producer has retired
                                   // No surface pointers: the class is size-capped and only swap/pipeline surfaces are handed on
  uint8_t baseSlot = 0;            // the slot the composed desktop came from last (out.mask & 1 with baseSlot != 0: promoted)

  SlotKind role(unsigned slot) const { return SlotKind(uint8_t(kind[slot]) & ~kReady); }
  unsigned cursorSlot() const
  {
    unsigned pick = kNoSlot;
    for (unsigned i = 0; i < kLayers; ++i)
      if (role(i) == SlotKind::cursor) pick = i;
    return pick;
  }
  uint32_t readyRoles() const
  {
    uint32_t ready = 0;
    for (unsigned i = 0; i < kLayers; ++i)
      if (uint8_t(kind[i]) & kReady) ready |= 1u << i;
    return roleReadySlots(ready, baseSlot, cursorSlot());
  }

  // `in`: the swap as the family hands it (changed slots in mask). `kinds`: slotKind of each changed slot's surface.
  // `retained`: the pipeline's current surfaces; role 2 also retains a low-slot desktop that is pending behind the active one.
  // `ready`: the family's per-slot ready bits. Unchanged slots keep their state; a newly ready bit also applies to a pending slot.
  // Returns the swap in role form for Pipeline::swapJob.
  SwapLayers resolve(const SwapLayers &in, const SlotKind kinds[kLayers], const LayerState *retained = nullptr, uint32_t ready = 0)
  {
    const unsigned previousCursor = cursorSlot();
    for (unsigned i = 0; i < kLayers; ++i) {
      if (in.mask >> i & 1)
        kind[i] = in.surface[i] ? kinds[i] : SlotKind::none;
      if ((ready >> i & 1) && role(i) != SlotKind::none) kind[i] = SlotKind(uint8_t(kind[i]) | kReady);
    }
    SwapLayers out;
    out.x1 = in.x1;
    out.y1 = in.y1;
    unsigned pick = kNoSlot;
    if (baseSlot < kLayers && role(baseSlot) == SlotKind::base)
      pick = baseSlot;   // a second desktop stays pending until the current base's slot clears
    else
      for (unsigned i = 0; i < kLayers && pick == kNoSlot; ++i)
        if (role(i) == SlotKind::base) pick = i;
    if (pick != kNoSlot) {
      const bool moved = pick != baseSlot;
      const void *surface = nullptr;
      if (in.mask >> pick & 1)
        surface = in.surface[pick];
      else if (moved && retained)
        surface = pick < 2 ? retained->surface[2] : retained->surface[pick];
      if (surface && (moved || (in.mask >> pick & 1))) {
        out.mask |= 1;
        out.surface[0] = surface;
        if (pick == 0 && (in.mask & 1)) {
          out.dirty = in.dirty;
          out.scaledWidth = in.scaledWidth;
          out.scaledHeight = in.scaledHeight;
        }   // else: a promoted/pending frame has no slot-0 damage or scaler geometry: compose it whole
      }
      baseSlot = uint8_t(pick);
    } else if (in.mask >> baseSlot & 1) {   // the desktop's slot was cleared and no other slot holds one: layer 0 off
      out.mask |= 1;
      baseSlot = 0;
    }
    const unsigned cursor = cursorSlot();
    if (cursor != previousCursor || (cursor != kNoSlot && (in.mask >> cursor & 1))) {
      out.mask |= 2;
      if (cursor != kNoSlot) {
        out.surface[1] = in.surface[cursor];
        if (cursor != 1 && (in.geometryMask >> cursor & 1)) {
          out.x1 = in.destination[cursor].x;
          out.y1 = in.destination[cursor].y;
        }
      }
    }
    for (unsigned i = 2; i < kLayers; ++i)
      if (in.mask >> i & 1) {
        out.mask |= 1u << i;
        out.surface[i] = in.surface[i];
      }
    // A second low-slot desktop is not visible yet, but CA can clear the active slot without sending it again. Keep one
    // reference in the otherwise unused role-2 slot; on promotion resolve reads that pointer above. High raw slots win.
    if (role(2) == SlotKind::none)
      for (unsigned i = 0; i < 2; ++i)
        if (in.mask >> i & 1) {
          out.mask |= 4;
          out.surface[2] = role(i) == SlotKind::base ? in.surface[i] : nullptr;
        }
    return out;
  }
};
// NativeGopDisplay keeps one in the padding before its pointer-aligned members (the class is at the 16 KiB kalloc_type limit).
static_assert(sizeof(LayerRoles) == 5 && alignof(LayerRoles) == 1, "LayerRoles must stay byte-packed");

}  // namespace gopcompose
