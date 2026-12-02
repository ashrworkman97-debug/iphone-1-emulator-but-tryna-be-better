/*
 * S5L8900 — measured FMC identification plus sparse raw NAND transactions.
 *
 * The controller reset/READ-ID path is measured from iPhone OS 1.0 (1A543a).
 * Page read/program/erase command sequencing follows the related S5L family
 * controller protocol and is still awaiting comparison with an unchanged
 * iPhone1,1 boot trace. Raw media semantics are delegated to nand_sparse.c.
 */
#include "fmc.h"
#include <stdbool.h>
#include <string.h>

#define NAND_CMD_RESET          0xffu
#define NAND_CMD_READ_ID        0x90u
#define NAND_CMD_READ0          0x00u
#define NAND_CMD_READ_START     0x30u
#define NAND_CMD_STATUS         0x70u
#define NAND_CMD_PROGRAM        0x80u
#define NAND_CMD_PROGRAM_CONFIRM 0x10u
#define NAND_CMD_BLOCK_ERASE    0x60u
#define NAND_CMD_ERASE_CONFIRM  0xd0u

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
           f->selected_bank < FMC_BANK_COUNT &&
           (f->config & ~S5L_FMC_CONFIG_DMA_ENABLE) ==
               (f->selected_bank == 0u
                ? S5L_FMC_CONFIG_BANK0 : S5L_FMC_CONFIG_BANK1);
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

static void fmc_complete_fifo(s5l_fmc_t *f) {
    s5l_fmc_fifo_kind_t completed_kind =
        (s5l_fmc_fifo_kind_t)f->fifo_kind;
    if (completed_kind == S5L_FMC_FIFO_PAGE ||
        completed_kind == S5L_FMC_FIFO_WRITE_PAGE)
        f->page_cursor += f->fifo_count;

    bool page_read = f->page_operation == S5L_FMC_OP_READ;
    f->fifo_kind = S5L_FMC_FIFO_NONE;
    f->fifo_count = 0u;
    f->fifo_pos = 0u;
    f->status &= ~S5L_FMC_STATUS_DATA_READY;

    if (page_read && f->page_valid) {
        f->phase = S5L_FMC_PHASE_PAGE_READ_ARMED;
    } else if (completed_kind == S5L_FMC_FIFO_WRITE_PAGE &&
               f->page_operation == S5L_FMC_OP_PROGRAM && f->page_valid) {
        f->phase = S5L_FMC_PHASE_PAGE_PROGRAM_ARMED;
    } else if (completed_kind == S5L_FMC_FIFO_STATUS &&
               (f->page_operation == S5L_FMC_OP_PROGRAM ||
                f->page_operation == S5L_FMC_OP_ERASE) && f->page_valid) {
        /* nand_wait_status_ready() exits NAND status mode with READ (0x00). */
        f->phase = S5L_FMC_PHASE_PAGE_STATUS_COMPLETE;
    } else {
        f->phase = S5L_FMC_PHASE_BANK_RESET;
        f->page_valid = 0u;
        f->page_operation = S5L_FMC_OP_NONE;
    }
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
    memset(fmc->write_buffer, 0xff, sizeof fmc->write_buffer);
}

static uint32_t fmc_read_fifo(s5l_fmc_t *f,
                              const nand_sparse_t *nand) {
    if (!f || f->phase != S5L_FMC_PHASE_DATA_READY ||
        f->fifo_kind == S5L_FMC_FIFO_NONE ||
        f->fifo_kind == S5L_FMC_FIFO_WRITE_PAGE ||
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
            bytes[0] = f->page_status ? f->page_status
                                      : S5L_FMC_READY_STATUS;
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

static void fmc_start_page_address(s5l_fmc_t *f,
                                   nand_sparse_t *nand) {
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
    f->page_status = 0u;
    if (f->page_operation == S5L_FMC_OP_PROGRAM) {
        nand_status_t st = nand_sparse_read_page(nand, f->page_index,
                          f->write_buffer,
                          f->write_buffer + nand->page_size);
        if (st != NAND_OK) {
            f->rejected++;
            f->page_valid = 0u;
            f->control = 0u;
            return;
        }
    }
    f->page_first_transfer = f->page_operation == S5L_FMC_OP_READ ? 1u : 0u;
    f->status |= S5L_FMC_STATUS_ADDR_DONE;
    f->phase = S5L_FMC_PHASE_PAGE_ADDRESS_DONE;
    f->control = 0u;
}

static void fmc_start_erase_address(s5l_fmc_t *f,
                                    const nand_sparse_t *nand) {
    uint32_t bank_pages = pages_per_bank(nand);
    if (!bank_pages || f->selected_bank >= FMC_BANK_COUNT ||
        f->address_count != 2u) {
        f->rejected++;
        f->control = 0u;
        return;
    }

    /* Block erase carries row-address cycles only; FMADDR0 is the page row,
     * unlike page READ/PROGRAM where the column occupies the low halfword. */
    uint32_t row = f->address & 0x00ffffffu;
    if (row >= bank_pages) {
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
    f->page_cursor = 0u;
    f->page_valid = 1u;
    f->page_first_transfer = 0u;
    f->page_status = 0u;
    f->status |= S5L_FMC_STATUS_ADDR_DONE;
    f->phase = S5L_FMC_PHASE_PAGE_ERASE_ADDRESS_DONE;
    f->control = 0u;
}

static void fmc_begin_write_fifo(s5l_fmc_t *f,
                                 const nand_sparse_t *nand) {
    if (!nand_geometry_valid(nand)) {
        f->rejected++;
        f->control = 0u;
        return;
    }
    uint32_t total = nand->page_size + nand->spare_size;
    uint64_t requested = (uint64_t)f->data_count + 1u;
    if (!fmc_state_has_id_source(f, nand) || !f->page_valid ||
        f->page_operation != S5L_FMC_OP_PROGRAM ||
        f->phase != S5L_FMC_PHASE_PAGE_PROGRAM_ARMED ||
        f->page_cursor > total || requested > total - f->page_cursor ||
        requested > UINT32_MAX || f->fifo_kind != S5L_FMC_FIFO_NONE) {
        f->rejected++;
        f->control = 0u;
        return;
    }
    f->fifo_kind = S5L_FMC_FIFO_WRITE_PAGE;
    f->fifo_count = (uint32_t)requested;
    f->fifo_pos = 0u;
    f->phase = S5L_FMC_PHASE_PAGE_WRITE_FIFO;
    f->control = 0u;
}

static void fmc_commit_program(s5l_fmc_t *f, nand_sparse_t *nand) {
    if (!f->page_valid || f->page_operation != S5L_FMC_OP_PROGRAM ||
        f->phase != S5L_FMC_PHASE_PAGE_PROGRAM_ARMED ||
        f->page_cursor < nand->page_size ||
        f->fifo_kind != S5L_FMC_FIFO_NONE) {
        f->rejected++;
        return;
    }
    nand_status_t st = nand_sparse_program_page(
        nand, f->page_index, f->write_buffer,
        f->write_buffer + nand->page_size);
    f->page_status = st == NAND_OK ? S5L_FMC_READY_STATUS
                                   : (S5L_FMC_READY_STATUS | 0x01u);
    f->phase = S5L_FMC_PHASE_PAGE_PROGRAM_COMPLETE;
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

static void fmc_write_fifo(s5l_fmc_t *f, uint32_t value) {
    if (!f || f->phase != S5L_FMC_PHASE_PAGE_WRITE_FIFO ||
        f->fifo_kind != S5L_FMC_FIFO_WRITE_PAGE ||
        f->fifo_pos >= f->fifo_count) {
        if (f) f->rejected++;
        return;
    }
    for (unsigned lane = 0u; lane < 4u && f->fifo_pos < f->fifo_count; lane++) {
        uint32_t at = f->page_cursor + f->fifo_pos;
        if (at >= sizeof f->write_buffer) {
            f->rejected++;
            return;
        }
        f->write_buffer[at] &= (uint8_t)(value >> (8u * lane));
        f->fifo_pos++;
    }
}

void s5l_fmc_write(s5l_fmc_t *f, nand_sparse_t *nand,
                   uint32_t offset, uint32_t value) {
    if (!f) return;
    f->writes++;
    switch (offset) {
        case S5L_FMC_REG_CONFIG:
            f->config = value;
            if ((value & ~S5L_FMC_CONFIG_DMA_ENABLE) ==
                S5L_FMC_CONFIG_BANK0)
                f->selected_bank = 0u;
            else if ((value & ~S5L_FMC_CONFIG_DMA_ENABLE) ==
                     S5L_FMC_CONFIG_BANK1)
                f->selected_bank = 1u;
            else
                f->selected_bank = 0xffu;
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
                } else if (f->command == NAND_CMD_PROGRAM &&
                           fmc_state_has_id_source(f, nand) &&
                           f->phase == S5L_FMC_PHASE_PAGE_PROGRAM_ADDRESS_COMMAND) {
                    fmc_start_page_address(f, nand);
                } else if (f->command == NAND_CMD_BLOCK_ERASE &&
                           fmc_state_has_id_source(f, nand) &&
                           f->phase == S5L_FMC_PHASE_PAGE_ERASE_ADDRESS_COMMAND) {
                    fmc_start_erase_address(f, nand);
                } else {
                    f->rejected++;
                    f->control = 0u;
                }
                return;
            }
            if (value == S5L_FMC_CONTROL_CLEAR_READ_FIFO ||
                value == (S5L_FMC_CONTROL_CLEAR_READ_FIFO |
                          S5L_FMC_CONTROL_CLEAR_WRITE_FIFO)) {
                if (f->phase == S5L_FMC_PHASE_DATA_READY &&
                    f->fifo_kind != S5L_FMC_FIFO_NONE &&
                    f->fifo_kind != S5L_FMC_FIFO_WRITE_PAGE &&
                    f->fifo_pos == f->fifo_count) {
                    fmc_complete_fifo(f);
                } else if (f->phase == S5L_FMC_PHASE_PAGE_WRITE_FIFO &&
                           f->fifo_kind == S5L_FMC_FIFO_WRITE_PAGE &&
                           f->fifo_pos == f->fifo_count) {
                    /* The S5L page-program DMA collect path writes CLEARRFIFO
                     * after DOWRITEDATA; it does not issue CLEARWFIFO here. */
                    fmc_complete_fifo(f);
                } else if (f->phase == S5L_FMC_PHASE_DATA_READY ||
                           f->phase == S5L_FMC_PHASE_PAGE_WRITE_FIFO) {
                    f->rejected++;
                }
                f->control = 0u;
                return;
            }
            if (value == S5L_FMC_CONTROL_CLEAR_WRITE_FIFO) {
                if (f->phase == S5L_FMC_PHASE_PAGE_WRITE_FIFO &&
                    f->fifo_kind == S5L_FMC_FIFO_WRITE_PAGE) {
                    /* Reset/cancel a partial write FIFO without committing it. */
                    if (nand && f->page_valid &&
                        nand_sparse_read_page(nand, f->page_index,
                            f->write_buffer,
                            f->write_buffer + nand->page_size) != NAND_OK) {
                        f->rejected++;
                    } else {
                        f->fifo_kind = S5L_FMC_FIFO_NONE;
                        f->fifo_count = 0u;
                        f->fifo_pos = 0u;
                        f->phase = S5L_FMC_PHASE_PAGE_PROGRAM_ARMED;
                    }
                }
                f->control = 0u;
                return;
            }
            if (value == S5L_FMC_CONTROL_WRITE_DATA) {
                fmc_begin_write_fifo(f, nand);
                return;
            }
            if (value == S5L_FMC_CONTROL_READ_DATA ||
                value == S5L_FMC_CONTROL_READ_DATA_BASIC) {
                if (value == S5L_FMC_CONTROL_READ_DATA &&
                    f->command == NAND_CMD_READ_ID &&
                    fmc_state_has_id_source(f, nand) &&
                    f->data_count == S5L_FMC_ID_BYTES - 1u &&
                    f->phase == S5L_FMC_PHASE_ADDRESS_ACKED) {
                    if (!fmc_start_fifo(f, S5L_FMC_FIFO_ID,
                                        S5L_FMC_ID_BYTES))
                        f->rejected++;
                    return;
                }
                if (f->command == NAND_CMD_STATUS &&
                    fmc_state_has_id_source(f, nand) &&
                    f->data_count == 0u &&
                    (f->phase == S5L_FMC_PHASE_PAGE_STATUS_COMMAND ||
                     (f->phase == S5L_FMC_PHASE_PAGE_READ_ARMED &&
                      f->page_operation == S5L_FMC_OP_READ) ||
                     f->phase == S5L_FMC_PHASE_PAGE_STATUS_COMPLETE)) {
                    if (!fmc_start_fifo(f, S5L_FMC_FIFO_STATUS, 1u))
                        f->rejected++;
                    return;
                }
                if (fmc_state_has_id_source(f, nand) && f->page_valid &&
                    f->page_operation == S5L_FMC_OP_READ &&
                    (f->phase == S5L_FMC_PHASE_PAGE_DATA_COMMAND ||
                     f->phase == S5L_FMC_PHASE_PAGE_READ_ARMED)) {
                    uint32_t total = nand->page_size + nand->spare_size;
                    uint64_t requested = (uint64_t)f->data_count + 1u;
                    if (f->page_cursor <= total &&
                        requested <= total - f->page_cursor &&
                        requested <= UINT32_MAX &&
                        fmc_start_fifo(f, S5L_FMC_FIFO_PAGE,
                                       (uint32_t)requested))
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
                f->page_operation = S5L_FMC_OP_READ;
                f->phase = S5L_FMC_PHASE_PAGE_ADDRESS_COMMAND;
            } else if (value == NAND_CMD_READ_START &&
                       fmc_state_has_id_source(f, nand) &&
                       f->page_operation == S5L_FMC_OP_READ &&
                       f->phase == S5L_FMC_PHASE_PAGE_ADDRESS_ACKED) {
                f->phase = S5L_FMC_PHASE_PAGE_CONFIRM;
            } else if (value == NAND_CMD_STATUS &&
                       fmc_state_has_id_source(f, nand) &&
                       (f->phase == S5L_FMC_PHASE_PAGE_CONFIRM ||
                        f->phase == S5L_FMC_PHASE_PAGE_PROGRAM_COMPLETE ||
                        f->phase == S5L_FMC_PHASE_PAGE_ERASE_COMPLETE)) {
                f->phase = S5L_FMC_PHASE_PAGE_STATUS_COMMAND;
            } else if (value == NAND_CMD_READ0 &&
                       fmc_state_has_id_source(f, nand) &&
                       f->phase == S5L_FMC_PHASE_PAGE_READ_ARMED &&
                       f->page_valid && f->page_operation == S5L_FMC_OP_READ) {
                if (f->page_first_transfer) {
                    f->page_first_transfer = 0u;
                    f->phase = S5L_FMC_PHASE_PAGE_DATA_COMMAND;
                } else {
                    f->page_valid = 0u;
                    f->phase = S5L_FMC_PHASE_PAGE_ADDRESS_COMMAND;
                }
            } else if (value == NAND_CMD_READ0 &&
                       fmc_state_has_id_source(f, nand) &&
                       f->phase == S5L_FMC_PHASE_PAGE_STATUS_COMPLETE &&
                       f->page_valid &&
                       (f->page_operation == S5L_FMC_OP_PROGRAM ||
                        f->page_operation == S5L_FMC_OP_ERASE)) {
                /* Leave the status-register mode after program/erase polling. */
                f->phase = S5L_FMC_PHASE_BANK_RESET;
                f->page_valid = 0u;
                f->page_operation = S5L_FMC_OP_NONE;
                f->page_status = 0u;
                f->page_cursor = 0u;
            } else if (value == NAND_CMD_PROGRAM &&
                       fmc_state_has_id_source(f, nand) &&
                       (f->phase == S5L_FMC_PHASE_BANK_RESET ||
                        (f->phase == S5L_FMC_PHASE_PAGE_READ_ARMED &&
                         f->page_operation == S5L_FMC_OP_READ &&
                         f->fifo_kind == S5L_FMC_FIFO_NONE))) {
                f->page_valid = 0u;
                f->page_first_transfer = 0u;
                f->page_operation = S5L_FMC_OP_PROGRAM;
                f->page_cursor = 0u;
                f->phase = S5L_FMC_PHASE_PAGE_PROGRAM_ADDRESS_COMMAND;
            } else if (value == NAND_CMD_PROGRAM_CONFIRM &&
                       fmc_state_has_id_source(f, nand)) {
                fmc_commit_program(f, nand);
            } else if (value == NAND_CMD_BLOCK_ERASE &&
                       fmc_state_has_id_source(f, nand) &&
                       (f->phase == S5L_FMC_PHASE_BANK_RESET ||
                        (f->phase == S5L_FMC_PHASE_PAGE_READ_ARMED &&
                         f->page_operation == S5L_FMC_OP_READ &&
                         f->fifo_kind == S5L_FMC_FIFO_NONE))) {
                f->page_valid = 0u;
                f->page_first_transfer = 0u;
                f->page_operation = S5L_FMC_OP_ERASE;
                f->phase = S5L_FMC_PHASE_PAGE_ERASE_ADDRESS_COMMAND;
            } else if (value == NAND_CMD_ERASE_CONFIRM &&
                       fmc_state_has_id_source(f, nand) &&
                       f->page_operation == S5L_FMC_OP_ERASE &&
                       f->phase == S5L_FMC_PHASE_PAGE_ERASE_ADDRESS_ACKED &&
                       f->page_valid) {
                uint32_t block = f->page_index / nand->pages_per_block;
                nand_status_t st = nand_sparse_erase_block(nand, block);
                f->page_status = st == NAND_OK ? S5L_FMC_READY_STATUS
                                               : (S5L_FMC_READY_STATUS | 0x01u);
                f->phase = S5L_FMC_PHASE_PAGE_ERASE_COMPLETE;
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
                (value & S5L_FMC_STATUS_ADDR_DONE) != 0u) {
                if (f->page_operation == S5L_FMC_OP_PROGRAM)
                    f->phase = S5L_FMC_PHASE_PAGE_PROGRAM_ARMED;
                else
                    f->phase = S5L_FMC_PHASE_PAGE_ADDRESS_ACKED;
            }
            if (f->phase == S5L_FMC_PHASE_PAGE_ERASE_ADDRESS_DONE &&
                (value & S5L_FMC_STATUS_ADDR_DONE) != 0u)
                f->phase = S5L_FMC_PHASE_PAGE_ERASE_ADDRESS_ACKED;

            if ((value & S5L_FMC_STATUS_DATA_READY) != 0u) {
                if (f->phase == S5L_FMC_PHASE_DATA_READY &&
                    f->fifo_kind != S5L_FMC_FIFO_NONE &&
                    f->fifo_kind != S5L_FMC_FIFO_WRITE_PAGE &&
                    f->fifo_pos == f->fifo_count) {
                    fmc_complete_fifo(f);
                } else {
                    clear &= ~S5L_FMC_STATUS_DATA_READY;
                    f->rejected++;
                }
            }
            f->status &= ~clear;
            return;
        }
        case S5L_FMC_REG_FIFO:
            fmc_write_fifo(f, value);
            return;
        default:
            f->rejected++;
            return;
    }
}
