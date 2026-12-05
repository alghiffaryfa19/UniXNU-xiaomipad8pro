#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the hardware-count wiring that the portable touch model cannot exercise."""
import re
import unittest
from pathlib import Path

PACKAGE = Path(__file__).resolve().parents[1]


class TouchIrqStatus(unittest.TestCase):
    def test_native_status_reports_the_touch_slot_even_without_mitigation(self):
        driver = (PACKAGE / "PianoTouch.cpp").read_text()
        status = driver.split("void PianoTouch::nativeStatus(", 1)[1].split("\n}", 1)[0]
        self.assertRegex(status, r'" irq_events=%u irq_live=%u", serving \? fPin\.gen\(\) : 0u,')
        self.assertNotIn("irqStorm", status.split('" irq_events=', 1)[0])
        self.assertIn('fPin.open("PianoTouch", 162,', driver)

        irq = (PACKAGE.parent / "common/PianoIrq.h").read_text()
        self.assertRegex(irq, r'uint32_t gen\(\) const \{ return ok \? generation\(&s->gen\[slot\]\) : 0; \}')
        self.assertRegex(irq, re.compile(r'kIntrStatus\) & 1\)\) continue;[^}]*kick\(&s->gen\[i\]\);', re.S))


if __name__ == "__main__":
    unittest.main()
