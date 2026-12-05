#!/usr/bin/env python3
"""Byte-for-byte regression against the device-1 K2V safety implementation."""
from pathlib import Path
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[3]
BASE = "de27d1f06f92473b31f41f214b1179daacc7686b"
GPU = "package/PianoA830/adreno830/"
CPU = "package/PianoThermal/"


def original(path):
    return subprocess.check_output(["git", "show", f"{BASE}:{path}"], cwd=ROOT)


class K2VSafetyParity(unittest.TestCase):
    def same_file(self, path):
        self.assertEqual(original(path), (ROOT / path).read_bytes(), path)

    def same_section(self, path, start, end):
        def section(data):
            at = data.index(start)
            return data[at:data.index(end, at + len(start)) + len(end)]

        self.assertEqual(section(original(path)), section((ROOT / path).read_bytes()), path)

    def test_charge_policy_and_firmware_programming(self):
        for name in ("ChargePolicy.c", "ChargePolicy.h", "ChargeLink.h", "ChargerWdog.h",
                     "ChargeImageDefaults.h", "PianoMca.c", "PianoMca.h", "PianoAdspFirmware.c"):
            self.same_file("package/PianoPower/" + name)

    def test_floor_and_cpu_heat_policy(self):
        path = CPU + "Envelope.h"
        self.same_section(path, b"constexpr int32_t kBatteryTrigMilli", b"\n\n")
        self.same_section(path, b"class BatteryGuard", b"inline bool batteryHoldsBoosts(BatteryHeat h) { return h >= BatteryHeat::hot; }")
        self.same_section(path, b"inline uint32_t batteryCapMhz", b"// The skin limits")

    def test_xo(self):
        path = GPU + "A830R3bThermal.h"
        self.same_section(path, b"static constexpr int32_t Skin25On", b"    enum Cause")
        self.same_section(path, b"        if(xoValid) {", b"        const uint8_t before")
        self.same_section(path, b"            if(xoHot && skinCap", b"        // Each valid input")

    def test_die_and_hard_exits(self):
        path = GPU + "A830R3bThermal.h"
        self.same_section(path, b"    void useAndroid()", b"    /* The skin inputs")
        self.same_section(path, b"    void tick(", b"    void resetPeaks()")
        for name in ("A830Qualification.h", "A830Emergency.h"):
            self.same_file(GPU + name)

    def test_shutdown(self):
        self.same_file(CPU + "Policy.h")
        self.same_section(CPU + "PianoThermal.cpp", b"void PianoThermal::protect(", b"void PianoThermal::cpuStart(")


if __name__ == "__main__":
    unittest.main()
