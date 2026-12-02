/*
 * S5L8900 — measured FMC identification plus raw NAND read-data path.
 *
 * The reset and READ ID sequence (including its values and ordering) is from
 * the actual 1A543a guest. The page-read command flow is implemented using the
 * documented S5L-family NAND sequence: READ0/address/READSTART, STATUS, then
 * data-out transfers through the FMC FIFO. It is not yet a claim that every
 * 1A543a driver timing/ECC detail has been validated.
 */
#include "fmc.h"
#include <stdbool.h>
#include <string.h>

#define NAND_CMD_RESET       0xffu
#define NAND_CMD_READ_ID     0x90u
#define NAND_CMD_READ0       0x00u
#define NAND_CMD_READ_START  0x30u
#define NAND_CMD_STATUS      0x70u

#define FMC_BANK_COUNT      2u
#define FMC_BLOCKS_PER_BANK 8192u

static bool nand_geometry_valid(const nand_sparse_t *n) {
    return n && n->page_size == NAND_DEFAULT_PAGE_SIZE &&
           n->spare_size == NAND_DEFAULT_SPARE_SIZE &&
           n->pages_per_block == NAND_DEFAULT_PAGES_PER_BLOCK &&
           n->block_count >= FMC_BANK_COUNT * FMC_BLOCKS_PER_BANK &&
           (n->block_count % FMC_BANK_COUNT) == 0u;
}

static uint32_t pages_per_bank(const nand_sparse_t *n) {
    if (!nand_geometry_valid(n)) return 0u;
    return (n->block_count / FMC_BANK_COUNT) * n->pages_per_block;
}

static bool fmc_state_has_id_source(const s5l_fmc_t *f,
                                    const nand_sparse_t *n) {
    return f && nand_geometry_valid(n) &&
           (f->selected_bank < FMC_BANK_COUNT) &&
           (f->config == (f->selected_bank == 0u
                         ? S5L_FMC_CONFIG_BANK0 : S5L_FMC_CONFIG_BANK1));
}

static bool fmc_start_fifo(s5l_fmc_t *f, s5l_fmc_fifo_kind_t kind,
                           uint32_t count) {
    if (!f || !count || f->fifo_kind != S5L_FMC_FIFO_NONE) return false;
    f->fifo_kind = (uint8_t)kind;
    f->fifo_count = count;
    f->fifo_pos = 0u;
    f->status |= S5L_FMC_STATUS_DATA_READY;
    f->phase = S5L_FMC_PHASE_DATA_READY;
    f->control = 0u;
    return true;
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

static uint32_t fmc_read_fifo(s5l_fmc_t *f,
                              const nand_sparse_t *nand) {
    if (!f || f->phase != S5L_FMC_PHASE_DATA_READY ||
        f->fifo_kind == S5L_FMC_FIFO_NONE ||
        f->fifo_pos >= f->fifo_count) {
        if (f) f->rejected++;
        return 0xffffffffu;
    }

    uint8_t bytes[4] = {0xffu, 0xffu, 0xffu, 0xffu};
    uint32_t remaining = f->fifo_count - f->fifo_pos;
    uint32_t take = remaining < 4u ? remaining : 4u;

    switch ((s5l_fmc_fifo_kind_t)f->fifo_kind) {
        case S5L_FMC_FIFO_ID:
            for (uint32_t i = 0; i < take; i++)
                bytes[i] = (uint8_t)(S5L_FMC_NAND_ID >>
                                     (8u * (f->fifo_pos + i)));
            break;
        case S5L_FMC_FIFO_STATUS:
            bytes[0] = S5L_FMC_READY_STATUS;
            break;
        case S5L_FMC_FIFO_PAGE:
            if (!nand || nand_sparse_read_bytes(nand, f->page_index,
                    f->page_cursor + f->fifo_pos, bytes, take) != NAND_OK) {
                f->rejected++;
                return 0xffffffffu;
            }
            break;
        default:
            f->rejected++;
            return 0xffffffffu;
    }

    f->fifo_pos += take;
    return (uint32_t)bytes[0] |
           ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) |
           ((uint32_t)bytes[3] << 24);
}

uint32_t s5l_fmc_read(s5l_fmc_t *f, const nand_sparse_t *nand,
                      uint32_t offset) {
    if (!f) return 0xffffffffu;
    f->reads++;
    switch (offset) {
        case S5L_FMC_REG_CONFIG:     return f->config;
        case S5L_FMC_REG_CONTROL:    return f->control;
        case S5L_FMC_REG_COMMAND:    return f->command;
        case S5L_FMC_REG_ADDRESS:    return f->address;
        case S5L_FMC_REG_ADDRESS1:   return f->address1;
        case S5L_FMC_REG_ADDR_COUNT: return f->address_count;
        case S5L_FMC_REG_DATA_COUNT: return f->data_count;
        case S5L_FMC_REG_STATUS:     return f->status;
        case S5L_FMC_REG_FIFO:       return fmc_read_fifo(f, nand);
        default:
            f->rejected++;
            return 0u;
    }
}

static void fmc_start_page_address(s5l_fmc_t *f,
                                   const nand_sparse_t *nand) {
    uint32_t bank_pages = pages_per_bank(nand);
    if (!bank_pages || f->selected_bank >= FMC_BANK_COUNT ||
        f->address_count != 4u) {
        f->rejected++;
        f->control = 0u;
        return;
    }

    uint32_t row = ((f->address1 & 0xffu) << 16) | (f->address >> 16);
    uint32_t column = f->address & 0xffffu;
    uint32_t page_bytes = nand->page_size + nand->spare_size;
    if (row >= bank_pages || column >= page_bytes) {
        f->rejected++;
        f->control = 0u;
        return;
    }

    uint64_t global_page = (uint64_t)f->selected_bank * bank_pages + row;
    if (global_page >= nand_sparse_total_pages(nand)) {
        f->rejected++;
        f->control = 0u;
        return;
    }

    f->page_index = (uint32_t)global_page;
    f->page_cursor = column;
    f->page_valid = 1u;
    f->page_first_transfer = 1u;
    f->status |= S5L_FMC_STATUS_ADDR_DONE;
    f->phase = S5L_FMC_PHASE_PAGE_ADDRESS_DONE;
    f->control = 0u;
}

void s5l_fmc_write(s5l_fmc_t *f, nand_sparse_t *nand,
                   uint32_t offset, uint32_t value) {
    if (!f) return;
    f->writes++;
    switch (offset) {
        case S5L_FMC_REG_CONFIG:
            f->config = value;
            if (value == S5L_FMC_CONFIG_BANK0) f->selected_bank = 0u;
            else if (value == S5L_FMC_CONFIG_BANK1) f->selected_bank = 1u;
            else f->selected_bank = 0xffu;
            return;

        case S5L_FMC_REG_CONTROL:
            if (value == S5L_FMC_CONTROL_RESET) {
                s5l_fmc_reset(f);
                return;
            }
            if (value == S5L_FMC_CONTROL_ADDR_START) {
                if (f->command == NAND_CMD_READ_ID &&
                    fmc_state_has_id_source(f, nand) &&
                    f->address_count == 0u && f->address == 0u &&
                    f->phase == S5L_FMC_PHASE_READ_ID_COMMAND) {
                    f->status |= S5L_FMC_STATUS_ADDR_DONE;
                    f->phase = S5L_FMC_PHASE_ADDRESS_DONE;
                    f->control = 0u;
                } else if (f->command == NAND_CMD_READ0 &&
                           fmc_state_has_id_source(f, nand) &&
                           f->phase == S5L_FMC_PHASE_PAGE_ADDRESS_COMMAND) {
                    fmc_start_page_address(f, nand);
                } else {
                    f->rejected++;
                    f->control = 0u;
                }
                return;
            }
            if (value == S5L_FMC_CONTROL_CLEAR_READ_FIFO) {
                if (f->phase == S5L_FMC_PHASE_DATA_READY &&
                    f->fifo_kind != S5L_FMC_FIFO_NONE &&
                    f->fifo_pos == f->fifo_count) {
                    if (f->fifo_kind == S5L_FMC_FIFO_PAGE)
                        f->page_cursor += f->fifo_count;
                    f->fifo_kind = S5L_FMC_FIFO_NONE;
                    f->fifo_count = 0u;
                    f->fifo_pos = 0u;
                    f->status &= ~S5L_FMC_STATUS_DATA_READY;
                    f->phase = f->page_valid
                             ? S5L_FMC_PHASE_PAGE_READ_ARMED
                             : S5L_FMC_PHASE_ADDRESS_ACKED;
                    f->control = 0u;
                } else {
                    f->rejected++;
                    f->control = 0u;
                }
                return;
            }
            if (value == S5L_FMC_CONTROL_CLEAR_WRITE_FIFO) {
                /* The write FIFO is implemented with the page-program path;
                 * until one is in flight, clear is an idempotent empty flush. */
                f->control = 0u;
                return;
            }
            if (value == S5L_FMC_CONTROL_READ_DATA ||
                value == S5L_FMC_CONTROL_READ_DATA_BASIC) {
                if (f->command == NAND_CMD_READ_ID &&
                    fmc_state_has_id_source(f, nand) &&
                    f->data_count == S5L_FMC_ID_BYTES - 1u &&
                    f->phase == S5L_FMC_PHASE_ADDRESS_ACKED) {
                    f->fifo_word = S5L_FMC_NAND_ID;
                    if (!fmc_start_fifo(f, S5L_FMC_FIFO_ID,
                                        S5L_FMC_ID_BYTES))
                        f->rejected++;
                    return;
                }
                if (f->command == NAND_CMD_STATUS &&
                    fmc_state_has_id_source(f, nand) &&
                    f->data_count == 0u &&
                    f->phase == S5L_FMC_PHASE_PAGE_STATUS_COMMAND) {
                    if (!fmc_start_fifo(f, S5L_FMC_FIFO_STATUS, 1u))
                        f->rejected++;
                    return;
                }
                if (fmc_state_has_id_source(f, nand) && f->page_valid &&
                    (f->phase == S5L_FMC_PHASE_PAGE_DATA_COMMAND ||
                     f->phase == S5L_FMC_PHASE_PAGE_READ_ARMED)) {
                    uint32_t count = f->data_count + 1u;
                    uint32_t total = nand->page_size + nand->spare_size;
                    if (count <= total - f->page_cursor &&
                        fmc_start_fifo(f, S5L_FMC_FIFO_PAGE, count))
                        return;
                }
                f->rejected++;
                f->control = 0u;
                return;
            }
            f->rejected++;
            f->control = value;
            return;

        case S5L_FMC_REG_COMMAND:
            f->command = value;
            if (value == NAND_CMD_RESET && f->config == S5L_FMC_CONFIG_RESET &&
                nand_geometry_valid(nand)) {
                /* The physical profile has two banks in the 2007 iPhone1,1
                 * IORegistry capture. */
                f->status |= S5L_FMC_STATUS_BANK0_READY |
                             S5L_FMC_STATUS_BANK1_READY;
                f->phase = S5L_FMC_PHASE_BANK_RESET;
            } else if (value == NAND_CMD_READ_ID &&
                       fmc_state_has_id_source(f, nand) &&
                       f->phase == S5L_FMC_PHASE_BANK_RESET) {
                f->phase = S5L_FMC_PHASE_READ_ID_COMMAND;
            } else if (value == NAND_CMD_READ0 &&
                       fmc_state_has_id_source(f, nand) &&
                       f->phase == S5L_FMC_PHASE_BANK_RESET) {
                f->page_valid = 0u;
                f->phase = S5L_FMC_PHASE_PAGE_ADDRESS_COMMAND;
            } else if (value == NAND_CMD_READ_START &&
                       fmc_state_has_id_source(f, nand) &&
                       f->phase == S5L_FMC_PHASE_PAGE_ADDRESS_ACKED) {
                f->phase = S5L_FMC_PHASE_PAGE_CONFIRM;
            } else if (value == NAND_CMD_STATUS &&
                       fmc_state_has_id_source(f, nand) &&
                       f->phase == S5L_FMC_PHASE_PAGE_CONFIRM) {
                f->phase = S5L_FMC_PHASE_PAGE_STATUS_COMMAND;
            } else if (value == NAND_CMD_READ0 &&
                       fmc_state_has_id_source(f, nand) &&
                       f->phase == S5L_FMC_PHASE_PAGE_READ_ARMED &&
                       f->page_valid) {
                if (f->page_first_transfer) {
                    /* Exit NAND status mode and resume data-out for the
                     * page whose address was latched before the status poll. */
                    f->page_first_transfer = 0u;
                    f->phase = S5L_FMC_PHASE_PAGE_DATA_COMMAND;
                } else {
                    /* The current page's requested byte ranges were consumed;
                     * this READ begins a fresh address cycle for the next page. */
                    f->page_valid = 0u;
                    f->phase = S5L_FMC_PHASE_PAGE_ADDRESS_COMMAND;
                }
            } else {
                f->rejected++;
            }
            return;

        case S5L_FMC_REG_ADDRESS:
            f->address = value;
            return;
        case S5L_FMC_REG_ADDRESS1:
            f->address1 = value;
            return;
        case S5L_FMC_REG_ADDR_COUNT:
            f->address_count = value;
            return;
        case S5L_FMC_REG_DATA_COUNT:
            f->data_count = value;
            return;

        case S5L_FMC_REG_STATUS: {
            uint32_t clear = value;
            if (f->phase == S5L_FMC_PHASE_ADDRESS_DONE &&
                (value & S5L_FMC_STATUS_ADDR_DONE) != 0u)
                f->phase = S5L_FMC_PHASE_ADDRESS_ACKED;
            if (f->phase == S5L_FMC_PHASE_PAGE_ADDRESS_DONE &&
                (value & S5L_FMC_STATUS_ADDR_DONE) != 0u)
                f->phase = S5L_FMC_PHASE_PAGE_ADDRESS_ACKED;

            if ((value & S5L_FMC_STATUS_DATA_READY) != 0u) {
                if (f->phase == S5L_FMC_PHASE_DATA_READY &&
                    f->fifo_kind != S5L_FMC_FIFO_NONE &&
                    f->fifo_pos == f->fifo_count) {
                    if (f->fifo_kind == S5L_FMC_FIFO_PAGE)
                        f->page_cursor += f->fifo_count;
                    f->fifo_kind = S5L_FMC_FIFO_NONE;
                    f->fifo_count = 0u;
                    f->fifo_pos = 0u;
                    f->phase = f->page_valid
                             ? S5L_FMC_PHASE_PAGE_READ_ARMED
                             : S5L_FMC_PHASE_ADDRESS_ACKED;
                } else {
                    clear &= ~S5L_FMC_STATUS_DATA_READY;
                    f->rejected++;
                }
            }
            f->status &= ~clear;
            return;
        }

        default:
            f->rejected++;
            return;
    }
}
