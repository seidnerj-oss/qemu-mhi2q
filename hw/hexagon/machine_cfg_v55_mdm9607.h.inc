/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * The private register block follows the layout of the other cores: interrupt
 * controller at +0x10000, timer at +0x20000.  Table entries marked "assumed"
 * keep the v66 offsets from the TCM base and are not confirmed for this core.
 */
static const struct hexagon_machine_config v55_mdm9607 = {
    .ddr_base =       0x80000000,
    .cfgbase =        0x04580000, /* assumed */
    .l2tcm_size =     0x00080000,
    .l2vic_base =     0x04110000,
    .l2vic_size =     0x00001000,
    .l2vic_cpu_int =  31,
    .csr_base =       0x04120000,
    .qtmr_region =    0x04121000,
    .cfgtable = {
        .l2tcm_base = 0x00000440,
        .subsystem_base = 0x00000410,
        .etm_base = 0x00000445, /* assumed */
        .l2cfg_base = 0x0000045a, /* assumed */
        .reserved2 = 0x00000459, /* assumed */
        .fastl2vic_base = 0x0000045e, /* assumed */
        .jtlb_size_entries = 0x00000080,
        .thread_enable_mask = 0x00000007,
        .eccreg_base = 0x0000045f, /* assumed */
        .l2line_size = 0x00000040, /* assumed */
        .l2tag_size = 0x00000100, /* assumed */
    },
};
