/*
 * S5L8900 — M68 NAND Flash Memory Controller.
 *
 * The 1A543a reset/READ ID sequence is directly measured. Page read, program,
 * and block erase use the register/FIFO command flow of the related S5L
 * controller family and remain subject to validation against an unchanged
 * iPhone1,1 1A543a boot.
 */
#ifndef S5LBOX_FMC_H
#define S5LBOX_FMC_H

#include <stdint.h>
#include "nand_sparse.h"

#define S5L_FMC_REG_CONFIG       0x000u
#define S5L_FMC_REG_CONTROL      0x004u
#define S5L_FMC_REG_COMMAND      0x008u
#define S5L_FMC_REG_ADDRESS      0x00cu
#define S5L_FMC_REG_ADDRESS1     0x010u
#define S5L_FMC_REG_ADDR_COUNT   0x02cu
#define S5L_FMC_REG_DATA_COUNT   0x030u
#define S5L_FMC_REG_STATUS       0x048u
#define S5L_FMC_REG_FIFO         0x080u

#define S5L_FMC_CONTROL_RESET       0x00000800u
#define S5L_FMC_CONTROL_ADDR_START  0x00000001u
#define S5L_FMC_CONTROL_READ_DATA   0x000007e2u
#define S5L_FMC_CONTROL_READ_ID     S5L_FMC_CONTROL_READ_DATA
#define S5L_FMC_CONTROL_READ_DATA_BASIC 0x00000002u
#define S5L_FMC_CONTROL_CLEAR_WRITE_FIFO 0x00000040u
#define S5L_FMC_CONTROL_CLEAR_READ_FIFO  0x00000080u
#define S5L_FMC_CONTROL_WRITE_DATA      0x00000004u
#define S5L_FMC_COMMAND_RESET       0x000000ffu
#define S5L_FMC_COMMAND_READ_ID     0x00000090u
#define S5L_FMC_COMMAND_READ0       0x00000000u
#define S5L_FMC_COMMAND_READ_START  0x00000030u
#define S5L_FMC_COMMAND_STATUS      0x00000070u
#define S5L_FMC_COMMAND_PROGRAM      0x00000080u
#define S5L_FMC_COMMAND_PROGRAM_CONFIRM 0x00000010u
#define S5L_FMC_COMMAND_BLOCK_ERASE  0x00000060u
#define S5L_FMC_COMMAND_ERASE_CONFIRM 0x000000d0u

#define S5L_FMC_STATUS_BANK0_READY  0x00000010u
#define S5L_FMC_STATUS_BANK1_READY  0x00000020u
#define S5L_FMC_STATUS_ADDR_DONE    0x00000004u
#define S5L_FMC_STATUS_DATA_READY   0x00000008u

#define S5L_FMC_CONFIG_RESET        0x000779ffu
#define S5L_FMC_CONFIG_BANK0        0x00077803u
#define S5L_FMC_CONFIG_BANK1        0x00077805u
#define S5L_FMC_CONFIG_DMA_ENABLE   0x00000400u
#define S5L_FMC_NAND_ID             0x2555d5ecu
#define S5L_FMC_ID_BYTES            4u
#define S5L_FMC_READY_STATUS        0x40u

typedef enum {
    S5L_FMC_PHASE_IDLE = 0,
    S5L_FMC_PHASE_BANK_RESET,
    S5L_FMC_PHASE_READ_ID_COMMAND,
    S5L_FMC_PHASE_ADDRESS_DONE,
    S5L_FMC_PHASE_ADDRESS_ACKED,
    S5L_FMC_PHASE_DATA_READY,
    S5L_FMC_PHASE_PAGE_ADDRESS_COMMAND,
    S5L_FMC_PHASE_PAGE_ADDRESS_DONE,
    S5L_FMC_PHASE_PAGE_ADDRESS_ACKED,
    S5L_FMC_PHASE_PAGE_CONFIRM,
    S5L_FMC_PHASE_PAGE_STATUS_COMMAND,
    S5L_FMC_PHASE_PAGE_DATA_COMMAND,
    S5L_FMC_PHASE_PAGE_READ_ARMED,
    S5L_FMC_PHASE_PAGE_PROGRAM_ADDRESS_COMMAND,
    S5L_FMC_PHASE_PAGE_PROGRAM_ARMED,
    S5L_FMC_PHASE_PAGE_WRITE_FIFO,
    S5L_FMC_PHASE_PAGE_PROGRAM_COMPLETE,
    S5L_FMC_PHASE_PAGE_ERASE_ADDRESS_COMMAND,
    S5L_FMC_PHASE_PAGE_ERASE_ADDRESS_DONE,
    S5L_FMC_PHASE_PAGE_ERASE_ADDRESS_ACKED,
    S5L_FMC_PHASE_PAGE_ERASE_COMPLETE,
    S5L_FMC_PHASE_PAGE_STATUS_COMPLETE
} s5l_fmc_phase_t;

typedef enum {
    S5L_FMC_FIFO_NONE = 0,
    S5L_FMC_FIFO_ID,
    S5L_FMC_FIFO_STATUS,
    S5L_FMC_FIFO_PAGE,
    S5L_FMC_FIFO_WRITE_PAGE
} s5l_fmc_fifo_kind_t;

typedef enum {
    S5L_FMC_OP_NONE = 0,
    S5L_FMC_OP_READ = 1,
    S5L_FMC_OP_PROGRAM = 2,
    S5L_FMC_OP_ERASE = 3
} s5l_fmc_page_operation_t;

typedef struct {
    uint32_t config;
    uint32_t control;
    uint32_t command;
    uint32_t address;
    uint32_t address_count;
    uint32_t data_count;
    uint32_t status;
    uint32_t fifo_word;
    uint32_t reads;
    uint32_t writes;
    uint32_t rejected;
    uint32_t address1;
    uint32_t page_index;
    uint32_t page_cursor;
    uint32_t fifo_count;
    uint32_t fifo_pos;
    uint8_t phase;
    uint8_t selected_bank;
    uint8_t fifo_kind;
    uint8_t page_valid;
    uint8_t page_first_transfer;
    uint8_t page_operation;
    uint8_t page_status;
    uint8_t reserved;
    uint8_t write_buffer[NAND_DEFAULT_PAGE_SIZE + NAND_DEFAULT_SPARE_SIZE];
} s5l_fmc_t;

void s5l_fmc_reset(s5l_fmc_t *fmc);
uint32_t s5l_fmc_read(s5l_fmc_t *fmc, const nand_sparse_t *nand,
                      uint32_t offset);
void s5l_fmc_write(s5l_fmc_t *fmc, nand_sparse_t *nand,
                   uint32_t offset, uint32_t value);

#endif /* S5LBOX_FMC_H */
