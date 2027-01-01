#!/usr/bin/env python3
#
# Functional test: no wakeup is lost between SEV and WFE.
#
# CPU 0 sleeps in WFE until CPU 1 has answered in memory. CPU 1 polls, waits
# for a time that changes in every round, answers and executes SEV, so that
# the SEV often hits CPU 0 while it is going to sleep. Interrupts and the
# event stream are off: one lost wakeup stops the guest for good.
#
# Copyright (c) 2027 seidnerj
#
# SPDX-License-Identifier: GPL-2.0-or-later

import struct

from qemu.machine.machine import AbnormalShutdown
from qemu_test import QemuSystemTest


CODE = (
    # CPU 0
    0xe3a05101,     # mov r5, #0x40000000   the shared word, start of RAM
    0xe3a00000,     # mov r0, #0
    0xe5850000,     # str r0, [r5]
    0xe3a003e1,     # mov r0, #0x84000003   PSCI CPU_ON
    0xe3a01001,     # mov r1, #1
    0xe28f2040,     # adr r2, sender
    0xe3a03000,     # mov r3, #0
    0xe1400070,     # hvc #0
    0xe3a07000,     # mov r7, #0
    0xe59f6070,     # ldr r6, last
    # next:
    0xe2877001,     # add r7, r7, #1
    0xe5857000,     # str r7, [r5]          odd: a question
    0xe2877001,     # add r7, r7, #1
    # wait:
    0xe5950000,     # ldr r0, [r5]
    0xe1500007,     # cmp r0, r7            even: the answer
    0x0a000001,     # beq answered
    0xe320f002,     # wfe
    0xeafffffa,     # b wait
    # answered:
    0xe1570006,     # cmp r7, r6
    0x3afffff5,     # blo next
    0xe59f0040,     # ldr r0, system_off
    0xe1400070,     # hvc #0
    0xeafffffe,     # b .
    # sender: CPU 1
    0xe3a05101,     # mov r5, #0x40000000
    0xe3a07001,     # mov r7, #1
    # poll:
    0xe5950000,     # ldr r0, [r5]
    0xe1500007,     # cmp r0, r7
    0xe320f001,     # yield
    0x1afffffb,     # bne poll
    0xe7ea10d7,     # ubfx r1, r7, #1, #11
    # delay:
    0xe2511001,     # subs r1, r1, #1
    0x5afffffd,     # bpl delay
    0xe2870001,     # add r0, r7, #1
    0xe5850000,     # str r0, [r5]
    0xf57ff04f,     # dsb sy
    0xe320f004,     # sev
    0xe2877002,     # add r7, r7, #2
    0xeafffff2,     # b poll
    0x84000008,     # system_off: PSCI SYSTEM_OFF
    # last: the last answer, added by the test
)


class SevWfe(QemuSystemTest):

    timeout = 120

    def ping_pong(self, thread, rounds):
        self.require_accelerator('tcg')
        image = self.scratch_file('sev-wfe.bin')
        with open(image, 'wb') as f:
            f.write(struct.pack(f'<{len(CODE) + 1}I', *CODE, 2 * rounds))
        self.set_machine('virt')
        self.vm.add_args('-accel', f'tcg,thread={thread}', '-cpu',
                         'cortex-a15', '-smp', '2', '-nodefaults',
                         '-bios', image)
        self.vm.launch()
        try:
            self.vm.wait(timeout=60)
        except AbnormalShutdown:
            self.fail(f'the guest did not finish {rounds} rounds: '
                      'a wakeup was lost')
        self.assertEqual(self.vm.exitcode(), 0)

    def test_multi_thread(self):
        self.ping_pong('multi', 200000)

    def test_single_thread(self):
        self.ping_pong('single', 20000)


if __name__ == '__main__':
    QemuSystemTest.main()
