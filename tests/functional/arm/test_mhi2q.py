#!/usr/bin/env python3
#
# Functional test: the mhi2q machine warns when single-threaded TCG runs
# without -icount, the combination that hangs QNX at SMP start-up.
#
# Copyright (c) 2026 seidnerj
#
# SPDX-License-Identifier: GPL-2.0-or-later

import struct

from qemu_test import QemuSystemTest


WARNING = 'add -icount shift=auto'


class Mhi2qMachine(QemuSystemTest):

    timeout = 30

    def boot_log(self, *args):
        self.require_accelerator('tcg')
        image = self.scratch_file('spin.bin')
        with open(image, 'wb') as f:
            f.write(struct.pack('<I', 0xeafffffe))  # b .
        self.set_machine('mhi2q')
        self.vm.add_args('-bios', image, *args)
        self.vm.launch()
        self.vm.shutdown()
        return self.vm.get_log()

    def test_single_thread_tcg_warns(self):
        log = self.boot_log('-accel', 'tcg,thread=single')
        self.assertIn(WARNING, log)

    def test_single_thread_tcg_with_icount_is_quiet(self):
        log = self.boot_log('-accel', 'tcg,thread=single',
                            '-icount', 'shift=auto')
        self.assertNotIn(WARNING, log)

    def test_multi_thread_tcg_is_quiet(self):
        log = self.boot_log('-accel', 'tcg,thread=multi')
        self.assertNotIn(WARNING, log)


if __name__ == '__main__':
    QemuSystemTest.main()
