/*
 * S5L8900 — the M68 NAND Flash Memory Controller (FMC).
 *
 * This first production slice models the exact reset -> READ ID sequence
 * observed in Apple's iPhone OS 1.0 driver. It deliberately does not claim
 * page I/O, ECC, DMA, erase/program, or VFL/FTL support yet.
 */
#ifndef S5LBOX_FMC_H
#define S5LBOX_FMC_H

#include <stdint.h>

#define S5L_FMC_REG_CONFIG       0x000u
#define S5L_FMC_REG_CONTROL      0x004u
#define S5L_FMC_REG_COMMAND      0x008u
#define S5L_FMC_REG_ADDRESS      0x00cu
#define S5L_FMC_REG_ADDR_COUNT   0x02cu
#define S5L_FMC_REG_DATA_COUNT   0x030u
#define S5L_FMC_REG_STATUS       0x048u
#define S5L_FMC_REG_FIFO         0x080u

#define S5L_FMC_CONTROL_RESET       0x00000800u
#define S5L_FMC_CONTROL_ADDR_START  0x00000001u
#define S5L_FMC_CONTROL_READ_ID     0x000007e2u
#define S5L_FMC_COMMAND_RESET       0x000000ffu
#define S5L_FMC_COMMAND_READ_ID     0x00000090u
#define S5L_FMC_STATUS_BANK0_READY  0x00000010u
#define S5L_FMC_STATUS_ADDR_DONE    0x00000004u
#define S5L_FMC_STATUS_DATA_READY   0x00000008u

/* Values captured from the 1A543a driver's reset and bank-0 READ ID path. */
#define S5L_FMC_CONFIG_RESET        0x000779ffu
#define S5L_FMC_CONFIG_BANK0        0x00077803u
#define S5L_FMC_NAND_ID              0x2555d5ecu
#define S5L_FMC_ID_BYTES             4u

typedef enum {
    S5L_FMC_PHASE_IDLE = 0,
    S5L_FMC_PHASE_BANK_RESET,
    S5L_FMC_PHASE_READ_ID_COMMAND,
    S5L_FMC_PHASE_ADDRESS_DONE,
    S5L_FMC_PHASE_ADDRESS_ACKED,
    S5L_FMC_PHASE_DATA_READY
} s5l_fmc_phase_t;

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
    uint8_t phase;
    uint8_t selected_bank;
    uint8_t fifo_count;
    uint8_t fifo_pos;
} s5l_fmc_t;

void s5l_fmc_reset(s5l_fmc_t *fmc);
uint32_t s5l_fmc_read(s5l_fmc_t *fmc, uint32_t offset);
void s5l_fmc_write(s5l_fmc_t *fmc, uint32_t offset, uint32_t value);

#endif /* S5LBOX_FMC_H */
