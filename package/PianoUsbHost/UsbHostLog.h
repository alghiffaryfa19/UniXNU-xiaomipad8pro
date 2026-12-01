// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace pianousbhost {
constexpr char kUsbHostLogPrefix[] = "PianoUsbHost: ";
constexpr unsigned kUsbHostLogLimit = 255;
constexpr char kRealLoanArmedFormat[] =
    "usb-host2: real loan armed: UFP host; piano-usbhost-back=%u s; piano-usbhost-sinkhost=%u; "
    "return on unplug, role change, stale status or deadline; no VBUS write [PianoUsbHost2V1]";
}  // namespace pianousbhost
