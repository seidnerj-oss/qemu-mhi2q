#!/usr/bin/env python3
#
# Functional tests: the mhi2q machine warns when single-threaded TCG runs
# without -icount, the combination that hangs QNX at SMP start-up, and
# MHI2_VCPU_STALL_US logs the time in which a vCPU ran no guest code.
#
# Copyright (c) 2026 seidnerj
#
# SPDX-License-Identifier: GPL-2.0-or-later

import os
import re
import struct
import time
from unittest import mock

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

    def counter(self, vm):
        return vm.cmd('human-monitor-command',
                      command_line='xp /1wx 0x80201008')

    def wait_for_guest(self, vm):
        """Return once the guest has counted on from now."""
        before = self.counter(vm)
        while self.counter(vm) == before:
            time.sleep(0.01)

    def pause_log(self, name):
        """The log of a run in which the guest is paused for 0.3 s."""
        self.require_accelerator('tcg')
        image = self.scratch_file('count.bin')
        with open(image, 'wb') as f:
            f.write(struct.pack('<3I',
                                0xe2811001,     # add r1, r1, #1
                                0xe58f1ffc,     # str r1, [pc, #0xffc]
                                0xeafffffc))    # b to the add
        self.set_machine('mhi2q')
        vm = self.get_vm(name=name)
        vm.add_args('-accel', 'tcg,thread=multi', '-bios', image)
        vm.launch()
        self.wait_for_guest(vm)
        vm.cmd('stop')
        time.sleep(0.3)
        vm.cmd('cont')
        self.wait_for_guest(vm)
        vm.shutdown()
        return vm.get_log()

    def test_stall_log(self):
        with mock.patch.dict(os.environ, MHI2_VCPU_STALL_US='200000'):
            log = self.pause_log('on')
        lines = re.findall(r'^vcpu-stall cpu=0 gap_us=(\d+) bql_us=(\d+) '
                           r'cpu_us=(\d+) at_us=\d+$', log, re.M)
        self.assertTrue(any(int(gap) >= 300000 and int(cpu) < int(gap)
                            for gap, _, cpu in lines), log)

    def test_stall_log_is_off(self):
        for value in (None, '0', 'x'):
            with mock.patch.dict(os.environ):
                os.environ.pop('MHI2_VCPU_STALL_US', None)
                if value is not None:
                    os.environ['MHI2_VCPU_STALL_US'] = value
                self.assertNotIn('vcpu-stall', self.pause_log(f'off-{value}'))


if __name__ == '__main__':
    QemuSystemTest.main()
