// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of the wake replay of the host's controller configuration (BtHostConfig.h, FIXLIST 56), against the whole ladder of
// tests/bt_bringup_host.cpp (BtBoardSim.h: the GENI UART model wired to the simulated controller of tests/QcaSim.h):
//   - the cache: the recorded set only, the last parameters, a host HCI_Reset empties it, commands split across writes and
//     interleaved with ACL data, replay order = first send with Write Scan Enable last;
//   - the first climb replays nothing; a wake climb replays the cached set in order, after the set-up and before the held host write,
//     and no replayed answer (nor the controller's unrelated events met meanwhile) reaches the host's stream;
//   - a refused command is reported with its opcode and status and the replay goes on; a controller that stops answering stops the
//     replay; the held write is released either way.
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoPower -I../../PianoKeyboard -I../../include bt_host_config_host.cpp -o /tmp/bt_host_config_host && /tmp/bt_host_config_host
#include "BtBoardSim.h"
#include "BtHostConfig.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace pianobt;
using namespace pianobt::sim;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static const uint8_t kMadeUpAddress[6] = {0x02, 0x00, 0x00, 0x5e, 0x10, 0x01};
static uint8_t gNvm[kNvmMaxBytes];
static Bringup gB;
static HostConfigCache gCache;   // 5 KiB, as a member of the kext's service: not on the stack
static uint8_t gRaw[16384];

static Options options()
{
  Options o;
  o.level = 4;
  o.setup.address = kMadeUpAddress;
  o.setup.ibs = 0;
  o.setup.deepSleep = 0;
  return o;
}

static std::vector<uint8_t> cmd(uint16_t op, std::vector<uint8_t> p)
{
  std::vector<uint8_t> f = {kH4Command, uint8_t(op), uint8_t(op >> 8), uint8_t(p.size())};
  f.insert(f.end(), p.begin(), p.end());
  return f;
}
static std::vector<uint8_t> acl(uint16_t handle, std::vector<uint8_t> d)
{
  std::vector<uint8_t> f = {kH4Acl, uint8_t(handle), uint8_t(handle >> 8), uint8_t(d.size()), uint8_t(d.size() >> 8)};
  f.insert(f.end(), d.begin(), d.end());
  return f;
}
static void append(std::vector<uint8_t> &to, const std::vector<uint8_t> &f) { to.insert(to.end(), f.begin(), f.end()); }

// pump()'s TX side: the host's bytes through an H4 decoder, each command shown to the cache.
static void observeStream(H4Decoder &dec, const uint8_t *b, size_t n)
{
  dec.feed(b, n, [](uint8_t type, const uint8_t *pkt, size_t bytes) {
    if (pkt && type == kH4Command) gCache.observe(pkt, bytes);
  });
}

static std::vector<uint16_t> order()
{
  const HostConfigCache::Entry *e[HostConfigCache::kSlots];
  const size_t n = gCache.replayOrder(e);
  std::vector<uint16_t> ops;
  for (size_t i = 0; i < n; ++i) ops.push_back(e[i]->opcode);
  return ops;
}

// The configuration bluetoothd sends at its start (the 27.3 order as the tablet trace shows it, abridged), split and interleaved.
static std::vector<uint8_t> hostInit()
{
  std::vector<uint8_t> s;
  append(s, cmd(0x0c03, {}));                                            // HCI_Reset: the cache starts empty
  append(s, cmd(0x0c1a, {0x00}));                                        // scan off first
  append(s, cmd(0x0c01, {0xff, 0xff, 0xfb, 0xff, 0x07, 0xf8, 0xbf, 0x3d}));   // Set Event Mask
  append(s, cmd(0x1009, {}));                                            // Read BD_ADDR: not configuration
  append(s, cmd(0x0c56, {0x01}));                                        // SSP on
  append(s, acl(0x0001, {1, 2, 3, 4, 5}));                               // ACL data in between
  append(s, cmd(0x0c7a, {0x01}));                                        // SC host support
  append(s, cmd(0x0c6d, {0x01, 0x00}));                                  // LE host support
  append(s, cmd(0x2001, {0x5f, 0x18, 0, 0, 0, 0, 0, 0}));                // LE Set Event Mask (as patched)
  append(s, cmd(0x0c24, {0x0c, 0x01, 0x1c}));                            // class of device
  std::vector<uint8_t> name(248, 0);
  std::memcpy(name.data(), "piano", 5);
  append(s, cmd(0x0c13, name));                                          // local name: 248 bytes
  append(s, cmd(0x0405, {1, 2, 3, 4, 5, 6, 0x18, 0xcc, 1, 0, 0, 0, 1})); // Create Connection: never replayed
  append(s, cmd(0x0c1a, {0x03}));                                        // inquiry + page scan on: the last value wins
  return s;
}

static void testCache()
{
  gCache.clear();
  H4Decoder dec;
  // A command recorded before the host's reset is gone after it.
  const std::vector<uint8_t> stale = cmd(0x0c20, {0x01});
  observeStream(dec, stale.data(), stale.size());
  CHECK(gCache.find(0x0c20));
  const std::vector<uint8_t> s = hostInit();
  // Fed in odd pieces: commands split across writes (the 248-byte name over several) are recorded whole.
  for (size_t at = 0; at < s.size();) {
    const size_t n = std::min<size_t>(7, s.size() - at);
    observeStream(dec, s.data() + at, n);
    at += n;
  }
  CHECK(!gCache.find(0x0c20) && gCache.resets() == 1);
  CHECK(!gCache.find(0x1009) && !gCache.find(0x0405) && !gCache.find(0x0c03));
  CHECK(gCache.count() == 8);
  const HostConfigCache::Entry *scan = gCache.find(0x0c1a);
  CHECK(scan && scan->len == 1 && scan->params[0] == 0x03);
  const HostConfigCache::Entry *name = gCache.find(0x0c13);
  CHECK(name && name->len == 248 && !std::memcmp(name->params, "piano", 5));
  const std::vector<uint16_t> want = {0x0c01, 0x0c56, 0x0c7a, 0x0c6d, 0x2001, 0x0c24, 0x0c13, 0x0c1a};
  CHECK(order() == want);   // first-send order, Write Scan Enable last although it was sent first
  // A malformed packet (length disagrees) is ignored.
  const uint8_t bad[] = {0x56, 0x0c, 0x02, 0x01};
  CHECK(!gCache.observe(bad, sizeof bad) && gCache.find(0x0c56)->len == 1);
  // A command never sent by the host is not in the order: Write Authentication Enable, Write Voice Setting, ...
  for (uint16_t op : order()) CHECK(op != 0x0c20 && op != 0x0c26 && op != 0x0c18);
}

static void answerAll(Board &b)
{
  for (uint16_t op : HostConfigCache::kOpcodes) b.chip.answer[op] = 0x00;
  b.chip.answer[0x0c14] = 0x00;   // Read Local Name: the held write in the wake test
  b.chip.answer[0x1009] = 0x00;
}

// The host's stream after the release (transportResult: raw mode) decoded: the events it sees.
static std::vector<std::vector<uint8_t>> hostEvents(Port &p)
{
  std::vector<std::vector<uint8_t>> out;
  H4Decoder dec;
  dec.feed(p.raw, p.rawHave, [&](uint8_t type, const uint8_t *pkt, size_t n) {
    if (pkt && type == kH4Event) out.emplace_back(pkt, pkt + n);
  });
  return out;
}

static size_t indexOf(const std::vector<std::string> &log, const std::string &line, size_t from = 0)
{
  for (size_t i = from; i < log.size(); ++i)
    if (log[i] == line) return i;
  return log.size();
}

// The kext's levels() tail on the model: replay (runs), then the release: raw mode and the held host write.
static HostReplay climbTail(Board &b, const Hw &hw, unsigned runs, const std::vector<uint8_t> &held, std::vector<std::string> *fails)
{
  (void)b;
  PortSetup ps{&gB.port, nullptr};
  const SetupIo io = portSetupIo(ps);
  CHECK(gB.port.raw == nullptr);   // still the set-up's decoder mode: events are consumed, not passed on
  const HostReplay h = replayHostConfig(runs, gCache, io, 3000, [&](uint16_t op, int err, uint8_t status) {
    char line[48];
    std::snprintf(line, sizeof line, "%04x %d %02x", op, err, status);
    if (fails) fails->push_back(line);
  });
  // transportResult(): the host's stream starts here; the held write goes out.
  gB.port.raw = gRaw;
  gB.port.rawCap = sizeof gRaw;
  gB.port.rawHave = 0;
  CHECK(portSend(gB.port, held.data(), held.size(), 1000) == kBtOk);
  for (unsigned i = 0; i < 200; ++i) {
    portPoll(gB.port);
    hw.udelay(hw.ctx, 50);
  }
  return h;
}

static void testWake(bool interleave)
{
  gB = {};
  Board b;
  answerAll(b);
  if (interleave)   // unrelated controller traffic before every answer: an LE advertising report and a vendor event
    b.chip.beforeAnswer = {{0x3e, 0x0c, 0x02, 0x01, 0x00, 0x00, 1, 2, 3, 4, 5, 6, 0x00, 0xc5}, {kEvVendor, 2, 0x04, 0x00}};
  const Hw hw = hwFor(b);
  const FwIo fw = fwFor(b);
  const Options o = options();
  const std::vector<uint8_t> held = cmd(0x0c14, {});

  // Climb 1 (boot): nothing replayed, even with a filled cache (the gate is the climb count, not the cache).
  {
    gCache.clear();
    const std::vector<uint8_t> s = hostInit();
    H4Decoder dec;
    observeStream(dec, s.data(), s.size());
    CHECK(gCache.count() == 8);
  }
  CHECK(bringUp(gB, hw, o, fw, gNvm, sizeof gNvm) == kBtOk && gB.up);
  const size_t setupLog = b.chip.log.size();
  {
    const HostReplay h = climbTail(b, hw, 1, held, nullptr);
    CHECK(h.sent == 0 && h.cached == 0 && b.chip.config.size() == 1 && b.chip.config.count(0x0c14));
    CHECK(b.chip.log.size() == setupLog + 1 && b.chip.log.back() == "cmd 0c14");
  }
  // The host's start: its stream through the TX observer and to the controller.
  {
    const std::vector<uint8_t> s = hostInit();
    H4Decoder dec;
    observeStream(dec, s.data(), s.size());
    H4Decoder split;
    split.feed(s.data(), s.size(), [&](uint8_t type, const uint8_t *pkt, size_t n) {
      if (!pkt || type != kH4Command) return;
      std::vector<uint8_t> f = {kH4Command};
      f.insert(f.end(), pkt, pkt + n);
      CHECK(portSend(gB.port, f.data(), f.size(), 1000) == kBtOk);
      hw.udelay(hw.ctx, 500);
    });
    for (unsigned i = 0; i < 200; ++i) {   // pump()'s RX side: the answers to the host
      portPoll(gB.port);
      hw.udelay(hw.ctx, 50);
    }
  }
  const std::map<uint16_t, std::vector<uint8_t>> before = b.chip.config;
  CHECK(before.size() == 8 && before.at(0x0c56) == std::vector<uint8_t>{0x01} && before.at(0x0c1a) == std::vector<uint8_t>{0x03});

  // A system sleep and the wake: the controller off, the ladder again (its HCI_Reset: the configuration is the default again).
  safeOff(gB, hw, o, PowerOff::sleep);
  gB.port.raw = nullptr;
  gB.port.rawCap = gB.port.rawHave = 0;
  CHECK(bringUp(gB, hw, o, fw, gNvm, sizeof gNvm) == kBtOk && gB.up);
  CHECK(b.chip.config.empty());
  const size_t wakeSetup = b.chip.log.size();
  CHECK(wakeSetup > 0 && b.chip.log[wakeSetup - 1] == "cmd 1009");   // the set-up's last: the address read back
  const unsigned lostBefore = b.lostEvents;   // the speed change's answer, sent at the new speed, is lost by design
  std::vector<std::string> fails;
  const HostReplay h = climbTail(b, hw, 2, held, &fails);
  CHECK(h.cached == 8 && h.sent == 8 && h.ok == 8 && h.failed == 0 && !h.stopped && fails.empty());
  // The controller holds the host's configuration again, value for value.
  std::map<uint16_t, std::vector<uint8_t>> now = b.chip.config;
  now.erase(0x0c14);   // the held write's own (a read; the model keeps every answered command)
  CHECK(now == before);
  // In order, after the set-up, before the held write.
  const std::vector<std::string> want = {"cmd 0c01", "cmd 0c56", "cmd 0c7a", "cmd 0c6d", "cmd 2001", "cmd 0c24", "cmd 0c13",
                                         "cmd 0c1a", "cmd 0c14"};
  CHECK(std::vector<std::string>(b.chip.log.begin() + long(wakeSetup), b.chip.log.end()) == want);
  // The host sees exactly the answer to its held write: no replayed Command Complete, none of the events met during the replay.
  const auto ev = hostEvents(gB.port);
  size_t completes = 0;
  for (const auto &e : ev) {
    CommandComplete cc;
    if (parseCommandComplete(e.data(), e.size(), cc)) {
      ++completes;
      CHECK(cc.opcode == 0x0c14);
    }
  }
  CHECK(completes == 1);
  CHECK(ev.size() == (interleave ? 3u : 1u));   // the held write's own answer, after the unrelated pair the controller sends first
  CHECK(!b.chip.junk && b.lostEvents == lostBefore && gB.port.droppedPackets == 0);
}

static void testFailures()
{
  gB = {};
  Board b;
  answerAll(b);
  const Hw hw = hwFor(b);
  const FwIo fw = fwFor(b);
  const Options o = options();
  gCache.clear();
  const std::vector<uint8_t> s = hostInit();
  H4Decoder dec;
  observeStream(dec, s.data(), s.size());
  // Refused: SC host support by Command Status 0x01, Write LE Host Support by a Command Complete status 0x12; the rest goes on.
  b.chip.refuse[0x0c7a] = 0x01;
  b.chip.answer[0x0c6d] = 0x12;
  CHECK(bringUp(gB, hw, o, fw, gNvm, sizeof gNvm) == kBtOk);
  std::vector<std::string> fails;
  const size_t at = b.chip.log.size();
  HostReplay h = climbTail(b, hw, 2, cmd(0x0c14, {}), &fails);
  CHECK(h.sent == 8 && h.ok == 6 && h.failed == 2 && !h.stopped);
  CHECK(fails.size() == 2 && fails[0] == "0c7a -6 01" && fails[1] == "0c6d -6 12");
  CHECK(b.chip.config.count(0x0c1a) && b.chip.log.back() == "cmd 0c14" && b.chip.log.size() == at + 9);
  CHECK(hostEvents(gB.port).size() == 1);

  // A controller that stops answering (Write Class of Device unanswered): the replay stops there, the held write still goes.
  safeOff(gB, hw, o, PowerOff::sleep);
  gB.port.raw = nullptr;
  gB.port.rawCap = gB.port.rawHave = 0;
  b.chip.refuse.clear();
  b.chip.answer[0x0c6d] = 0x00;
  b.chip.answer.erase(0x0c24);
  CHECK(bringUp(gB, hw, o, fw, gNvm, sizeof gNvm) == kBtOk);
  fails.clear();
  h = climbTail(b, hw, 3, cmd(0x0c14, {}), &fails);
  CHECK(h.sent == 6 && h.ok == 5 && h.failed == 1 && h.stopped && h.lastFailedOpcode == 0x0c24 && h.lastError == kSetupTimeout);
  CHECK(fails.size() == 1 && fails[0] == "0c24 -4 00");
  CHECK(b.chip.log.back() == "cmd 0c14" && indexOf(b.chip.log, "cmd 0c13", at + 9) == b.chip.log.size());
  CHECK(hostEvents(gB.port).size() == 1);

  // An empty cache (a client that never configured, or one closed since): a wake climb sends nothing.
  safeOff(gB, hw, o, PowerOff::sleep);
  gB.port.raw = nullptr;
  gB.port.rawCap = gB.port.rawHave = 0;
  CHECK(bringUp(gB, hw, o, fw, gNvm, sizeof gNvm) == kBtOk);
  gCache.clear();
  const size_t mark = b.chip.log.size();
  h = climbTail(b, hw, 4, cmd(0x0c14, {}), nullptr);
  CHECK(h.sent == 0 && b.chip.log.size() == mark + 1);
}

int main()
{
  testCache();
  testWake(false);
  testWake(true);
  testFailures();
  if (failures) {
    std::printf("bt_host_config_host: %d failures\n", failures);
    return 1;
  }
  std::printf("bt_host_config_host: all passed\n");
  return 0;
}
