/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * PianoIR user client (tooling/ir/SPEC.md §2): the ONE selector-0 IOConnectCallStructMethod
 * with PianoIrTxIn/Out (contract: package/PianoIR/PianoIrMsg.h). Host-test builds define
 * PR_HOST_TX and get a counting stub instead of IOKit. The engine's send entry points call
 * the single global tx function installed here by pr_tx_open().
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "pr_internal.h"

pr_tx_fn pr_tx_fn_ptr = NULL;

static char g_summary[128] = "";

const char *pr_tx_last_summary(void) { return g_summary; }

/* out->err (errno-style from the kext) → zh reason for the app's alert. */
const char *pr_tx_errstr(int err)
{
  switch (err) {
    case 0:          return "发送完成";
    case -EINVAL:    return "时长列表不合法";
    case -ENODEV:    return "PianoIR 驱动未就绪";
    case -EPERM:     return "驱动拒绝访问";
    case -EBUSY:     return "IR 总线忙";
    case -ETIMEDOUT: return "发送超时";
    case -EIO:       return "IR 总线错误";
    default:         return "未知错误";
  }
}

/* "N us at H Hz, mode X" summary of one send (N = total wire microseconds). */
static void set_summary(uint32_t count, const uint32_t *us, uint32_t carrier, const char *mode)
{
  uint64_t total = 0;
  for (uint32_t i = 0; i < count; i++) total += us[i];
  if (carrier == 0u) carrier = 38000u;                     /* the driver's default carrier */
  snprintf(g_summary, sizeof(g_summary), "%llu us at %u Hz, mode %s",
           (unsigned long long)total, carrier, mode);
}

#if defined(PR_HOST_TX)

/* ---- host-test stub: count the last send ---- */
uint32_t pr_host_tx_last[PR_MAX_ENTRIES];
uint32_t pr_host_tx_last_count;
uint32_t pr_host_tx_last_carrier;
uint32_t pr_host_tx_last_duty;

static int host_send(const uint32_t *us, uint32_t count, uint32_t carrier, uint32_t duty)
{
  pr_host_tx_last_count = count;
  pr_host_tx_last_carrier = carrier;
  pr_host_tx_last_duty = duty;
  for (uint32_t i = 0; i < count && i < PR_MAX_ENTRIES; i++) pr_host_tx_last[i] = us[i];
  set_summary(count, us, carrier, "host-stub");
  return 0;
}

int pr_driver_ready(void) { return 1; }

int pr_tx_open(void)
{
  pr_tx_fn_ptr = host_send;
  pr_host_tx_last_count = 0;
  return 0;
}

void pr_tx_close(void) { pr_tx_fn_ptr = NULL; }

#elif defined(__MACH__)

#include <mach/mach.h>
#include <IOKit/IOKitLib.h>
#include "PianoIR/PianoIrMsg.h"

static io_service_t g_service = MACH_PORT_NULL;
static io_connect_t g_connect = MACH_PORT_NULL;

int pr_driver_ready(void)
{
  io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoIR"));
  if (s == MACH_PORT_NULL) return 0;
  IOObjectRelease(s);
  return 1;
}

static int device_send(const uint32_t *us, uint32_t count, uint32_t carrier, uint32_t duty)
{
  PianoIrTxIn in;
  PianoIrTxOut out;
  size_t outsz = sizeof(out);
  if (g_connect == MACH_PORT_NULL) return -ENODEV;
  if (count > PR_MAX_ENTRIES) return -EINVAL;              /* the kext's cap is 1024 */
  memset(&in, 0, sizeof(in));
  memset(&out, 0, sizeof(out));
  in.carrierHz = carrier;
  in.dutyPct = duty;
  in.count = count;
  for (uint32_t i = 0; i < count; i++) in.durationsUs[i] = us[i];

  kern_return_t kr = IOConnectCallStructMethod(g_connect, kPianoIrSelectorTransmit,
                                               &in, sizeof(in), &out, &outsz);
  if (kr != KERN_SUCCESS) return -EIO;
  if (outsz >= sizeof(out) && out.err == 0) {
    const char *mode = out.mode == kPianoIrModeFifo ? "fifo" :
                       out.mode == kPianoIrModeDma  ? "dma"  : "none";
    set_summary(count, us, out.carrierHz, mode);
  } else {
    set_summary(count, us, carrier, "err");
  }
  return out.err;
}

int pr_tx_open(void)
{
  if (g_service == MACH_PORT_NULL) {
    g_service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoIR"));
    if (g_service == MACH_PORT_NULL) return -ENODEV;       /* the reference is ours to release */
  }
  if (g_connect == MACH_PORT_NULL) {
    kern_return_t kr = IOServiceOpen(g_service, mach_task_self(), 0, &g_connect);
    if (kr != KERN_SUCCESS) {
      IOObjectRelease(g_service);
      g_service = MACH_PORT_NULL;
      return -ENODEV;
    }
  }
  pr_tx_fn_ptr = device_send;
  return 0;
}

void pr_tx_close(void)
{
  pr_tx_fn_ptr = NULL;
  if (g_connect != MACH_PORT_NULL) {
    IOServiceClose(g_connect);
    g_connect = MACH_PORT_NULL;
  }
  if (g_service != MACH_PORT_NULL) {
    IOObjectRelease(g_service);
    g_service = MACH_PORT_NULL;
  }
}

#else  /* no IOKit, not a host-test build: tx is unavailable */

int pr_driver_ready(void) { return 0; }

int pr_tx_open(void) { return -ENODEV; }

void pr_tx_close(void) { pr_tx_fn_ptr = NULL; }

#endif
