#include "fmc.h"
#include "soc.h"
#include "snapshot.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned passed, failed;
#define CHECK(c, msg) do { \
    if (c) passed++; else { failed++; printf("FAIL %s:%d: %s\n", __func__, __LINE__, msg); } \
} while (0)

static bool make_nand(nand_sparse_t *n) {
    return nand_sparse_init(n, NAND_DEFAULT_PAGE_SIZE, NAND_DEFAULT_SPARE_SIZE,
                            NAND_DEFAULT_PAGES_PER_BLOCK,
                            S5L8900_NAND_BANKS *
                            S5L8900_NAND_BLOCKS_PER_BANK);
}

static void prepare_bank(s5l_fmc_t *f, const nand_sparse_t *n) {
    s5l_fmc_reset(f);
    s5l_fmc_write(f, (nand_sparse_t *)n, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_RESET);
    s5l_fmc_write(f, (nand_sparse_t *)n, S5L_FMC_REG_CONFIG,
                  S5L_FMC_CONFIG_RESET);
    s5l_fmc_write(f, (nand_sparse_t *)n, S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_RESET);
}

static void test_controller_reset_self_clears_and_empty_device(void) {
    s5l_fmc_t f = {0};
    s5l_fmc_write(&f, NULL, S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_RESET);
    s5l_fmc_write(&f, NULL, S5L_FMC_REG_CONTROL, S5L_FMC_CONTROL_RESET);
    CHECK(s5l_fmc_read(&f, NULL, S5L_FMC_REG_CONTROL) == 0u,
          "controller reset must clear the self-clearing reset request");
    CHECK(s5l_fmc_read(&f, NULL, S5L_FMC_REG_STATUS) == 0u,
          "controller reset must clear stale status");
    s5l_fmc_write(&f, NULL, S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_RESET);
    s5l_fmc_write(&f, NULL, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_RESET);
    CHECK(s5l_fmc_read(&f, NULL, S5L_FMC_REG_STATUS) == 0u,
          "missing NAND must not be reported as a ready physical bank");
}

static void test_two_bank_reset_and_read_id(void) {
    nand_sparse_t nand;
    CHECK(make_nand(&nand), "could not allocate sparse two-bank geometry");
    s5l_fmc_t f = {0};
    prepare_bank(&f, &nand);
    CHECK(s5l_fmc_read(&f, &nand, S5L_FMC_REG_STATUS) ==
          (S5L_FMC_STATUS_BANK0_READY | S5L_FMC_STATUS_BANK1_READY),
          "both physical NAND banks should be discovered");
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_STATUS, 0xff0u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_BANK0);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ_ID);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_ADDR_COUNT, 0u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_ADDRESS, 0u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_ADDR_START);
    CHECK(s5l_fmc_read(&f, &nand, S5L_FMC_REG_STATUS) ==
          S5L_FMC_STATUS_ADDR_DONE, "READ ID address phase did not complete");
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_STATUS,
                  S5L_FMC_STATUS_ADDR_DONE);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_DATA_COUNT, 3u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA);
    CHECK(s5l_fmc_read(&f, &nand, S5L_FMC_REG_STATUS) ==
          S5L_FMC_STATUS_DATA_READY, "READ ID data phase did not complete");
    CHECK(s5l_fmc_read(&f, &nand, S5L_FMC_REG_FIFO) == S5L_FMC_NAND_ID,
          "READ ID returned the wrong four bytes");
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_STATUS,
                  S5L_FMC_STATUS_DATA_READY);
    CHECK(s5l_fmc_read(&f, &nand, S5L_FMC_REG_STATUS) == 0u,
          "data-ready status did not acknowledge");
    CHECK(f.rejected == 0u, "valid reset/READ ID sequence was rejected");
    nand_sparse_free(&nand);
}

static void test_data_count_overflow_fails_closed(void) {
    nand_sparse_t nand;
    CHECK(make_nand(&nand), "could not allocate NAND for overflow test");

    s5l_fmc_t read = {0};
    prepare_bank(&read, &nand);
    s5l_fmc_write(&read, &nand, S5L_FMC_REG_STATUS, 0xff0u);
    s5l_fmc_write(&read, &nand, S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_BANK0);
    s5l_fmc_write(&read, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ0);
    s5l_fmc_write(&read, &nand, S5L_FMC_REG_ADDR_COUNT, 4u);
    s5l_fmc_write(&read, &nand, S5L_FMC_REG_ADDRESS, 0u);
    s5l_fmc_write(&read, &nand, S5L_FMC_REG_ADDRESS1, 0u);
    s5l_fmc_write(&read, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_ADDR_START);
    s5l_fmc_write(&read, &nand, S5L_FMC_REG_STATUS,
                  S5L_FMC_STATUS_ADDR_DONE);
    s5l_fmc_write(&read, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ_START);
    s5l_fmc_write(&read, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_STATUS);
    s5l_fmc_write(&read, &nand, S5L_FMC_REG_DATA_COUNT, 0xffffffffu);
    s5l_fmc_write(&read, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    CHECK((read.status & S5L_FMC_STATUS_DATA_READY) == 0u,
          "overflowing READ count must not arm the FIFO");
    CHECK(read.rejected != 0u, "overflowing READ count must be rejected");

    s5l_fmc_t write = {0};
    prepare_bank(&write, &nand);
    s5l_fmc_write(&write, &nand, S5L_FMC_REG_STATUS, 0xff0u);
    s5l_fmc_write(&write, &nand, S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_BANK0);
    s5l_fmc_write(&write, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_PROGRAM);
    s5l_fmc_write(&write, &nand, S5L_FMC_REG_ADDR_COUNT, 4u);
    s5l_fmc_write(&write, &nand, S5L_FMC_REG_ADDRESS, 0u);
    s5l_fmc_write(&write, &nand, S5L_FMC_REG_ADDRESS1, 0u);
    s5l_fmc_write(&write, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_ADDR_START);
    s5l_fmc_write(&write, &nand, S5L_FMC_REG_STATUS,
                  S5L_FMC_STATUS_ADDR_DONE);
    s5l_fmc_write(&write, &nand, S5L_FMC_REG_DATA_COUNT, 0xffffffffu);
    s5l_fmc_write(&write, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_WRITE_DATA);
    CHECK(write.phase == S5L_FMC_PHASE_PAGE_PROGRAM_ARMED &&
          write.fifo_kind == S5L_FMC_FIFO_NONE,
          "overflowing WRITE count must not arm the FIFO");
    CHECK(write.rejected != 0u, "overflowing WRITE count must be rejected");

    nand_sparse_free(&nand);
}

static void test_page_and_oob_fifo_reads(void) {
    nand_sparse_t nand;
    CHECK(make_nand(&nand), "could not allocate sparse NAND");
    uint8_t data[NAND_DEFAULT_PAGE_SIZE], spare[NAND_DEFAULT_SPARE_SIZE];
    uint8_t back[NAND_DEFAULT_PAGE_SIZE], spare_back[NAND_DEFAULT_SPARE_SIZE];
    for (unsigned i = 0; i < sizeof data; i++) data[i] = (uint8_t)i;
    for (unsigned i = 0; i < sizeof spare; i++)
        spare[i] = (uint8_t)(0xa0u + i);
    const uint32_t page = 42u;
    CHECK(nand_sparse_program_page(&nand, page, data, spare) == NAND_OK,
          "could not seed sparse NAND page");

    s5l_fmc_t f = {0};
    prepare_bank(&f, &nand);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_STATUS, 0xff0u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_BANK0);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ0);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_ADDR_COUNT, 4u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_ADDRESS, page << 16);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_ADDRESS1, 0u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_ADDR_START);
    CHECK(s5l_fmc_read(&f, &nand, S5L_FMC_REG_STATUS) ==
          S5L_FMC_STATUS_ADDR_DONE, "page address phase did not complete");
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_STATUS,
                  S5L_FMC_STATUS_ADDR_DONE);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ_START);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_STATUS);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_DATA_COUNT, 0u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    CHECK(s5l_fmc_read(&f, &nand, S5L_FMC_REG_FIFO) == 0xffffff40u,
          "ready-status FIFO did not report NAND ready");
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ0);

    /* The S5L page driver performs two transfers, not one combined 2112-byte
     * request: first the 0x800-byte main area, then the 0x40-byte spare area. */
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_DATA_COUNT,
                  NAND_DEFAULT_PAGE_SIZE - 1u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    for (unsigned word = 0; word < NAND_DEFAULT_PAGE_SIZE / 4u; word++) {
        uint32_t expected = (uint32_t)data[word * 4u] |
            ((uint32_t)data[word * 4u + 1u] << 8) |
            ((uint32_t)data[word * 4u + 2u] << 16) |
            ((uint32_t)data[word * 4u + 3u] << 24);
        CHECK(s5l_fmc_read(&f, &nand, S5L_FMC_REG_FIFO) == expected,
              "page FIFO word did not match NAND data bytes");
    }
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO |
                  S5L_FMC_CONTROL_CLEAR_WRITE_FIFO);
    CHECK(f.page_cursor == NAND_DEFAULT_PAGE_SIZE,
          "page cursor did not advance to the spare area");

    s5l_fmc_write(&f, &nand, S5L_FMC_REG_DATA_COUNT,
                  NAND_DEFAULT_SPARE_SIZE - 1u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    for (unsigned word = 0; word < NAND_DEFAULT_SPARE_SIZE / 4u; word++) {
        uint32_t expected = (uint32_t)spare[word * 4u] |
            ((uint32_t)spare[word * 4u + 1u] << 8) |
            ((uint32_t)spare[word * 4u + 2u] << 16) |
            ((uint32_t)spare[word * 4u + 3u] << 24);
        CHECK(s5l_fmc_read(&f, &nand, S5L_FMC_REG_FIFO) == expected,
              "OOB FIFO word did not match spare bytes");
    }
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO |
                  S5L_FMC_CONTROL_CLEAR_WRITE_FIFO);
    CHECK(f.page_cursor == NAND_DEFAULT_PAGE_SIZE + NAND_DEFAULT_SPARE_SIZE,
          "page cursor did not reach the end of data plus OOB");
    CHECK(f.rejected == 0u, "valid page/OOB transfer was rejected");
    CHECK(nand_sparse_allocated_pages(&nand) == 1u,
          "reading a page should not materialize extra NAND pages");
    CHECK(nand_sparse_read_page(&nand, page, back, spare_back) == NAND_OK,
          "final NAND page read failed");
    CHECK(memcmp(back, data, sizeof data) == 0 &&
          memcmp(spare_back, spare, sizeof spare) == 0,
          "FMC reads mutated the raw NAND page");

    /* Start a second NAND page read immediately after the first main+OOB
     * ranges are consumed. This catches confusing the status-exit READ command
     * with a new page's READ/address/READSTART sequence. */
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ0);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_ADDR_COUNT, 4u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_ADDRESS, (page + 1u) << 16);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_ADDRESS1, 0u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_ADDR_START);
    CHECK((s5l_fmc_read(&f, &nand, S5L_FMC_REG_STATUS) &
           S5L_FMC_STATUS_ADDR_DONE) != 0u,
          "second page address cycle did not start after the first page");
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_STATUS,
                  S5L_FMC_STATUS_ADDR_DONE);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ_START);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_STATUS);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_DATA_COUNT, 0u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    CHECK((s5l_fmc_read(&f, &nand, S5L_FMC_REG_FIFO) & 0xffu) ==
          S5L_FMC_READY_STATUS, "second page ready status did not read");
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ0);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_DATA_COUNT,
                  NAND_DEFAULT_PAGE_SIZE - 1u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    bool all_ones = true;
    for (unsigned word = 0; word < NAND_DEFAULT_PAGE_SIZE / 4u; word++)
        if (s5l_fmc_read(&f, &nand, S5L_FMC_REG_FIFO) != 0xffffffffu)
            all_ones = false;
    CHECK(all_ones, "erased next page must arrive through the FIFO as 0xff");
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO |
                  S5L_FMC_CONTROL_CLEAR_WRITE_FIFO);
    CHECK(nand_sparse_allocated_pages(&nand) == 1u,
          "reading an erased next page must not allocate sparse NAND memory");
    CHECK(f.rejected == 0u, "sequential page read was rejected");
    nand_sparse_free(&nand);
}

static void test_bank_one_maps_to_second_half(void) {
    nand_sparse_t nand;
    CHECK(make_nand(&nand), "could not allocate NAND");
    uint8_t data[NAND_DEFAULT_PAGE_SIZE], got[4];
    memset(data, 0x5a, sizeof data);
    uint32_t row = 7u;
    uint32_t page = (nand.block_count / 2u) *
                    nand.pages_per_block + row;
    CHECK(nand_sparse_program_page(&nand, page, data, NULL) == NAND_OK,
          "could not seed bank 1 page");
    s5l_fmc_t f = {0};
    prepare_bank(&f, &nand);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_STATUS, 0xff0u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_BANK1);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ0);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_ADDR_COUNT, 4u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_ADDRESS, row << 16);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_ADDRESS1, 0u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_ADDR_START);
    CHECK((s5l_fmc_read(&f, &nand, S5L_FMC_REG_STATUS) &
          S5L_FMC_STATUS_ADDR_DONE) != 0u, "bank 1 page address failed");
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_STATUS,
                  S5L_FMC_STATUS_ADDR_DONE);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ_START);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_STATUS);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_DATA_COUNT, 0u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL, S5L_FMC_CONTROL_READ_DATA_BASIC);
    (void)s5l_fmc_read(&f, &nand, S5L_FMC_REG_FIFO);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ0);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_DATA_COUNT, 3u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL, S5L_FMC_CONTROL_READ_DATA_BASIC);
    uint32_t word = s5l_fmc_read(&f, &nand, S5L_FMC_REG_FIFO);
    got[0] = (uint8_t)word; got[1] = (uint8_t)(word >> 8);
    got[2] = (uint8_t)(word >> 16); got[3] = (uint8_t)(word >> 24);
    CHECK(got[0] == 0x5au && got[1] == 0x5au &&
          got[2] == 0x5au && got[3] == 0x5au,
          "bank 1 read did not use the second half of raw NAND");
    nand_sparse_free(&nand);
}

static void test_page_read_uses_machine_dma_fifo(void) {
    s5l8900_t m;
    if (!s5l8900_init_soc(&m, 0x08000000u, 16u << 20)) {
        CHECK(false, "could not initialize machine for FMC/DMA test");
        return;
    }

    uint8_t page[NAND_DEFAULT_PAGE_SIZE], spare[NAND_DEFAULT_SPARE_SIZE];
    for (unsigned i = 0; i < sizeof page; i++) page[i] = (uint8_t)(i * 7u + 3u);
    for (unsigned i = 0; i < sizeof spare; i++) spare[i] = (uint8_t)(0xe0u - i);
    const uint32_t page_index = 91u;
    CHECK(nand_sparse_program_page(m.nand, page_index, page, spare) == NAND_OK,
          "could not program fixture page into machine NAND");

    const uint32_t fmc = S5L8900_FMC_BASE;
    const uint32_t dmac = S5L8900_DMAC0_BASE;
    const uint32_t dest = 0x08010000u;
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_RESET);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONFIG,
                  S5L_FMC_CONFIG_RESET);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_RESET);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_STATUS, 0xff0u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONFIG,
                  S5L_FMC_CONFIG_BANK0 | S5L_FMC_CONFIG_DMA_ENABLE);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_READ0);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_ADDR_COUNT, 4u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_ADDRESS, page_index << 16);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_ADDRESS1, 0u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_ADDR_START);
    CHECK((m.bus.read32(m.bus.ctx, fmc + S5L_FMC_REG_STATUS) &
          S5L_FMC_STATUS_ADDR_DONE) != 0u,
          "page address phase did not complete through machine bus");
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_STATUS,
                  S5L_FMC_STATUS_ADDR_DONE);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_READ_START);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONFIG,
                  S5L_FMC_CONFIG_BANK0);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_STATUS);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_DATA_COUNT, 0u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    CHECK((m.bus.read32(m.bus.ctx, fmc + S5L_FMC_REG_FIFO) & 0xffu) ==
          S5L_FMC_READY_STATUS, "NAND status register did not report ready");
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_READ0);
    /* The S5L DMA path re-enables FMCTRL0_ENABLEDMA for data-out. */
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONFIG,
                  S5L_FMC_CONFIG_BANK0 | S5L_FMC_CONFIG_DMA_ENABLE);

    const uint32_t dmac_cfg = 0x00001000u | 0x00008000u | 1u;
    const uint32_t dmac_ctrl = (2u << 18) | (2u << 21) |
                               0x08000000u | 0x80000000u;
    m.bus.write32(m.bus.ctx, dmac + 0x030u, 1u); /* controller enable */

    /* Transfer 1: the 2 KiB main-data area. */
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_DATA_COUNT,
                  NAND_DEFAULT_PAGE_SIZE - 1u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    m.bus.write32(m.bus.ctx, dmac + 0x100u, fmc + S5L_FMC_REG_FIFO);
    m.bus.write32(m.bus.ctx, dmac + 0x104u, dest);
    m.bus.write32(m.bus.ctx, dmac + 0x108u, 0u);
    m.bus.write32(m.bus.ctx, dmac + 0x10cu,
                  dmac_ctrl | (NAND_DEFAULT_PAGE_SIZE / 4u));
    m.bus.write32(m.bus.ctx, dmac + 0x110u, dmac_cfg);
    CHECK(s5l_pl080_run(&m.dmac[0], &m.bus, NULL, NULL),
          "DMA terminal-count IRQ did not assert for main data");
    CHECK(memcmp(m.ram + (dest - m.ram_base), page, sizeof page) == 0,
          "DMA did not copy actual NAND main-data bytes into guest RAM");
    CHECK(m.fmc.fifo_pos == NAND_DEFAULT_PAGE_SIZE,
          "FMC main-data FIFO count did not complete");
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO |
                  S5L_FMC_CONTROL_CLEAR_WRITE_FIFO);
    m.bus.write32(m.bus.ctx, dmac + 0x008u, 1u); /* clear channel 0 TC */

    /* Transfer 2: the 64-byte spare/OOB area, continuing at the same page. */
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_DATA_COUNT,
                  NAND_DEFAULT_SPARE_SIZE - 1u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    m.bus.write32(m.bus.ctx, dmac + 0x100u, fmc + S5L_FMC_REG_FIFO);
    m.bus.write32(m.bus.ctx, dmac + 0x104u, dest + NAND_DEFAULT_PAGE_SIZE);
    m.bus.write32(m.bus.ctx, dmac + 0x108u, 0u);
    m.bus.write32(m.bus.ctx, dmac + 0x10cu,
                  dmac_ctrl | (NAND_DEFAULT_SPARE_SIZE / 4u));
    m.bus.write32(m.bus.ctx, dmac + 0x110u, dmac_cfg);
    CHECK(s5l_pl080_run(&m.dmac[0], &m.bus, NULL, NULL),
          "DMA terminal-count IRQ did not assert for spare data");
    CHECK(memcmp(m.ram + (dest - m.ram_base) + NAND_DEFAULT_PAGE_SIZE,
                 spare, sizeof spare) == 0,
          "DMA did not copy actual NAND OOB bytes into guest RAM");
    CHECK(m.dmac[0].bytes_moved ==
          NAND_DEFAULT_PAGE_SIZE + NAND_DEFAULT_SPARE_SIZE,
          "DMA total byte count did not match main plus OOB transfers");
    CHECK(m.fmc.fifo_pos == NAND_DEFAULT_SPARE_SIZE,
          "FMC OOB FIFO count did not complete");
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO |
                  S5L_FMC_CONTROL_CLEAR_WRITE_FIFO);
    CHECK(m.fmc.page_cursor ==
          NAND_DEFAULT_PAGE_SIZE + NAND_DEFAULT_SPARE_SIZE,
          "two DMA transfers did not consume exactly one NAND page and OOB");
    CHECK(m.fmc.rejected == 0u,
          "valid machine FMC/PL080 transaction was rejected");

    s5l8900_free(&m);
}

static void test_program_and_erase_through_dma(void) {
    s5l8900_t m;
    if (!s5l8900_init(&m, 0x08000000u, 16u << 20)) {
        CHECK(false, "could not initialize machine for NAND write test");
        return;
    }

    const uint32_t fmc = S5L8900_FMC_BASE;
    const uint32_t dmac = S5L8900_DMAC0_BASE;
    const uint32_t source = 0x08020000u;
    const uint32_t page = 91u;
    uint8_t data[NAND_DEFAULT_PAGE_SIZE], spare[NAND_DEFAULT_SPARE_SIZE];
    uint8_t back[NAND_DEFAULT_PAGE_SIZE], spare_back[NAND_DEFAULT_SPARE_SIZE];
    for (unsigned i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(0xf0u ^ (i * 3u));
    for (unsigned i = 0; i < sizeof spare; i++)
        spare[i] = (uint8_t)(0xe0u ^ i);
    memcpy(m.ram + (source - m.ram_base), data, sizeof data);
    memcpy(m.ram + (source - m.ram_base) + sizeof data, spare, sizeof spare);

    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_RESET);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONFIG,
                  S5L_FMC_CONFIG_RESET);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_RESET);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_STATUS, 0xff0u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONFIG,
                  S5L_FMC_CONFIG_BANK0 | S5L_FMC_CONFIG_DMA_ENABLE);

    /* PAGE PROGRAM + five address cycles. */
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_PROGRAM);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_ADDR_COUNT, 4u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_ADDRESS, page << 16);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_ADDRESS1, 0u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_ADDR_START);
    CHECK((m.bus.read32(m.bus.ctx, fmc + S5L_FMC_REG_STATUS) &
           S5L_FMC_STATUS_ADDR_DONE) != 0u,
          "program page address phase did not complete");
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_STATUS,
                  S5L_FMC_STATUS_ADDR_DONE);

    const uint32_t m2p_cfg = 0x00000800u | 0x00008000u | 1u; /* Flow=1: memory -> peripheral */
    const uint32_t m2p_ctrl = (2u << 18) | (2u << 21) |
                              0x04000000u | 0x80000000u;
    m.bus.write32(m.bus.ctx, dmac + 0x030u, 1u);

    /* The main-area write is intentionally checkpointed half-complete. One
     * FIFO word arrives, then the save/restore must retain that buffered word,
     * the remaining DMA count, and the NAND page destination. */
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_DATA_COUNT,
                  NAND_DEFAULT_PAGE_SIZE - 1u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_WRITE_DATA);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_FIFO,
                  (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
                  ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24));
    CHECK(m.fmc.fifo_pos == 4u, "first manual write word did not enter FMC FIFO");

    uint8_t *saved = NULL;
    size_t saved_len = 0;
    snapshot_status_t st = snapshot_save_mem(&m, &saved, &saved_len);
    CHECK(st == SNAP_OK && saved && saved_len != 0u,
          "mid-program FMC write-buffer snapshot could not be saved");
    if (st == SNAP_OK && saved) {
        m.fmc.write_buffer[0] = 0u;
        m.fmc.fifo_pos = 0u;
        m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                      S5L_FMC_COMMAND_PROGRAM_CONFIRM);
        CHECK(nand_sparse_read_page(m.nand, page, back, spare_back) == NAND_OK,
              "could not inspect media after premature program-confirm");
        bool still_erased = true;
        for (unsigned i = 0; i < sizeof back; i++)
            if (back[i] != 0xffu) still_erased = false;
        for (unsigned i = 0; i < sizeof spare_back; i++)
            if (spare_back[i] != 0xffu) still_erased = false;
        CHECK(still_erased,
              "program-confirm must not commit an incomplete FMC write FIFO");
        CHECK(snapshot_load_mem(&m, saved, saved_len) == SNAP_OK,
              "mid-program FMC write-buffer snapshot did not restore");
        CHECK(m.fmc.fifo_pos == 4u && m.fmc.write_buffer[0] == data[0] &&
              m.fmc.write_buffer[3] == data[3],
              "snapshot did not preserve the partially filled NAND write buffer");
    }
    free(saved);

    /* DMA remaining 2,044 main bytes from source+4 into the fixed FMC FIFO. */
    m.bus.write32(m.bus.ctx, dmac + 0x100u, source + 4u);
    m.bus.write32(m.bus.ctx, dmac + 0x104u, fmc + S5L_FMC_REG_FIFO);
    m.bus.write32(m.bus.ctx, dmac + 0x108u, 0u);
    m.bus.write32(m.bus.ctx, dmac + 0x10cu,
                  m2p_ctrl | ((NAND_DEFAULT_PAGE_SIZE - 4u) / 4u));
    m.bus.write32(m.bus.ctx, dmac + 0x110u, m2p_cfg);
    CHECK(s5l_pl080_run(&m.dmac[0], &m.bus, NULL, NULL),
          "PL080 did not finish the NAND main-area write");
    CHECK(m.fmc.fifo_pos == NAND_DEFAULT_PAGE_SIZE,
          "main-area DMA did not fill exactly 2,048 bytes");
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO);
    m.bus.write32(m.bus.ctx, dmac + 0x008u, 1u);

    /* The OOB write is a second, separate 64-byte transfer. */
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_DATA_COUNT,
                  NAND_DEFAULT_SPARE_SIZE - 1u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_WRITE_DATA);
    m.bus.write32(m.bus.ctx, dmac + 0x100u,
                  source + NAND_DEFAULT_PAGE_SIZE);
    m.bus.write32(m.bus.ctx, dmac + 0x104u, fmc + S5L_FMC_REG_FIFO);
    m.bus.write32(m.bus.ctx, dmac + 0x108u, 0u);
    m.bus.write32(m.bus.ctx, dmac + 0x10cu,
                  m2p_ctrl | (NAND_DEFAULT_SPARE_SIZE / 4u));
    m.bus.write32(m.bus.ctx, dmac + 0x110u, m2p_cfg);
    CHECK(s5l_pl080_run(&m.dmac[0], &m.bus, NULL, NULL),
          "PL080 did not finish the NAND OOB write");
    CHECK(m.fmc.fifo_pos == NAND_DEFAULT_SPARE_SIZE,
          "OOB DMA did not fill exactly 64 bytes");
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO);
    m.bus.write32(m.bus.ctx, dmac + 0x008u, 1u);
    CHECK(m.fmc.page_cursor ==
          NAND_DEFAULT_PAGE_SIZE + NAND_DEFAULT_SPARE_SIZE,
          "FMC write cursor did not reach the end of main plus OOB");

    /* Program-confirm is the only point where raw NAND is changed. */
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_PROGRAM_CONFIRM);
    /* nand_wait_status_ready() disables the DMA-enable bit for polling. */
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONFIG,
                  S5L_FMC_CONFIG_BANK0);
    CHECK(nand_sparse_read_page(m.nand, page, back, spare_back) == NAND_OK,
          "could not read back the programmed NAND page");
    CHECK(memcmp(back, data, sizeof data) == 0,
          "program-confirm did not commit the DMA main-area bytes");
    CHECK(memcmp(spare_back, spare, sizeof spare) == 0,
          "program-confirm did not commit the DMA OOB bytes");

    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_STATUS);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_DATA_COUNT, 0u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    CHECK((m.bus.read32(m.bus.ctx, fmc + S5L_FMC_REG_FIFO) & 0xffu) ==
          S5L_FMC_READY_STATUS,
          "successful NAND program did not report ready status");
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_READ0);

    /* Block erase is a separate row-address transaction and erases the whole
     * NAND block containing the page, reclaiming its sparse page allocation. */
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONFIG,
                  S5L_FMC_CONFIG_BANK0);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_BLOCK_ERASE);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_ADDR_COUNT, 2u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_ADDRESS, page);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_ADDRESS1, 0x5au);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_ADDR_START);
    CHECK((m.bus.read32(m.bus.ctx, fmc + S5L_FMC_REG_STATUS) &
           S5L_FMC_STATUS_ADDR_DONE) != 0u,
          "block-erase address phase did not complete");
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_STATUS,
                  S5L_FMC_STATUS_ADDR_DONE);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_ERASE_CONFIRM);
    CHECK(nand_sparse_allocated_pages(m.nand) == 0u,
          "erase-confirm did not reclaim the programmed sparse page");
    CHECK(nand_sparse_read_page(m.nand, page, back, spare_back) == NAND_OK,
          "read after NAND block erase failed");
    bool erased = true;
    for (unsigned i = 0; i < sizeof back; i++)
        if (back[i] != 0xffu) erased = false;
    for (unsigned i = 0; i < sizeof spare_back; i++)
        if (spare_back[i] != 0xffu) erased = false;
    CHECK(erased, "block erase did not restore main plus OOB to all ones");

    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_STATUS);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_DATA_COUNT, 0u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    CHECK((m.bus.read32(m.bus.ctx, fmc + S5L_FMC_REG_FIFO) & 0xffu) ==
          S5L_FMC_READY_STATUS,
          "successful block erase did not report ready status");
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_READ0);

    /* A bad-block erase completes its command path but reports NAND FAIL in
     * the status byte; it must not be mistaken for an FMC protocol rejection. */
    nand_sparse_mark_bad(m.nand, page / NAND_DEFAULT_PAGES_PER_BLOCK);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONFIG,
                  S5L_FMC_CONFIG_BANK0);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_BLOCK_ERASE);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_ADDR_COUNT, 2u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_ADDRESS, page);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_ADDRESS1, 0x5au);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_ADDR_START);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_STATUS,
                  S5L_FMC_STATUS_ADDR_DONE);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_ERASE_CONFIRM);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_STATUS);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_DATA_COUNT, 0u);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    CHECK((m.bus.read32(m.bus.ctx, fmc + S5L_FMC_REG_FIFO) & 0xffu) ==
          (S5L_FMC_READY_STATUS | 1u),
          "bad-block erase did not report NAND FAIL status");
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO);
    m.bus.write32(m.bus.ctx, fmc + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_READ0);

    CHECK(m.fmc.rejected == 0u,
          "valid NAND program/erase transaction was rejected");
    s5l8900_free(&m);
}

static void test_program_buffer_preserves_cleared_nand_bits(void) {
    nand_sparse_t nand;
    CHECK(make_nand(&nand), "could not allocate sparse NAND");
    const uint32_t page = 17u;
    uint8_t original[NAND_DEFAULT_PAGE_SIZE];
    uint8_t original_oob[NAND_DEFAULT_SPARE_SIZE];
    uint8_t back[NAND_DEFAULT_PAGE_SIZE];
    uint8_t back_oob[NAND_DEFAULT_SPARE_SIZE];
    memset(original, 0xf0, sizeof original);
    memset(original_oob, 0xe0, sizeof original_oob);
    CHECK(nand_sparse_program_page(&nand, page, original, original_oob) == NAND_OK,
          "could not seed previously programmed NAND page");

    s5l_fmc_t f = {0};
    prepare_bank(&f, &nand);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_STATUS, 0xff0u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_BANK0);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_PROGRAM);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_ADDR_COUNT, 4u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_ADDRESS, page << 16);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_ADDRESS1, 0u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_ADDR_START);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_STATUS,
                  S5L_FMC_STATUS_ADDR_DONE);

    /* Attempt to program all 1s over a page whose bits are already cleared.
     * Real NAND leaves those cleared bits alone instead of raising them. */
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_DATA_COUNT,
                  NAND_DEFAULT_PAGE_SIZE - 1u);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_WRITE_DATA);
    for (unsigned i = 0; i < NAND_DEFAULT_PAGE_SIZE / 4u; i++)
        s5l_fmc_write(&f, &nand, S5L_FMC_REG_FIFO, 0xffffffffu);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_PROGRAM_CONFIRM);

    CHECK(nand_sparse_read_page(&nand, page, back, back_oob) == NAND_OK,
          "could not read NAND after repeat programming");
    CHECK(memcmp(back, original, sizeof original) == 0,
          "programming 1s over 0s must not set cleared NAND bits");
    CHECK(memcmp(back_oob, original_oob, sizeof original_oob) == 0,
          "untouched OOB bytes must remain unchanged");
    CHECK(f.page_status == S5L_FMC_READY_STATUS,
          "legal repeat programming should report ready");
    CHECK(f.rejected == 0u,
          "legal 1-to-0 staging must not be treated as a program error");
    nand_sparse_free(&nand);
}

static void prepare_completed_page_read(s5l_fmc_t *f,
                                       nand_sparse_t *nand) {
    prepare_bank(f, nand);
    s5l_fmc_write(f, nand, S5L_FMC_REG_STATUS, 0xff0u);
    s5l_fmc_write(f, nand, S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_BANK0);
    s5l_fmc_write(f, nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ0);
    s5l_fmc_write(f, nand, S5L_FMC_REG_ADDR_COUNT, 4u);
    s5l_fmc_write(f, nand, S5L_FMC_REG_ADDRESS, 0u);
    s5l_fmc_write(f, nand, S5L_FMC_REG_ADDRESS1, 0u);
    s5l_fmc_write(f, nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_ADDR_START);
    s5l_fmc_write(f, nand, S5L_FMC_REG_STATUS,
                  S5L_FMC_STATUS_ADDR_DONE);
    s5l_fmc_write(f, nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ_START);
    s5l_fmc_write(f, nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_STATUS);
    s5l_fmc_write(f, nand, S5L_FMC_REG_DATA_COUNT, 0u);
    s5l_fmc_write(f, nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    (void)s5l_fmc_read(f, nand, S5L_FMC_REG_FIFO);
    s5l_fmc_write(f, nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO);
    s5l_fmc_write(f, nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ0);
    s5l_fmc_write(f, nand, S5L_FMC_REG_DATA_COUNT, 3u);
    s5l_fmc_write(f, nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    (void)s5l_fmc_read(f, nand, S5L_FMC_REG_FIFO);
    s5l_fmc_write(f, nand, S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO |
                  S5L_FMC_CONTROL_CLEAR_WRITE_FIFO);
}

static void test_read_to_program_and_erase_transitions(void) {
    nand_sparse_t nand;
    CHECK(make_nand(&nand), "could not allocate NAND");
    s5l_fmc_t f = {0};

    prepare_completed_page_read(&f, &nand);
    CHECK(f.phase == S5L_FMC_PHASE_PAGE_READ_ARMED &&
          f.fifo_kind == S5L_FMC_FIFO_NONE,
          "read page must return to an idle FIFO state before next operation");
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_PROGRAM);
    CHECK(f.phase == S5L_FMC_PHASE_PAGE_PROGRAM_ADDRESS_COMMAND &&
          f.page_operation == S5L_FMC_OP_PROGRAM,
          "program must be accepted directly after a completed page read");

    prepare_completed_page_read(&f, &nand);
    s5l_fmc_write(&f, &nand, S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_BLOCK_ERASE);
    CHECK(f.phase == S5L_FMC_PHASE_PAGE_ERASE_ADDRESS_COMMAND &&
          f.page_operation == S5L_FMC_OP_ERASE,
          "block erase must be accepted directly after a completed page read");
    CHECK(f.rejected == 0u,
          "valid read-to-program/erase transitions must not be rejected");
    nand_sparse_free(&nand);
}

static void test_snapshot_rejects_different_nand_media(void) {
    s5l8900_t m;
    if (!s5l8900_init(&m, 0x08000000u, 16u << 20)) {
        CHECK(false, "could not initialize NAND snapshot identity machine");
        return;
    }

    uint8_t *saved = NULL;
    size_t saved_len = 0u;
    m.cpu.r[0] = 0x11223344u;
    CHECK(snapshot_save_mem(&m, &saved, &saved_len) == SNAP_OK &&
          saved != NULL, "could not save erased-media checkpoint");
    if (!saved) {
        s5l8900_free(&m);
        return;
    }

    uint8_t changed[NAND_DEFAULT_PAGE_SIZE];
    memset(changed, 0x7e, sizeof changed);
    CHECK(nand_sparse_program_page(m.nand, 19u, changed, NULL) == NAND_OK,
          "could not mutate NAND after checkpoint");
    m.cpu.r[0] = 0xaabbccddu;

    CHECK(snapshot_load_mem(&m, saved, saved_len) == SNAP_ERR_GEOMETRY,
          "checkpoint with a different NAND image must be refused");
    CHECK(m.cpu.r[0] == 0xaabbccddu,
          "NAND identity rejection must happen before CPU state is modified");

    free(saved);
    s5l8900_free(&m);
}

static void test_machine_mmio_and_snapshot(void) {
    s5l8900_t m;
    if (!s5l8900_init(&m, 0x08000000u, 16u << 20)) {
        CHECK(false, "could not initialize machine for FMC bus test");
        return;
    }
    CHECK(m.nand != NULL && nand_sparse_total_pages(m.nand) == 2097152u,
          "machine must attach the two-bank NAND geometry");
    const uint32_t base = S5L8900_FMC_BASE;
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_CONTROL, S5L_FMC_CONTROL_RESET);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_RESET);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_RESET);
    CHECK(m.bus.read32(m.bus.ctx, base + S5L_FMC_REG_STATUS) ==
          (S5L_FMC_STATUS_BANK0_READY | S5L_FMC_STATUS_BANK1_READY),
          "machine bus did not route two-bank NAND reset status");

    uint8_t seed[NAND_DEFAULT_PAGE_SIZE];
    memset(seed, 0x3c, sizeof seed);
    CHECK(nand_sparse_program_page(m.nand, 3u, seed, NULL) == NAND_OK,
          "could not seed machine NAND");
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_STATUS, 0xff0u);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_BANK0);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ0);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_ADDR_COUNT, 4u);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_ADDRESS, 3u << 16);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_ADDRESS1, 0u);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_ADDR_START);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_STATUS,
                  S5L_FMC_STATUS_ADDR_DONE);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_COMMAND,
                  S5L_FMC_COMMAND_READ_START);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_STATUS);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_DATA_COUNT, 0u);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    (void)m.bus.read32(m.bus.ctx, base + S5L_FMC_REG_FIFO);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_CLEAR_READ_FIFO);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ0);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_DATA_COUNT, 3u);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_DATA_BASIC);
    uint8_t *saved = NULL;
    size_t saved_len = 0;
    snapshot_status_t st = snapshot_save_mem(&m, &saved, &saved_len);
    CHECK(st == SNAP_OK && saved && saved_len != 0u,
          "FMC machine state did not save to a checkpoint");
    if (st == SNAP_OK && saved) {
        CHECK(m.bus.read32(m.bus.ctx, base + S5L_FMC_REG_FIFO) == 0x3c3c3c3cu,
              "pre-restore machine FMC FIFO returned wrong page bytes");
        m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_CONTROL,
                      S5L_FMC_CONTROL_RESET);
        CHECK(snapshot_load_mem(&m, saved, saved_len) == SNAP_OK,
              "FMC machine state did not restore from a checkpoint");
        CHECK(m.bus.read32(m.bus.ctx, base + S5L_FMC_REG_STATUS) ==
              S5L_FMC_STATUS_DATA_READY,
              "checkpoint did not preserve in-flight NAND FIFO status");
        CHECK(m.bus.read32(m.bus.ctx, base + S5L_FMC_REG_FIFO) ==
              0x3c3c3c3cu,
              "checkpoint did not preserve the unread NAND FIFO word");
    }
    free(saved);
    s5l8900_free(&m);
}

int main(void) {
    test_controller_reset_self_clears_and_empty_device();
    test_two_bank_reset_and_read_id();
    test_data_count_overflow_fails_closed();
    test_page_and_oob_fifo_reads();
    test_bank_one_maps_to_second_half();
    test_page_read_uses_machine_dma_fifo();
    test_program_and_erase_through_dma();
    test_program_buffer_preserves_cleared_nand_bits();
    test_read_to_program_and_erase_transitions();
    test_snapshot_rejects_different_nand_media();
    test_machine_mmio_and_snapshot();
    printf("FMC + NAND: %u passed, %u failed\n", passed, failed);
    return failed ? 1 : 0;
}
