/*
 * S5L8900 clock1 gate register model.
 *
 * OpeniBoot identifies clock1 at 0x3c500000, with CL2_GATES at +0x48 and
 * CL3_GATES at +0x4c. clock_gate_switch() selects CL2 when gate < 0x20 and
 * uses write-one-to-set for OFF / write-one-to-clear for ON.
 *
 * The power-on value of the gate words was not recovered from the original
 * 1A543a kernel. We conservatively initialize all gates as OFF (ones), and
 * retain every documented word written by the guest. This is an explicit
 * reset assumption, not a claimed measurement.
 */
#include "soc.h"

#include <string.h>

static void note_unknown(s5l_clock_t *clock, uint32_t off) {
    for (unsigned i = 0; i < clock->unknown_off_count; i++)
        if (clock->unknown_off[i] == off) return;
    if (clock->unknown_off_count < S5L_CLOCK_UNKNOWN)
        clock->unknown_off[clock->unknown_off_count++] = off;
}

void s5l_clock_reset(s5l_clock_t *clock) {
    if (!clock) return;
    memset(clock, 0, sizeof *clock);
    clock->regs[S5L8900_CLOCK_CL2_GATES >> 2] = S5L_CLOCK_RESET_CL2;
    clock->regs[S5L8900_CLOCK_CL3_GATES >> 2] = S5L_CLOCK_RESET_CL3;
}

uint32_t s5l_clock_read(s5l_clock_t *clock, uint32_t off) {
    if (!clock) return 0u;
    clock->reads++;
    if ((off & 3u) == 0u && off < sizeof clock->regs)
        return clock->regs[off >> 2];
    clock->unknown_reads++;
    note_unknown(clock, off);
    return 0u;
}

void s5l_clock_write(s5l_clock_t *clock, uint32_t off, uint32_t value) {
    if (!clock) return;
    clock->writes++;
    if ((off & 3u) == 0u && off < sizeof clock->regs) {
        clock->regs[off >> 2] = value;
        return;
    }
    clock->unknown_writes++;
    note_unknown(clock, off);
}
