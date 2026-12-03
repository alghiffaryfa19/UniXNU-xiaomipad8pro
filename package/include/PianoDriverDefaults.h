// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Installed driver levels, shared by drivers and the kexts that consume their boot settings.
// The diagnostic image recipes pass explicit level overrides.
namespace pianoboot {
constexpr unsigned kDefaultGpuLevel = 2;
constexpr unsigned kDefaultUsbLevel = 2;
constexpr unsigned kDefaultKeyboardLevel = 2;
constexpr unsigned kDefaultBacklightLevel = 2;
constexpr unsigned kDefaultTouchLevel = 2;
constexpr unsigned kDefaultCpuFreqLevel = 3;
constexpr unsigned kDefaultDpuLevel = 2;
constexpr unsigned kDefaultWifiLevel = 8;
constexpr unsigned kDefaultAudioLevel = 10;
constexpr unsigned kDefaultPolicyLevel = 2;
constexpr unsigned kDefaultVideoLevel = 6;
constexpr unsigned kDefaultPowerLevel = 2;
constexpr unsigned kDefaultSensorsLevel = 4;
constexpr unsigned kDefaultBluetoothLevel = 5;
constexpr unsigned kDefaultCameraLevel = 5;
constexpr unsigned kDefaultInputLevel = 2;
constexpr unsigned kDefaultSmcLevel = 1;
constexpr unsigned kDefaultThermalLevel = 2;
constexpr unsigned kDefaultAksLevel = 1;
constexpr unsigned kDefaultUsbHostLevel = 4;
constexpr unsigned kDefaultDpLevel = 2;
}
