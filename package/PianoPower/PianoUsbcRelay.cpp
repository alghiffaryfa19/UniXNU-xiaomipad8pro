// SPDX-License-Identifier: BSD-2-Clause-Patent
// The USB-C relay's kernel glue (UsbcRelay.h; the contract is package/include/PianoUsbcContract.h): the piano_usbc_* functions a client
// kext calls from its threads, and the three hooks PianoPower's own thread calls (step after each pass, receive before PianoMca sees a
// message, pending in its wait). One spin lock guards the core; callbacks run on PianoPower's thread with it dropped, counted in busy
// so a detach can wait them out. Nothing here touches the charger owner or the DSP: requests go out through piano_adsp_send on the
// channel PianoPower passes in.
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
extern "C" {
#include "PianoAdsp.h"
}
#include "UsbcRelay.h"
#include "UsbcObservation.h"
#include "PianoUsbComboLease.h"
#include "PianoUsbcArbiter.h"

PianoUsbComboLease piano_usbc_combo_lease;
SYSCTL_DECL(_machdep);

namespace {
UsbcRelay gRelay;                 // zero: no client (usbc_relay_attach sets what a client needs)
PianoUsbcObservation gObservation;
PianoUsbcSourceRequest gSource;
UsbcDpObservation gDpObservation;
pianousbc::Arbiter gArbiter;      // the connector plan (PianoUsbcArbiter.h), under gLock
pianousbc::PolicyStore gPolicy;   // machdep.piano_usbc.* (unset = each consumer's boot value)
IOSimpleLock *volatile gLock;
const void *volatile gWake;       // PianoPower's wait event (set by the first step)
thread_t volatile gOwner;         // PianoPower's thread (set by the first step)

// The lock, made by whoever needs it first (a client may attach before PianoPower's first step).
IOSimpleLock *lock()
{
  IOSimpleLock *l = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (l) return l;
  IOSimpleLock *fresh = IOSimpleLockAlloc();
  if (!fresh) return nullptr;
  IOSimpleLock *expected = nullptr;
  if (__atomic_compare_exchange_n(&gLock, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
  IOSimpleLockFree(fresh);
  return expected;
}

void wakeOwner()
{
  if (const void *w = __atomic_load_n(&gWake, __ATOMIC_ACQUIRE)) thread_wakeup((event_t)w);
}

struct Held {
  IOSimpleLock *l;
  explicit Held(bool initialize = true) : l(initialize ? lock() : __atomic_load_n(&gLock, __ATOMIC_ACQUIRE))
  {
    if (l) IOSimpleLockLock(l);
  }
  ~Held() { if (l) IOSimpleLockUnlock(l); }
};
}  // namespace

extern "C" int piano_usbc_attach(const PianoUsbcClient *client, void *context)
{
  int r;
  {
    Held h;
    if (!h.l) return -2;
    r = usbc_relay_attach(&gRelay, client, context);
  }
  if (!r) wakeOwner();   // a ready owner tells the client at its next step
  return r;
}

extern "C" void piano_usbc_detach(void)
{
  {
    Held h;
    if (!h.l || !gRelay.attached) return;
    gRelay.closing = 1;   // no new callback starts
  }
  // A callback in progress returns first, unless this is that callback (PianoPower's thread).
  if (current_thread() != __atomic_load_n(&gOwner, __ATOMIC_ACQUIRE))
    for (;;) {
      uint32_t busy;
      {
        Held h;
        busy = gRelay.busy;
      }
      if (!busy) break;
      IOSleep(1);
    }
  Held h;
  usbc_relay_detach(&gRelay);
}

extern "C" int piano_usbc_send(const void *data, uint32_t length)
{
  int r;
  {
    Held h;
    if (!h.l) return -4;
    r = usbc_relay_queue(&gRelay, static_cast<const uint8_t *>(data), length);
  }
  if (!r) wakeOwner();
  return r;
}

extern "C" void piano_usbc_status(PianoUsbcStatus *out)
{
  if (!out) return;
  Held h;
  usbc_relay_status(&gRelay, out);
}

extern "C" void piano_usbc_observation(PianoUsbcObservation *out)
{
  if (!out) return;
  Held h;
  if (h.l) *out = gObservation;
  else memset(out, 0, sizeof *out);
}

static uint64_t relayNowMs()
{
  uint64_t ticks, ns;
  clock_get_uptime(&ticks);
  absolutetime_to_nanoseconds(ticks, &ns);
  return ns / 1000000;
}

extern "C" void piano_usbc_relay_observe(const PianoUsbcObservation *snapshot)
{
  const uint64_t now = relayNowMs();
  Held h;
  if (!h.l || !snapshot) return;
  gObservation = *snapshot;
  usbc_source_observe(&gSource, &gObservation);
  gArbiter.ucsi(*snapshot, now);
  gArbiter.refresh(piano_usbc_combo_lease.word(), gPolicy.snapshot(now));
}

extern "C" int piano_usbc_source_request(uint32_t generation, uint32_t ticket, uint64_t expires_ms)
{
  const uint64_t now = relayNowMs();
  {
    Held h;
    if (!h.l || !usbc_source_request(&gSource, &gObservation, generation, ticket, expires_ms, now)) return 0;
  }
  wakeOwner();
  return 1;
}

extern "C" PianoUsbcSourceRequest piano_usbc_relay_source(void)
{
  Held h;
  return h.l ? gSource : PianoUsbcSourceRequest{};
}

extern "C" void piano_usbc_dp_observation(PianoUsbcDpObservation *out)
{
  if (!out) return;
  Held h(false);
  *out = h.l ? gDpObservation.get() : PianoUsbcDpObservation{};
}

extern "C" int piano_usbc_dp_init(void) { return lock() != nullptr; }

extern "C" void piano_usbc_dp_publish(const PianoUsbcObservation *snapshot, uint64_t request, uint64_t committed)
{
  Held h(false);
  if (h.l) gDpObservation.publish(*snapshot, request, committed);
}

extern "C" void piano_usbc_dp_revoke(void)
{
  Held h(false);
  if (h.l) gDpObservation.revoke();
}

// ---------------------------------------------------------------------------------------------------- the connector arbiter
extern "C" void piano_usbc_plan(PianoUsbcPlan *out)
{
  if (!out) return;
  const uint64_t now = relayNowMs();
  Held h;
  if (!h.l) {
    memset(out, 0, sizeof *out);
    return;
  }
  gArbiter.refresh(piano_usbc_combo_lease.word(), gPolicy.snapshot(now));
  *out = gArbiter.plan();
}

extern "C" void piano_usbc_policy(PianoUsbcPolicy *out)
{
  if (!out) return;
  const uint64_t now = relayNowMs();
  Held h;
  if (!h.l) {
    memset(out, 0, sizeof *out);   // version 0: every consumer keeps its boot values
    return;
  }
  *out = gPolicy.snapshot(now);
}

extern "C" void piano_usbc_plan_report(uint32_t function, uint64_t epoch, uint32_t state, uint32_t level)
{
  Held h;
  if (h.l) gArbiter.report(function, epoch, state, level);
}

extern "C" int piano_usbc_arbiter_pan(const uint8_t *data, uint32_t length)
{
  const uint64_t now = relayNowMs();
  Held h;
  return h.l && gArbiter.pan(data, length, now);
}

extern "C" void piano_usbc_arbiter_revoke(void)
{
  Held h(false);
  if (h.l) gArbiter.revoke();
}

namespace {
// machdep.piano_usbc.<switch>: read -1 (unset: the consumers' boot value) or the set value; write a value, or -1 to unset.
int switchSysctl(struct sysctl_oid *oidp, void *, int arg2, struct sysctl_req *req)
{
  const unsigned sw = unsigned(arg2);
  if (sw >= PIANO_USBC_SW_COUNT) return EINVAL;
  int v;
  {
    Held h;
    if (!h.l) return ENOMEM;
    const PianoUsbcPolicy p = gPolicy.snapshot(relayNowMs());
    v = (p.set >> sw) & 1u ? p.value[sw] : -1;
  }
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  const uint64_t now = relayNowMs();
  Held h;
  if (!h.l) return ENOMEM;
  if (gPolicy.write(sw, v, now)) return EINVAL;
  gArbiter.refresh(piano_usbc_combo_lease.word(), gPolicy.snapshot(now));
  return 0;
}

// machdep.piano_usbc.renew (1: renew the dead-man timer) and .reset (1: every switch back to its boot value).
int controlSysctl(struct sysctl_oid *oidp, void *, int arg2, struct sysctl_req *req)
{
  int v = 0;
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  if (v != 1) return EINVAL;
  const uint64_t now = relayNowMs();
  Held h;
  if (!h.l) return ENOMEM;
  if (arg2) gPolicy.reset(now);
  else gPolicy.renew(now);
  gArbiter.refresh(piano_usbc_combo_lease.word(), gPolicy.snapshot(now));
  return 0;
}

struct LineBuffer {
  char *text;
  size_t size, used;
  void operator()(const char *format, ...) __attribute__((format(printf, 2, 3)))
  {
    if (used + 1 >= size) return;
    va_list ap;
    va_start(ap, format);
    const int n = vsnprintf(text + used, size - used, format, ap);
    va_end(ap);
    if (n > 0) used = used + size_t(n) < size ? used + size_t(n) : size - 1;
  }
};

// machdep.piano_usbc.state: the connector plan, the leases and the switches, one line (read only).
int stateSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  PianoUsbcPlan plan;
  PianoUsbcPolicy policy;
  uint64_t remaining;
  const uint64_t now = relayNowMs();
  {
    Held h;
    if (!h.l) return ENOMEM;
    policy = gPolicy.snapshot(now);
    remaining = gPolicy.remaining(now);
    gArbiter.refresh(piano_usbc_combo_lease.word(), policy);
    plan = gArbiter.plan();
  }
  char *text = static_cast<char *>(IOMalloc(1024));
  if (!text) return ENOMEM;
  text[0] = 0;
  LineBuffer line{text, 1024, 0};
  pianousbc::stateLine(plan, policy, now, remaining, line);
  const int err = sysctl_handle_string(oidp, text, 1024, req);
  IOFree(text, 1024);
  return err;
}

struct sysctl_oid_list gUsbcChildren;   // zero: an empty list
struct sysctl_oid gUsbcNode;
struct sysctl_oid gUsbcOids[PIANO_USBC_SW_COUNT + 3];
bool gUsbcRegistered;

void fillOid(struct sysctl_oid &o, const char *name, int kind, int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *),
             int arg2, const char *format, const char *description)
{
  o.oid_parent = &gUsbcChildren;
  o.oid_number = OID_AUTO;
  o.oid_kind = kind | CTLFLAG_LOCKED | CTLFLAG_OID2;
  o.oid_arg1 = nullptr;
  o.oid_arg2 = arg2;
  o.oid_name = name;
  o.oid_handler = handler;
  o.oid_fmt = format;
  o.oid_descr = description;
  o.oid_version = SYSCTL_OID_VERSION;
}
}  // namespace

extern "C" void piano_usbc_arbiter_start(void)
{
  if (gUsbcRegistered || !lock()) return;
  gUsbcRegistered = true;
  gUsbcNode.oid_parent = &sysctl__machdep_children;
  gUsbcNode.oid_number = OID_AUTO;
  gUsbcNode.oid_kind = CTLTYPE_NODE | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
  gUsbcNode.oid_arg1 = &gUsbcChildren;
  gUsbcNode.oid_arg2 = 0;
  gUsbcNode.oid_name = "piano_usbc";
  gUsbcNode.oid_handler = nullptr;
  gUsbcNode.oid_fmt = "N";
  gUsbcNode.oid_descr = "PianoPower: the USB-C connector arbiter (plan, leases, live switches)";
  gUsbcNode.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gUsbcNode);
  for (unsigned sw = 0; sw != PIANO_USBC_SW_COUNT; ++sw) {
    fillOid(gUsbcOids[sw], pianousbc::switchName(sw), CTLTYPE_INT | CTLFLAG_RW, switchSysctl, int(sw), "I",
            "USB-C live switch (-1 = the boot value; root)");
    sysctl_register_oid(&gUsbcOids[sw]);
  }
  fillOid(gUsbcOids[PIANO_USBC_SW_COUNT], "renew", CTLTYPE_INT | CTLFLAG_RW, controlSysctl, 0, "I",
          "1: renew the USB-C dead-man timer");
  fillOid(gUsbcOids[PIANO_USBC_SW_COUNT + 1], "reset", CTLTYPE_INT | CTLFLAG_RW, controlSysctl, 1, "I",
          "1: every USB-C switch back to its boot value");
  fillOid(gUsbcOids[PIANO_USBC_SW_COUNT + 2], "state", CTLTYPE_STRING | CTLFLAG_RD, stateSysctl, 0, "A",
          "USB-C connector plan, leases and switches");
  for (unsigned i = PIANO_USBC_SW_COUNT; i != PIANO_USBC_SW_COUNT + 3; ++i) sysctl_register_oid(&gUsbcOids[i]);
}

// ---------------------------------------------------------------------------------------------------- PianoPower's hooks
extern "C" void piano_usbc_relay_step(PianoAdspChannel *channel, int ready, uint32_t generation, const void *wake)
{
  __atomic_store_n(&gWake, wake, __ATOMIC_RELEASE);
  __atomic_store_n(&gOwner, current_thread(), __ATOMIC_RELEASE);
  PianoUsbcClient client = {};
  void *context = nullptr;
  bool tell = false;
  uint32_t told = 0;
  {
    Held h;
    if (!h.l) return;
    gRelay.kick = 0;
    if (usbc_relay_link(&gRelay, ready, generation)) {
      tell = true;
      client = gRelay.client;
      context = gRelay.context;
      told = gRelay.generation;
      gRelay.busy++;
    }
  }
  if (tell) {
    if (client.state) client.state(context, ready != 0, told);
    Held h;
    usbc_relay_told(&gRelay);
    gRelay.busy--;
  }
  if (!channel) return;
  // The queue, in order; a full channel queue keeps the request for the next pass (PianoPower's thread wakes at least every 5 s while
  // the charger is linked).
  for (unsigned n = 0; n < PIANO_USBC_QUEUE; ++n) {
    uint8_t out[PIANO_USBC_MAX_MESSAGE];
    uint32_t length = 0;
    {
      Held h;
      const uint8_t *data = nullptr;
      length = usbc_relay_peek(&gRelay, &data);
      if (length) memcpy(out, data, length);
    }
    if (!length) break;
    const int r = piano_adsp_send(channel, out, length);
    Held h;
    if (r) {
      gRelay.send_failures++;
      break;
    }
    usbc_relay_pop(&gRelay);
  }
}

extern "C" int piano_usbc_relay_receive(const uint8_t *data, uint32_t length)
{
  PianoUsbcClient client = {};
  void *context = nullptr;
  {
    Held h;
    if (!h.l) return 0;
    if (usbc_relay_classify(&gRelay, data, length) == USBC_MINE_NONE) return 0;
    client = gRelay.client;
    context = gRelay.context;
    gRelay.busy++;
    gRelay.delivered++;
  }
  client.ucsi(context, data, length);
  Held h;
  gRelay.busy--;
  return 1;
}

extern "C" int piano_usbc_relay_pending(void)
{
  Held h;
  return h.l && gRelay.kick;
}

extern "C" int piano_usbc_relay_attached(void)
{
  Held h;
  return h.l && gRelay.attached && !gRelay.closing;
}
