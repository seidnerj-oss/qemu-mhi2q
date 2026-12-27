#ifndef HW_MISC_TEGRA30_HOST1X_H
#define HW_MISC_TEGRA30_HOST1X_H
#include "hw/core/sysbus.h"
#include "hw/misc/tegra30_mc.h"
#include "qemu/timer.h"
#define TYPE_TEGRA30_HOST1X "tegra30-host1x"
#define TEGRA30_HOST1X_GATHER_DEPTH 4
OBJECT_DECLARE_SIMPLE_TYPE(Tegra30Host1xState, TEGRA30_HOST1X)
struct Tegra30Host1xState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    uint32_t regs[0x24000 / 4];
    uint32_t enabled;
    Tegra30MCState *mc;
    uint32_t channel_class[8];
    uint32_t gr2d[3][0x80];
    /*
     * Where a stopped channel resumes: the level (0 = push buffer, n =
     * nth nested gather) holding the opcode that stopped, GET/END of each
     * gather entered on the way down, and the data words still owed by a
     * partly consumed opcode at that level.
     */
    uint32_t stop_depth[8];
    uint32_t gather_get[8][TEGRA30_HOST1X_GATHER_DEPTH];
    uint32_t gather_end[8][TEGRA30_HOST1X_GATHER_DEPTH];
    uint32_t op_count[8];
    uint32_t op_code[8];
    uint32_t op_method[8];
    uint32_t op_mask[8];
    uint32_t op_next[8];
    /* Channels stopped on an unmet WAIT_SYNCPT, rerun on any increment. */
    uint32_t wait_blocked;
    /* Channels that used up a run's budget; budget_timer reruns them. */
    uint32_t budget_blocked;
    QEMUTimer *budget_timer;
    /* Channels stopped on an MLOCK held by another; rerun on any release. */
    uint32_t mlock_blocked;
    /* Channels queued to run; set while one runs so runs never nest. */
    uint32_t run_pending;
    bool running;
};
void tegra30_host1x_increment(Tegra30Host1xState *s, unsigned id);
#endif
