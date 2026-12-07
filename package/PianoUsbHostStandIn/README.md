# PianoUsbHostStandIn

The standard native collection also needs these definitions for BluetoothFamily's
USB consumer dependencies. It compiles this package's source into ARMPlatformStandIn,
with the cable keys, and substitutes the same seven Apple bundles there. The optional
USB host profile therefore does not add a second standalone copy of this kext.

The stand-in (`scripts/kc-build.py` `stands_in_for`) for seven Apple SoC kexts that Apple's USB host stack reaches through its
libraries and piano does not have: AppleSMC, RTBuddy, AppleA7IOP, AppleARMPMU, AppleEmbeddedTempSensor, AppleOnboardSerial and
IOSlowAdaptiveClockingFamily (IOUSBHostFamily -> AppleSMC -> the rest; IOAccessoryManager -> AppleOnboardSerial). The kept kexts refer
to them only through two metaclasses, `AppleSMCFamily` and `AppleOnboardSerialSync`, which this kext defines as classes no object
belongs to. AppleARMPlatform's eleven `gAppleARMUSBCable*` keys are in `package/ARMPlatformStandIn/UsbCableKeys.cpp`.

The standalone arm64e check uses `tooling/k27/build-native-usbhost-standin.sh` and `tooling/k27/kext/PianoUsbHostStandIn.json`.
The bundled link path uses ARMPlatformStandIn and can be checked with the 27.3 `usbhost-a2` profile. Design and link
measurements are in [USB host / OTG](../../docs/drivers/usb-host.md#fix-image-gate).
Sources and licences are in `UPSTREAM` and `LICENSE` (BSD-2-Clause-Patent).
