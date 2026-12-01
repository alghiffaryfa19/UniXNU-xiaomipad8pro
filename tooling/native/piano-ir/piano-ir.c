// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano-ir: the IR transmitter from the tablet's macOS (docs/drivers/ir.md). Talks to the PianoIR kext (boot argument
// piano-ir=1) through its ONE user-client method (selector 0, package/PianoIR/PianoIrMsg.h); the encoders are
// package/PianoIR/IrEncoders.h and the kext checks every send itself. The kext offers the client only to an administrator
// (run with sudo, or from the root shell of pianousb-shell).
//   piano-ir status                                   (also without arguments): machdep.piano_ir_state
//   piano-ir send-nec ADDR CMD [--repeat N] [--carrier HZ] [--duty PCT]
//                                                   an NEC frame (ADDR 0..0xff, CMD 0..0xff) and N repeat codes 110 ms apart
//   piano-ir send-raw [--carrier HZ] [--duty PCT] D ...
//                                                   durations in us, pulse first, alternating, pulse last (odd count); ir-ctl's
//                                                   "+9000 -4500" signs and "pulse"/"space" words are accepted; "-" reads them
//                                                   from standard input; a trailing space is dropped
// The result is the out.err errno-style code (0 sent, -EINVAL/-ENODEV/-EPERM/-EBUSY/-ETIMEDOUT/-EIO): exit 0 when every send
// went out, 1 when one failed, 2 on a usage error or no PianoIR service.
// Build on the Mac (arm64, ad-hoc signed by the linker):
//   cc -O2 -Wall -Wextra -I package/PianoIR -o piano-ir piano-ir.c -framework IOKit -framework CoreFoundation
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <sys/sysctl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "IrEncoders.h"
#include "PianoIrMsg.h"

static int showState(void)
{
  char state[256];
  size_t size = sizeof state;
  if (sysctlbyname("machdep.piano_ir_state", state, &size, NULL, 0) != 0) {
    fprintf(stderr, "piano-ir: machdep.piano_ir_state: %s\n", strerror(errno));
    return 1;
  }
  printf("%s\n", state);
  return 0;
}

static long long number(const char *s)
{
  char *end = NULL;
  errno = 0;
  // base 10 unless the string is explicitly hex (0x/0X): base 0 would read a leading zero as octal, so '0777' meant 511
  const int base = (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) ? 16 : 10;
  const long long v = strtoll(s, &end, base);
  return (!errno && end != s && !*end && v >= 0) ? v : -1;
}

static long long monoUs(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void sleepUs(long long us)
{
  if (us <= 0) return;
  struct timespec ts = {(time_t)(us / 1000000), (long)(us % 1000000) * 1000};
  nanosleep(&ts, NULL);
}

static int usage(void)
{
  fprintf(stderr, "usage: piano-ir status | send-nec ADDR CMD [--repeat N] [--carrier HZ] [--duty PCT] | "
                  "send-raw [--carrier HZ] [--duty PCT] D ...\n");
  return 2;
}

// Durations from words (argv or standard input): numbers with an optional sign (ir-ctl's marks and spaces);
// "pulse"/"space" words are skipped.
static int addWord(const char *w, uint32_t *list, unsigned *n)
{
  if (!strcmp(w, "pulse") || !strcmp(w, "space")) return 0;
  int neg = 0;
  const char *d = w;
  if (*d == '+') ++d;
  else if (*d == '-') { neg = 1; ++d; }
  const long long v = number(d);
  // a negative word is a space: it must land on the space position (an odd list index), that is, right after a pulse
  if (v < 1 || v > 500000 || (neg && (*n & 1u) == 0u)) {
    fprintf(stderr, "piano-ir: not a duration: '%s'\n", w);
    return -1;
  }
  if (*n >= 1024u) {
    fprintf(stderr, "piano-ir: more than 1024 durations\n");
    return -1;
  }
  list[(*n)++] = (uint32_t)v;
  return 0;
}

static io_service_t openService(void)
{
  io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoIR"));
  if (!s) fprintf(stderr, "piano-ir: no PianoIR service (boot with piano-ir=1)\n");
  return s;
}

// One transmit through selector 0; prints the wire it put on the bus. 0 when out.err is 0.
static int transmit(io_connect_t conn, const PianoIrTxIn *in, PianoIrTxOut *out)
{
  size_t outSize = sizeof *out;
  const kern_return_t r = IOConnectCallStructMethod(conn, kPianoIrSelectorTransmit, in, sizeof *in, out, &outSize);
  if (r != KERN_SUCCESS) {
    fprintf(stderr, "piano-ir: method failed (0x%x)\n", r);
    return 1;
  }
  if (out->err) {
    const char *why = out->err == -22 ? "the list or carrier/duty is not valid" : out->err == -19 ? "the transmitter is not ready (see 'piano-ir status')"
                          : out->err == -1 ? "not privileged" : out->err == -16 ? "another send is in flight"
                          : out->err == -110 ? "the engine timed out" : "the engine failed";
    fprintf(stderr, "piano-ir: err %d (%s)\n", out->err, why);
    if (out->err == -19) showState();   // the state line is the refusal reason (e.g. the survey-only GPI-DMA note)
    return 1;
  }
  printf("sent: %u bytes, %u us wire at %u Hz (period %u, high %u), mode %s, cmd_done %u\n", out->bytes, out->wireUs,
         out->carrierHz, out->period, out->high, out->mode == kPianoIrModeDma ? "SE DMA" : "FIFO", out->cmdDone);
  return 0;
}

static void fill(PianoIrTxIn *in, const uint32_t *d, unsigned n, long long carrier, long long duty)
{
  memset(in, 0, sizeof *in);
  in->carrierHz = (uint32_t)carrier;
  in->dutyPct = (uint32_t)duty;
  in->count = n;
  memcpy(in->durationsUs, d, n * sizeof *d);
}

int main(int argc, char **argv)
{
  const char *cmd = argc > 1 ? argv[1] : "status";
  long long carrier = 0, duty = 0, repeat = 0;
  if (!strcmp(cmd, "status")) {
    if (argc > 2) return usage();
    return showState();
  }
  io_service_t s = openService();
  if (!s) return 2;
  io_connect_t conn;
  if (IOServiceOpen(s, mach_task_self(), 0, &conn) != KERN_SUCCESS) {
    fprintf(stderr, "piano-ir: could not open PianoIR (sudo? piano-ir=1?)\n");
    IOObjectRelease(s);
    return 2;
  }
  int rc = 0;
  if (!strcmp(cmd, "send-raw")) {
    static uint32_t list[1024];
    unsigned n = 0;
    for (int i = 2; i < argc && rc == 0; i++) {
      if (!strcmp(argv[i], "--carrier") && i + 1 < argc) {
        carrier = number(argv[++i]);
        if (carrier < 0) return usage();
      } else if (!strcmp(argv[i], "--duty") && i + 1 < argc) {
        duty = number(argv[++i]);
        if (duty < 0) return usage();
      } else if (!strcmp(argv[i], "-")) {
        char w[64];
        while (rc == 0 && scanf("%63s", w) == 1) rc = addWord(w, list, &n) ? 2 : 0;
      } else rc = addWord(argv[i], list, &n) ? 2 : 0;
    }
    if (rc) goto done;
    if (n && !(n & 1)) n--;   // a trailing space carries nothing: dropped (LIRC files often end with one)
    if (!n) return usage();
    PianoIrTxIn in;
    PianoIrTxOut out;
    fill(&in, list, n, carrier, duty);
    rc = transmit(conn, &in, &out);
  } else if (!strcmp(cmd, "send-nec")) {
    if (argc < 4) return usage();
    const long long addr = number(argv[2]), code = number(argv[3]);
    for (int i = 4; i < argc; i++) {
      if (!strcmp(argv[i], "--repeat") && i + 1 < argc) repeat = number(argv[++i]);
      else if (!strcmp(argv[i], "--carrier") && i + 1 < argc) {
        carrier = number(argv[++i]);
        if (carrier < 0) return usage();
      } else if (!strcmp(argv[i], "--duty") && i + 1 < argc) {
        duty = number(argv[++i]);
        if (duty < 0) return usage();
      } else return usage();
    }
    if (addr < 0 || addr > 0xff || code < 0 || code > 0xff || repeat < 0 || repeat > 50) return usage();
    uint32_t frame[IR_NEC_ENTRIES];
    const int n = ir_nec_frame((unsigned)addr, (unsigned)code, frame);
    PianoIrTxIn in;
    PianoIrTxOut out;
    fill(&in, frame, (unsigned)n, carrier, duty);
    long long start = monoUs();   // the send returns once the frame is on the wire: each repeat starts 110 ms after the last start
    rc = transmit(conn, &in, &out);
    for (long long r = 0; r < repeat && rc == 0; r++) {
      // the NEC repeat code is the 8-bit address+command again: here the same frame, 110 ms after the previous start
      sleepUs(start + IR_NEC_PERIOD_US - monoUs());
      start = monoUs();
      rc = transmit(conn, &in, &out);
    }
  } else {
    rc = usage();
  }
done:
  IOServiceClose(conn);
  IOObjectRelease(s);
  return rc;
}
