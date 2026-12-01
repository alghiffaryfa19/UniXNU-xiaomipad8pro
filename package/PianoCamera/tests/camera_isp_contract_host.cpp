// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all camera_isp_contract_host.cpp -o /tmp/camera_isp_contract_host && /tmp/camera_isp_contract_host
// Synthetic pixels only. Exercise the production ISP and CMIO output helpers;
// no camera, IOSurface service, calibration, encoder or framework is required.
#include "../CameraIsp.h"
#include "../PianoCameraABI.h"
#include "../../../tooling/camera/extension/CameraOutput.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {
// The test packs arbitrary RAW10 samples independently of pianoRaw10(). Leave
// row padding poisoned so including it in AWB statistics fails the assertions.
std::vector<uint8_t> rawFrame(uint32_t w, uint32_t h, uint32_t stride, uint32_t bayer,
                              const std::array<uint32_t, 3> &above, uint32_t black)
{
  std::vector<uint8_t> raw((h - 1) * stride + w / 4 * 5, 0xa5);
  for (uint32_t y = 0; y < h; ++y)
    for (uint32_t x = 0; x < w; x += 4) {
      uint8_t *group = raw.data() + y * stride + x / 4 * 5;
      group[4] = 0;
      for (unsigned k = 0; k < 4; ++k) {
        const auto v = black + above[pianoBayerChannel(bayer, y, x + k)];
        assert(v <= 1023);
        group[k] = uint8_t(v / 4);
        group[4] |= uint8_t((v % 4) << (k * 2));
      }
    }
  return raw;
}

void awbResetAndLimits()
{
  constexpr uint32_t w = 16, h = 8, stride = 32;
  std::array<float, w * h / 4 * 3> work;
  std::array<uint8_t, w * h / 4 * 3> rgb;
  PianoIspStats stats{};
  const std::array<std::array<uint32_t, 3>, 6> scenes{{
      {1, 100, 900}, {900, 100, 1}, {0, 100, 0}, {900, 0, 900}, {0, 0, 0}, {959, 959, 959}}};
  for (auto bayer : {kPianoCameraBGGR, kPianoCameraGRBG, kPianoCameraBGGR}) {
    for (const auto &scene : scenes) {
      const auto raw = rawFrame(w, h, stride, bayer, scene, 64);
      assert(!pianoIsp(raw.data(), raw.size(), w, h, stride, bayer, 64, 1,
                       work.data(), work.size(), rgb.data(), rgb.size(), &stats));
      for (unsigned ch = 0; ch < 3; ++ch) {
        assert(stats.mean[ch] == scene[ch]);
        assert(std::isfinite(stats.gain[ch]) && stats.gain[ch] >= .25f && stats.gain[ch] <= 4);
        const float wanted = ch == 1 || !scene[ch] ? 1.f :
                             std::clamp(float(scene[1]) / scene[ch], .25f, 4.f);
        assert(std::fabs(stats.gain[ch] - wanted) < .00001f);
      }
      assert(std::isfinite(stats.digital) && stats.digital >= 1 && stats.digital <= 16);
      if (scene == scenes[4]) {
        assert(stats.digital == 16);
        assert(std::all_of(rgb.begin(), rgb.end(), [](auto v) { return v == 0; }));
      }
      if (scene == scenes[5]) {
        assert(stats.digital == 1);
        assert(std::all_of(rgb.begin(), rgb.end(), [](auto v) { return v == 255; }));
      }
    }
    // Reuse the same work, output and stats following the extreme frames. A
    // neutral frame must be identical to conversion with fresh scratch/state.
    const auto raw = rawFrame(w, h, stride, bayer, {160, 160, 160}, 64);
    assert(!pianoIsp(raw.data(), raw.size(), w, h, stride, bayer, 64, 1,
                     work.data(), work.size(), rgb.data(), rgb.size(), &stats));
    std::array<float, work.size()> freshWork{};
    std::array<uint8_t, rgb.size()> freshRgb{};
    PianoIspStats fresh{};
    assert(!pianoIsp(raw.data(), raw.size(), w, h, stride, bayer, 64, 1,
                     freshWork.data(), freshWork.size(), freshRgb.data(), freshRgb.size(), &fresh));
    assert(rgb == freshRgb && work == freshWork);
    assert(stats.gain[0] == 1 && stats.gain[1] == 1 && stats.gain[2] == 1 && stats.digital == fresh.digital);
  }
}

void percentileBoundary()
{
  // Exactly 100 output pixels: one clipped pixel lies above nearest-rank p99;
  // two clipped pixels include one at rank 99 and suppress digital brightening.
  constexpr uint32_t w = 20, h = 20, stride = 32;
  for (unsigned highlights : {1u, 2u}) {
    auto raw = rawFrame(w, h, stride, kPianoCameraBGGR, {0, 0, 0}, 64);
    for (unsigned pixel = 0; pixel < highlights; ++pixel)
      for (unsigned dy = 0; dy < 2; ++dy)
        for (unsigned dx = 0; dx < 2; ++dx) {
          const unsigned x = pixel * 2 + dx;
          uint8_t *group = raw.data() + dy * stride + x / 4 * 5;
          group[x % 4] = 255;
          group[4] |= uint8_t(3u << (2 * (x % 4)));
        }
    std::array<float, 300> work{};
    std::array<uint8_t, 300> rgb{};
    PianoIspStats stats{};
    assert(!pianoIsp(raw.data(), raw.size(), w, h, stride, kPianoCameraBGGR, 64, 1,
                     work.data(), work.size(), rgb.data(), rgb.size(), &stats));
    assert(stats.digital == (highlights == 1 ? 16 : 1));
    assert(rgb[0] == 255 && rgb.back() == 0);
  }
}

void invalidRawIsAtomic()
{
  // Exact last packed byte is sufficient; trailing final-row padding isn't
  // accessed. One byte less must reject before changing any caller output.
  constexpr uint32_t w = 8, h = 5, stride = 16;
  auto raw = rawFrame(w, h, stride, kPianoCameraGRBG, {10, 20, 30}, 64);
  std::array<float, 24> work;
  std::array<uint8_t, 24> rgb;
  PianoIspStats stats{};
  for (unsigned invalid = 0; invalid < 9; ++invalid) {
    work.fill(-7);
    rgb.fill(0xa5);
    stats.digital = -7;
    assert(pianoIsp(invalid == 8 ? nullptr : raw.data(), raw.size() - (invalid == 0),
                     invalid == 1 ? w - 1 : w, invalid == 2 ? 0 : h, invalid == 3 ? 9 : stride,
                     invalid == 4 ? 4 : kPianoCameraGRBG, invalid == 5 ? 1023 : 64, 1,
                     work.data(), work.size() - (invalid == 6), rgb.data(), rgb.size() - (invalid == 7), &stats) == -1);
    assert(std::all_of(work.begin(), work.end(), [](float v) { return v == -7; }));
    assert(std::all_of(rgb.begin(), rgb.end(), [](auto v) { return v == 0xa5; }));
    assert(stats.digital == -7);
  }
  assert(!pianoIsp(raw.data(), raw.size(), w, h, stride, kPianoCameraGRBG, 64, 1,
                   work.data(), work.size(), rgb.data(), rgb.size(), &stats));
  assert(stats.width == 4 && stats.height == 2);  // Last incomplete Bayer row is cropped.

  // Reject an unrepresentable packed pitch and more pixels than the ISP's
  // histogram counters can hold, even if the caller claims enough input bytes.
  PianoIspLayout untouched{11, 13, 17};
  assert(pianoIspLayout(UINT32_MAX & ~3u, 2, UINT32_MAX, SIZE_MAX, 1, &untouched) == -1);
  assert(pianoIspLayout(65536, 262144, 81920, SIZE_MAX, 1, &untouched) == -1);
  assert(untouched.width == 11 && untouched.height == 13 && untouched.samples == 17);
}

void videoRangeContract()
{
  // Independent floating BT.709 equations detect accidental 420f/full-range or
  // BT.601 conversion. Include random 2x2 chroma blocks and every RGB cube vertex.
  constexpr unsigned stride = 12;
  std::array<uint8_t, stride * 2> bgra;
  uint32_t random = 0x31415926;
  for (unsigned trial = 0; trial < 520; ++trial) {
    bgra.fill(0xa5);
    double r = 0, g = 0, b = 0;
    std::array<uint8_t, 8> ys, uv;
    ys.fill(0xa5); uv.fill(0xa5);
    for (unsigned y = 0; y < 2; ++y)
      for (unsigned x = 0; x < 2; ++x) {
        auto *p = bgra.data() + y * stride + x * 4;
        for (unsigned ch = 0; ch < 3; ++ch) {
          random = random * 1664525u + 1013904223u;
          p[ch] = trial < 8 ? uint8_t((trial & (1u << ch)) ? 255 : 0) : uint8_t(random >> 24);
        }
        p[3] = 17;  // Alpha must not influence the color equations.
        b += p[0]; g += p[1]; r += p[2];
      }
    assert(pianoOutputBGRAto420v(bgra.data(), 2, 2, stride, ys.data() + 1, 3, uv.data() + 1, 3));
    for (unsigned y = 0; y < 2; ++y)
      for (unsigned x = 0; x < 2; ++x) {
        const auto *p = bgra.data() + y * stride + x * 4;
        const double luma = .2126 * p[2] + .7152 * p[1] + .0722 * p[0];
        const int code = ys[1 + y * 3 + x];
        assert(std::abs(code - std::lround(16 + 219 * luma / 255)) <= 1);
        assert(code >= 16 && code <= 235);
      }
    const double luma = .2126 * r + .7152 * g + .0722 * b;
    assert(std::abs(int(uv[1]) - std::lround(128 + 224 * (b - luma) / (4 * 255 * 1.8556))) <= 1);
    assert(std::abs(int(uv[2]) - std::lround(128 + 224 * (r - luma) / (4 * 255 * 1.5748))) <= 1);
    assert(uv[1] >= 16 && uv[1] <= 240 && uv[2] >= 16 && uv[2] <= 240);
    for (unsigned i : {0u, 3u, 6u, 7u}) assert(ys[i] == 0xa5);
    for (unsigned i : {0u, 3u, 4u, 5u, 6u, 7u}) assert(uv[i] == 0xa5);
    if (trial == 0 || trial == 7) {
      assert(ys[1] == (trial ? 235 : 16));
      assert(uv[1] == 128 && uv[2] == 128);
    }
  }
  // Odd native front height (459) cannot be sent directly as NV12. The daily
  // compatibility path fits BGRA into an even 640x480 image before conversion.
  uint8_t sentinel = 0xa5;
  assert(!pianoOutputBGRAto420v(&sentinel, 816, 459, 3264, &sentinel, 816, &sentinel, 816));
  assert(sentinel == 0xa5);
  assert(pianoOutputDurationValid(1, 1001, 30000));
  assert(!pianoOutputDurationValid(0, 1001, 30000));
  assert(!pianoOutputDurationValid(1, INT64_MAX, INT32_MAX));
  assert(!pianoOutputDurationValid(1, 1, INT32_MAX));
  assert(!pianoOutputSourceFresh(UINT64_MAX, UINT64_MAX - PIANO_OUTPUT_MAX_SOURCE_AGE_NS - 1));
  assert(pianoOutputSourceFresh(UINT64_MAX, UINT64_MAX - PIANO_OUTPUT_MAX_SOURCE_AGE_NS));
}
}  // namespace

int main()
{
  awbResetAndLimits();
  percentileBoundary();
  invalidRawIsAtomic();
  videoRangeContract();
  std::puts("camera_isp_contract_host: AWB reset/clamps/p99/short RAW/video-range contract PASS");
}
