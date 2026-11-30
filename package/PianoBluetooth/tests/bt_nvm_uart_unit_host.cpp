// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic firmware and H4 streams through the host GENI, SPMI and HCI models.
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -pthread -I.. -I../../include bt_nvm_uart_unit_host.cpp -o /tmp/bt_nvm_uart_unit_host && /tmp/bt_nvm_uart_unit_host
#include "BtBoardSim.h"
#include "BtHciLinkModel.h"
#include "BtTtySession.h"
#include "BtUartRing.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace pianobt;
using namespace pianobt::sim;
using namespace pianobt::host;
using Bytes = std::vector<uint8_t>;
using Power = HciLinkModel::Power;

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)

void setTlvLength(Bytes &image, size_t header, size_t length)
{
  for (unsigned i = 0; i < 3; ++i) image.at(header + 1 + i) = uint8_t(length >> (8 * i));
}

Bytes tag(uint16_t id, size_t length)
{
  Bytes bytes = {uint8_t(id), uint8_t(id >> 8), uint8_t(length), uint8_t(length >> 8), 0, 0, 0, 0, 0, 0, 0, 0};
  bytes.resize(bytes.size() + length, 0x5a);
  return bytes;
}

Bytes tagList(const Bytes &tags, bool envelope)
{
  Bytes image = {2, 0, 0, 0};
  setTlvLength(image, 0, tags.size());
  image.insert(image.end(), tags.begin(), tags.end());
  if (envelope) {
    image.insert(image.begin(), {4, 0, 0, 0});
    setTlvLength(image, 0, image.size() - 4);
  }
  return image;
}

void expectNvmError(Bytes image, std::string_view why)
{
  const NvmInfo info = patchNvm(image.data(), image.size(), 0x11, 0, 0);
  if (info.ok || !info.why || info.why != why) {
    std::fprintf(stderr, "NVM of %zu bytes: expected %.*s, got %s\n",
                 image.size(), int(why.size()), why.data(), info.why ? info.why : "(no error)");
    std::exit(1);
  }
}

void testNvmBounds()
{
  for (bool envelope : {false, true}) {
    expectNvmError(tagList({}, envelope), "empty tag list");
    const Bytes complete = tag(1, 3);
    for (size_t tail = 1; tail < 12; ++tail) {
      expectNvmError(tagList(Bytes(tail), envelope), "truncated tag header");
      Bytes tags = complete;
      tags.resize(tags.size() + tail);
      expectNvmError(tagList(tags, envelope), "truncated tag header");
    }

    Bytes overrun = complete;
    overrun.pop_back();
    expectNvmError(tagList(overrun, envelope), "a tag runs past the list");
    for (size_t length : {0u, 5u, 7u})
      expectNvmError(tagList(tag(kTagBdAddr, length), envelope), "the address tag is not six bytes");
    for (size_t length : {0u, 1u, 2u})
      expectNvmError(tagList(tag(kTagHci, length), envelope), "the HCI tag is shorter than three bytes");
    expectNvmError(tagList(tag(kTagDeepSleep, 0), envelope), "the sleep tag is empty");

    Bytes longList = tagList(complete, envelope);
    setTlvLength(longList, envelope ? 4 : 0, complete.size() + 1);
    expectNvmError(longList, "the tag list is longer than the file");
  }

  expectNvmError({4, 3, 0, 0, 2, 0, 0}, "an enclosing header without a second one");
  Bytes envelope = makeNvm(true, 0x83, 0x01);
  for (size_t length : {size_t(0), envelope.size() - 5, envelope.size() - 3}) {
    setTlvLength(envelope, 0, length);
    expectNvmError(envelope, "the enclosing length does not match the file");
  }

  // A sibling TLV can supply enough physical bytes for an incomplete tag, but
  // those bytes are outside the declared Bluetooth list.
  const Bytes hci = tag(kTagHci, 3);
  Bytes innerHeader = tagList(Bytes(hci.begin(), hci.begin() + 11), true);
  Bytes innerPayload = tagList(Bytes(hci.begin(), hci.end() - 1), true);
  for (Bytes *image : {&innerHeader, &innerPayload}) {
    image->insert(image->end(), {3, 2, 0, 0, 0x51, 0x52});
    setTlvLength(*image, 0, image->size() - 4);
  }
  expectNvmError(innerHeader, "truncated tag header");
  expectNvmError(innerPayload, "a tag runs past the list");
}

void testNvmPatching()
{
  for (bool envelope : {false, true}) {
    Bytes image = makeNvm(envelope, 0x35, 0xa4);
    if (envelope) {
      // The envelope can hold a second TLV after the Bluetooth tag list.
      image.insert(image.end(), {3, 2, 0, 0, 0x51, 0x52});
      setTlvLength(image, 0, image.size() - 4);
    }
    Bytes expected = image;
    // Offsets in makeNvm's unknown, address, HCI and deep-sleep tag sequence.
    const size_t header = envelope ? 8 : 4;
    const size_t hci = header + 14 + 18 + 12;
    const size_t sleep = hci + 16;
    expected.at(hci) = 0xb5;
    expected.at(hci + 1) = 0x11;
    expected.at(sleep) = 0xa5;
    NvmInfo info = patchNvm(image.data(), image.size(), 0x11, 1, 1);
    CHECK(info.ok && !info.why && info.tags == 4 && info.hci && info.sleep && info.address);
    CHECK(info.addressAt == header + 14 + 12);
    CHECK(info.hciBefore == 0x35 && info.baudBefore == 0 && info.sleepBefore == 0xa4);
    CHECK(info.hciAfter == 0xb5 && info.baudAfter == 0x11 && info.sleepAfter == 0xa5);
    CHECK(image == expected);

    expected.at(hci + 1) = 0x0e;
    info = patchNvm(image.data(), image.size(), 0x0e, -1, -1);
    CHECK(info.ok && image == expected);

    expected.at(hci) = 0x35;
    expected.at(hci + 1) = 0x00;
    expected.at(sleep) = 0xa4;
    info = patchNvm(image.data(), image.size(), 0x00, 0, 0);
    CHECK(info.ok && image == expected);
  }
}

void testDownloadPlans()
{
  constexpr std::array<uint8_t, 7> elf = {0x7f, 'E', 'L', 'F', 1, 1, 1};
  CHECK(planDownload(elf.data(), 6, 6, false).kind == FwKind::unknown);
  const DownloadPlan p = planDownload(elf.data(), 7, 7, false);
  CHECK(p.kind == FwKind::elf && p.mode == 3 && p.segments == 1 && segmentWaits(p, 0, 7));

  std::array<uint8_t, 28> tlv = {1};
  CHECK(planDownload(tlv.data(), 27, 27, false).kind == FwKind::unknown);
  CHECK(planDownload(tlv.data(), 14, 28, false).kind == FwKind::unknown);
  for (uint8_t mode = 0; mode <= 3; ++mode) {
    tlv[14] = mode;
    const DownloadPlan plan = planDownload(tlv.data(), 15, 2 * kSegmentMax, false);
    CHECK(plan.kind == FwKind::tlvPatch && plan.mode == mode && plan.segments == 2);
    CHECK(segmentWaits(plan, 0, kSegmentMax) == (mode == 0 || mode == 2));
    CHECK(segmentWaits(plan, 1, kSegmentMax));
  }
  for (uint32_t length = 0; length < 4; ++length)
    CHECK(planDownload(tlv.data(), length, length, true).kind == FwKind::unknown);
  const DownloadPlan nvm = planDownload(tlv.data(), 4, 4, true);
  CHECK(nvm.kind == FwKind::tlvNvm && nvm.mode == 0 && nvm.segments == 1);
}

void testUartRing()
{
  constexpr size_t kPackets = 2400;
  const std::array<Bytes, 4> headers = {{{kH4Command, 0x01, 0xfc, 0},
                                        {kH4Acl, 0x2a, 0x20, 0, 0},
                                        {kH4Event, kEvVendor, 0},
                                        {kH4Sco, 0x2a, 0x00, 0}}};
  std::vector<Bytes> frames;
  Bytes stream;
  for (size_t i = 0; i < kPackets; ++i) {
    if (i == kPackets / 2) stream.push_back(0x06);   // Unrecognized H4 type between packets.
    Bytes frame = headers[i % headers.size()];
    const bool acl = frame.front() == kH4Acl;
    size_t payload = i % 47;
    if (i % 31 == 0) {
      if (acl) payload = (i / headers.size()) % 2 ? 1024 : 257;
      if (frame.front() == kH4Sco) payload = 255;
    }
    frame[frame.size() - (acl ? 2 : 1)] = uint8_t(payload);
    if (acl) frame.back() = uint8_t(payload >> 8);
    for (size_t j = 0; j < payload; ++j) frame.push_back(uint8_t(i + j));
    stream.insert(stream.end(), frame.begin(), frame.end());
    frames.push_back(std::move(frame));
  }

  Board board;
  const Hw hw = hwFor(board);
  Bringup bt;
  Options options;
  options.level = 3;
  CHECK(bringUp(bt, hw, options, fwFor(board), nullptr, 0) == kBtOk);
  Port &port = bt.port;
  std::array<uint8_t, Board::kRxBytes> raw{};
  port.raw = raw.data();
  port.rawCap = raw.size();
  port.rawHave = 0;

  std::array<uint8_t, BT_TTY_FIFO> ring{};
  uint32_t head = BT_TTY_FIFO - 2, queued = 0;   // The first packet's header crosses the ring boundary.
  unsigned writeWraps = 0, readWraps = 0;
  size_t observed = 0, received = 0, read = 0;
  bool readerStarted = false, partialFlush = false;
  H4Decoder decoder;
  const auto sink = [&](uint8_t type, const uint8_t *packet, size_t length) {
    CHECK(received < frames.size());
    const Bytes &expected = frames[received++];
    CHECK(type == expected.front() && length == expected.size() - 1 && packet);
    CHECK(std::equal(expected.begin() + 1, expected.end(), packet));
  };

  // Observe new bytes once, then offer the retained prefix to the tty. A
  // short offer moves both the raw byte count and the observer's cursor.
  const auto flush = [&] {
    decoder.feed(raw.data() + observed, port.rawHave - observed, sink);
    observed = port.rawHave;
    const uint32_t taken = std::min(uint32_t(port.rawHave), BT_TTY_FIFO - queued);
    if (!taken) return;
    if (taken < port.rawHave) partialFlush = true;
    const uint32_t tail = (head + queued) % BT_TTY_FIFO;
    if (taken > BT_TTY_FIFO - tail) ++writeWraps;
    bt_tty_fifo_put(ring.data(), head, &queued, raw.data(), taken);
    port.rawHave -= taken;
    observed -= taken;
    std::memmove(raw.data(), raw.data() + taken, port.rawHave);
  };

  const uint64_t initialRx = port.rxBytes;
  for (size_t at = 0, poll = 0; read < stream.size(); ++poll) {
    CHECK(poll < stream.size());
    if (board.rxFifo.empty() && at < stream.size()) {
      const size_t count = std::min(stream.size() - at, 3 + poll % (raw.size() - 2));
      board.rxFifo.insert(board.rxFifo.end(), stream.begin() + at, stream.begin() + at + count);
      at += count;
    }
    flush();
    const size_t pending = board.rxFifo.size();
    const size_t before = port.rawHave;
    const size_t count = portPoll(port);
    if (pending && !count) {
      CHECK(queued == BT_TTY_FIFO && board.rxFifo.size() == pending && port.rawHave == before);
      CHECK(pending > port.rawCap - before);
      readerStarted = true;
    } else {
      CHECK(count == pending && port.rawHave == before + count && board.rxFifo.empty());
    }
    flush();

    // Stall the reader until backpressure reaches GENI, then drain across wraps.
    if (!readerStarted) continue;
    std::array<uint8_t, 17> chunk{};
    while (queued >= chunk.size() || (at == stream.size() && queued)) {
      const uint32_t n = std::min(queued, uint32_t(chunk.size()));
      if (n > BT_TTY_FIFO - head) ++readWraps;
      bt_tty_fifo_get(ring.data(), &head, &queued, chunk.data(), n);
      CHECK(read + n <= stream.size() && std::equal(chunk.begin(), chunk.begin() + n, stream.begin() + read));
      read += n;
    }
  }
  CHECK(readerStarted && partialFlush && port.backpressurePolls > 0);
  CHECK(writeWraps > 1 && readWraps > 1 && !queued && !port.rawHave && !observed && board.rxFifo.empty());
  CHECK(received == kPackets && decoder.idle());
  const auto &stats = decoder.stats();
  CHECK(stats.packets == kPackets && stats.resyncs == 1 && !stats.oversized && !stats.ibs);
  CHECK(stats.bytes == stream.size() && port.rxBytes - initialRx == stream.size());
  port.raw = nullptr;
  port.rawCap = 0;
  safeOff(bt, hw, options);
}

Bytes hidReport(uint16_t handle, const Bytes &report)
{
  // ATT Handle Value Notification on the LE ATT fixed channel.
  Bytes l2cap = {uint8_t(3 + report.size()), 0, 4, 0, 0x1b, 0x20, 0};
  l2cap.insert(l2cap.end(), report.begin(), report.end());
  Bytes h4(5 + l2cap.size());
  CHECK(h4Acl(h4.data(), h4.size(), handle, 2, l2cap.data(), uint16_t(l2cap.size())) == h4.size());
  return h4;
}

void testFullDuplexHid()
{
  constexpr uint16_t keyboard = 0x2a, mouse = 0x2b, audio = 0x2c;
  constexpr uint8_t voice = 0x2d;
  Bytes rx, tx = {kH4Command, 0x01, 0x20, 8, 0x1f, 0x10, 0, 0, 0, 0, 0, 0};
  const auto append = [](Bytes &to, const Bytes &frame) { to.insert(to.end(), frame.begin(), frame.end()); };
  // One media SDU split into two controller-sized ACL frames. Each fragment
  // crosses 512-byte pump chunks, with traffic on other handles between them.
  Bytes audioPayload(1024), mediaStart(5 + audioPayload.size()), mediaTail(mediaStart.size());
  for (size_t i = 0; i < audioPayload.size(); ++i) audioPayload[i] = uint8_t(i);
  audioPayload[0] = 0xfc;
  audioPayload[1] = 0x07;  // L2CAP SDU length 2044 plus 4-byte header.
  audioPayload[2] = 0x40;
  audioPayload[3] = 0;
  CHECK(h4Acl(mediaStart.data(), mediaStart.size(), audio, 2, audioPayload.data(), audioPayload.size()) == mediaStart.size());
  std::fill(audioPayload.begin(), audioPayload.end(), 0x04);
  CHECK(h4Acl(mediaTail.data(), mediaTail.size(), audio, 1, audioPayload.data(), audioPayload.size()) == mediaTail.size());
  for (unsigned i = 0; i < 1900; ++i) {
    append(rx, hidReport(mouse, {uint8_t(i & 1), uint8_t(i), 0, 1}));
    if (i % 19) continue;
    append(rx, hidReport(keyboard, {0, 0, uint8_t(i & 1 ? 4 : 0), 0, 0, 0, 0, 0}));
    Bytes advertising = {kH4Event, 0x3e, 31, 0x0d, 1};
    advertising.resize(34, 0);
    advertising[18] = uint8_t(-52);  // RSSI
    advertising[28] = 5;
    append(rx, advertising);
    append(rx, {kH4Event, 0x13, 9, 2, 0x2a, 0, 1, 0, 0x2b, 0, 1, 0});
    append(tx, {kH4Acl, 0x2a, 0x20, 8, 0, 4, 0, 4, 0, 0x52, 0x21, 0, uint8_t(i & 1)});
    append(tx, {kH4Acl, 0x2b, 0x20, 7, 0, 3, 0, 4, 0, 0x0a, 0x21, 0});
    if (!(i % 76)) {
      Bytes sco = {kH4Sco, voice, 0, 60};
      sco.resize(64, uint8_t(i));
      append(rx, sco);
      sco.back() ^= 0xff;
      append(tx, sco);
    }
    if (i == 380) append(tx, mediaStart);
    if (i == 760) {
      append(tx, mediaTail);
      append(rx, {kH4Event, 0x13, 5, 1, uint8_t(audio), 0, 2, 0});
    }
  }

  Board board;
  const Hw hw = hwFor(board);
  Bringup bt;
  Options options;
  options.level = 3;
  CHECK(bringUp(bt, hw, options, fwFor(board), nullptr, 0) == kBtOk);
  Port &port = bt.port;
  std::array<uint8_t, Board::kRxBytes> staging{};
  CHECK(!port.raw && !port.rawHave && !port.rawCap);
  port.raw = staging.data();
  port.rawCap = staging.size();
  board.chipTx.insert(board.chipTx.end(), rx.begin(), rx.end());
  board.holdCtsUntilRxDrained = true;
  Bytes wireTx, delivered;
  board.runtimeTx = &wireTx;

  struct RxService {
    Port &port;
    Bytes &delivered;
    std::array<uint8_t, BT_TTY_FIFO> ring{};
    uint32_t head = BT_TTY_FIFO - 3, queued = 0;
    unsigned blocked = 0;
    static void flush(void *context)
    {
      auto &s = *static_cast<RxService *>(context);
      const uint32_t n = std::min(BT_TTY_FIFO - s.queued, uint32_t(s.port.rawHave));
      bt_tty_fifo_put(s.ring.data(), s.head, &s.queued, s.port.raw, n);
      s.port.rawHave -= n;
      std::memmove(s.port.raw, s.port.raw + n, s.port.rawHave);
      if (!n) ++s.blocked;
      // Pause userspace until backpressure reaches the FIFO, then read small, unaligned fragments.
      if (s.blocked >= 2) s.read(31);
    }
    void read(uint32_t limit)
    {
      const uint32_t n = std::min(queued, limit);
      const size_t at = delivered.size();
      delivered.resize(at + n);
      if (n) bt_tty_fifo_get(ring.data(), &head, &queued, delivered.data() + at, n);
    }
  } service{port, delivered};

  std::array<uint8_t, BT_TTY_FIFO> txRing{};
  uint32_t txHead = BT_TTY_FIFO - 2, txQueued = 0;
  bt_tty_fifo_put(txRing.data(), txHead, &txQueued, tx.data(), uint32_t(tx.size()));
  H4LeMaskPatcher mask;
  for (uint32_t limit = 5; txQueued; limit = 512) {
    uint8_t chunk[512];
    const uint32_t count = std::min(txQueued, limit);
    bt_tty_fifo_get(txRing.data(), &txHead, &txQueued, chunk, count);
    mask.patch(chunk, count, true, [](const H4LeMaskPatcher::Seen &seen) {
      CHECK(seen.from == 0x101f && seen.to == 0x185f);
    });
    CHECK(portSend(port, chunk, count, 1000, RxService::flush, &service) == kBtOk);
  }
  service.read(BT_TTY_FIFO);
  RxService::flush(&service);
  service.read(BT_TTY_FIFO);
  CHECK(service.blocked >= 2 && port.backpressurePolls && !port.txTimeouts && !port.rawHave);
  if (delivered != rx || !board.chipTx.empty() || !board.rxFifo.empty()) {
    const auto mismatch = std::mismatch(rx.begin(), rx.end(), delivered.begin(), delivered.end());
    std::fprintf(stderr, "RX mismatch at %zu, expected %zu bytes, received %zu, %zu on wire, %zu in GENI\n",
                 size_t(mismatch.first - rx.begin()), rx.size(), delivered.size(), board.chipTx.size(), board.rxFifo.size());
    CHECK(false);
  }
  tx[4] = 0x5f;
  tx[5] = 0x18;
  CHECK(wireTx == tx && mask.stats().patched == 1);

  H4Decoder decoder;
  unsigned keys = 0, moves = 0, ads = 0, hidCredits = 0, audioCredits = 0, voicePackets = 0;
  for (uint8_t b : delivered) {
    decoder.feed(&b, 1, [&](uint8_t type, const uint8_t *frame, size_t len) {
      CHECK(frame);
      if (type == kH4Acl) {
        CHECK(len >= 11 && frame[8] == 0x1b);
        (le16(frame) == (0x2000 | keyboard) ? keys : moves)++;
      } else if (type == kH4Sco) {
        CHECK(len == 63 && le16(frame) == voice && frame[2] == 60);
        ++voicePackets;
      } else if (frame[0] == 0x3e) {
        ++ads;
      } else {
        CHECK(type == kH4Event && len >= 7 && frame[0] == 0x13);
        if (frame[2] == 1) {
          CHECK(len == 7 && le16(frame + 3) == audio);
          audioCredits += le16(frame + 5);
        } else {
          CHECK(len == 11 && frame[2] == 2 && le16(frame + 3) == keyboard && le16(frame + 7) == mouse);
          hidCredits += le16(frame + 5) + le16(frame + 9);
        }
      }
    });
  }
  CHECK(decoder.idle() && !decoder.stats().resyncs && keys == 100 && moves == 1900 && ads == 100);
  CHECK(hidCredits == 200 && audioCredits == 2 && voicePackets == 25);
  board.rtsStuck = true;
  CHECK(portSend(port, tx.data(), 10, 2, RxService::flush, &service) == kBtTx);
  CHECK(port.txTimeouts == 1 && !board.mActive && wireTx == tx);
  safeOff(bt, hw, options);
}

void testRawRxOverrun()
{
  Board board;
  Hw hw = hwFor(board);
  Bringup bt;
  Options options;
  options.level = 4;
  std::array<uint8_t, kNvmMaxBytes> nvm{};
  std::array<uint8_t, Board::kRxBytes> staging{};
  Port &port = bt.port;
  const auto start = [&] {
    CHECK(bringUp(bt, hw, options, fwFor(board), nvm.data(), nvm.size()) == kBtOk);
    CHECK(!port.rxOverrun && !port.rawHave && !(board.sIrq & kSRxFifoWriteError));
    port.raw = staging.data();
    port.rawCap = staging.size();
  };

  start();
  board.sIrq |= kSRxFifoWriteError;
  CHECK(board.rxFifo.empty() && !portPoll(port) && port.rxOverrun);
  safeOff(bt, hw, options);

  start();
  port.rawHave = port.rawCap;
  board.rxFifo = {kH4Event, kEvVendor, 0};
  CHECK(!portPoll(port) && !port.rxOverrun && port.backpressurePolls == 1);
  board.sIrq |= kSRxFifoWriteError;
  CHECK(!portPoll(port) && port.rxOverrun && board.rxFifo.size() == 3);
  CHECK(!port.rawHave && port.backpressurePolls == 1);
  safeOff(bt, hw, options);
  CHECK(board.rxFifo.empty() && !board.powered && !board.sActive);

  start();
  // Latch loss after the first word read, while TX waits on CTS. Data in the
  // snapshot must never reach the receive callback, even if TX can cancel.
  const auto read = hw.read;
  hw.read = [](void *context, unsigned win, uint32_t off) {
    auto &b = *static_cast<Board *>(context);
    const uint32_t value = b.read(win, off);
    if (win == kWinSe && off == kRxFifo) b.sIrq |= kSRxFifoWriteError;
    return value;
  };
  board.rxFifo = {kH4Event, kEvVendor, 0};
  board.rtsStuck = true;
  const Bytes command = {kH4Command, 3, 0x0c, 0};
  unsigned delivered = 0;
  const auto receive = [](void *context) { ++*static_cast<unsigned *>(context); };
  CHECK(portSend(port, command.data(), command.size(), 1000, receive, &delivered) == kBtRxOverrun);
  CHECK(!port.rawHave && port.rxOverrun && !board.mActive && !port.txTimeouts && !delivered);
  board.sIrq = 0;
  CHECK(!portPoll(port) && port.rxOverrun);
  hw.read = read;
  board.rtsStuck = false;
  safeOff(bt, hw, options);

  start();
  board.rxFifo = {kH4Event, kEvVendor, 0};
  CHECK(portPoll(port) == 3 && port.rawHave == 3 && staging[0] == kH4Event && !port.rxOverrun);
  hw.read = [](void *context, unsigned win, uint32_t off) {
    auto &b = *static_cast<Board *>(context);
    const uint32_t value = b.read(win, off);
    if (win == kWinSe && off == kMIrqStatus && (value & kMCmdDone)) b.sIrq |= kSRxFifoWriteError;
    return value;
  };
  CHECK(portSend(port, command.data(), command.size(), 1000, receive, &delivered) == kBtRxOverrun);
  CHECK(!port.rawHave && port.rxOverrun && !board.mActive && !delivered);
  safeOff(bt, hw, options);
}

void testGeniCancelAndAbort()
{
  Board board;
  Hw hw = hwFor(board);
  Bringup bt;
  Options options;
  options.level = 4;
  std::array<uint8_t, kNvmMaxBytes> nvm{};
  CHECK(bringUp(bt, hw, options, fwFor(board), nvm.data(), nvm.size()) == kBtOk);
  hw.write = [](void *context, unsigned win, uint32_t off, uint32_t value, const char *why) {
    auto &b = *static_cast<Board *>(context);
    if (win == kWinSe && value == kCmdCancel && (off == kMCmdCtrl || off == kSCmdCtrl)) {
      // A cancel acknowledgement can arrive while the sequencer is still active.
      (off == kMCmdCtrl ? b.mIrq : b.sIrq) |= kIrqCmdCancel;
      return;
    }
    b.write(win, off, value, why);
    if (win == kWinSe && off == kSCmdCtrl && value == kCmdAbort) b.rxFifo.push_back(0xfa);
  };
  board.rtsStuck = true;
  const Bytes command = {kH4Command, 3, 0x0c, 0};
  const unsigned aborts = bt.port.aborts;
  CHECK(portSend(bt.port, command.data(), command.size(), 2) == kBtTx);
  CHECK(!board.mActive && board.txFifo.empty() && bt.port.aborts == aborts + 1);
  safeOff(bt, hw, options);
  CHECK(!board.sActive && board.rxFifo.empty() && bt.port.aborts == aborts + 2 && !bt.port.evCount);
}

Bytes complete(uint16_t opcode)
{
  return {kH4Event, kEvCommandComplete, 4, 1, uint8_t(opcode), uint8_t(opcode >> 8), 0};
}

uint64_t drainLink(HciLinkModel &link, bool timeout)
{
  CHECK(link.beginWake(link.snapshot().epoch));
  const uint64_t epoch = link.snapshot().epoch;
  CHECK(link.receive(epoch, complete(kReset)));
  Bytes mask = {kH4Command, 0x01, 0x20, 8, 1, 0, 0, 0, 0, 0, 0, 0};
  CHECK(link.transmit(epoch, mask) && link.receive(epoch, complete(kSetLeEventMask)));
  CHECK(link.snapshot().power == Power::ready && link.snapshot().commandCredit);
  CHECK(link.snapshot().aclCredits() == HciLinkModel::kAclCapacity);

  // Connect to an explicit synthetic peer, then fill the ACL window on that handle.
  constexpr std::array<uint8_t, 7> peer = {1, 1, 2, 3, 4, 5, 0xc6};
  Bytes create = {kH4Command, 0x0d, 0x20, 25, 0x10, 0, 0x10, 0, 0};
  create.insert(create.end(), peer.begin(), peer.end());
  create.insert(create.end(), {0, 6, 0, 12, 0, 0, 0, 20, 0, 0, 0, 0, 0});
  const Bytes status = {kH4Event, kEvCommandStatus, 4, 0, 1, 0x0d, 0x20};
  Bytes connected = {kH4Event, 0x3e, 19, 1, 0, 0x2a, 0, 0};
  connected.insert(connected.end(), peer.begin(), peer.end());
  connected.insert(connected.end(), {12, 0, 0, 0, 20, 0, 0});
  CHECK(link.transmit(epoch, create) && !link.snapshot().commandCredit);
  CHECK(link.receive(epoch, status) && link.receive(epoch, connected));
  Bytes acl = {kH4Acl, 0x2a, 0, 4, 0, 0, 0, 4, 0};
  for (unsigned i = 0; i < HciLinkModel::kAclCapacity; ++i) CHECK(link.transmit(epoch, acl));
  CHECK(!link.snapshot().aclCredits() && !link.transmit(epoch, acl));

  CHECK(link.beginSuspend(epoch) && !link.resetAfterDrain(epoch));
  if (timeout) {
    link.advance(epoch, HciLinkModel::kDrainMs);
  } else {
    const Bytes completed = {kH4Event, 0x13, 5, 1, 0x2a, 0, HciLinkModel::kAclCapacity, 0};
    CHECK(link.receive(epoch, completed));
    CHECK(link.snapshot().commandCredit && link.snapshot().aclCredits() == HciLinkModel::kAclCapacity);
    CHECK(link.resetAfterDrain(epoch) && link.receive(epoch, complete(kReset)));
  }
  const auto down = link.snapshot();
  CHECK(down.power == Power::powerDownReady && down.forcedPowerCycle == timeout);
  CHECK(!down.pending && !down.commandCredit && down.aclCredits() == HciLinkModel::kAclCapacity);
  return epoch;
}

void testConnectedSleepAndCoexistence()
{
  Board board;
  constexpr uint32_t peerVote = kVoteCore | (1u << 17);
  board.gcc[kGccQup2Vote] = peerVote;
  const Hw hw = hwFor(board);
  const FwIo fw = fwFor(board);
  Options options;
  options.level = 4;
  Bringup bt;
  HciLinkModel link;
  BtTtySession tty{};
  tty.boot = -1;
  std::array<uint8_t, kNvmMaxBytes> scratch{};
  const auto bringOnline = [&] {
    CHECK(bringUp(bt, hw, options, fw, scratch.data(), scratch.size()) == kBtOk);
    CHECK(bt_tty_session_result(&tty, 0));
  };
  const auto open = [&] {
    CHECK(!tty.open);
    tty.open = true;
    CHECK(!bt_tty_session_attach(&tty, 0));
    return tty.generation;
  };

  CHECK(piano_wcn_rails_get(&board.wifi, PIANO_WCN_WLAN) == PianoWcnOk);
  bringOnline();
  const uint64_t oldFile = open();
  const uint64_t oldLink = drainLink(link, true);
  CHECK(piano_wcn_rails_put(&board.wifi, PIANO_WCN_WLAN | PIANO_WCN_RELEASE) == PIANO_WCN_BT);
  CHECK(piano_wcn_rails_get(&board.wifi, PIANO_WCN_WLAN) == PianoWcnOk && board.rails.txs == 6);

  // A full staging buffer and the tail of an old ACL in GENI coexist when
  // sleep invalidates the file. Clearing tty rings alone cannot drain GENI.
  Port &port = bt.port;
  std::array<uint8_t, Board::kRxBytes> stale{};
  port.raw = stale.data();
  port.rawCap = port.rawHave = stale.size();
  board.rxFifo.insert(board.rxFifo.end(), {0x3e, 0, 0x07});
  CHECK(!portPoll(port) && board.rxFifo.size() == 3);
  CHECK(bt_tty_session_off(&tty, ENETDOWN, kBtTtySuspended));
  CHECK(bt_tty_session_read_status(&tty, oldFile, false) == EAGAIN);   // The reader parks; the file is held, not retired.
  CHECK(bt_tty_session_status(&tty, oldFile) == EAGAIN);               // A held write blocks here (it used to fail with EIO).
  board.gccVoteBusy = true;
  safeOff(bt, hw, options);
  CHECK(link.powerOff(oldLink));
  CHECK(!board.powered && board.rails.allOn() && board.rails.txs == 6 && !board.sActive && !board.mActive);
  CHECK(board.rxFifo.empty() && !port.rawHave && !port.evCount && port.dec.idle());
  CHECK(bt.uart.added == (kVoteBits & ~peerVote) && board.g(kGccQup2Vote) == (kVoteBits | peerVote));
  const uint64_t lowAt = board.us;

  // Wi-Fi holds its rail lock across a reset step as wake starts.
  CHECK(!piano_wcn_pmu_lock(&board.wifi, 1));
  board.railOps.sleep_ms = [](void *c, uint32_t ms) {
    auto &b = *static_cast<Board *>(c);
    b.us += uint64_t(ms) * 1000;
    CHECK(!piano_wcn_pmu_lock(&b.wifi, 0));
  };
  board.gccVoteBusy = false;
  CHECK(bt_tty_session_resume(&tty));
  CHECK(bt_tty_session_read_status(&tty, oldFile, false) == EAGAIN);   // Still held until the climb reports.
  bringOnline();
  CHECK(board.poweredAt >= lowAt + options.btEnLowMs * 1000 && !board.unclocked);
  CHECK(board.rails.txs == 6 && board.pmuOwner == 0 && !board.chip.junk);
  CHECK(!tty.held && tty.attached && tty.generation == oldFile);       // The wake climb succeeded under the SAME file.
  CHECK(bt_tty_session_read_status(&tty, oldFile, false) == EAGAIN);   // No ESTALE: no reopen; data parks until it arrives.
  CHECK(!bt_tty_session_read_status(&tty, oldFile, true));             // The same reader gets the wake's first event.
  CHECK(!bt_tty_session_status(&tty, oldFile));                        // The held write proceeds on the same generation.
  // When the daemon does close its (still live) file, the worker resets the H4 controller before the next open.
  bt_tty_session_close(&tty);
  CHECK(bt_tty_session_take_recovery(&tty));   // Taken by the worker before its reset climb.
  CHECK(bt_tty_session_result(&tty, 0));       // The reset climb's result admits the next open.
  const uint64_t newFile = open();
  CHECK(bt_tty_session_read_status(&tty, oldFile, true) == EIO && !bt_tty_session_read_status(&tty, newFile, true));
  const uint64_t newLink = drainLink(link, false);
  CHECK(newLink != oldLink && !link.receive(oldLink, complete(kReset)));

  bt_tty_session_close(&tty);
  CHECK(!bt_tty_session_result(&tty, 0));   // Late BlueTool acknowledgement cannot admit a new open.
  tty.open = true;
  CHECK(bt_tty_session_attach(&tty, 0) == EAGAIN && bt_tty_session_take_recovery(&tty));
  CHECK(!bt_tty_session_take_recovery(&tty));
  safeOff(bt, hw, options);
  CHECK(link.powerOff(newLink) && board.g(kGccQup2Vote) == peerVote && board.rails.txs == 6);
  CHECK(piano_wcn_rails_put(&board.wifi, PIANO_WCN_WLAN | PIANO_WCN_RELEASE) == 0);
  CHECK(!board.rails.allOn() && board.rails.txs == 12);
}

void testWakeReadHandoff()
{
  for (const int wakeResult : {0, EIO}) {
    BtTtySession tty{};
    tty.open = true;
    const uint64_t oldFile = tty.generation;
    CHECK(!bt_tty_session_attach(&tty, 0));
    CHECK(bt_tty_session_read_ready(&tty, true) && !bt_tty_session_read_ready(&tty, false));
    // Another reader or an input flush can consume the data before read.
    CHECK(bt_tty_session_read_status(&tty, oldFile, false) == EAGAIN);
    CHECK(!bt_tty_session_read_status(&tty, oldFile, true));

    // A second sleep can arrive while the first wake is loading firmware.
    CHECK(bt_tty_session_off(&tty, ENETDOWN, kBtTtySuspended));
    CHECK(bt_tty_session_resume(&tty));
    CHECK(bt_tty_session_off(&tty, ENETDOWN, kBtTtySuspended));
    CHECK(!bt_tty_session_result(&tty, 0) && !bt_tty_session_result(&tty, EIO));
    CHECK(!bt_tty_session_fault(&tty, EIO, 0));
    CHECK(tty.boot == ENETDOWN && bt_tty_session_read_status(&tty, oldFile, false) == EAGAIN);
    CHECK(!bt_tty_session_read_ready(&tty, true) && !bt_tty_session_read_ready(&tty, false));
    CHECK(bt_tty_session_status(&tty, oldFile) == EAGAIN);   // A held write blocks (EAGAIN); it does not fail (that was the EIO bug).
    CHECK(tty.held && tty.attached && tty.generation == oldFile && tty.wake == kBtTtyWakeNone);
    CHECK(bt_tty_session_resume(&tty) && tty.boot == -1 && tty.held);
    CHECK(bt_tty_session_result(&tty, wakeResult));
    if (wakeResult == 0) {
      // The climb succeeded: the SAME open file continues (no retire, no ESTALE, no reopen).
      CHECK(!tty.held && tty.attached && tty.generation == oldFile && tty.wake == kBtTtyWakeNone);
      CHECK(bt_tty_session_read_status(&tty, oldFile, false) == EAGAIN);   // Parks for data, it does not fail.
      CHECK(!bt_tty_session_read_ready(&tty, false) && bt_tty_session_read_ready(&tty, true));
      CHECK(!bt_tty_session_status(&tty, oldFile));                        // The held write proceeds.
      CHECK(!bt_tty_session_take_recovery(&tty));
      // Repeated sleep with the same file must park it again and release it again.
      CHECK(bt_tty_session_off(&tty, ENETDOWN, kBtTtySuspended));
      CHECK(bt_tty_session_read_status(&tty, oldFile, false) == EAGAIN && tty.held);
      CHECK(bt_tty_session_resume(&tty));
      CHECK(bt_tty_session_result(&tty, 0));
      CHECK(!tty.held && !bt_tty_session_status(&tty, oldFile));
    } else {
      // A failed climb retires the held file exactly as the old sleep retire did.
      CHECK(!tty.held && !tty.attached && tty.wake == kBtTtyWakeFinished && tty.boot == EIO);
      CHECK(bt_tty_session_read_status(&tty, oldFile, false) == ESTALE);
      CHECK(bt_tty_session_read_ready(&tty, false));
      CHECK(bt_tty_session_status(&tty, oldFile) == EIO);
      // Repeated sleep with the same unreopened file must park that reader again.
      CHECK(bt_tty_session_off(&tty, ENETDOWN, kBtTtySuspended));
      CHECK(bt_tty_session_read_status(&tty, oldFile, false) == EAGAIN);
      CHECK(bt_tty_session_resume(&tty));
      CHECK(bt_tty_session_result(&tty, EIO));
      CHECK(bt_tty_session_read_status(&tty, oldFile, false) == ESTALE);
    }

    bt_tty_session_close(&tty);
    CHECK(bt_tty_session_read_status(&tty, oldFile, false) == ENXIO);
    tty.open = true;
    if (wakeResult == 0) {
      CHECK(bt_tty_session_take_recovery(&tty));   // The close of a LIVE file arms the worker's H4 reset.
      CHECK(bt_tty_session_result(&tty, 0));       // The reset climb's result admits the new open.
      CHECK(!bt_tty_session_attach(&tty, 0));
    } else {
      CHECK(!bt_tty_session_take_recovery(&tty));  // The retired file was already dead; no reset is needed.
      CHECK(bt_tty_session_attach(&tty, 0) == wakeResult);   // The restart path: the new open fails with the climb's error.
      CHECK(bt_tty_session_result(&tty, 0) && !bt_tty_session_attach(&tty, 0));
    }
    CHECK(!bt_tty_session_read_status(&tty, tty.generation, true));
    CHECK(bt_tty_session_read_status(&tty, oldFile, true) == EIO);
  }

  BtTtySession tty{};
  tty.open = true;
  CHECK(!bt_tty_session_attach(&tty, 0));
  CHECK(bt_tty_session_off(&tty, ENETDOWN, kBtTtySuspended));
  bt_tty_session_close(&tty);  // A daemon that closes during its own held sleep still held a live session: the worker resets.
  CHECK(bt_tty_session_take_recovery(&tty));   // Taken by the worker before its reset climb.
  CHECK(bt_tty_session_resume(&tty));
  CHECK(bt_tty_session_result(&tty, 0));       // The reset climb's result.
  CHECK(bt_tty_session_read_status(&tty, tty.generation, false) == ENXIO);

  tty.open = true;
  CHECK(!bt_tty_session_attach(&tty, 0));
  CHECK(bt_tty_session_off(&tty, ENETDOWN, kBtTtySuspended));
  CHECK(bt_tty_session_off(&tty, ENETDOWN, kBtTtyShuttingDown));  // Shutdown during sleep retires the held file as before.
  CHECK(!bt_tty_session_off(&tty, ENETDOWN, kBtTtySuspended));
  CHECK(!bt_tty_session_resume(&tty) && !bt_tty_session_result(&tty, 0));
  CHECK(bt_tty_session_read_status(&tty, tty.generation, false) == EIO);
  CHECK(bt_tty_session_attach(&tty, 0) == ENETDOWN);
}

void testSleepHoldsFile()
{
  // WAKE-EIO2 ONE change (c): a plain system sleep does NOT retire the open file — the wake climb brings the controller back
  // underneath the SAME file, so bluetoothd's first write after kIOMessageSystemWillPowerOn succeeds instead of ending EIO.
  BtTtySession tty{};
  tty.open = true;
  const uint64_t file = tty.generation;
  CHECK(!bt_tty_session_attach(&tty, 0));
  CHECK(!bt_tty_session_status(&tty, file) && tty.attached);
  // Sleep entry: the file is kept (attached, same generation, no wake churn), I/O reports EAGAIN while held.
  CHECK(bt_tty_session_off(&tty, ENETDOWN, kBtTtySuspended));
  CHECK(tty.held && tty.attached && tty.generation == file && !tty.recover);
  CHECK(tty.boot == ENETDOWN && tty.power == kBtTtySuspended && tty.wake == kBtTtyWakeNone);
  CHECK(bt_tty_session_status(&tty, file) == EAGAIN);                 // a write blocks here; it does not fail
  CHECK(bt_tty_session_read_status(&tty, file, false) == EAGAIN);     // the reader parks across the sleep
  CHECK(bt_tty_session_read_status(&tty, file, true) == EAGAIN);      // ... even with data offered (the FIFOs were cleared)
  CHECK(!bt_tty_session_read_ready(&tty, true) && !bt_tty_session_read_ready(&tty, false));
  // A write issued before the sleep completes holds through it; the wake re-arms the climb (boot pending, still held).
  CHECK(bt_tty_session_resume(&tty));
  CHECK(tty.held && tty.boot == -1 && tty.power == kBtTtyRunning);
  CHECK(bt_tty_session_status(&tty, file) == EAGAIN);
  // power_result(true, 0): released on the SAME generation; the write proceeds, the parked read resumes.
  CHECK(bt_tty_session_result(&tty, 0));
  CHECK(!tty.held && tty.attached && tty.generation == file && tty.wake == kBtTtyWakeNone);
  CHECK(!bt_tty_session_status(&tty, file));
  CHECK(!bt_tty_session_read_status(&tty, file, true));

  // Climb failure: retire exactly as today (EIO; the daemon's restart path stays the fallback).
  CHECK(bt_tty_session_off(&tty, ENETDOWN, kBtTtySuspended) && tty.held);
  CHECK(bt_tty_session_resume(&tty));
  CHECK(bt_tty_session_result(&tty, EIO));
  CHECK(!tty.held && !tty.attached && tty.wake == kBtTtyWakeFinished && tty.boot == EIO);
  CHECK(bt_tty_session_status(&tty, file) == EIO);
  CHECK(bt_tty_session_read_status(&tty, file, true) == ESTALE);

  // Deadline: 30 s past the wake with no result retires too; a late result lands as today's wake retire.
  BtTtySession slow{};
  slow.open = true;
  const uint64_t slowFile = slow.generation;
  CHECK(!bt_tty_session_attach(&slow, 0));
  CHECK(bt_tty_session_off(&slow, ENETDOWN, kBtTtySuspended) && slow.held);
  CHECK(bt_tty_session_resume(&slow));
  CHECK(bt_tty_session_hold_expire(&slow, EIO));
  CHECK(!slow.held && !slow.attached && slow.wake == kBtTtyWakePending && slow.boot == EIO);
  CHECK(!bt_tty_session_hold_expire(&slow, EIO));                      // only once
  CHECK(bt_tty_session_status(&slow, slowFile) == EIO);                // the held write ends EIO
  CHECK(bt_tty_session_read_status(&slow, slowFile, false) == EAGAIN); // the reader stays parked until the result
  CHECK(bt_tty_session_result(&slow, 0));                              // the late climb result finishes the retire
  CHECK(slow.wake == kBtTtyWakeFinished);
  CHECK(bt_tty_session_read_status(&slow, slowFile, true) == ESTALE);

  // A runtime fault while held retires at once — real faults never hold (the fault relaunch path is unchanged).
  BtTtySession flaky{};
  flaky.open = true;
  CHECK(!bt_tty_session_attach(&flaky, 0));
  const uint64_t flakyFile = flaky.generation;
  CHECK(bt_tty_session_off(&flaky, ENETDOWN, kBtTtySuspended) && flaky.held);
  CHECK(bt_tty_session_resume(&flaky));
  CHECK(bt_tty_session_fault(&flaky, EIO, 1));
  CHECK(!flaky.held && !flaky.attached && flaky.wake == kBtTtyWakePending && flaky.boot == EIO);
  CHECK(bt_tty_session_status(&flaky, flakyFile) == EIO);              // EIO at once, no hold
  CHECK(bt_tty_session_fault_finished(&flaky) && flaky.fault_relaunched);
  CHECK(bt_tty_session_read_status(&flaky, flakyFile, true) == ESTALE);

  // A shutdown while held retires at once as before (no reopen, the daemon dies with the system).
  BtTtySession off{};
  off.open = true;
  CHECK(!bt_tty_session_attach(&off, 0));
  const uint64_t offFile = off.generation;
  CHECK(bt_tty_session_off(&off, ENETDOWN, kBtTtySuspended) && off.held);
  CHECK(bt_tty_session_off(&off, ENETDOWN, kBtTtyShuttingDown));
  CHECK(!off.held && !off.attached && off.wake == kBtTtyWakeNone && off.power == kBtTtyShuttingDown);
  CHECK(bt_tty_session_status(&off, offFile) == EIO);
  CHECK(bt_tty_session_read_status(&off, offFile, true) == EIO);
}

void testRuntimeFaultReadHandoff()
{
  for (bool sleep_before_reopen : {false, true}) {
    BtTtySession tty{};
    tty.open = true;
    CHECK(!bt_tty_session_attach(&tty, 0));
    const uint64_t oldFile = tty.generation;
    CHECK(!bt_tty_session_read_ready(&tty, false));
    CHECK(bt_tty_session_fault(&tty, EIO, 0));
    CHECK(tty.boot == EIO && !bt_tty_session_read_ready(&tty, false));
    CHECK(bt_tty_session_read_status(&tty, oldFile, true) == EAGAIN);
    CHECK(bt_tty_session_status(&tty, oldFile) == EIO);
    if (sleep_before_reopen) {
      CHECK(bt_tty_session_off(&tty, ENETDOWN, kBtTtySuspended));
      CHECK(!bt_tty_session_fault_finished(&tty) && !tty.fault_relaunched);
      CHECK(!bt_tty_session_fault(&tty, EIO, 0));
      CHECK(tty.boot == ENETDOWN && bt_tty_session_read_status(&tty, oldFile, true) == EAGAIN);
      CHECK(bt_tty_session_resume(&tty) && bt_tty_session_result(&tty, 0));
    } else {
      CHECK(bt_tty_session_fault_finished(&tty) && tty.fault_relaunched);
    }
    CHECK(bt_tty_session_read_ready(&tty, false) && bt_tty_session_read_status(&tty, oldFile, false) == ESTALE);
    bt_tty_session_close(&tty);
    CHECK(!bt_tty_session_take_recovery(&tty));
    tty.open = true;
    CHECK(bt_tty_session_attach(&tty, 0) == (sleep_before_reopen ? 0 : EIO));
    CHECK(bt_tty_session_result(&tty, 0) && !bt_tty_session_attach(&tty, 0));
    CHECK(bt_tty_session_status(&tty, oldFile) == EIO);
    CHECK(bt_tty_session_read_status(&tty, oldFile, true) == EIO);
    CHECK(!bt_tty_session_read_status(&tty, tty.generation, true));
  }

  BtTtySession tty{};
  tty.open = true;
  CHECK(!bt_tty_session_attach(&tty, 0));
  bt_tty_session_close(&tty);   // Native close won before the fault was reported.
  tty.open = true;              // Open is waiting for setup, with no H4 reader yet.
  CHECK(bt_tty_session_attach(&tty, 0) == EAGAIN);
  CHECK(bt_tty_session_fault(&tty, EIO, 0));
  CHECK(bt_tty_session_read_status(&tty, tty.generation, false) == EIO);
  CHECK(!bt_tty_session_take_recovery(&tty));
  CHECK(bt_tty_session_result(&tty, EIO) && bt_tty_session_attach(&tty, 0) == EIO);
  CHECK(bt_tty_session_result(&tty, 0) && !bt_tty_session_attach(&tty, 0));
}

void testRuntimeFaultRecovery()
{
  for (const int fault : {kBtTx, kBtRxOverrun}) {
    Board board;
    const Hw hw = hwFor(board);
    const FwIo fw = fwFor(board);
    Options options;
    options.level = 4;
    Bringup bt;
    BtTtySession tty{};
    std::array<uint8_t, kNvmMaxBytes> nvm{};
    std::array<uint8_t, Board::kRxBytes> staging{};
    const Bytes command = {kH4Command, 3, 0x0c, 0};
    const Bytes event = complete(kOpReset);
    const auto open = [&](uint64_t now) {
      CHECK(bringUp(bt, hw, options, fw, nvm.data(), nvm.size()) == kBtOk);
      bt.port.raw = staging.data();
      bt.port.rawCap = staging.size();
      CHECK(!bt.port.rawHave && !bt.port.rxOverrun && board.rxFifo.empty());
      tty.open = true;
      CHECK(bt_tty_session_result(&tty, 0) && !bt_tty_session_attach(&tty, now));
      return tty.generation;
    };
    const auto fail = [&](uint64_t file, uint64_t now, int readError) {
      board.rtsStuck = true;
      if (fault == kBtRxOverrun) board.sIrq |= kSRxFifoWriteError;
      CHECK(portSend(bt.port, command.data(), command.size(), 2) == fault);
      CHECK(bt_tty_session_fault(&tty, EIO, now));
      CHECK(bt_tty_session_read_status(&tty, file, true) == (readError == ESTALE ? EAGAIN : readError));
      CHECK(bt_tty_session_status(&tty, file) == EIO);
      safeOff(bt, hw, options);
      CHECK(bt_tty_session_fault_finished(&tty) == (readError == ESTALE));
      CHECK(bt_tty_session_read_status(&tty, file, true) == readError);
      CHECK(!board.powered && !board.sActive && !board.mActive && !bt.port.rawHave);
      board.rtsStuck = false;
      bt_tty_session_close(&tty);
      CHECK(!bt_tty_session_take_recovery(&tty));
    };

    const uint64_t old = open(0);
    fail(old, 1, ESTALE);
    const uint64_t retry = open(100);
    CHECK(board.poweredAt >= bt.btEnLowSince + options.btEnLowMs * 1000);
    CHECK(bt_tty_session_read_status(&tty, old, true) == EIO);
    CHECK(portSend(bt.port, command.data(), command.size(), 2) == kBtOk);
    CHECK(portPoll(bt.port) == event.size() && std::equal(event.begin(), event.end(), staging.begin()));
    fail(retry, 30099, EIO);
    const uint64_t manual = open(31000);
    fail(manual, 61000, ESTALE);
    CHECK(board.bt.puts == 3 && !board.bt.put_unbalanced);
  }
}

void testFaultSleepRailHandoff()
{
  enum class SleepAt { beforeFault, whileParking, afterRuntimePut };
  for (auto sleepAt : {SleepAt::beforeFault, SleepAt::whileParking, SleepAt::afterRuntimePut}) {
    for (bool wifiSleeping : {false, true}) {
      Board board;
      Hw hw = hwFor(board);
      Options options;
      options.level = 4;
      options.sampleBtEn = true;
      hw.railsPut = [](void *context, bool release, bool systemSleep) {
        auto &b = *static_cast<Board *>(context);
        if (systemSleep) ++b.sleepRailPuts;
        return piano_wcn_rails_put_checked(&b.bt, wcnBtSampledPutFlags(release, true, true), [](void *c) -> int {
          auto &b = *static_cast<Board *>(c);
          CHECK(!b.powered && !(piano_wcn_rails_owners(&b.bt) & PIANO_WCN_WLAN));
          return (b.bten[kPgMode] & 3u) == kPgModeInputOutput;
        });
      };
      Bringup bt;
      BtTtySession tty{};
      tty.open = true;
      std::array<uint8_t, kNvmMaxBytes> nvm{};
      CHECK(piano_wcn_rails_get(&board.wifi, PIANO_WCN_WLAN) == PianoWcnOk);
      CHECK(bringUp(bt, hw, options, fwFor(board), nvm.data(), nvm.size()) == kBtOk);
      CHECK(!bt_tty_session_attach(&tty, 0));
      if (wifiSleeping) {
        CHECK(piano_wcn_rails_put(&board.wifi, PIANO_WCN_WLAN | PIANO_WCN_RELEASE | PIANO_WCN_DEFER_WLAN_RELEASE) == PIANO_WCN_BT);
        CHECK(board.railState & PIANO_WCN_WLAN_PARKED);
      }
      const auto sleep = [&] {
        board.sleepPending = true;
        CHECK(bt_tty_session_off(&tty, ENETDOWN, kBtTtySuspended));
      };
      if (sleepAt == SleepAt::beforeFault) sleep();
      if (sleepAt == SleepAt::whileParking) board.sleepOnBtPadRead = true;
      if (bt_tty_session_fault(&tty, EIO, 1)) {
        safeOff(bt, hw, options);
        if (!cancelled(hw)) CHECK(bt_tty_session_fault_finished(&tty));
      }
      const bool runtimePut = sleepAt == SleepAt::afterRuntimePut;
      CHECK(board.bt.puts == unsigned(runtimePut));
      if (sleepAt != SleepAt::beforeFault) sleep();
      CHECK(bt_tty_session_read_status(&tty, tty.generation, true) == EAGAIN);
      const auto cancels = bt.port.cancels;
      const auto pmicWrites = board.pmicWrites.size();
      safeOff(bt, hw, options, PowerOff::sleep);
      CHECK(board.bt.puts == 1 && board.sleepRailPuts == unsigned(!runtimePut) && !board.bt.put_unbalanced);
      CHECK(board.rails.allOn() == !wifiSleeping && board.rails.txs == (wifiSleeping ? 12u : 6u));
      CHECK(!board.powered && !bt.power.railsHeld && !board.sActive && !board.mActive);
      if (sleepAt != SleepAt::beforeFault) CHECK(bt.port.cancels == cancels && board.pmicWrites.size() == pmicWrites);
      CHECK((board.railState & (PIANO_WCN_CLIENTS | PIANO_WCN_WLAN_PARKED)) == (wifiSleeping ? 0u : unsigned(PIANO_WCN_WLAN)));
    }
  }
}

void testDownloadsAndPowerCycles()
{
  static_assert(kSegmentMax == 243);
  const std::vector<unsigned> cases[] = {{242}, {243}, {243, 1}, {243, 243}, {243, 243, 1}};
  Board board;
  const Hw hw = hwFor(board);
  const FwIo fw = fwFor(board);
  const auto initialRails = board.rails.enabled;
  Options options;
  options.level = 5;
  Bringup bt;
  HciLinkModel link;
  std::array<uint8_t, kNvmMaxBytes> scratch{};
  const auto checkOff = [&] {
    CHECK(board.rails.enabled == initialRails && !board.railState && !board.pmuOwner);
    CHECK(!board.powered && !(board.bten[kPgOutSrc] & kPgOutLevel));
    CHECK(!bt.up && !bt.power.railsHeld && !bt.uart.engineUp && !board.sActive && !board.mActive);
    CHECK(!board.g(kGccQup2Vote) && !board.unclocked);
    const auto off = link.snapshot();
    CHECK(off.power == Power::off && !off.commandCredit && off.aclCredits() == HciLinkModel::kAclCapacity);
  };

  for (const auto &lengths : cases) {
    size_t bytes = 0;
    for (unsigned length : lengths) bytes += length;
    Bytes patch(bytes);
    for (size_t i = 0; i < bytes; ++i) patch[i] = uint8_t(i * 7 + 3);
    constexpr std::array<uint8_t, 7> elf = {0x7f, 'E', 'L', 'F', 1, 1, 1};
    std::copy(elf.begin(), elf.end(), patch.begin());
    Bytes tags = tag(kTagHci, 3);
    tags.at(12) = 0xda;   // IBS set in the image.
    const Bytes padding = tag(1, bytes - 8 - tags.size() - 12);
    tags.insert(tags.end(), padding.begin(), padding.end());
    const Bytes nvm = tagList(tags, true);
    Bytes patchedNvm = nvm;
    patchedNvm.at(8 + 12) = 0x5a;
    patchedNvm.at(8 + 13) = 0x11;
    board.chip.files["gngbtfw20.mbn"] = patch;
    board.chip.files["gngbtnv20.b2e"] = nvm;
    board.chip.expect[Sim::kPatch] = uint32_t(bytes);
    board.chip.expect[Sim::kNvm] = uint32_t(bytes);

    CHECK(bringUp(bt, hw, options, fw, scratch.data(), bytes) == kBtOk);
    CHECK(bt.up && bt.power.railsHeld && board.powered && board.rails.allOn());
    CHECK(bt.setup.rampatchPlan.kind == FwKind::elf && bt.setup.nvmPlan.kind == FwKind::tlvNvm);
    CHECK(board.chip.segmentLengths[Sim::kPatch] == lengths && board.chip.segmentLengths[Sim::kNvm] == lengths);
    CHECK(board.chip.received[Sim::kPatch] == patch && board.chip.received[Sim::kNvm] == patchedNvm);
    CHECK(bt.setup.acks == 1 + lengths.size());   // Final ELF segment, then every NVM segment.

    const uint64_t epoch = drainLink(link, bytes % 2 != 0);
    safeOff(bt, hw, options);
    CHECK(link.powerOff(epoch));
    checkOff();

    // qcaSetup rejects the file after the ELF transfer. bringUp must unwind before returning.
    board.chip.files["gngbtnv20.b2e"] = tagList(Bytes{0}, true);
    const unsigned transactions = board.rails.txs;
    CHECK(bringUp(bt, hw, options, fw, scratch.data(), scratch.size()) == kBtSetup);
    CHECK(bt.setup.step == -kStepNvm && bt.setup.error == kSetupBadFile);
    CHECK(bt.setup.nvmInfo.why && std::string_view(bt.setup.nvmInfo.why) == "truncated tag header");
    CHECK(board.rails.txs > transactions);
    checkOff();
  }
}
}  // namespace

int main()
{
  testNvmBounds();
  testNvmPatching();
  testDownloadPlans();
  testUartRing();
  testFullDuplexHid();
  testRawRxOverrun();
  testGeniCancelAndAbort();
  testConnectedSleepAndCoexistence();
  testWakeReadHandoff();
  testSleepHoldsFile();
  testRuntimeFaultReadHandoff();
  testRuntimeFaultRecovery();
  testFaultSleepRailHandoff();
  testDownloadsAndPowerCycles();
  std::puts("PASS 14 cases covering NVM bounds, ACL/SCO/HID and credits, CTS and RX fault recovery, shared-rail sleep handoff, and the sleep-held tty file");
}
