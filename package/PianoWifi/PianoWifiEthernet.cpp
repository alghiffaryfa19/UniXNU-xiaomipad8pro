// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifiEthernet: the macOS side of the Wi-Fi path as docs/drivers/wifi.md section 5.2 B settles it — **an Ethernet-like
// interface, not a Wi-Fi one**: an IOEthernetController that publishes the interface (en0 on the 27.3 line, boot 10b; en1 where
// PianoNullEthernet takes en0), built in, carrying the networks PianoWifi's level 6 scan found as the registry property
// `piano-wifi-scan`. With PianoWifi's level 8 it carries the station's frames (802.3 both ways) through PianoWifi's network
// boundary (PianoWifiNet.h): it attaches with piano_wifi_net_attach, its output goes to piano_wifi_net_send, PianoWifi's thread
// hands it the received frames and the link's state (up once the port is authorized, down when the association ends). EAPOL
// frames never come here: they are the 802.1X port's (docs §13.7).
//
// Why a separate kext: the controller needs IONetworkingFamily, and PianoWifi — which owns the chip, the rails and the DMA
// window — needs nothing of it. This one has no hardware of its own: it matches the resource `PianoWifiLink`, which PianoWifi
// publishes only when level 6 came up, so without `piano-wifi=6` (or when the level failed) macOS never sees the interface.
// It links against PianoWifi (a library dependency) for the three boundary functions. Its shape is PianoNullEthernet's, which
// is already vtable-checked in this collection (tooling/k27/kext/PianoWifiEthernet.json carries the same check).
//
// The address: the interface takes the virtual device's (PianoWifi's property `piano-wifi-mac`), which the station's frames
// carry as their source; until that is there it keeps the locally administered address below, piano's own made-up one and
// not the unit's (the unit's own is in the `persist` partition, never logged, never committed).
#include "../include/PianoDriverDefaults.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOBSD.h>   // kIOBSDNameKey
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <sys/sysctl.h>
#include <net/kpi_interface.h>
#include <net/if.h>   // IFF_UP, IFF_RUNNING
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"   // the family's headers mix anonymous enums
#define __PRIVATE_SPI__   // the shipped family uses IONetworkController's reserved slots 2-5, as PianoNullEthernet does
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkData.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IONetworkStats.h>
#include <IOKit/network/IOOutputQueue.h>   // kIOReturnOutputDropped
#pragma clang diagnostic pop
#include "../include/PianoIfSelfName.h"   // en0 takes unit 0 in the kernel at the hand-over (2026-12-05)
#include "PianoWifiNet.h"
#include "WifiLinkQuality.h"
#include "WifiTxPull.h"   // the TX pull model's contract (piano-wifi-tx-pull), shared with tests/tx_pull_host.cpp
#include "WifiApple80211.h"   // kSheng*: the UniXNU-sheng binding bits, read where the medium is chosen (below; the class
                              // that acts on them is included at the end of this file)

// The k27 family's private SPI, called directly: the shipped family exports the symbols (the SDK header hides them), and a
// virtual re-declaration would call through a vtable slot that is not the family's. PianoUsbNet's pattern (oqStart...).
//   configureOutputPullModel(queueSlots, options, bufPool, bufSize, startDelayTimeoutUs): the family's driver queue and the
//   switch that makes it call outputStart instead of outputPacket (the classq's packets then give the sending socket the
//   flow advisory).
//   dequeueOutputPackets(maxCount, packets, nextState, &got, &bytes): takes up to maxCount packets out of the family's
//   classq; up to one at a time here, and only after the boundary said the ring has room, so a frame the ring cannot take
//   is never already dequeued.
//   signalOutputThread(0): wakes the family's output thread, which calls outputStart again.
//   startOutputThread(0) / stopOutputThread(0): the output thread is born in state Init|Halted (the family's
//   IONetworkInterface constructor) and if_start_precheck returns early while Halted, so outputStart is never reached
//   until the driver starts the thread (this is why the pull boots showed outstart=0: configureOutputPullModel alone
//   does not run it). Pull-model drivers call startOutputThread when they are ready to send and stopOutputThread when
//   they stop. Names verified against the k27 KC's exports (out/k27/kc-k27-native.nm).
IOReturn ifaceConfigureOutputPullModel(IONetworkInterface *, UInt32, UInt32, UInt32, UInt32, UInt32)
    __asm("__ZN18IONetworkInterface24configureOutputPullModelEjjjjj");
IOReturn ifaceDequeueOutputPackets(IONetworkInterface *, UInt32, mbuf_t *, mbuf_t *, UInt32 *, UInt64 *)
    __asm("__ZN18IONetworkInterface20dequeueOutputPacketsEjPP6__mbufS2_PjPy");
IOReturn ifaceSignalOutputThread(IONetworkInterface *, UInt32) __asm("__ZN18IONetworkInterface18signalOutputThreadEj");
IOReturn ifaceStartOutputThread(IONetworkInterface *, UInt32) __asm("__ZN18IONetworkInterface17startOutputThreadEj");
IOReturn ifaceStopOutputThread(IONetworkInterface *, UInt32) __asm("__ZN18IONetworkInterface16stopOutputThreadEj");

namespace {
constexpr UInt64 kLinkSpeed = 150 * 1000000ULL;      // what a 2.4 GHz link of this chip reaches; macOS shows it, nothing more
constexpr uint64_t kWaitNs = 2ULL * 1000 * 1000 * 1000;

static_assert(pianowifi::kTxPullRingFull == ENOBUFS, "kTxPullRingFull is the full ring's answer (ENOBUFS)");
static_assert(pianowifi::kTxPullQueueSlots >= 128, "the family's driver queue holds at least one depth of PianoWifi's ring");

// The TX pull model's counters (WifiTxPull.h): file-statics so machdep.piano_wifi_tx_pull_state reads them without holding
// on to a driver (PianoWifi.cpp's gNetSend* pattern). The family's output thread and PianoWifi's thread meet on them, so the
// kext reaches every field with __atomic builtins; mode and configured are fixed before the attach lets callbacks in.
// (sysctl.h's own SYSCTL_DECL(_machdep) gives sysctl__machdep_children; PianoWifi80211.h repeats it further down.)
pianowifi::TxPullModel gTxPull;
struct sysctl_oid gOidTxPullState;
bool gOidTxPullUp;

int sysctlTxPullState(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  pianowifi::TxPullModel snapshot;
  snapshot.mode = gTxPull.mode;
  snapshot.configured = gTxPull.configured;
  snapshot.reserve = gTxPull.reserve;
  snapshot.outputStartCalls = __atomic_load_n(&gTxPull.outputStartCalls, __ATOMIC_RELAXED);
  snapshot.dequeued = __atomic_load_n(&gTxPull.dequeued, __ATOMIC_RELAXED);
  snapshot.fullStops = __atomic_load_n(&gTxPull.fullStops, __ATOMIC_RELAXED);
  snapshot.signals = __atomic_load_n(&gTxPull.signals, __ATOMIC_RELAXED);
  snapshot.turns = __atomic_load_n(&gTxPull.turns, __ATOMIC_RELAXED);
  char line[192];
  const size_t n = snapshot.format(line, sizeof line);
  if (req->newptr) return EPERM;
  return SYSCTL_OUT(req, line, n + 1);
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[300];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoWifiEthernet: %s\n", line);
}
}  // namespace

class PianoWifiEthernet : public IOEthernetController {
  OSDeclareDefaultStructors(PianoWifiEthernet)

  IOEthernetInterface *fInterface = nullptr;
  bool fTakeEn0 = false;   // piano-wifi-en0=1: take over PianoNullEthernet's built-in en0 (its address, primary)
  // piano-wifi-txerr (boot 10s, default 1): an output refused returns its errno (ENOBUFS when PianoWifi's queue is full,
  // ENETDOWN, EMSGSIZE). With no output queue the family's if_output returns outputPacket's value to the stack as an errno:
  // kIOReturnOutputDropped is 2, ENOENT, which TCP does not take for a full queue and hands to the writer (boots 10q and 10r:
  // every upload's nc ended after 0.1-0.6 s, when the queue first filled); TCP takes ENOBUFS as a full queue and goes on.
  bool fTxErrno = true;
  bool takeOverEn0();
  // A work loop of its own (PianoUsbNet's pattern). Boot 10g: without one the controller had its provider's (IOResources,
  // none), the family's command gate never ran, and en0 was UP and RUNNING in ifconfig while enable() was never called and
  // not one frame reached outputPacket.
  IOWorkLoop *fWorkLoop = nullptr;
  // Locally administered, "PIAN"; not the unit's own. The same as WifiHw.h kLocalMac, the virtual device's address when the
  // firmware reports none; never PianoNullEthernet's 0x01 (boot 10h: an interface with en0's address got no name of its own).
  // PianoWifi publishes the address the device really took as piano-wifi-mac, which wins.
  IOEthernetAddress fAddress = {{0x02, 0x50, 0x49, 0x41, 0x4e, 0x04}};
  bool fAttached = false;
  UInt64 fTxFrames = 0, fTxDrops = 0, fRxFrames = 0, fRxDrops = 0, fLinkChanges = 0;
  // RX and link quality run on the radio thread. Stop waits for its callbacks.
  pianowifi::RxBatchStats fRxBatch;
  IONetworkStats *fNetworkStats = nullptr;
  int fPreviousQuality = 0, fPublishedQuality = 0;
  unsigned fQualityIfindex = 0;
  // after boot 10f-c (the port open, en0 "link up", and not one frame of en0's ever handed to PianoWifi): why each output was
  // dropped, whether the stack brought the interface up at all, and the first frames each way (length, type, group bit)
  UInt64 fTxDown = 0, fTxSize = 0, fTxRefused = 0, fEnables = 0, fDisables = 0;
  int fLastRefusal = 0;
  unsigned fTxLogged = 0, fRxLogged = 0;
  void counters(const char *why);
  uint8_t fTxBuffer[PIANO_WIFI_NET_FRAME_MAX];   // one output at a time (the family serializes outputPacket, and its
                                                 // output thread alone runs outputStart: never the two at once)

  void takeScanList(IOService *wifi);
  // The output both models share (the push path's accounting, kept as it was): copies the frame, hands it to PianoWifi's
  // ring, counts and consumes the packet. Returns 0 queued, or the errno (ENETDOWN, EMSGSIZE, ENOBUFS).
  int sendOutput(mbuf_t packet, uint64_t ticket = 0);
  void receiveFrame(const uint8_t *frame, uint32_t length, bool batch);
  void flushRxBatch();
  static void netInput(void *ctx, const uint8_t *frame, uint32_t length);
  static void netBatchInput(void *ctx, const uint8_t *frame, uint32_t length);
  static void netBatchFinish(void *ctx, int enabled, int rssi);
  static void netLink(void *ctx, int up, const uint8_t *mac);
  static void netSent(void *ctx, int drained);   // the boundary's completions callback (PianoWifiNet.h v2)

 protected:
  // Called after the link state and selected medium are updated. The plain
  // Ethernet personality has no additional event work; PianoWifi80211 uses
  // the hook for the sheng event pair.
  virtual void linkChanged(bool) {}
  void syncRunning(bool authorized, bool force = false);

  // The link's medium, for PianoWifi80211 (the subclass included at the end of this file): the Ethernet one is always there,
  // the IEEE 802.11 one (piano-wifi-sheng bit 0x1, the UniXNU-sheng macOS fact: "the framework lists wireless interfaces by
  // this media type" — their en0's SIOCGIFMEDIA answer, ShengEthernet.cpp:271-277) beside it while the apple80211 front end
  // runs, and which of the two is the selected medium is a run-time switch (machdep.piano_wifi_sheng re-selects).
  IONetworkMedium *fMedium = nullptr;
  IONetworkMedium *fMedium11 = nullptr;
  bool fMedium11On = false, fLinkUp = false;
  bool linkUp() const { return __atomic_load_n(&fLinkUp, __ATOMIC_ACQUIRE); }

 protected:   // PianoWifi80211's free() reaches the chain (the medium members above too: applyMedium re-selects them)
  bool createWorkLoop() override
  {
    fWorkLoop = IOWorkLoop::workLoop();
    return fWorkLoop != nullptr;
  }
  void free() override
  {
    OSSafeReleaseNULL(fWorkLoop);
    IOEthernetController::free();
  }

 public:
  IOWorkLoop *getWorkLoop() const override { return fWorkLoop; }
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn getHardwareAddress(IOEthernetAddress *address) override
  {
    *address = fAddress;
    return kIOReturnSuccess;
  }
  IOReturn enable(IONetworkInterface *) override
  {
    ++fEnables;
    note("the interface is brought up (enable %llu): the stack may send now%s", fEnables, linkUp() ? "" : " (the link is down)");
    return kIOReturnSuccess;
  }
  IOReturn disable(IONetworkInterface *) override
  {
    ++fDisables;
    note("the interface is taken down (disable %llu)", fDisables);
    return kIOReturnSuccess;
  }
  UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }
  UInt32 outputPacket(mbuf_t packet, void *) override;   // the push model (piano-wifi-tx-pull=0), byte for byte as before
  IOReturn outputStart(IONetworkInterface *interface, IOOptionBits options) override;   // the pull model (the default)
  IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
  IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
  IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }
};

OSDefineMetaClassAndStructors(PianoWifiEthernet, IOEthernetController)

// What level 6 found, copied onto this driver so that `ioreg -c PianoWifiEthernet` (and tooling/native/piano-wifi) finds the
// list on the interface's own driver as well as on PianoWifi. The addresses are whole, as the list a later join needs; a log
// line never carries them (docs/drivers/wifi.md section 11).
void PianoWifiEthernet::takeScanList(IOService *wifi)
{
  if (!wifi) return;
  if (OSObject *scan = wifi->copyProperty("piano-wifi-scan")) {
    setProperty("piano-wifi-scan", scan);
    if (OSArray *list = OSDynamicCast(OSArray, scan)) note("the scan list has %u network(s)", list->getCount());
    scan->release();
  }
  if (OSObject *summary = wifi->copyProperty("piano-wifi-scan-summary")) {
    setProperty("piano-wifi-scan-summary", summary);
    summary->release();
  }
  if (OSObject *mac = wifi->copyProperty("piano-wifi-mac")) {
    OSData *bytes = OSDynamicCast(OSData, mac);
    if (bytes && bytes->getLength() == sizeof fAddress.bytes) {
      memcpy(fAddress.bytes, bytes->getBytesNoCopy(), sizeof fAddress.bytes);
      note("the interface takes the virtual device's address (last two bytes %02x:%02x)", fAddress.bytes[4], fAddress.bytes[5]);
    }
    mac->release();
  }
}

void PianoWifiEthernet::counters(const char *why)
{
  ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr;
  const uint32_t flags = ifp ? uint32_t(ifnet_flags(ifp)) : 0;
  OSString *name = fInterface ? OSDynamicCast(OSString, fInterface->getProperty(kIOBSDNameKey)) : nullptr;
  note("%s: %s (%s), interface flags %#x (up %u, running %u), enables %llu; out %llu sent, dropped %llu (link down %llu, "
       "size %llu, refused %llu, last %d); in %llu, dropped %llu",
       why, name ? name->getCStringNoCopy() : "no BSD name yet", ifp ? "attached to the network stack" : "not attached",
       flags, (flags & IFF_UP) ? 1u : 0u, (flags & IFF_RUNNING) ? 1u : 0u, fEnables, fTxFrames, fTxDrops, fTxDown, fTxSize,
       fTxRefused, fLastRefusal, fRxFrames, fRxDrops);
}

// A received frame, on PianoWifi's thread (one at a time): into an mbuf of the family's and up the stack.
void PianoWifiEthernet::netInput(void *ctx, const uint8_t *frame, uint32_t length)
{
  if (ctx) static_cast<PianoWifiEthernet *>(ctx)->receiveFrame(frame, length, false);
}

void PianoWifiEthernet::netBatchInput(void *ctx, const uint8_t *frame, uint32_t length)
{
  static_cast<PianoWifiEthernet *>(ctx)->receiveFrame(frame, length, true);
}

void PianoWifiEthernet::receiveFrame(const uint8_t *frame, uint32_t length, bool batch)
{
  if (!fInterface || !frame || length < 14 || length > PIANO_WIFI_NET_FRAME_MAX) return;
  mbuf_t m = (!batch || fInterface->getIfnet()) ? allocatePacket(length) : nullptr;
  if (m && mbuf_copyback(m, 0, length, frame, MBUF_DONTWAIT) != 0) {
    freePacket(m);
    m = nullptr;
  }
  if (batch) {
    const bool queued = m != nullptr;
    if (m) fInterface->inputPacket(m, length, IONetworkInterface::kInputOptionQueuePacket);
    if (fRxBatch.add(queued)) flushRxBatch();
    return;
  }
  if (!m) {
    ++fRxDrops;
    return;
  }
  fInterface->inputPacket(m, length);
  ++fRxFrames;
  if (fRxLogged < 6) {
    ++fRxLogged;
    note("in: frame %llu, %u bytes, type %#06x, %s", fRxFrames, length, unsigned(frame[12] << 8 | frame[13]),
         (frame[0] & 1) ? "group addressed" : "to us");
  }
  if ((fRxFrames & 255) == 0) counters("every 256 frames in");
}

void PianoWifiEthernet::flushRxBatch()
{
  if (!fRxBatch.pending) return;
  if (!fNetworkStats) {
    IONetworkData *data = fInterface->getNetworkData(kIONetworkStatsKey);
    if (data && data->getSize() == sizeof(IONetworkStats))
      fNetworkStats = static_cast<IONetworkStats *>(const_cast<void *>(data->getBuffer()));
  }
  const unsigned refused = fRxBatch.pending - fRxBatch.queued;
  // The family forwards changes in inputErrors when it next pushes packets to BSD.
  if (fNetworkStats) fNetworkStats->inputErrors += refused;
  const unsigned submitted = fRxBatch.queued ? fInterface->flushInputQueue() : 0;
  const unsigned dropped = fRxBatch.finish(submitted);
  if (fNetworkStats) {
    fNetworkStats->inputPackets += submitted;
    fNetworkStats->inputErrors += dropped - refused;
  } else if (dropped) {
    if (ifnet_t ifp = fInterface->getIfnet()) ifnet_stat_increment_in(ifp, 0, 0, dropped);
  }
  fRxFrames += submitted;
  fRxDrops += dropped;
  if ((fRxBatch.batches & 127) == 1 || (dropped && fRxBatch.drops == dropped)) {
    const auto &s = fRxBatch.sizes;
    note("WifiLink RX batches=%llu largest=%u drops=%llu sizes 1=%llu 2=%llu 4=%llu 8=%llu 16=%llu 32=%llu 64=%llu",
         fRxBatch.batches, fRxBatch.largest, fRxBatch.drops, s[0], s[1], s[2], s[3], s[4], s[5], s[6]);
  }
}

void PianoWifiEthernet::netBatchFinish(void *ctx, int enabled, int rssi)
{
  auto *self = static_cast<PianoWifiEthernet *>(ctx);
  self->flushRxBatch();
  if (!enabled && !self->fQualityIfindex) return;
  ifnet_t ifp = self->fInterface ? self->fInterface->getIfnet() : nullptr;
  const unsigned index = ifp ? ifnet_index(ifp) : 0;
  const bool published = index && index == self->fQualityIfindex;
  if (!published) self->fQualityIfindex = 0;
  if (!index || (!enabled && !published)) return;
  const bool active = self->linkUp() && (ifnet_flags(ifp) & IFF_UP);
  const int metric = enabled ? pianowifi::linkQuality(active, rssi) : self->fPreviousQuality;
  if (enabled && published && metric == self->fPublishedQuality) return;
  const int previous = published ? self->fPreviousQuality : ifnet_link_quality(ifp);
  // XNU publishes KEV_DL_LINK_QUALITY_METRIC_CHANGED when the metric changes.
  if (!ifnet_set_link_quality(ifp, metric)) {
    self->fPreviousQuality = previous;
    self->fPublishedQuality = metric;
    self->fQualityIfindex = enabled ? index : 0;
    note("WifiLink enabled=%d rssi=%d metric=%d", enabled, active ? rssi : 0, metric);
  }
}

// The link's state, on PianoWifi's thread (and once from the attach).
void PianoWifiEthernet::netLink(void *ctx, int up, const uint8_t *mac)
{
  auto *self = static_cast<PianoWifiEthernet *>(ctx);
  if (!self) return;
  const bool now = up != 0;
  if (mac && now) {
    bool same = true;
    for (unsigned i = 0; i < 6; ++i) same = same && mac[i] == self->fAddress.bytes[i];
    if (!same) note("the station's address is not the interface's: its frames would carry the wrong source (the interface "
                    "keeps its own; docs §13.7)");
  }
  if (now == self->linkUp()) { self->syncRunning(now); return; }
  __atomic_store_n(&self->fLinkUp, now, __ATOMIC_RELEASE);
  ++self->fLinkChanges;
  IONetworkMedium *medium = (self->fMedium11On && self->fMedium11) ? self->fMedium11 : self->fMedium;
  self->setLinkStatus(now ? (kIONetworkLinkValid | kIONetworkLinkActive) : kIONetworkLinkValid, medium,
                      now ? kLinkSpeed : 0);
  self->syncRunning(now, true);
  self->linkChanged(now);
  // A link's up after the ring was cleared (netLinkSnapshot, which frees the slots without a completions turn) must
  // restart a pull the family may still hold stopped; an idle family only runs an outputStart that finds nothing.
  if (now && gTxPull.active() && self->fInterface) ifaceSignalOutputThread(self->fInterface, 0);
  note("the link is %s (PianoWifi's port %s)", now ? "up" : "down", now ? "is authorized" : "closed: the association ended");
  self->counters(now ? "at the link's up" : "at the link's down");
}

// Family enable can set RUNNING while the station is still waiting for its
// first profile. A repeated down is also meaningful after late BSD attach or
// re-enable; repair only this bit, without changing administrative IFF_UP.
void PianoWifiEthernet::syncRunning(bool authorized, bool force)
{
  ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr;
  if (ifp) {
    if (!force && ((ifnet_flags(ifp) & IFF_RUNNING) != 0) == authorized) return;
    ifnet_set_flags(ifp, authorized ? IFF_RUNNING : 0, IFF_RUNNING);
    const uint32_t flags = uint32_t(ifnet_flags(ifp));
    note("the authorized link set IFF_RUNNING=%u (PianoWifiBsdLinkV1 ifnet flags %#x; DHCP gate %s)", (flags & IFF_RUNNING) ? 1u : 0u, flags,
         (flags & IFF_RUNNING) ? "open" : "closed");
  }
}

// The output both models share: copy the frame into fTxBuffer and hand it to PianoWifi's ring, with the push path's
// accounting unchanged (queued, dropped by reason, the first frames logged). Consumes the packet.
int PianoWifiEthernet::sendOutput(mbuf_t packet, uint64_t ticket)
{
  const size_t length = mbuf_pkthdr_len(packet);
  const bool up = linkUp();
  const bool copied = up && length >= 14 && length <= sizeof fTxBuffer && mbuf_copydata(packet, 0, length, fTxBuffer) == 0;
  int rc;
  if (copied)
    rc = ticket ? piano_wifi_net_send_reserved(fTxBuffer, uint32_t(length), ticket)
                : piano_wifi_net_send(fTxBuffer, uint32_t(length));
  else {
    if (ticket) piano_wifi_net_tx_cancel(ticket);
    rc = up ? EMSGSIZE : ENETDOWN;
  }
  freePacket(packet);
  if (fTxLogged < 6 && copied) {
    ++fTxLogged;
    note("out: frame %llu, %zu bytes, type %#06x, %s: %s (%d)", fTxFrames + fTxDrops + 1, length,
         unsigned(fTxBuffer[12] << 8 | fTxBuffer[13]), (fTxBuffer[0] & 1) ? "group addressed" : "unicast",
         rc ? "dropped" : "handed to PianoWifi", rc);
  }
  if (rc) {
    ++fTxDrops;
    if (rc == ENETDOWN) ++fTxDown;
    else if (rc == EMSGSIZE) ++fTxSize;
    else ++fTxRefused;
    fLastRefusal = rc;
    return rc;
  }
  ++fTxFrames;
  if ((fTxFrames & 255) == 0) counters("every 256 frames out");
  return 0;
}

// The push model (piano-wifi-tx-pull=0): the family hands one packet at a time and takes outputPacket's value back as an
// errno for the writer. Byte for byte as before (a full ring answers ENOBUFS; the family never flow-controls a push
// interface, which is why the pull model is the default — docs/drivers/wifi.md section 5.2 B).
UInt32 PianoWifiEthernet::outputPacket(mbuf_t packet, void *)
{
  const int rc = sendOutput(packet);
  if (rc == 0) return kIOReturnOutputSuccess;
  return fTxErrno ? UInt32(rc) : kIOReturnOutputDropped;
}

// Stop before dequeueing when the TX ring has no room or the link is down.
// The optional reservation keeps the 802.1X producer from taking the probed
// slot between dequeue and send. A transmit turn that frees space restarts
// the pull through netSent.
IOReturn PianoWifiEthernet::outputStart(IONetworkInterface *interface, IOOptionBits)
{
  __atomic_add_fetch(&gTxPull.outputStartCalls, 1ull, __ATOMIC_RELAXED);
  const bool reserve = gTxPull.reserveBeforeDequeue();
  bool full = false;
  while (gTxPull.wantFrame(full)) {
    const uint64_t ticket = reserve ? piano_wifi_net_tx_reserve() : 0;
    const bool room = reserve ? ticket != 0 : piano_wifi_net_tx_room() != 0;
    if (!room) {
      __atomic_add_fetch(&gTxPull.fullStops, 1ull, __ATOMIC_RELAXED);
      full = true;
      break;
    }
    mbuf_t m = nullptr;
    UInt32 got = 0;
    UInt64 bytes = 0;
    ifaceDequeueOutputPackets(interface, 1, &m, nullptr, &got, &bytes);
    if (!got || !m) {
      if (ticket) piano_wifi_net_tx_cancel(ticket);
      break;
    }
    __atomic_add_fetch(&gTxPull.dequeued, 1ull, __ATOMIC_RELAXED);
    if (sendOutput(m, ticket) == pianowifi::kTxPullRingFull) {
      __atomic_add_fetch(&gTxPull.fullStops, 1ull, __ATOMIC_RELAXED);
      full = true;
    }
  }
  return full ? kIOReturnNoResources : kIOReturnSuccess;
}

// PianoWifi's thread: a transmit turn freed at least one slot of the TX ring (once per turn, never per frame). One
// signalOutputThread per such turn while the pull is this boot's model: a full-ring stop and its restart can never miss
// each other, and an idle family only runs an outputStart that finds its classq empty.
void PianoWifiEthernet::netSent(void *ctx, int drained)
{
  auto *self = static_cast<PianoWifiEthernet *>(ctx);
  if (!self || !drained) return;
  __atomic_add_fetch(&gTxPull.turns, 1ull, __ATOMIC_RELAXED);
  if (!gTxPull.active()) return;
  __atomic_add_fetch(&gTxPull.signals, 1ull, __ATOMIC_RELAXED);
  if (self->fInterface) ifaceSignalOutputThread(self->fInterface, 0);
}

// piano-wifi-en0=1: the Wi-Fi interface becomes the built-in en0. PianoNullEthernet publishes en0 at boot (TimeSync takes
// its clock identifier from a built-in interface's address once, at its start, and WindowServer waits for that); once level
// 6 is up and this driver starts, PianoNullEthernet is terminated, its interface leaves the network stack, and this one
// registers with the same address (02:50:49:41:4e:01, which PianoWifi then gives the firmware's virtual device too), built
// in and primary — so configd's saved naming gives it en0 again. Off by default: the interface takes its own address and the
// next free unit (boot 10i). Returns true once no interface is named en0 any more.
// The stack's own view of en0: an ifnet of that name (ifnet_find_by_name), and an interface in the registry that carries it.
static bool ifnetNamed(const char *name)
{
  ifnet_t ifp = nullptr;
  if (ifnet_find_by_name(name, &ifp) != 0 || !ifp) return false;
  ifnet_release(ifp);
  return true;
}

static bool registryNamed(const char *name)
{
  OSDictionary *named = IOService::serviceMatching("IONetworkInterface");
  OSDictionary *props = OSDictionary::withCapacity(1);
  OSString *bsd = OSString::withCString(name);
  IOService *found = nullptr;
  if (named && props && bsd) {
    props->setObject(kIOBSDNameKey, bsd);
    named->setObject(gIOPropertyMatchKey, props);
    found = IOService::copyMatchingService(named);
  }
  OSSafeReleaseNULL(named);
  OSSafeReleaseNULL(props);
  OSSafeReleaseNULL(bsd);
  if (!found) return false;
  found->release();
  return true;
}

// The null controller's own interface (its child in the service plane), retained, or null once it is gone.
static IONetworkInterface *nullInterface(IOService *null)
{
  IONetworkInterface *found = nullptr;
  if (OSIterator *children = null->getChildIterator(gIOServicePlane)) {
    while (OSObject *child = children->getNextObject()) {
      IONetworkInterface *iface = OSDynamicCast(IONetworkInterface, child);
      if (iface && !iface->isInactive()) {
        found = iface;
        found->retain();
        break;
      }
    }
    children->release();
  }
  return found;
}

bool PianoWifiEthernet::takeOverEn0()
{
  // PianoNullEthernet never calls registerService() on itself (only its interface is registered), so matching does not find
  // it (boot 10j: "no PianoNullEthernet to stand down"): it is looked for among IOResources' children by its class.
  IOService *null = nullptr;
  if (IOService *resources = IOService::getResourceService()) {
    if (OSIterator *children = resources->getChildIterator(gIOServicePlane)) {
      while (OSObject *child = children->getNextObject()) {
        IOService *svc = OSDynamicCast(IOService, child);
        if (svc && svc->getMetaClass() && strcmp(svc->getMetaClass()->getClassName(), "PianoNullEthernet") == 0) {
          null = svc;
          null->retain();
          break;
        }
      }
      children->release();
    }
  }
  if (!null) {
    note("en0: no PianoNullEthernet to stand down (ifnet en0 %s)", ifnetNamed("en0") ? "exists" : "does not exist");
    return !ifnetNamed("en0") && !registryNamed("en0");
  }
  // Before: whether the stack has named anything en0 yet (configd names the interfaces; at this point of the boot it may not
  // have), and the null's interface with its BSD name.
  IONetworkInterface *theirs = nullInterface(null);
  OSString *theirName = theirs ? OSDynamicCast(OSString, theirs->getProperty(kIOBSDNameKey)) : nullptr;
  note("en0: before the stand-down: ifnet en0 %s, an interface named en0 in the registry %s; PianoNullEthernet's interface %s%s",
       ifnetNamed("en0") ? "exists" : "does not exist", registryNamed("en0") ? "exists" : "does not exist",
       theirs ? "is there, BSD name " : "is not there", theirs ? (theirName ? theirName->getCStringNoCopy() : "none yet") : "");
  OSSafeReleaseNULL(theirs);
  // Boots 10j and 10k-en0: terminate() left en0 the null's (its interface stayed attached and named, ours never got a name).
  // The null detaches its interface itself, synchronously; terminate() is only the fallback for a null without the call.
  const OSSymbol *standDown = OSSymbol::withCString("PianoNullEthernetStandDown");
  const IOReturn rc = standDown ? null->callPlatformFunction(standDown, true, nullptr, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
  OSSafeReleaseNULL(standDown);
  note("en0: PianoNullEthernet is asked to stand down (piano-wifi-en0=1): %s (%#x)",
       rc == kIOReturnSuccess ? "its interface was detached" : "no stand-down call: the controller is terminated instead", rc);
  if (rc != kIOReturnSuccess) null->terminate();
  // Free means the stack's real state: no ifnet named en0, no interface in the registry named en0, and the null's interface
  // gone from the registry; the times at which each came are logged.
  uint64_t ifnetGoneMs = ~0ull, nameGoneMs = ~0ull, ifaceGoneMs = ~0ull;
  bool free = false;
  unsigned waited = 0;
  for (; waited <= 10000; waited += 100) {
    const bool ifnetThere = ifnetNamed("en0"), nameThere = registryNamed("en0");
    IONetworkInterface *iface = nullInterface(null);
    const bool ifaceThere = iface != nullptr;
    OSSafeReleaseNULL(iface);
    if (!ifnetThere && ifnetGoneMs == ~0ull) ifnetGoneMs = waited;
    if (!nameThere && nameGoneMs == ~0ull) nameGoneMs = waited;
    if (!ifaceThere && ifaceGoneMs == ~0ull) ifaceGoneMs = waited;
    if (!ifnetThere && !nameThere && !ifaceThere) {
      free = true;
      break;
    }
    IOSleep(100);
  }
  // The controller itself stays (without its interface): terminating it let IOResources' next matching start a new instance,
  // which took en0 again (boot 10m-en0).
  null->release();
  auto at = [](uint64_t ms) { return ms == ~0ull ? -1 : int(ms); };
  if (free)
    note("en0: free after %u ms (ifnet en0 gone at %d ms, the registry's name at %d ms, the null's interface at %d ms): this "
         "interface is registered as the primary built-in one",
         waited, at(ifnetGoneMs), at(nameGoneMs), at(ifaceGoneMs));
  else
    note("en0: still taken after 10 s (ifnet en0 %s, the registry's name %s, the null's interface %s): this interface is "
         "registered as a secondary one",
         ifnetGoneMs == ~0ull ? "still there" : "gone", nameGoneMs == ~0ull ? "still there" : "gone",
         ifaceGoneMs == ~0ull ? "still there" : "gone");
  return free;
}

bool PianoWifiEthernet::start(IOService *provider)
{
  if (!IOEthernetController::start(provider)) return false;
  // piano-wifi-en0: by default at level 8 (piano-wifi=8, since boot 10o-en0) this interface takes en0 over from
  // PianoNullEthernet; the same default as PianoWifi's, whose station takes the null's address for it.
  uint32_t level = pianoboot::kDefaultWifiLevel, takeEn0 = 0;
  PE_parse_boot_argn("piano-wifi", &level, sizeof level);
  if (!PE_parse_boot_argn("piano-wifi-en0", &takeEn0, sizeof takeEn0)) takeEn0 = level >= 8 ? 1 : 0;
  fTakeEn0 = takeEn0 != 0;
  uint32_t txErrno = 1;
  if (!PE_parse_boot_argn("piano-wifi-txerr", &txErrno, sizeof txErrno)) txErrno = 1;
  fTxErrno = txErrno != 0;
  // PianoWifi is the service that published the resource this driver matched: its properties are the scan's.
  OSDictionary *matching = IOService::serviceMatching("PianoWifi");
  IOService *wifi = matching ? IOService::waitForMatchingService(matching, kWaitNs) : nullptr;
  OSSafeReleaseNULL(matching);
  takeScanList(wifi);
  OSSafeReleaseNULL(wifi);

  // The medium: Ethernet auto full duplex (what the interface has been until now), and — while the apple80211 front end runs
  // — an IEEE 802.11 auto one beside it, the UniXNU-sheng macOS-verified form (their en0's SIOCGIFMEDIA answer; the family
  // answers that ioctl from this dictionary, ShengEthernet.cpp:271-277). piano-wifi-sheng bit 0x1 selects the 802.11 one from
  // the start; both stay published either way, so the run-time switch (machdep.piano_wifi_sheng, PianoWifi80211::applyMedium)
  // only re-selects, never re-publishes.
  // Without piano-wifi-sheng the 802.11 medium is selected (kShengBootDefault, PianoWifiMediaDefaultV1); =0 keeps the Ethernet one.
  uint32_t apple80211On = 1, sheng = pianowifi::a80211::kShengBootDefault;
  PE_parse_boot_argn("piano-wifi-apple80211", &apple80211On, sizeof apple80211On);   // absent: on, as the probe gate reads it
  PE_parse_boot_argn("piano-wifi-sheng", &sheng, sizeof sheng);
  OSDictionary *media = OSDictionary::withCapacity(2);
  IONetworkMedium *medium = IONetworkMedium::medium(IOMediumType(kIOMediumEthernetAuto) | IOMediumType(kIOMediumOptionFullDuplex),
                                                    kLinkSpeed);
  if (media && apple80211On) {
    if (IONetworkMedium *medium11 = IONetworkMedium::medium(IOMediumType(kIOMediumIEEE80211Auto), kLinkSpeed)) {
      if (IONetworkMedium::addMedium(media, medium11)) fMedium11 = medium11;
      else medium11->release();
    }
  }
  if (!media || !medium || !IONetworkMedium::addMedium(media, medium) || !publishMediumDictionary(media)) {
    OSSafeReleaseNULL(media);
    OSSafeReleaseNULL(medium);
    OSSafeReleaseNULL(fMedium11);
    note("cannot publish the medium");
    return false;
  }
  media->release();
  fMedium = medium;   // kept for the link's changes (released in stop)
  fMedium11On = apple80211On != 0 && (sheng & pianowifi::a80211::kShengMedium) != 0 && fMedium11 != nullptr;
  IONetworkMedium *selected = fMedium11On ? fMedium11 : medium;
  setSelectedMedium(selected);
  // The interface exists and is valid, but there is no link until PianoWifi's port is authorized.
  setLinkStatus(kIONetworkLinkValid, selected, 0);
  if (fMedium11)
    note("the medium dictionary carries an IEEE 802.11 auto medium beside the Ethernet one (piano-wifi-apple80211): %s is "
         "selected (piano-wifi-sheng bit 0x1, machdep.piano_wifi_sheng re-selects at run time)",
         fMedium11On ? "the 802.11 one" : "the Ethernet one");
  if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&fInterface), false)) {
    OSSafeReleaseNULL(fMedium);
    OSSafeReleaseNULL(fMedium11);
    note("cannot attach the interface");
    return false;
  }
  fInterface->setProperty(kIOBuiltin, true);
  // The TX model, fixed at the attach (docs/drivers/wifi.md section 5.2 B): the family's pull model by default, so a full
  // TX ring becomes classq backpressure with the flow advisory a push-model interface never gives (a bare ENOBUFS had
  // Network.framework's QUIC retry in a tight loop, 918k log lines on the c12 boot). Mode 0 is the push model as before.
  uint32_t txPull = 1;
  if (!PE_parse_boot_argn("piano-wifi-tx-pull", &txPull, sizeof txPull)) txPull = 1;
  uint32_t txReserve = 1;
  PE_parse_boot_argn("piano-wifi-tx-reserve", &txReserve, sizeof txReserve);
  gTxPull.configure(txPull, txReserve);
  if (!gOidTxPullUp) {
    bzero(&gOidTxPullState, sizeof gOidTxPullState);
    gOidTxPullState.oid_parent = &sysctl__machdep_children;
    gOidTxPullState.oid_number = OID_AUTO;
    gOidTxPullState.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gOidTxPullState.oid_name = "piano_wifi_tx_pull_state";
    gOidTxPullState.oid_handler = sysctlTxPullState;
    gOidTxPullState.oid_fmt = "A";
    gOidTxPullState.oid_descr = "PianoWifiEthernet's TX pull model this boot: mode and the outputStart/dequeue/full-stop/signal counts";
    gOidTxPullState.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gOidTxPullState);
    gOidTxPullUp = true;
  }
  if (gTxPull.mode) {
    const IOReturn rc = ifaceConfigureOutputPullModel(fInterface, pianowifi::kTxPullQueueSlots, 0, 0, 0, 0);
    gTxPull.configured = rc == kIOReturnSuccess;
    if (gTxPull.configured)
    {
      note("the TX uses the family's pull model (piano-wifi-tx-pull=1): the driver queue is %u frames (PianoWifi's ring "
           "holds 128), outputStart pulls while the ring has room, a full ring stops it with kIOReturnNoResources until a "
           "completion's signalOutputThread; machdep.piano_wifi_tx_pull_state shows the counts",
           unsigned(pianowifi::kTxPullQueueSlots));
      // The output thread stays Halted after attachInterface + configureOutputPullModel; until startOutputThread
      // clears the halt, if_start_precheck returns early and outputStart is never called (the c14t pull boots: outstart=0,
      // no DHCP, no frame out — the C14T verdict a). Start it now that the pull model is in place.
      const IOReturn trc = ifaceStartOutputThread(fInterface, 0);
      note(trc == kIOReturnSuccess ? "the TX output thread started (rc %#x): outputStart now runs while the ring has room"
                                   : "the TX output thread REFUSED to start (rc %#x): outputStart will not run",
           trc);
    }
    else
      note("the TX pull model: the family REFUSED configureOutputPullModel (%#x): outputPacket answers the errno as before",
           rc);
  } else {
    note("the TX uses the push model (piano-wifi-tx-pull=0): outputPacket answers ENOBUFS on a full ring, as before");
  }
  // PianoNullEthernet keeps the primary built-in en0 (TimeSync), unless this interface takes it over (piano-wifi-en0=1).
  const bool en0Free = fTakeEn0 && takeOverEn0();
  fInterface->setProperty(kIOPrimaryInterface, en0Free);
  // InterfaceNamer normally assigns a missing interface only after the registry becomes quiet.  The
  // IO80211Interface identity A/B makes that wait observable because its namer path opens IONetworkStack
  // and waits for the interface identity before declaring quiet.  The sheng port's verified path avoids
  // the cycle by publishing the complete en0 identity before registration.  Keep this behind its own bit:
  // it is only valid for the Wi-Fi en0 hand-over, and leaves the family naming path unchanged otherwise.
  const bool preassigned = en0Free && (sheng & pianowifi::a80211::kShengInterfaceName);
  if (preassigned) {
    OSString *name = OSString::withCString("en0");
    OSNumber *unit = OSNumber::withNumber(0ULL, 32);
    if (name && unit) {
      fInterface->setProperty(kIOBSDNameKey, name);
      fInterface->setProperty("BSD Name", name);
      fInterface->setProperty("IOInterfaceName", name);
      fInterface->setProperty("IOInterfaceNamePrefix", "en");
      fInterface->setProperty("IOInterfaceUnit", unit);
      fInterface->setProperty(kIOBuiltin, true);
      fInterface->setProperty(kIOPrimaryInterface, true);
      note("en0: preassigned BSD/IOKit identity before registration (unit 0, prefix en, built-in primary)");
    } else {
      note("en0: cannot preassign BSD/IOKit identity (no property object)");
    }
    OSSafeReleaseNULL(name);
    OSSafeReleaseNULL(unit);
  }
  fInterface->registerService(kIOServiceSynchronous);
  // The hand-over's interface takes unit 0 the same way PianoNullEthernet's did (PianoIfSelfName.h): en0 was just freed, and
  // configd's database may not have met the placeholder yet (a fast radio) or may hold another unit for this address (the
  // boot of 2026-12-05 04:34: en3). Not with the preassigned identity (that A/B names the interface by its properties), and
  // only from the kernel's own threads: IONetworkStack checks the calling task.
  if (en0Free && !preassigned) {
    const pianoifname::Result named = pianoIfNameUnit0(fInterface, 1000);
    note("PianoEn0SelfNameV1 %s: unit %d, %u request(s), %u ms, last error %#x%s", pianoifname::outcomeName(named.outcome),
         int(named.unit), named.attempts, named.waitedMs, unsigned(named.lastError),
         (named.outcome == pianoifname::kNamedByUs || named.outcome == pianoifname::kAlreadyNamed) && named.unit != 0
             ? " (NOT en0)" : "");
  }
  // PianoWifi's network boundary: from here its thread may hand frames and the link's state to this driver.
  piano_wifi_net_client client;
  bzero(&client, sizeof client);
  client.version = PIANO_WIFI_NET_VERSION;
  client.ctx = this;
  client.input = &PianoWifiEthernet::netInput;
  client.link = &PianoWifiEthernet::netLink;
  client.sent = &PianoWifiEthernet::netSent;
  client.ifindex = [](void *ctx) -> uint32_t {
    auto *self = static_cast<PianoWifiEthernet *>(ctx);
    ifnet_t ifp = self->fInterface ? self->fInterface->getIfnet() : nullptr;
    return ifp ? ifnet_index(ifp) : 0;
  };
  const piano_wifi_net_rx_batch rx{&PianoWifiEthernet::netBatchInput, &PianoWifiEthernet::netBatchFinish};
  const int rc = piano_wifi_net_attach_rx_batch(&client, &rx);
  fAttached = rc == 0;
  // Without the preassignment bit the BSD name comes later, from configd (the counters' lines carry it): getUnitNumber() is 0
  // until then, which is why boot 10a's "en0 published" was taken for the BSD name it never had.
  note("the interface is published (MAC ..:%02x:%02x, built in, %s, link down until the station's port is "
       "authorized, its own work loop %s; macOS names it); PianoWifi's data path %s; the scan list is the property "
       "piano-wifi-scan",
       fAddress.bytes[4], fAddress.bytes[5], en0Free ? "primary (en0 was freed)" : "not primary",
       fWorkLoop ? "running" : "MISSING",
       fAttached ? "attached" : rc == ENODEV ? "not there (below level 6)" : "refused the attach");
  return true;
}

void PianoWifiEthernet::stop(IOService *provider)
{
  if (fAttached) piano_wifi_net_detach(this);   // returns when no callback of ours runs
  fAttached = false;
  counters("at the stop");
  if (fInterface) {
    if (fRxBatch.queued) fInterface->clearInputQueue();
    fRxBatch = {};
    fNetworkStats = nullptr;
    fQualityIfindex = 0;
    // The pull model's output thread is halted before the interface goes away (the mirror of the start in start()).
    if (gTxPull.active()) ifaceStopOutputThread(fInterface, 0);
    detachInterface(fInterface);
    OSSafeReleaseNULL(fInterface);
  }
  OSSafeReleaseNULL(fMedium);
  OSSafeReleaseNULL(fMedium11);
  IOEthernetController::stop(provider);
}

// piano-wifi-apple80211=1: the same controller as a Wi-Fi interface for airportd (docs/drivers/wifi-menu.md section 5): a
// subclass of the class above, kept in its own file and compiled in this translation unit (it needs the class's declaration).
#include "PianoWifi80211.h"
