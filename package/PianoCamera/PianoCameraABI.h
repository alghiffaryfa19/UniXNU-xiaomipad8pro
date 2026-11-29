// SPDX-License-Identifier: GPL-2.0-or-later
// PianoCamera's user client (level 5's kernel side, first version: one capture per call; docs/drivers/camera.md section 4.5). C,
// shared by the kext and its user-space clients (tooling/native/piano-camera-grab, later the camera extension).
//
//   IOServiceOpen(the "PianoCamera" service, task, 0, &connect)          an administrator only (this version)
//   IOConnectCallStructMethod(connect, kPianoCameraInfo, NULL, 0, &info, &size)          the service and the last capture
//   IOConnectCallStructMethod(connect, kPianoCameraCapture, &args, sizeof args, &info, &size)
//        powers the sensor up, streams with the exposure loop, keeps the last frame, powers everything down again (a few
//        seconds; one capture at a time: kIOReturnBusy otherwise); info describes the frame
//   IOConnectMapMemory64(connect, kPianoCameraMemoryRaw, ...)                the last capture's RAW10 frame, MIPI-packed: info.height lines
//        of info.stride bytes (4 pixels in 5 bytes: their 8 high bits, then a byte of their 2 low bits, pixel 0 in bits 1:0)
#pragma once
#include <stdint.h>

#define kPianoCameraABIVersion 1u

enum {
  kPianoCameraInfo = 0,
  kPianoCameraCapture = 1,
};
enum { kPianoCameraMemoryRaw = 0 };
enum { kPianoCameraRear = 1, kPianoCameraFront = 2 };
// The Bayer order of the frame's first two lines (CameraHw.h: the rear S5KJN1 unflipped GRBG, the c3r colour bars confirm it; the
// front OV32D40 BGGR, its driver's media bus code).
enum { kPianoCameraRGGB = 0, kPianoCameraGRBG = 1, kPianoCameraGBRG = 2, kPianoCameraBGGR = 3 };
// A live frame's `bayer` on the Spectra pixel path (piano-camera-pix=1): not RAW but NV12 from the hardware ISP: `height` lines of
// `stride` bytes of Y, then height / 2 lines of interleaved CbCr (8 bits, full range, BT.601, the image upright); `black` is 0.
enum { kPianoCameraNV12 = 16 };

typedef struct {
  uint32_t version;     // kPianoCameraABIVersion
  uint32_t sensor;      // kPianoCameraRear or kPianoCameraFront
  uint32_t pattern;     // the rear's colour bars (1) or the scene (0)
  uint32_t ae;          // the exposure loop (1) or the drivers' defaults (0)
  uint32_t aeTarget;    // its target above the black level (0: the kext's piano-camera-ae-target)
  uint32_t timeoutMs;   // how long the call waits (0: 20000)
} PianoCameraCaptureArgs;

typedef struct {
  uint32_t version;     // kPianoCameraABIVersion
  uint32_t status;      // 0: a frame is in memory 0; else the step the capture failed at (3xx, 2xx), or 1 (no capture yet)
  uint32_t sensor, width, height, stride, bayer, black;
  uint64_t bytes;       // stride x height
  uint32_t exposure, gain, gainUnit;   // the frame's controls (gainUnit: the gain code of 1x)
  uint32_t aeVerdict, aeSamples;       // CameraStream.h AeVerdict (0 not run, 1 converged, 2 dark, 3 dim, 4 saturated, ...)
  uint32_t means[4];    // the frame's mean per Bayer position (with the black level)
  uint32_t sequence;    // captures since boot
  uint32_t level;       // piano-camera's level
  uint64_t timeNs;      // when the frame was kept (mach_absolute_time in ns)
  char verdict[96];     // the result line's text
} PianoCameraFrameInfo;

// ABI v2. Start owns one sensor and one ring until Stop/close. A connection
// starts at most once. A Start while another connection's session runs ends
// that session (newest client wins: its Wait and later calls answer NotOpen)
// and waits for its teardown; Busy if that fails (CameraLiveArbiter.h).
// Wait sleeps until it leases a ready slot or times out;
// Release must return that slot's sequence. Memory 1 exposes only the payloads.
#define kPianoCameraLiveVersion 2u
#define kPianoCameraSlotBytes (16u * 1024u * 1024u)
enum { kPianoCameraSlots = 3 };
enum {
  kPianoCameraLiveStart = 2,
  kPianoCameraLiveStop,
  kPianoCameraLiveInfo,
  kPianoCameraLiveWait,
  kPianoCameraLiveRelease,
};
enum { kPianoCameraMemoryRing = 1 };
enum { kPianoCameraStarting = 1, kPianoCameraStreaming, kPianoCameraStopped, kPianoCameraFailed };

typedef struct {
  uint32_t version, sensor;
} PianoCameraLiveStartArgs;

typedef struct {
  uint32_t version, slot;
  uint64_t sequence;
} PianoCameraLiveReleaseArgs;

typedef struct {
  uint32_t version, sensor, slot, width, height, stride, bayer, black;
  uint32_t exposure, gain, gainUnit, bytes;
  uint64_t sequence, sofTicks, drops;
} PianoCameraLiveFrame;

typedef struct {
  uint32_t version, sensor, state, failedStep, guardFault, smmuFault, cleanOff, aeSamples;
  uint64_t produced, dropped, paced;
} PianoCameraLiveStatus;

// What Wait will deliver, asked before Start on any open connection (no stream needed): `pix` 0 = RAW10 at about 15 frames a
// second (the layouts above), 1 = NV12 width x height at `fps` from the hardware ISP. A kext without this selector answers
// kIOReturnUnsupported or kIOReturnNotPrivileged: RAW. The answer can change from 1 to 0 once per boot (the pixel path failed to
// start: the kext falls back to RAW for the rest of the boot); a provider that advertised formats for the other answer restarts.
enum { kPianoCameraLiveMode = 9 };
typedef struct {
  uint32_t version;   // kPianoCameraLiveVersion
  uint32_t pix, width, height, stride, fps;
  uint32_t fullRange, matrix601;
} PianoCameraLiveMode;

// Administrator control of an active rear live stream, with the boot gate
// piano-camera-rear-focus=1. It uses a separate connection from the provider.
enum { kPianoCameraFocusGet = 7, kPianoCameraFocusSet = 8 };
enum { kPianoCameraFocusMax = 1023, kPianoCameraFocusScan = 1024, kPianoCameraFocusUnknown = 1025 };
enum {
  kPianoCameraFocusOff, kPianoCameraFocusInitializing, kPianoCameraFocusReady,
  kPianoCameraFocusMoving, kPianoCameraFocusScanning, kPianoCameraFocusUnavailable, kPianoCameraFocusFailed
};

typedef struct {
  uint32_t version;  // kPianoCameraLiveVersion
  uint32_t command;  // 0..1023 DAC, or kPianoCameraFocusScan
} PianoCameraFocusArgs;

typedef struct {
  uint32_t version, state;
  uint32_t dac;      // last acknowledged DAC, or kPianoCameraFocusUnknown
  uint32_t queued;   // latest request still in the worker mailbox, or kPianoCameraFocusUnknown
} PianoCameraFocusStatus;
