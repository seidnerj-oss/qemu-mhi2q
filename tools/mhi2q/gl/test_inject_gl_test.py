# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 seidnerj
"""Tests for inject_gl_test: python3 -m unittest tools/mhi2q/gl/test_inject_gl_test.py"""
import re
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import inject_gl_test  # noqa: E402

# Bytes of the "##" comment header in proc/boot/start_qcore.sh (MHI2Q
# P5092 MU1329 ifs_coreservices2.img) that patch() overwrites; it needs at
# least two bytes of filler.
HEADER_BYTES = 3934


def i2c2_bypass(script):
    """The shell lines of the /dev/i2c2 camera bypass, comments dropped."""
    lines = [line.strip() for line in script.splitlines()]
    start = next(i for i, line in enumerate(lines)
                 if 'i2c2' in line and not line.startswith('#'))
    end = start
    while lines[end].endswith(('&&', '||')):
        end += 1
    return ' '.join(lines[start:end + 1])


class CameraBypassTest(unittest.TestCase):
    def test_bypass_does_not_depend_on_i2c_service_timing(self):
        # hebm2: "waitfor /dev/i2c_service 5" timed out, the && chain skipped
        # the link, the capture module probed the absent ADV7282 and the
        # display manager crashed in CService::ReleaseServiceManagers.
        bypass = i2c2_bypass(inject_gl_test.DISPLAY_STACK)
        self.assertNotIn('i2c_service', bypass)

    def test_bypass_waits_long_enough_for_dev_i2c2(self):
        bypass = i2c2_bypass(inject_gl_test.DISPLAY_STACK)
        wait = re.search(r'waitfor /dev/i2c2 (\d+)', bypass)
        self.assertIsNotNone(wait)
        self.assertGreaterEqual(int(wait.group(1)), 60)

    def test_bypass_reports_when_it_does_not_happen(self):
        bypass = i2c2_bypass(inject_gl_test.DISPLAY_STACK)
        self.assertIn('glbridge: bypass /dev/i2c2', bypass)
        self.assertRegex(bypass, r'\|\| echo "glbridge: no /dev/i2c2 bypass')

    def test_every_command_set_fits_the_script_header(self):
        for mode, commands in inject_gl_test.COMMANDS.items():
            with self.subTest(mode=mode):
                self.assertLessEqual(len(commands.encode()), HEADER_BYTES - 2)

    def test_trace_variant_carries_the_same_bypass(self):
        self.assertEqual(i2c2_bypass(inject_gl_test.COMMANDS['display-stack-trace']),
                         i2c2_bypass(inject_gl_test.DISPLAY_STACK))


if __name__ == '__main__':
    unittest.main()
