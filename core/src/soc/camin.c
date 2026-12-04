/*
 * S5L8900 camera input (CAMIN) MMIO register window.
 *
 * This is intentionally a register-file model, not yet a capture engine.
 * The 1A543a AppleH1CamIn driver maps CAMIN at 0x39700000 and the recovered
 * setup paths access offsets through 0x15c. Reads and writes in that range
 * retain their values so the original driver can configure and inspect the
 * block. Unknown offsets are counted and retained in a bounded diagnostic
 * list. No undocumented status bits, completion interrupts, or DMA effects
 * are fabricated here.
 */
#include "soc.h"

#include <string.h>

static void note_unknown(s5l_camin_t *camin, uint32_t off) {
    for (unsigned i = 0u; i < camin->unknown_off_count; i++)
        if (camin->unknown_off[i] == off) return;
    if (camin->unknown_off_count < S5L_CAMIN_UNKNOWN_OFF)
        camin->unknown_off[camin->unknown_off_count++] = off;
}

void s5l_camin_reset(s5l_camin_t *camin) {
    if (!camin) return;
    memset(camin, 0, sizeof *camin);
}

uint32_t s5l_camin_read(s5l_camin_t *camin, uint32_t off) {
    if (!camin) return 0u;
    camin->reads++;
    if ((off & 3u) == 0u && off < S5L_CAMIN_REG_BYTES)
        return camin->regs[off >> 2u];
    camin->unknown_reads++;
    note_unknown(camin, off);
    return 0u;
}

void s5l_camin_write(s5l_camin_t *camin, uint32_t off, uint32_t value) {
    if (!camin) return;
    camin->writes++;
    if ((off & 3u) == 0u && off < S5L_CAMIN_REG_BYTES) {
        camin->regs[off >> 2u] = value;
        return;
    }
    camin->unknown_writes++;
    note_unknown(camin, off);
}
