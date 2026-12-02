// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 6, the firmware's own message interface (WMI): its codec, the five messages this level sends, the four events
// it reads, and the scan list it builds — all as portable pieces the owner steps (host tests: tests/wmi_host.cpp against a
// firmware model). New code for this repository; the command and event identifiers, every tag, the order of the fields inside a
// structure and the resource configuration this chip's firmware wants are wire facts of WifiHw.h, read from the Ubuntu kernel of
// docs/drivers/wifi.md section 3 for those facts only — no code, comment or table of it is here.
//
// The shape: a command is a 4-byte header (the identifier in its low 24 bits) and then TLVs; an event is the same header and
// then TLVs. A TLV is one 32-bit word — length in its low half, tag in its high half — and its value, padded to a whole number
// of words. A structure inside a TLV is its members in order, each a 32-bit word (a MAC address is six bytes and two of padding),
// and the structure's own first word is its TLV header. An array of structures is a TLV of tag "array of structures" whose value
// is the structures, each with its own header.
//
// The exchange of this level, after the host transport's handshake (WifiHtc.h):
//   601 the firmware's service-ready event   <- what the chip can do: its radio chains, its bands, how many memory regions it
//                                               wants (none on this chip family) and its service bitmap
//   602 the host's initialisation            -> the resource configuration (73 words, the values of this chip's own entry), an
//                                               empty memory-chunk array, and no hardware mode (this chip has a single one)
//   603 the firmware's ready event           <- the chip's MAC address and its status: the interface is usable from here on
//   604 a station virtual device             -> one vdev, so that a scan has something to run on (never started: a scan does
//                                               not need a started vdev on this chip family)
//   605 a passive scan                       -> the channel list of WifiHw.h, dwell times, passive flags
//   606 the scan's events and its results    <- started, then one management frame per beacon or probe answer (the frame itself,
//                                               its channel and its signal strength), then completed
//   607 the teardown                         -> the scan stopped if it still runs, the vdev deleted
#pragma once
#include "PianoWifiNet.h"
#include "WifiScanAge.h"
#include <stdint.h>
#include "WifiHw.h"

namespace pianowifi {

// ------------------------------------------------------------------------------------------------------------- the codec
struct WmiWriter {
  uint8_t *buffer = nullptr;
  uint32_t capacity = 0, length = 0;
  bool overflow = false;
};

inline void wmiBegin(WmiWriter &w, uint8_t *buffer, uint32_t capacity, uint32_t command)
{
  w = WmiWriter{buffer, capacity, 0, false};
  if (!buffer || capacity < kWmiCmdHeaderBytes) {
    w.overflow = true;
    return;
  }
  const uint32_t header = command & kWmiCmdIdMask;
  for (unsigned i = 0; i < 4; ++i) buffer[i] = uint8_t(header >> (8 * i));
  w.length = kWmiCmdHeaderBytes;
}

inline uint32_t wmiEnd(const WmiWriter &w) { return w.overflow ? 0 : w.length; }

// A TLV of `bytes` (the value's length): the value, zeroed, or null when it would not fit. The length the header carries is
// the padded one, which is what the firmware's own host writes and what lets a reader that walks by the header's length land
// on the next TLV (a value that is not a whole number of words is padded with zeros).
inline uint8_t *wmiTlv(WmiWriter &w, uint32_t tag, uint32_t bytes)
{
  if (w.overflow) return nullptr;
  const uint32_t padded = (bytes + 3u) & ~3u;
  if (padded > kWmiTlvLenMask || padded + kWmiTlvHeaderBytes > w.capacity - w.length) {
    w.overflow = true;
    return nullptr;
  }
  uint8_t *at = w.buffer + w.length;
  const uint32_t header = (padded & kWmiTlvLenMask) | (tag & 0xffffu) << kWmiTlvTagShift;
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(header >> (8 * i));
  for (uint32_t i = 0; i < padded; ++i) at[kWmiTlvHeaderBytes + i] = 0;
  w.length += kWmiTlvHeaderBytes + padded;
  return at + kWmiTlvHeaderBytes;
}

// A structure's own TLV: its header counts only the words after it, which is how the firmware reads the structures that carry
// one (the initialisation command, the resource configuration, a virtual device, a scan).
inline uint8_t *wmiStruct(WmiWriter &w, uint32_t tag, uint32_t words)
{
  return wmiTlv(w, tag, words * 4);
}

inline void wmiPut(uint8_t *at, uint32_t word, uint32_t value)
{
  if (!at) return;
  for (unsigned i = 0; i < 4; ++i) at[word * 4 + i] = uint8_t(value >> (8 * i));
}

inline uint32_t wmiGet(const uint8_t *at, uint32_t word)
{
  uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) v |= uint32_t(at[word * 4 + i]) << (8 * i);
  return v;
}

struct WmiTlvRef {
  uint32_t tag = 0, length = 0;
  const uint8_t *value = nullptr;
};

// The TLVs of an event's payload, one call each. False when there is nothing left or the next header lies about its length.
// The walk advances by exactly the length the header carries, as the firmware's own host does: a firmware that does not pad a
// value is then still read correctly, and one that does pad it counts the padding in the length.
inline bool wmiNext(const uint8_t *&at, uint32_t &left, WmiTlvRef &out)
{
  if (!at || left < kWmiTlvHeaderBytes) return false;
  const uint32_t header = wmiGet(at, 0);
  const uint32_t length = header & kWmiTlvLenMask;
  if (length + kWmiTlvHeaderBytes > left) return false;
  out.tag = header >> kWmiTlvTagShift;
  out.length = length;
  out.value = at + kWmiTlvHeaderBytes;
  at += kWmiTlvHeaderBytes + length;
  left -= kWmiTlvHeaderBytes + length;
  return true;
}

// The first TLV of a tag in an event's payload (the payload is what follows the 4-byte header).
inline const uint8_t *wmiFind(const uint8_t *payload, uint32_t length, uint32_t tag, uint32_t *size)
{
  const uint8_t *at = payload;
  uint32_t left = length;
  WmiTlvRef tlv;
  while (wmiNext(at, left, tlv))
    if (tlv.tag == tag) {
      if (size) *size = tlv.length;
      return tlv.value;
    }
  return nullptr;
}

inline uint32_t wmiEventId(const uint8_t *message, uint32_t length)
{
  return length < kWmiCmdHeaderBytes ? 0 : wmiGet(message, 0) & kWmiCmdIdMask;
}

// ------------------------------------------------------------------------------------------ 601: the service-ready event
struct WmiServiceReady {
  bool seen = false;
  uint32_t fwBuild = 0, phyCapability = 0, rfChains = 0, htCaps = 0, vhtCaps = 0, sysCaps = 0, memRequests = 0,
           scanChannels = 0, boardId = 0, supportedMacs = 0, dbsHwModes = 0, chainMask = 0, defaultHwMode = 0;
  uint32_t serviceBitmap[4] = {};
  bool bitmapSeen = false;
};

// The fields this level needs, read by their place in the structure (a firmware that sends a shorter one is not a failure: what
// is missing stays zero and the log says so).
inline bool wmiParseServiceReady(WmiServiceReady &out, const uint8_t *payload, uint32_t length)
{
  uint32_t size = 0;
  const uint8_t *ev = wmiFind(payload, length, kWmiTagServiceReadyEvent, &size);
  if (!ev || size < 4 * 20) return false;
  out.seen = true;
  out.fwBuild = wmiGet(ev, 0);
  out.phyCapability = wmiGet(ev, 7);
  out.rfChains = wmiGet(ev, 9);
  out.htCaps = wmiGet(ev, 10);
  out.vhtCaps = wmiGet(ev, 11);
  out.sysCaps = wmiGet(ev, 15);
  out.memRequests = wmiGet(ev, 18);
  out.scanChannels = wmiGet(ev, 19);
  if (size >= 4 * 21) out.boardId = wmiGet(ev, 20);
  if (size >= 4 * 27) out.supportedMacs = wmiGet(ev, 26);
  if (size >= 4 * 29) out.dbsHwModes = wmiGet(ev, 28);
  if (size >= 4 * 30) out.chainMask = wmiGet(ev, 29);
  if (size >= 4 * 31) out.defaultHwMode = wmiGet(ev, 30);
  uint32_t bitmapSize = 0;
  const uint8_t *bitmap = wmiFind(payload, length, kWmiTagArrayUint32, &bitmapSize);
  if (bitmap && bitmapSize >= 16) {
    for (unsigned i = 0; i < 4; ++i) out.serviceBitmap[i] = wmiGet(bitmap, i);
    out.bitmapSeen = true;
  }
  return true;
}

// ------------------------------------------------------------------- the firmware's MAC configuration (piano-wifi-sbs)
// The service-ready-ext event's own structure (tag 0x1ac) begins with the firmware's two default words: the concurrent-scan
// configuration bits, then the firmware-mode configuration bits. That is where the Linux driver of this chip takes them from
// (ath12k wmi.h struct wmi_service_ready_ext_event, its first two fields; read in wmi.c ath12k_pull_svc_ready_ext and kept by
// ath12k_wmi_svc_rdy_ext_parse for its MAC-configuration command).
struct WmiMacConfigDefaults {
  bool seen = false;
  uint32_t concScan = 0, fwMode = 0;
};

inline bool wmiParseMacConfigDefaults(WmiMacConfigDefaults &out, const uint8_t *payload, uint32_t length)
{
  uint32_t size = 0;
  const uint8_t *ev = wmiFind(payload, length, kWmiTagServiceReadyExtEvent, &size);
  if (!ev || size < 2 * 4) return false;
  out.seen = true;
  out.concScan = wmiGet(ev, 0);
  out.fwMode = wmiGet(ev, 1);
  return true;
}

// The firmware-mode bits piano-wifi-sbs asks for: 0 the defaults without asynchronous SBS, 1 the defaults as they are.
inline uint32_t wmiMacConfigFwMode(const WmiMacConfigDefaults &defaults, int32_t sbsArg)
{
  return sbsArg == kSbsArgOff ? (defaults.fwMode & ~kWmiFwModeCfgAsyncSbs) : defaults.fwMode;
}

// WMI_PDEV_SET_MAC_CONFIG: one structure of three words (the radio, the concurrent-scan bits, the firmware-mode bits) and no
// TLV behind it; the radio is the whole chip's (the layout of ath12k wmi.h struct ath12k_wmi_pdev_set_mac_config_cmd).
inline uint32_t wmiBuildPdevSetMacConfig(WmiWriter &w, uint8_t *buffer, uint32_t capacity, uint32_t pdevId, uint32_t concScan,
                                         uint32_t fwMode)
{
  wmiBegin(w, buffer, capacity, kWmiCmdPdevSetMacConfig);
  uint8_t *cmd = wmiStruct(w, kWmiTagPdevSetMacConfigCmd, kWmiMacConfigWords);
  if (cmd) {
    wmiPut(cmd, 0, pdevId);
    wmiPut(cmd, 1, concScan);
    wmiPut(cmd, 2, fwMode);
  }
  return wmiEnd(w);
}

// wifi6-he (opt-in piano-wifi-he): the chip's own HE capability, read from every boot's service-ready-ext event — its own
// structure's HE words (12 the capability, 18 the extension, the ten-word PPE block between them; WifiHw.h) — and from the
// event's MAC/PHY capabilities array (tag 0x210), whose per-band HE words the join needs (the 5 GHz ones for a 5 GHz network,
// the 2.4 GHz ones for a 2.4 GHz one). Everything is read only when the structure is long enough: what is missing stays zero
// and `seen` false, which is how the HE lane stays off a firmware that sends neither.
struct WmiHePpe {
  uint32_t numssM1 = 0, ruMask = 0, word[8] = {};
};

struct WmiHeCaps {
  bool seen = false;                // the MAC/PHY capabilities entry with its HE fields arrived
  uint32_t eventCap = 0, eventCapExt = 0;   // the ext event's own two words, read for the log and the 2 GHz fallback
  uint32_t cap2g = 0, cap5g = 0;            // he_cap_info_2g/5g: the two MAC-capability words (48 bits) in one word each
  uint32_t cap2gExt = 0, cap5gExt = 0;      // he_cap_info_2g_ext/5g_ext (the upper MAC capabilities)
  uint32_t capInternal = 0;                 // he_cap_info_internal
  uint32_t suppMcs2g = 0, suppMcs5g = 0;    // he_supp_mcs_2g/5g
  uint32_t phy2g[3] = {}, phy5g[3] = {};    // he_cap_phy_info_2g/5g: the 11 PHY-capability bytes in three words
  WmiHePpe ppet2g, ppet5g;
};

inline bool wmiParseHeCaps(WmiHeCaps &out, const uint8_t *payload, uint32_t length)
{
  uint32_t size = 0;
  const uint8_t *ev = wmiFind(payload, length, kWmiTagServiceReadyExtEvent, &size);
  if (ev && size >= (kWmiSvcRdyExtHeCapExtAt + 1) * 4) {
    out.eventCap = wmiGet(ev, kWmiSvcRdyExtHeCapAt);
    out.eventCapExt = wmiGet(ev, kWmiSvcRdyExtHeCapExtAt);
  }
  // The MAC/PHY capabilities. On this firmware the 0x210 entries ride inside an array-of-structures TLV (the reference's
  // WMI_SERVICE_READY_EXT_EVENT carries them nested, one entry per MAC), not at the payload's top level — so after the
  // top-level look (this repository's model form) the array containers are walked: each entry its own TLV header inside
  // the container's value, the walk strict about the lengths. Of several entries the one whose HE words are not silent
  // stands for the chip (a band-less MAC's entry is all zeros); entries are read whole or not at all.
  const uint8_t *caps = wmiFind(payload, length, kWmiTagMacPhyCapabilities, &size);
  if (!caps || size < kWmiMacPhyCapsWords * 4) {
    const uint8_t *at = payload;
    uint32_t left = length;
    WmiTlvRef container;
    while (!caps && wmiNext(at, left, container)) {
      if (container.tag != kWmiTagArrayStruct) continue;
      const uint8_t *in = container.value;
      uint32_t inLeft = container.length;
      WmiTlvRef entry;
      while (wmiNext(in, inLeft, entry)) {
        if (entry.tag != kWmiTagMacPhyCapabilities || entry.length < kWmiMacPhyCapsWords * 4) continue;
        if (!caps) caps = entry.value;   // the first whole entry: the fallback
        if (wmiGet(entry.value, kWmiMacPhyHeCap2gAt) || wmiGet(entry.value, kWmiMacPhyHeCap5gAt)) {
          caps = entry.value;            // the first entry that actually speaks HE: the chip's
          break;
        }
      }
    }
    if (caps) size = kWmiMacPhyCapsWords * 4;   // every accepted entry was length-checked above
  }
  if (!caps || size < kWmiMacPhyCapsWords * 4) return false;
  out.seen = true;
  out.cap2g = wmiGet(caps, kWmiMacPhyHeCap2gAt);
  out.suppMcs2g = wmiGet(caps, kWmiMacPhyHeMcs2gAt);
  out.cap5g = wmiGet(caps, kWmiMacPhyHeCap5gAt);
  out.suppMcs5g = wmiGet(caps, kWmiMacPhyHeMcs5gAt);
  for (unsigned i = 0; i < 3; ++i) {
    out.phy2g[i] = wmiGet(caps, kWmiMacPhyHeCapPhy2gAt + i);
    out.phy5g[i] = wmiGet(caps, kWmiMacPhyHeCapPhy5gAt + i);
  }
  auto ppe = [&](WmiHePpe &p, uint32_t at) {
    p.numssM1 = wmiGet(caps, at);
    p.ruMask = wmiGet(caps, at + 1);
    for (unsigned i = 0; i < 8; ++i) p.word[i] = wmiGet(caps, at + 2 + i);
  };
  ppe(out.ppet2g, kWmiMacPhyHePpet2gAt);
  ppe(out.ppet5g, kWmiMacPhyHePpet5gAt);
  out.cap2gExt = wmiGet(caps, kWmiMacPhyHeCap2gExtAt);
  out.cap5gExt = wmiGet(caps, kWmiMacPhyHeCap5gExtAt);
  out.capInternal = wmiGet(caps, kWmiMacPhyHeCapInternalAt);
  return true;
}

// The firmware's answers about its MACs. Linux parses none of them; the layouts are the vendor WMI interface's (the hardware
// mode's response: status, configured mode index, vdev-to-MAC entries; the transition: old mode, new mode, vdev-to-MAC entries;
// the MAC configuration's response: status), each followed by an array of {vdev, pdev/MAC} entries. Every field is read only
// when the structure is long enough, and the log carries the raw words, so a layout that is not this firmware's shows.
struct WmiMacEvent {
  bool seen = false;
  uint32_t words = 0;               // how many words the fixed structure carried
  uint32_t w0 = 0, w1 = 0, w2 = 0;  // its first three
  uint32_t entries = 0;             // vdev-to-MAC entries found behind it
  uint32_t vdevId = 0, macId = 0;   // the first of them
};

inline bool wmiParseMacEvent(WmiMacEvent &out, const uint8_t *payload, uint32_t length, uint32_t tag)
{
  uint32_t size = 0;
  const uint8_t *ev = wmiFind(payload, length, tag, &size);
  if (!ev || size < 4) return false;
  out = WmiMacEvent{};
  out.seen = true;
  out.words = size / 4;
  out.w0 = wmiGet(ev, 0);
  if (out.words >= 2) out.w1 = wmiGet(ev, 1);
  if (out.words >= 3) out.w2 = wmiGet(ev, 2);
  uint32_t arraySize = 0;
  const uint8_t *array = wmiFind(payload, length, kWmiTagArrayStruct, &arraySize);
  if (array) {
    const uint8_t *at = array;
    uint32_t left = arraySize;
    WmiTlvRef entry;
    while (wmiNext(at, left, entry)) {
      if (entry.tag != kWmiTagPdevSetHwModeRespVdevMacEntry || entry.length < 8) continue;
      if (!out.entries) {
        out.vdevId = wmiGet(entry.value, 0);
        out.macId = wmiGet(entry.value, 1);
      }
      ++out.entries;
    }
  }
  return true;
}

// ------------------------------------------------------------------------------------- 602: the host's initialisation
// The resource configuration is written as a whole: every word of this chip's entry that has a value, and zero for the rest (a
// firmware of another build may read further into the structure, and a zero is what its own host would send there).
inline void wmiBuildResourceConfig(uint8_t *cfg, uint32_t chainMask)
{
  if (!cfg) return;
  const uint32_t chains = chainMask ? chainMask : 3u;
  wmiPut(cfg, 0, kWmiCfgNumVdevs);
  wmiPut(cfg, 1, kWmiCfgNumPeers);
  wmiPut(cfg, 2, kWmiCfgNumOffloadPeers);
  wmiPut(cfg, 3, kWmiCfgNumOffloadReorderBuffs);
  wmiPut(cfg, 4, kWmiCfgNumPeerKeys);
  wmiPut(cfg, 5, kWmiCfgNumTids);
  wmiPut(cfg, 6, kWmiCfgAstSkidLimit);
  wmiPut(cfg, 7, chains);
  wmiPut(cfg, 8, chains);
  wmiPut(cfg, 9, kWmiCfgRxTimeoutLoPri);
  wmiPut(cfg, 10, kWmiCfgRxTimeoutLoPri);
  wmiPut(cfg, 11, kWmiCfgRxTimeoutLoPri);
  wmiPut(cfg, 12, kWmiCfgRxTimeoutHiPri);
  wmiPut(cfg, 13, kWmiCfgDecapModeNativeWifi);
  wmiPut(cfg, 14, kWmiCfgScanMaxPending);
  wmiPut(cfg, 15, kWmiCfgBmissOffloadMaxVdev);
  wmiPut(cfg, 16, kWmiCfgRoamOffloadMaxVdev);
  wmiPut(cfg, 17, kWmiCfgRoamOffloadMaxApProfiles);
  wmiPut(cfg, 21, kWmiCfgTxDbgLogSize);
  wmiPut(cfg, 26, kWmiCfgVowConfig);
  wmiPut(cfg, 27, kWmiCfgGtkOffloadMaxVdev);
  wmiPut(cfg, 28, kWmiCfgNumMsduDesc);
  wmiPut(cfg, 29, kWmiCfgMaxFragEntries);
  wmiPut(cfg, 30, kWmiCfgNumTdlsVdevs);
  wmiPut(cfg, 31, kWmiCfgNumTdlsConnTableEntries);
  wmiPut(cfg, 32, kWmiCfgBeaconTxOffloadMaxVdev);
  wmiPut(cfg, 33, kWmiCfgNumMulticastFilterEntries);
  wmiPut(cfg, 34, kWmiCfgNumWowFilters);
  wmiPut(cfg, 43, kWmiCfgFlag1);
  wmiPut(cfg, 53, kWmiCfgUsePdevId);
  wmiPut(cfg, 56, kWmiCfgPeerMapUnmapVersion);
  wmiPut(cfg, 67, kWmiCfgFlags2);
}

// The initialisation command: the fixed structure (its host interface versions are all zero, which is what this firmware's own
// host sends), the resource configuration, and an empty array of memory chunks (this chip's firmware asks for none; a firmware
// that does ask is a failure of this level, reported by the owner, since nothing here may hand it memory it did not plan for).
inline uint32_t wmiBuildInit(WmiWriter &w, uint8_t *buffer, uint32_t capacity, uint32_t chainMask)
{
  wmiBegin(w, buffer, capacity, kWmiCmdInit);
  uint8_t *fixed = wmiStruct(w, kWmiTagInitCmd, 7);   // six words of interface version, then the number of memory chunks
  if (fixed) wmiPut(fixed, 6, 0);
  uint8_t *cfg = wmiStruct(w, kWmiTagResourceConfig, kWmiResourceConfigWords);
  wmiBuildResourceConfig(cfg, chainMask);
  (void)wmiTlv(w, kWmiTagArrayStruct, 0);             // no memory chunks
  return wmiEnd(w);
}

// ------------------------------------------------------------------------------------------------- 603: the ready event
struct WmiReady {
  bool seen = false;
  uint8_t mac[6] = {};
  uint8_t extraMac[6] = {};      // the first of the addresses the array behind the event carries, when there is one
  bool extraMacSeen = false;
  uint32_t status = 0, dscpTables = 0, extraMacs = 0, totalPeers = 0, maxAstIndex = 0;
};

// An address is usable for a virtual device when it is neither all zeros nor a group address (bit 0 of its first byte).
inline bool wmiMacUsable(const uint8_t *mac)
{
  if (!mac || (mac[0] & 1)) return false;
  for (unsigned i = 0; i < 6; ++i)
    if (mac[i]) return true;
  return false;
}

inline bool wmiParseReady(WmiReady &out, const uint8_t *payload, uint32_t length)
{
  uint32_t size = 0;
  const uint8_t *ev = wmiFind(payload, length, kWmiTagReadyEvent, &size);
  if (!ev || size < 4 * 13) return false;
  out.seen = true;
  for (unsigned i = 0; i < 6; ++i) out.mac[i] = ev[24 + i];
  out.status = wmiGet(ev, 8);
  out.dscpTables = wmiGet(ev, 9);
  out.extraMacs = wmiGet(ev, 10);
  out.totalPeers = wmiGet(ev, 11);
  if (size >= 4 * 14) out.maxAstIndex = wmiGet(ev, 13);
  // Behind the event the firmware may carry an array of addresses (as many as word 10 says). This chip's own host only uses
  // them when it has more than one radio, but on this unit the event's own address is all zeros and one such address is
  // announced, so it is read here and used when it is usable (P22, docs §10.27).
  if (out.extraMacs) {
    uint32_t arraySize = 0;
    const uint8_t *array = wmiFind(payload, length, kWmiTagArrayFixedStruct, &arraySize);
    if (array && arraySize >= 8) {
      for (unsigned i = 0; i < 6; ++i) out.extraMac[i] = array[i];
      out.extraMacSeen = wmiMacUsable(out.extraMac);
    }
  }
  return true;
}

// ------------------------------------------------------------------------------- 604: a station virtual device, and its end
// The fixed structure is eleven words (identifier, type, subtype, the MAC address and its padding, how many stream entries
// follow, the radio, and four the host leaves zero), then one stream entry per band.
inline uint32_t wmiBuildVdevCreate(WmiWriter &w, uint8_t *buffer, uint32_t capacity, uint32_t vdevId, const uint8_t *mac,
                                   uint32_t pdevId, uint32_t chains)
{
  wmiBegin(w, buffer, capacity, kWmiCmdVdevCreate);
  uint8_t *cmd = wmiStruct(w, kWmiTagVdevCreateCmd, 11);
  if (cmd) {
    wmiPut(cmd, 0, vdevId);
    wmiPut(cmd, 1, kWmiVdevTypeStation);
    wmiPut(cmd, 2, kWmiVdevSubtypeNone);
    for (unsigned i = 0; i < 6; ++i) cmd[3 * 4 + i] = mac ? mac[i] : 0;
    wmiPut(cmd, 5, kWmiBandCount);
    wmiPut(cmd, 6, pdevId);
    wmiPut(cmd, 9, 0);                            // the statistics identifier is not valid
    wmiPut(cmd, 10, kWmiVdevStatsIdInvalid);
  }
  // One stream entry per band inside an array of structures; each entry carries its own TLV header, as a structure in an array
  // of structures does.
  uint8_t *array = wmiTlv(w, kWmiTagArrayStruct, kWmiBandCount * 4 * 4);
  if (array)
    for (uint32_t band = 0; band < kWmiBandCount; ++band) {
      uint8_t *entry = array + band * 16;
      const uint32_t header = 3 * 4 | (uint32_t(kWmiTagVdevTxrxStreams) & 0xffffu) << kWmiTlvTagShift;
      for (unsigned i = 0; i < 4; ++i) entry[i] = uint8_t(header >> (8 * i));
      wmiPut(entry + 4, 0, band);
      wmiPut(entry + 4, 1, chains ? chains : 1);
      wmiPut(entry + 4, 2, chains ? chains : 1);
    }
  return wmiEnd(w);
}

inline uint32_t wmiBuildVdevDelete(WmiWriter &w, uint8_t *buffer, uint32_t capacity, uint32_t vdevId)
{
  wmiBegin(w, buffer, capacity, kWmiCmdVdevDelete);
  uint8_t *cmd = wmiStruct(w, kWmiTagVdevDeleteCmd, 1);
  if (cmd) wmiPut(cmd, 0, vdevId);
  return wmiEnd(w);
}

// ------------------------------------------------------------------------------------------------ 605: a passive scan
struct WmiScanRequest {
  uint32_t scanId = kWmiScanId, requestorId = kWmiScanRequestorId, vdevId = 0;
  uint32_t channels[kAssocChannelCount] = {};   // the static table's 22, or every channel of the regulatory list (P23b)
  uint32_t channelCount = 0;
  bool passive = true;
  uint32_t dwellActiveMs = kWmiScanDwellActiveMs, dwellPassiveMs = kWmiScanDwellPassiveMs;
  uint32_t minRestMs = kWmiScanMinRestMs;
  uint32_t maxScanTimeMs = kWmiScanMaxTimeMs;
  // An active scan's directed probe (level 7, a network that does not say its name): the name the probe requests carry, and
  // the elements the firmware appends to them (the rates: a probe request must carry them). Empty: a wildcard probe, or none
  // at all for a passive scan.
  uint8_t ssid[kSsidMax] = {};
  uint32_t ssidLength = 0;
  const uint8_t *extraIe = nullptr;
  uint32_t extraIeLength = 0;
};

// The channel list this level scans: the 2.4 GHz band, then the 5 GHz band's channels that need no radar detection.
inline void wmiScanChannels(WmiScanRequest &request, bool with5GHz)
{
  request.channelCount = 0;
  for (uint32_t f : kScanChannels24) request.channels[request.channelCount++] = f;
  if (!with5GHz) return;
  for (uint32_t f : kScanChannels5) request.channels[request.channelCount++] = f;
}

// Reuse the radio's full scan plan for a periodic or requested refresh.
inline void wmiPrepareRefreshScan(WmiScanRequest &request, uint32_t id, uint32_t vdev, uint32_t limit, bool regulatory,
                                  bool associated)
{
  request.scanId = id;
  request.vdevId = vdev;
  request.passive = true;
  request.ssidLength = 0;
  request.extraIe = nullptr;
  request.extraIeLength = 0;
  if (associated) {
    request.dwellPassiveMs = 110; // enough for a common 100 TU beacon interval
    request.minRestMs = 200;     // give traffic multiple beacon intervals on the home channel
  }
  if (request.maxScanTimeMs > limit) request.maxScanTimeMs = limit;
  if (!request.channelCount && !regulatory) wmiScanChannels(request, true);
}

// Firmware can revisit a channel between home-channel rests. Count each
// frequency once so a silent but fully swept band can still age the list.
struct WmiScanCoverage {
  uint32_t missing = 0;
  bool visited[kAssocChannelCount] = {};

  void begin(const WmiScanRequest &request) {
    missing = request.channelCount;
    for (uint32_t i = 0; i < request.channelCount; ++i) visited[i] = false;
  }
  void visit(const WmiScanRequest &request, uint32_t freq) {
    for (uint32_t i = 0; i < request.channelCount; ++i) {
      if (request.channels[i] != freq) continue;
      if (!visited[i]) {
        visited[i] = true;
        --missing;
      }
      return;
    }
  }
};

// The start-scan command: the fixed structure (34 words, of which this level sets the identifiers, the dwell times and the
// flags), then the channel list as an array of 32-bit frequencies, then two empty arrays (no identifier to look for, no address
// to look for) and one empty array of extra elements — all four are written even when empty, as the firmware reads them by
// position.
inline uint32_t wmiBuildStartScan(WmiWriter &w, uint8_t *buffer, uint32_t capacity, const WmiScanRequest &request,
                                 uint32_t singleChannel = 0)
{
  const uint32_t channelCount = singleChannel ? 1 : request.channelCount;
  wmiBegin(w, buffer, capacity, kWmiCmdStartScan);
  uint8_t *cmd = wmiStruct(w, kWmiTagStartScanCmd, kWmiStartScanWords);
  if (cmd) {
    wmiPut(cmd, 0, request.scanId);
    wmiPut(cmd, 1, request.requestorId);
    wmiPut(cmd, 2, request.vdevId);
    wmiPut(cmd, 3, kWmiScanPriorityZero);
    wmiPut(cmd, 4, kWmiScanEvStarted | kWmiScanEvCompleted | kWmiScanEvBssChannel | kWmiScanEvForeignChannel |
                       kWmiScanEvDequeued);
    wmiPut(cmd, 5, request.dwellActiveMs);
    wmiPut(cmd, 6, request.dwellPassiveMs);
    wmiPut(cmd, 7, request.minRestMs);
    wmiPut(cmd, 8, kWmiScanMaxRestMs);
    wmiPut(cmd, 12, singleChannel && request.maxScanTimeMs > 1000 ? 1000 : request.maxScanTimeMs);
    wmiPut(cmd, 13, kWmiScanProbeDelayMs);
    wmiPut(cmd, 14, (request.passive ? kWmiScanFlagPassive : 0u) | kWmiScanFlagChanStatEvent);
    wmiPut(cmd, 16, channelCount);
    wmiPut(cmd, 17, 1);                        // one address to look for, the broadcast one below (this firmware's own host
                                               // always sends it, so that a later active scan's probes carry it)
    wmiPut(cmd, 18, request.ssidLength ? 1u : 0u);   // a network asked for by name (a directed probe), or none
    wmiPut(cmd, 19, request.extraIe ? request.extraIeLength : 0u);   // the elements added to a probe (their real length)
    wmiPut(cmd, 20, 0);                        // and no probe repeats
    wmiPut(cmd, 35, kWmiScanDwellActive2GhzMs);   // none of its own for the 2.4 GHz band: it takes the general one
    wmiPut(cmd, 36, kWmiScanDwell6GhzMs);         // and the 6 GHz band's two, which this scan never reaches
    wmiPut(cmd, 37, kWmiScanDwell6GhzMs);
  }
  uint8_t *channels = wmiTlv(w, kWmiTagArrayUint32, channelCount * 4);
  if (channels)
    for (uint32_t i = 0; i < channelCount; ++i) wmiPut(channels, i, singleChannel ? singleChannel : request.channels[i]);
  // the names to look for: none, or one {length word, 32 bytes}
  uint8_t *names = wmiTlv(w, kWmiTagArrayFixedStruct, request.ssidLength ? 4u + kSsidMax : 0u);
  if (names && request.ssidLength) {
    wmiPut(names, 0, request.ssidLength);
    for (uint32_t i = 0; i < request.ssidLength && i < kSsidMax; ++i) names[4 + i] = request.ssid[i];
  }
  uint8_t *bssid = wmiTlv(w, kWmiTagArrayFixedStruct, 8);   // one address entry: six bytes and two of padding
  if (bssid)
    for (unsigned i = 0; i < 6; ++i) bssid[i] = 0xff;
  // the elements to add to a probe: none, or the request's (padded to a whole word; the fixed structure has their length)
  const uint32_t ieBytes = request.extraIe ? request.extraIeLength : 0u;
  uint8_t *ies = wmiTlv(w, kWmiTagArrayByte, ieBytes);
  if (ies)
    for (uint32_t i = 0; i < ieBytes; ++i) ies[i] = request.extraIe[i];
  return wmiEnd(w);
}

inline uint32_t wmiBuildStopScan(WmiWriter &w, uint8_t *buffer, uint32_t capacity, const WmiScanRequest &request)
{
  wmiBegin(w, buffer, capacity, kWmiCmdStopScan);
  uint8_t *cmd = wmiStruct(w, kWmiTagStopScanCmd, 5);
  if (cmd) {
    // The firmware matches the scan by its identifier and the "this one" kind; the requestor and the virtual device are zero
    // in what its own host sends, and the same bytes go out here.
    wmiPut(cmd, 0, 0);
    wmiPut(cmd, 1, request.scanId);
    wmiPut(cmd, 2, kWmiStopScanOne);
    wmiPut(cmd, 3, 0);
    wmiPut(cmd, 4, kWmiPdevIdSoc);
  }
  return wmiEnd(w);
}

// ----------------------------------------------------------------------------- 606: the scan's events and its results
struct WmiScanEvent {
  uint32_t type = 0, reason = 0, freq = 0, requestorId = 0, scanId = 0, vdevId = 0;
};

inline bool wmiParseScanEvent(WmiScanEvent &out, const uint8_t *payload, uint32_t length)
{
  uint32_t size = 0;
  const uint8_t *ev = wmiFind(payload, length, kWmiTagScanEvent, &size);
  if (!ev || size < 4 * 6) return false;
  out.type = wmiGet(ev, 0);
  out.reason = wmiGet(ev, 1);
  out.freq = wmiGet(ev, 2);
  out.requestorId = wmiGet(ev, 3);
  out.scanId = wmiGet(ev, 4);
  out.vdevId = wmiGet(ev, 5);
  return true;
}

inline bool wmiScanCompleted(const WmiScanEvent &event)
{
  return (event.type & kWmiScanEvCompleted) && !(event.type & (kWmiScanEvDequeued | kWmiScanEvStartFailed)) &&
         event.reason == kWmiScanReasonCompleted;
}

inline const char *wmiScanReasonName(uint32_t reason)
{
  switch (reason) {
  case kWmiScanReasonCompleted: return "completed";
  case kWmiScanReasonCancelled: return "cancelled";
  case kWmiScanReasonPreempted: return "preempted";
  case kWmiScanReasonTimedOut: return "timed out";
  default: return "an internal failure of the firmware";
  }
}

// One network the scan found. The identifier and the address are kept so that the macOS side can list them; neither is ever
// part of a committed file (docs/drivers/wifi.md section 11), and the driver's own log masks the address unless it is asked not
// to (piano-wifi-bssid=1).
// What a join needs of a network's elements (level 7, WifiSta.h): its RSN element read into suites (the 00-0F-AC types as bits;
// a suite of another organisation sets the "other" bit), whether it also speaks WPA1 or HT, its rates as it announces them.
struct ScanSecurity {
  bool rsn = false, wpa1 = false;
  uint8_t mgmtCipher = kRsnMgmtCipherBipCmac128;   // RSN default if omitted
  uint8_t groupCipher = 0;          // the 00-0F-AC type, 0 when none or another organisation's
  uint32_t pairwise = 0, akm = 0;   // bit N: 00-0F-AC type N; bit 31: a suite of another organisation
  uint16_t rsnCaps = 0;
  bool truncated = false;           // the element ended inside a field: nothing after that field is believed
};

struct ScanEntry {
  uint8_t bssid[6] = {};
  char ssid[kSsidMax + 1] = {};
  uint8_t ssidRaw[kSsidMax] = {};   // the name's bytes as they came (a join compares these; ssid[] is the printable form)
  uint8_t ssidLength = 0;
  bool hidden = false;
  uint32_t freq = 0;
  uint8_t channel = 0;
  int32_t rssi = 0;
  uint32_t beacons = 0, probes = 0;
  uint16_t capability = 0;
  uint32_t heardFreq = 0;           // where the radio was tuned when it heard the frame (a strong neighbour leaks into the
                                    // channels next to its own: boot 10a heard a channel 40 access point while on 5260 MHz)
  bool offChannel = false;          // heardFreq is not the frequency of the channel the network names
  uint8_t htPrimary = 0;            // the HT operation element's primary channel, 0 when none
  uint16_t beaconInterval = 0;      // in TU, from the frame's fixed fields
  uint8_t dtimPeriod = 0;           // from the TIM element (beacons only), 0 when none was seen
  uint8_t rates[16] = {};           // the supported and extended rates, as the frame carries them (bit 7: basic)
  uint8_t rateCount = 0;
  bool ht = false;
  ScanSecurity security;
  uint8_t rsnElement[64] = {};      // the RSN element whole (identifier, length, body) for level 8's 802.1X port; 0 bytes when
  uint8_t rsnElementLength = 0;     // there is none or it is longer than this (the handshake's check then has nothing to compare)
  uint8_t rsnxe[18] = {}, rsnxeLength = 0;   // RSNXE header and up to 16 capability bytes
  bool rsnxeMalformed = false;
  // HT, VHT and WMM (level 7's piano-wifi-phy, boot 10r): the elements' bodies as the frame carried them (the HT operation's
  // first two bytes, the VHT operation's first three), and whether the network speaks WMM (QoS: HT needs it)
  uint8_t htCap[26] = {}, htOp[2] = {}, vhtCap[12] = {}, vhtOp[3] = {};
  bool htCapSeen = false, htOpSeen = false, vhtCapSeen = false, vhtOpSeen = false, wmm = false;
  // wifi6-he (opt-in): the network's HE capability and operation elements, as the frames carried them. The capability's body
  // (extension element 255, extension identifier 35): MAC 6, PHY 11, the MCS-NSS set of the width bits (4/8/12), then PPE
  // when present (kept as far as it fits, believed only whole for its own content — heCapBodyComplete). The operation's body
  // (extension identifier 36) in the standard's field order: the four-byte parameters word and the two-byte basic MCS-NSS
  // set, then — each only when its present bit says so, in this order — the three-byte VHT-operation information (bit 14:
  // the width a 5 GHz HE network names when it sends no VHT operation element of its own), a one-byte co-hosted indicator,
  // and a five-byte 6 GHz information; the buffer keeps the first bytes the read needs (11).
  uint8_t heCap[kDot11HeCapMaxBytes] = {}, heCapLength = 0;
  uint8_t heOp[11] = {}, heOpLength = 0;
  bool heCapSeen = false, heOpSeen = false;
  // The 802.11d Country element's alpha-2 (PianoWifiReg11dV1 mode 2, REG11D-HOST.md): the two letters the access point
  // advertises, the third body byte (the environment) ignored. Never logged, never published — only the mode-2 vote reads it.
  char country[2] = {};
  bool countrySeen = false;
  uint32_t heardRound = 0;          // the list's round when a frame of the network last came (scanExpire)
  uint64_t heardNs = 0;             // continuous clock at RX, when wifi-sleep-scans=1
};

struct ScanList {
  ScanEntry entries[kScanEntriesMax];
  uint32_t count = 0;
  // 2026-11-23 (scanExpire): the full scan rounds since the list began, and the frames the current round put in
  uint32_t round = 0, roundFrames = 0;
  // 2026-11-23 (T-18, office): the network the station is on (never evicted from a full list), and how many entries a full
  // list gave up for a newer network
  uint8_t keepBssid[6] = {};
  bool keepSet = false;
  uint32_t evicted = 0;
  // dropped: no room left in the list. badFrames: the firmware's own checks failed on the frame.
  uint32_t frames = 0, beacons = 0, probes = 0, ignored = 0, dropped = 0, badFrames = 0;
};

struct WmiMgmtRx {
  uint32_t channel = 0, snr = 0, rate = 0, phyMode = 0, bytes = 0, status = 0, flags = 0, freq = 0;
  int32_t rssi = 0;          // the header's own word, kept for the log
  int32_t signalDbm = 0;     // the signal-to-noise ratio plus the noise floor: what a list shows
  const uint8_t *frame = nullptr;
};

// The management frame of a scan result: its header and then the frame itself.
inline bool wmiParseMgmtRx(WmiMgmtRx &out, const uint8_t *payload, uint32_t length)
{
  uint32_t size = 0;
  const uint8_t *hdr = wmiFind(payload, length, kWmiTagMgmtRxHeader, &size);
  if (!hdr || size < 4 * 12) return false;
  out.channel = wmiGet(hdr, 0);
  out.snr = wmiGet(hdr, 1);
  out.rate = wmiGet(hdr, 2);
  out.phyMode = wmiGet(hdr, 3);
  out.bytes = wmiGet(hdr, 4);
  out.status = wmiGet(hdr, 5);
  out.flags = wmiGet(hdr, 10);
  out.rssi = int32_t(wmiGet(hdr, 11));
  out.freq = size >= 4 * 17 ? wmiGet(hdr, 16) : 0;
  out.signalDbm = int32_t(out.snr) + kNoiseFloorDbm;
  uint32_t frameBytes = 0;
  const uint8_t *frame = wmiFind(payload, length, kWmiTagArrayByte, &frameBytes);
  if (!frame || !out.bytes || out.bytes > frameBytes) return false;
  out.frame = frame;
  return true;
}

// The identifier and the address out of a beacon or a probe answer: the frame's third address is the network's, and its body
// carries the elements, of which element 0 is the name and element 3 the channel. An element that runs past the frame ends the
// walk (a frame from the air is never trusted for its own length).
// A channel number's centre frequency: 1-13 and 14 on 2.4 GHz, 32-177 on 5 GHz (which band a number is in is plain from the
// number on these two bands). `heard` decides only for a 6 GHz frame (a number that is not a 2.4/5 GHz one), whose frequency
// is then the header's. 0 when the number is no channel of ours.
inline uint32_t dot11ChannelFreq(uint32_t channel, uint32_t heard)
{
  if (heard >= 5925) return 0;
  if (channel >= 1 && channel <= 13) return 2407 + 5 * channel;
  if (channel == 14) return 2484;
  if (channel >= 32 && channel <= 177) return 5000 + 5 * channel;
  return 0;
}

inline uint32_t dot11ChannelOfFreq(uint32_t mhz)
{
  if (mhz == 2484) return 14;
  if (mhz >= 2412 && mhz <= 2472 && (mhz - 2407) % 5 == 0) return (mhz - 2407) / 5;
  if (mhz >= 5160 && mhz <= 5885 && mhz % 5 == 0) return (mhz - 5000) / 5;
  return 0;
}

// The RSN element's body (version, group suite, pairwise suites, key-management suites, capabilities), from the air: every
// count is checked against what is left, and a field cut short ends the read with `truncated` (what came before stands).
inline void wmiParseRsn(ScanSecurity &out, const uint8_t *body, uint32_t bytes)
{
  out.rsn = true;
  uint32_t at = 2;   // the version
  if (!body || bytes < at || body[0] != 1 || body[1] != 0) {
    out.truncated = true;
    return;
  }
  auto suite = [&](uint32_t from, uint8_t &type) {
    const bool ours = body[from] == 0x00 && body[from + 1] == 0x0f && body[from + 2] == 0xac;
    type = ours ? body[from + 3] : 0;
    return ours;
  };
  if (bytes < at + 4) {
    // An element of the version alone means the defaults: CCMP both ways and PSK (802.11's own rule for an omitted field).
    out.groupCipher = kRsnCipherCcmp;
    out.pairwise = 1u << kRsnCipherCcmp;
    out.akm = 1u << kRsnAkmPsk;
    out.truncated = bytes != at;
    return;
  }
  uint8_t type = 0;
  if (suite(at, type)) out.groupCipher = type;
  at += 4;
  for (unsigned list = 0; list < 2; ++list) {
    uint32_t &bits = list ? out.akm : out.pairwise;
    if (bytes < at + 2) {
      if (!bits) bits = list ? (1u << kRsnAkmPsk) : (1u << kRsnCipherCcmp);
      if (bytes != at) out.truncated = true;
      return;
    }
    const uint32_t count = uint32_t(body[at] | body[at + 1] << 8);
    at += 2;
    if (count > 16 || bytes < at + 4 * count) {
      out.truncated = true;
      return;
    }
    for (uint32_t i = 0; i < count; ++i, at += 4) {
      if (suite(at, type) && type < 31) bits |= 1u << type;
      else bits |= 1u << 31;
    }
  }
  if (bytes == at) return;
  if (bytes - at == 1) {
    out.truncated = true;
    return;
  }
  out.rsnCaps = uint16_t(body[at] | body[at + 1] << 8);
  at += 2;
  if (bytes == at) return;
  if (bytes - at < 2) {
    out.truncated = true;
    return;
  }
  const uint32_t pmkids = uint32_t(body[at] | body[at + 1] << 8);
  at += 2;
  const uint32_t pmkidBytes = pmkids * 16;
  out.truncated = bytes - at < pmkidBytes || (bytes - at != pmkidBytes && bytes - at != pmkidBytes + 4);
  if (!out.truncated && bytes - at == pmkidBytes + 4) suite(at + pmkidBytes, out.mgmtCipher);
}

// The HE capability body's own lengths (the standard's rules, shared with the choice in WifiHtVht.h): the MCS-NSS set from
// the width bits of PHY capability 0 (four bytes, four more when 160 is named, four more when 80+80 is); the PPE thresholds
// from their own first byte — a header of **seven** bits (three of streams-minus-one, four of RU index bitmask), then six
// bits per stream and set RU index, rounded up to whole bytes. Two streams and one RU: (7 + 12 + 7) / 8 = **3** bytes.
inline uint32_t heMcsNssSetBytes(uint8_t widthBits)
{
  uint32_t count = kDot11HeMcsNssBytes;
  if (widthBits & kDot11HeWidth160In5G) count += 4;
  if (widthBits & kDot11HeWidth80p80In5G) count += 4;
  return count;
}

inline uint32_t hePpeFieldBytes(uint8_t header)
{
  unsigned ru = 0;
  for (unsigned i = 0; i < 4; ++i) ru += ((header & kDot11HePpeRuMask) >> kDot11HePpeRuShift) >> i & 1u;
  const unsigned nss = (header & kDot11HePpeNssMask) + 1;
  return uint32_t((7 + ru * nss * 6 + 7) >> 3);
}

// Whether a HE capability body is complete for its own content: MAC 6 + PHY 11, the MCS-NSS set its width bits ask for,
// and the PPE thresholds of their own header when PHY capability 6 says they are there. A body cut short inside any of
// them is a truncated element: the beacon parse does not believe it (and the lane stays off it).
inline bool heCapBodyComplete(const uint8_t *cap, uint32_t bytes)
{
  if (!cap || bytes < kDot11HeCapMinBytes) return false;
  uint32_t need = kDot11HeCapMacBytes + kDot11HeCapPhyBytes + heMcsNssSetBytes(cap[kDot11HeCapMacBytes]);
  if (cap[kDot11HeCapMacBytes + 6] & kDot11HePhyCap6PpePresent) {
    if (bytes < need + 1) return false;   // not even the PPE header byte is there
    need += hePpeFieldBytes(cap[need]);
  }
  return bytes >= need;
}

// The HE capability body's own lengths (the standard's rules, shared with the choice in WifiHtVht.h): the MCS-NSS set from
// the width bits of PHY capability 0 (four bytes, four more when 160 is named, four more when 80+80 is); the PPE thresholds
// from their own first byte — a header of **seven** bits (three of streams-minus-one, four of RU index bitmask), then six
// bits per stream and set RU index, rounded up to whole bytes. Two streams and one RU: (7 + 12 + 7) / 8 = **3** bytes.
inline uint32_t heMcsNssSetBytes(uint8_t widthBits)
{
  uint32_t count = kDot11HeMcsNssBytes;
  if (widthBits & kDot11HeWidth160In5G) count += 4;
  if (widthBits & kDot11HeWidth80p80In5G) count += 4;
  return count;
}

inline uint32_t hePpeFieldBytes(uint8_t header)
{
  unsigned ru = 0;
  for (unsigned i = 0; i < 4; ++i) ru += ((header & kDot11HePpeRuMask) >> kDot11HePpeRuShift) >> i & 1u;
  const unsigned nss = (header & kDot11HePpeNssMask) + 1;
  return uint32_t((7 + ru * nss * 6 + 7) >> 3);
}

// Whether a HE capability body is complete for its own content: MAC 6 + PHY 11, the MCS-NSS set its width bits ask for,
// and the PPE thresholds of their own header when PHY capability 6 says they are there. A body cut short inside any of
// them is a truncated element: the beacon parse does not believe it (and the lane stays off it).
inline bool heCapBodyComplete(const uint8_t *cap, uint32_t bytes)
{
  if (!cap || bytes < kDot11HeCapMinBytes) return false;
  uint32_t need = kDot11HeCapMacBytes + kDot11HeCapPhyBytes + heMcsNssSetBytes(cap[kDot11HeCapMacBytes]);
  if (cap[kDot11HeCapMacBytes + 6] & kDot11HePhyCap6PpePresent) {
    if (bytes < need + 1) return false;   // not even the PPE header byte is there
    need += hePpeFieldBytes(cap[need]);
  }
  return bytes >= need;
}

inline bool wmiParseBeacon(ScanEntry &out, const uint8_t *frame, uint32_t length, bool &isProbe)
{
  if (!frame || length < kDot11HeaderBytes + kDot11BeaconFixedBytes) return false;
  const uint32_t control = frame[0];
  if ((control & kDot11FcTypeMask) != kDot11FcTypeManagement) return false;
  const uint32_t subtype = control & kDot11FcSubtypeMask;
  if (subtype != kDot11SubtypeBeacon && subtype != kDot11SubtypeProbeResponse) return false;
  isProbe = subtype == kDot11SubtypeProbeResponse;
  for (unsigned i = 0; i < 6; ++i) out.bssid[i] = frame[16 + i];   // the third address
  out.beaconInterval = uint16_t(frame[kDot11HeaderBytes + 8] | frame[kDot11HeaderBytes + 9] << 8);
  out.capability = uint16_t(frame[kDot11HeaderBytes + 10] | frame[kDot11HeaderBytes + 11] << 8);
  uint32_t at = kDot11HeaderBytes + kDot11BeaconFixedBytes;
  while (at + 2 <= length) {
    const uint32_t id = frame[at], bytes = frame[at + 1];
    if (at + 2 + bytes > length) {
      if (id == PIANO_WIFI_RSNXE_ID) out.rsnxeMalformed = true;
      break;
    }
    const uint8_t *body = frame + at + 2;
    if (id == kDot11ElementSsid && bytes <= kSsidMax) {
      out.ssidLength = uint8_t(bytes);
      for (uint32_t i = 0; i < bytes; ++i) {
        const uint8_t c = body[i];
        out.ssidRaw[i] = c;
        out.ssid[i] = (c >= 0x20 && c < 0x7f) ? char(c) : '?';   // printable only: a name is logged, never a byte string
      }
      out.ssid[bytes] = 0;
      // A hidden network sends an empty name or a name of zero bytes of its real length.
      bool zeros = bytes > 0;
      for (uint32_t i = 0; i < bytes; ++i) zeros = zeros && body[i] == 0;
      out.hidden = bytes == 0 || zeros;
    } else if (id == kDot11ElementDsParams && bytes == 1) {
      out.channel = body[0];
    } else if ((id == kDot11ElementRates || id == kDot11ElementExtRates) && bytes) {
      for (uint32_t i = 0; i < bytes && out.rateCount < sizeof out.rates; ++i) out.rates[out.rateCount++] = body[i];
    } else if (id == kDot11ElementTim && bytes >= 2) {
      out.dtimPeriod = body[1];
    } else if (id == kDot11ElementRsn && bytes >= 2) {
      wmiParseRsn(out.security, body, bytes);
      if (2 + bytes <= sizeof out.rsnElement) {
        for (uint32_t i = 0; i < 2 + bytes; ++i) out.rsnElement[i] = frame[at + i];
        out.rsnElementLength = uint8_t(2 + bytes);
      }
    } else if (id == PIANO_WIFI_RSNXE_ID) {
      if (out.rsnxeLength || !bytes || bytes > sizeof out.rsnxe - 2 || (body[0] & 15u) + 1 != bytes) {
        out.rsnxeMalformed = true;
      } else {
        out.rsnxeLength = uint8_t(2 + bytes);
        for (uint32_t i = 0; i < out.rsnxeLength; ++i) out.rsnxe[i] = frame[at + i];
      }
    } else if (id == kDot11ElementHtCap) {
      out.ht = true;
      if (bytes >= kDot11HtCapBytes) {
        for (uint32_t i = 0; i < kDot11HtCapBytes; ++i) out.htCap[i] = body[i];
        out.htCapSeen = true;
      }
    } else if (id == kDot11ElementHtOperation && bytes >= 1) {
      out.htPrimary = body[0];
      if (bytes >= 2) {
        out.htOp[0] = body[0];
        out.htOp[1] = body[1];
        out.htOpSeen = true;
      }
    } else if (id == kDot11ElementVhtCap && bytes >= kDot11VhtCapBytes) {
      for (uint32_t i = 0; i < kDot11VhtCapBytes; ++i) out.vhtCap[i] = body[i];
      out.vhtCapSeen = true;
    } else if (id == kDot11ElementVhtOperation && bytes >= 3) {
      for (uint32_t i = 0; i < 3; ++i) out.vhtOp[i] = body[i];
      out.vhtOpSeen = true;
    } else if (id == kDot11ElementExtension && bytes >= 1) {
      // 802.11ax: element 255's first body byte names the extension. 35 the HE capabilities, 36 the HE operation; nothing
      // else of the extension element is this level's business. The capability is believed only whole for its own content
      // (P1 review: the width bits make the MCS-NSS set 8 or 12 bytes, and a PPE-present body carries the thresholds — a
      // fixed minimum accepts a set cut short in the middle); it is still kept as far as it fits.
      if (body[0] == kDot11ExtIdHeCap && heCapBodyComplete(body + 1, bytes - 1)) {
        const uint32_t keep = bytes - 1 < sizeof out.heCap ? bytes - 1 : sizeof out.heCap;
        for (uint32_t i = 0; i < keep; ++i) out.heCap[i] = body[1 + i];
        out.heCapLength = uint8_t(keep);
        out.heCapSeen = true;
      } else if (body[0] == kDot11ExtIdHeOperation && bytes - 1 >= 6) {
        const uint32_t keep = bytes - 1 < sizeof out.heOp ? bytes - 1 : sizeof out.heOp;
        for (uint32_t i = 0; i < keep; ++i) out.heOp[i] = body[1 + i];
        out.heOpLength = uint8_t(keep);
        out.heOpSeen = true;
      }
    } else if (id == kDot11ElementVendor && bytes >= 4 && body[0] == 0x00 && body[1] == 0x50 && body[2] == 0xf2 &&
               body[3] == 0x01) {
      out.security.wpa1 = true;
    } else if (id == kDot11ElementVendor && bytes >= 5 && body[0] == 0x00 && body[1] == 0x50 && body[2] == 0xf2 &&
               body[3] == 0x02 && body[4] <= 1) {
      out.wmm = true;   // WMM's information (0) or parameter (1) element
    } else if (id == kDot11ElementCountry && bytes >= 3) {
      // The Country element's first channel triplet (and every one after it) stays inside the frame by the loop's own
      // rule: an element that runs past the frame ends the walk before this branch is reached (REG11D-HOST.md).
      out.country[0] = char(body[0]);
      out.country[1] = char(body[1]);
      out.countrySeen = true;
    }
    at += 2 + bytes;
  }
  return true;
}

// A frame into the list: a network already there is updated (the strongest signal and the counters), a new one is added while
// there is room. Returns the entry, or null when the list is full, the frame did not pass the firmware's own checks, or it is
// not a scan result.
inline ScanEntry *scanAdd(ScanList &list, const WmiMgmtRx &rx, uint64_t heardNs = 0)
{
  ++list.frames;
  if (rx.status & kWmiRxStatusBad) {   // a frame whose check failed may carry any bytes at all: nothing of it is believed
    ++list.badFrames;
    return nullptr;
  }
  ScanEntry found;
  bool isProbe = false;
  if (!wmiParseBeacon(found, rx.frame, rx.bytes, isProbe)) {
    ++list.ignored;
    return nullptr;
  }
  // The network's own channel is what its frame says (the DS parameter set, else the HT operation's primary channel), and
  // its frequency is that channel's: the header's frequency is only where the radio was tuned when it heard the frame, which
  // for a strong neighbour can be another channel altogether (boot 10a, 2026-11-13: an access point of channel 40 heard at
  // 5260 MHz, joined on 5260, and its authentication never acknowledged). The header's channel number and frequency are
  // used only when the frame names no channel.
  found.heardFreq = rx.freq;
  if (!found.channel && found.htPrimary) found.channel = found.htPrimary;
  if (!found.channel && rx.channel && rx.channel <= 233) found.channel = uint8_t(rx.channel);
  const uint32_t named = dot11ChannelFreq(found.channel, rx.freq);
  found.freq = named ? named : rx.freq;
  found.offChannel = named && rx.freq && rx.freq != named;
  found.rssi = rx.signalDbm;
  found.heardRound = list.round;
  found.heardNs = heardNs;
  ++list.roundFrames;
  if (isProbe) ++list.probes;
  else ++list.beacons;
  for (uint32_t i = 0; i < list.count; ++i) {
    ScanEntry &have = list.entries[i];
    bool same = true;
    for (unsigned k = 0; k < 6; ++k) same = same && have.bssid[k] == found.bssid[k];
    if (!same) continue;
    // T-18 (office, many access points of one network): the signal is this round's strongest, not the best ever heard: a
    // far access point heard strong an hour ago must not win the rejoin over the one next to the tablet now
    if (have.heardRound != list.round || found.rssi > have.rssi) have.rssi = found.rssi;
    if (found.ssidLength && !found.hidden && (!have.ssidLength || have.hidden)) {
      have.ssidLength = found.ssidLength;
      for (unsigned k = 0; k <= kSsidMax; ++k) have.ssid[k] = found.ssid[k];
      for (unsigned k = 0; k < kSsidMax; ++k) have.ssidRaw[k] = found.ssidRaw[k];
      have.hidden = false;
    }
    if (found.channel) have.channel = found.channel;
    if (found.freq) have.freq = found.freq;
    if (found.heardFreq) have.heardFreq = found.heardFreq;
    have.offChannel = found.offChannel;
    if (found.htPrimary) have.htPrimary = found.htPrimary;
    // The newest frame's elements stand (a probe answer carries no TIM, so the DTIM period is kept from a beacon).
    if (found.beaconInterval) have.beaconInterval = found.beaconInterval;
    if (found.dtimPeriod) have.dtimPeriod = found.dtimPeriod;
    if (found.rateCount) {
      have.rateCount = found.rateCount;
      for (unsigned k = 0; k < sizeof have.rates; ++k) have.rates[k] = found.rates[k];
    }
    have.capability = found.capability;
    have.ht = have.ht || found.ht;
    if (found.security.rsn || found.security.wpa1) have.security = found.security;
    if (found.security.rsn || found.rsnxeLength || found.rsnxeMalformed) {
      have.rsnxeLength = found.rsnxeLength;
      have.rsnxeMalformed = found.rsnxeMalformed;
      for (uint32_t i = 0; i < found.rsnxeLength; ++i) have.rsnxe[i] = found.rsnxe[i];
    }
    if (found.rsnElementLength) {
      have.rsnElementLength = found.rsnElementLength;
      for (unsigned k = 0; k < sizeof have.rsnElement; ++k) have.rsnElement[k] = found.rsnElement[k];
    }
    if (found.htCapSeen) {
      for (unsigned k = 0; k < sizeof have.htCap; ++k) have.htCap[k] = found.htCap[k];
      have.htCapSeen = true;
    }
    if (found.htOpSeen) {
      have.htOp[0] = found.htOp[0];
      have.htOp[1] = found.htOp[1];
      have.htOpSeen = true;
    }
    if (found.vhtCapSeen) {
      for (unsigned k = 0; k < sizeof have.vhtCap; ++k) have.vhtCap[k] = found.vhtCap[k];
      have.vhtCapSeen = true;
    }
    if (found.vhtOpSeen) {
      for (unsigned k = 0; k < sizeof have.vhtOp; ++k) have.vhtOp[k] = found.vhtOp[k];
      have.vhtOpSeen = true;
    }
    if (found.heCapSeen) {
      for (unsigned k = 0; k < sizeof have.heCap; ++k) have.heCap[k] = found.heCap[k];
      have.heCapLength = found.heCapLength;
      have.heCapSeen = true;
    }
    if (found.heOpSeen) {
      for (unsigned k = 0; k < sizeof have.heOp; ++k) have.heOp[k] = found.heOp[k];
      have.heOpLength = found.heOpLength;
      have.heOpSeen = true;
    }
    have.wmm = have.wmm || found.wmm;
    if (found.countrySeen) {
      have.country[0] = found.country[0];
      have.country[1] = found.country[1];
      have.countrySeen = true;
    }
    have.heardRound = found.heardRound;
    have.heardNs = found.heardNs;
    if (isProbe) ++have.probes;
    else ++have.beacons;
    return &have;
  }
  ScanEntry *slot = nullptr;
  if (list.count == kScanEntriesMax) {
    // T-18 (office: more than 32 networks in the air): a full list gives up its stalest entry (heard in the oldest round,
    // then the weakest) for a network heard now, when that entry was not heard in this round or is weaker than the new one;
    // the network the station is on is never given up. Before, a full list dropped every newer network for good, so the
    // access point next to the tablet could be missing from every rejoin.
    ScanEntry *victim = nullptr;
    for (uint32_t i = 0; i < list.count; ++i) {
      ScanEntry &e = list.entries[i];
      bool keep = list.keepSet;
      for (unsigned k = 0; keep && k < 6; ++k) keep = e.bssid[k] == list.keepBssid[k];
      if (keep) continue;
      if (!victim || e.heardRound < victim->heardRound || (e.heardRound == victim->heardRound && e.rssi < victim->rssi)) victim = &e;
    }
    if (!victim || (victim->heardRound >= list.round && victim->rssi >= found.rssi)) {
      ++list.dropped;
      return nullptr;
    }
    ++list.evicted;
    slot = victim;
  } else {
    slot = &list.entries[list.count++];
  }
  ScanEntry &entry = *slot;
  entry = found;
  entry.beacons = isProbe ? 0 : 1;
  entry.probes = isProbe ? 1 : 0;
  return &entry;
}

// A candidate newly visible to Apple can restart discovery even if the last
// scan was empty. A known entry can miss a scan without leaving the cache.
inline bool scanFoundCandidate(const ScanList &previous, const ScanList &current)
{
  for (uint32_t i = 0; i < current.count; ++i) {
    const ScanEntry &entry = current.entries[i];
    if (entry.heardRound != current.round || entry.hidden || !entry.ssidLength || !dot11ChannelOfFreq(entry.freq)) continue;
    bool known = false;
    for (uint32_t j = 0; j < previous.count && !known; ++j) {
      const ScanEntry &old = previous.entries[j];
      if (old.hidden || old.ssidLength != entry.ssidLength || old.freq != entry.freq)
        continue;
      known = true;
      for (unsigned k = 0; k < sizeof entry.bssid && known; ++k) known = old.bssid[k] == entry.bssid[k];
      for (unsigned k = 0; k < entry.ssidLength && known; ++k) known = old.ssidRaw[k] == entry.ssidRaw[k];
    }
    if (!known) return true;
  }
  return false;
}

// 2026-11-23 (private evidence notes): the list forgets. Before it, a network stayed in the list,
// and in every SCAN_RESULT airportd read (stamped with the time of the read), long after it was gone: a hotspot switched off
// was offered to auto-join again and again, every join of it failed, and the list's 32 places filled for good. A full scan
// begins a round (scanRoundBegin); at its end scanExpire removes every entry not heard in the last `keep` rounds (two:
// wpa_supplicant's bss_expiration_scan_count), and `suspect` (the access point an association just lost by itself) as soon as
// one round has not heard it. A silent round removes nothing unless the worker verified a full channel sweep, and
// `keepBssid` (the network the station is on) is never removed. Returns how many entries went.
inline void scanRoundBegin(ScanList &list)
{
  ++list.round;
  list.roundFrames = 0;
}

inline void scanRoundCancel(ScanList &list)
{
  if (list.round) {
    for (uint32_t i = 0; i < list.count; ++i)
      if (list.entries[i].heardRound == list.round) --list.entries[i].heardRound;
    --list.round;
  }
  list.roundFrames = 0;
}

inline uint32_t scanExpire(ScanList &list, uint32_t keep, const uint8_t *suspect, const uint8_t *keepBssid, bool swept = false,
                           uint64_t nowNs = 0)
{
  const bool expireRounds = list.round && (list.roundFrames || swept) && keep;
  if (!expireRounds && !nowNs) return 0;
  auto same = [](const uint8_t *a, const uint8_t *b) {
    if (!a || !b) return false;
    for (unsigned k = 0; k < 6; ++k)
      if (a[k] != b[k]) return false;
    return true;
  };
  uint32_t kept = 0, removed = 0;
  for (uint32_t i = 0; i < list.count; ++i) {
    const ScanEntry &e = list.entries[i];
    // an entry stamped by an earlier list (a restart's seeded network) counts as heard now
    const uint32_t missed = e.heardRound <= list.round ? list.round - e.heardRound : 0;
    const bool gone = !same(e.bssid, keepBssid) && (scanExpired(e.heardNs, nowNs) ||
                      (expireRounds && (missed >= keep || (missed >= 1 && same(e.bssid, suspect)))));
    if (gone) {
      ++removed;
      continue;
    }
    if (kept != i) list.entries[kept] = e;
    ++kept;
  }
  list.count = kept;   // every reader stops at count; scanAdd writes a new entry whole
  return removed;
}

inline uint32_t scanFinishRefresh(ScanList &list, bool completed, const uint8_t *suspect, const uint8_t *keepBssid,
                                  bool swept = false, uint64_t nowNs = 0)
{
  constexpr uint32_t kScanExpireRounds = 2;
  if (!completed || (!list.roundFrames && !swept)) {
    scanRoundCancel(list);
    return completed && nowNs ? scanExpire(list, 0, nullptr, keepBssid, false, nowNs) : 0;
  }
  return scanExpire(list, kScanExpireRounds, suspect, keepBssid, swept, nowNs);
}

// The address of a network as a line may carry it: masked to its first three bytes unless the owner asked for all of it, so
// that a log pasted into a document cannot carry the owner's environment (section 11).
inline void scanFormatBssid(const ScanEntry &entry, bool full, char *out, uint32_t capacity)
{
  static const char *const hex = "0123456789abcdef";
  if (!out || capacity < 18) return;
  uint32_t n = 0;
  for (unsigned i = 0; i < 6 && n + 3 < capacity; ++i) {
    if (i) out[n++] = ':';
    if (full || i < 3) {
      out[n++] = hex[entry.bssid[i] >> 4];
      out[n++] = hex[entry.bssid[i] & 0xf];
    } else {
      out[n++] = '*';
      out[n++] = '*';
    }
  }
  out[n] = 0;
}

}  // namespace pianowifi
