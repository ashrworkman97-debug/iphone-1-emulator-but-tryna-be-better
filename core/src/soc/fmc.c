/*
 * S5L8900 — first measured FMC transactions for iPhone1,1 / M68AP.
 *
 * Register meanings and transaction order are intentionally limited to the
 * 1A543a reset and _fmcReadID path documented in plans/storage.md. Unknown
 * commands do not complete successfully: the guest must not mistake an
 * unsupported operation for working flash.
 */
#include "fmc.h"
#include <stdbool.h>
#include <string.h>

static bool fmc_state_has_id_source(const s5l_fmc_t *fmc) {
    return fmc && fmc->config == S5L_FMC_CONFIG_BANK0 &&
           fmc->selected_bank == 0u;
}

void s5l_fmc_reset(s5l_fmc_t *fmc) {
    if (!fmc) return;
    uint32_t reads = fmc->reads;
    uint32_t writes = fmc->writes;
    uint32_t rejected = fmc->rejected;
    memset(fmc, 0, sizeof *fmc);
    fmc->reads = reads;
    fmc->writes = writes;
    fmc->rejected = rejected;
    fmc->selected_bank = 0xffu;
}

uint32_t s5l_fmc_read(s5l_fmc_t *fmc, uint32_t offset) {
    if (!fmc) return 0xffffffffu;
    fmc->reads++;
    switch (offset) {
        case S5L_FMC_REG_CONFIG:     return fmc->config;
        case S5L_FMC_REG_CONTROL:    return fmc->control;
        case S5L_FMC_REG_COMMAND:    return fmc->command;
        case S5L_FMC_REG_ADDRESS:    return fmc->address;
        case S5L_FMC_REG_ADDR_COUNT: return fmc->address_count;
        case S5L_FMC_REG_DATA_COUNT: return fmc->data_count;
        case S5L_FMC_REG_STATUS:     return fmc->status;
        case S5L_FMC_REG_FIFO:
            if (fmc->phase == S5L_FMC_PHASE_DATA_READY &&
                fmc->fifo_count == S5L_FMC_ID_BYTES && fmc->fifo_pos == 0u) {
                fmc->fifo_pos = S5L_FMC_ID_BYTES;
                fmc->fifo_count = 0u;
                return fmc->fifo_word;
            }
            fmc->rejected++;
            return 0xffffffffu; /* NAND data bus is pulled high when idle. */
        default:
            fmc->rejected++;
            return 0u;
    }
}

void s5l_fmc_write(s5l_fmc_t *fmc, uint32_t offset, uint32_t value) {
    if (!fmc) return;
    fmc->writes++;
    switch (offset) {
        case S5L_FMC_REG_CONFIG:
            fmc->config = value;
            fmc->selected_bank = value == S5L_FMC_CONFIG_BANK0 ? 0u : 0xffu;
            return;

        case S5L_FMC_REG_CONTROL:
            if (value == S5L_FMC_CONTROL_RESET) {
                s5l_fmc_reset(fmc);
                return;
            }
            if (value == S5L_FMC_CONTROL_ADDR_START) {
                if (fmc->command == S5L_FMC_COMMAND_READ_ID &&
                    fmc_state_has_id_source(fmc) &&
                    fmc->address_count == 0u && fmc->address == 0u &&
                    fmc->phase == S5L_FMC_PHASE_READ_ID_COMMAND) {
                    fmc->status |= S5L_FMC_STATUS_ADDR_DONE;
                    fmc->phase = S5L_FMC_PHASE_ADDRESS_DONE;
                    fmc->control = 0u;
                } else {
                    fmc->rejected++;
                    fmc->control = 0u;
                }
                return;
            }
            if (value == S5L_FMC_CONTROL_READ_ID) {
                if (fmc->command == S5L_FMC_COMMAND_READ_ID &&
                    fmc_state_has_id_source(fmc) &&
                    fmc->data_count == 3u &&
                    fmc->phase == S5L_FMC_PHASE_ADDRESS_ACKED) {
                    fmc->fifo_word = S5L_FMC_NAND_ID;
                    fmc->fifo_count = S5L_FMC_ID_BYTES;
                    fmc->fifo_pos = 0u;
                    fmc->status |= S5L_FMC_STATUS_DATA_READY;
                    fmc->phase = S5L_FMC_PHASE_DATA_READY;
                    fmc->control = 0u;
                } else {
                    fmc->rejected++;
                    fmc->control = 0u;
                }
                return;
            }
            fmc->rejected++;
            fmc->control = value;
            return;

        case S5L_FMC_REG_COMMAND:
            fmc->command = value;
            if (value == S5L_FMC_COMMAND_RESET &&
                fmc->config == S5L_FMC_CONFIG_RESET) {
                /* The first bring-up gate exposes one verified bank. */
                fmc->status |= S5L_FMC_STATUS_BANK0_READY;
                fmc->phase = S5L_FMC_PHASE_BANK_RESET;
            } else if (value == S5L_FMC_COMMAND_READ_ID &&
                       fmc_state_has_id_source(fmc) &&
                       fmc->phase == S5L_FMC_PHASE_BANK_RESET) {
                fmc->phase = S5L_FMC_PHASE_READ_ID_COMMAND;
            } else {
                fmc->rejected++;
            }
            return;

        case S5L_FMC_REG_ADDRESS:
            fmc->address = value;
            return;

        case S5L_FMC_REG_ADDR_COUNT:
            fmc->address_count = value;
            return;

        case S5L_FMC_REG_DATA_COUNT:
            fmc->data_count = value;
            return;

        case S5L_FMC_REG_STATUS:
            fmc->status &= ~value; /* status bits are write-one-to-clear */
            if (fmc->phase == S5L_FMC_PHASE_ADDRESS_DONE &&
                (value & S5L_FMC_STATUS_ADDR_DONE) != 0u)
                fmc->phase = S5L_FMC_PHASE_ADDRESS_ACKED;
            return;

        default:
            fmc->rejected++;
            return;
    }
}
