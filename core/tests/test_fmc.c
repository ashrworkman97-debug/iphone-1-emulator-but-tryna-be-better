#include "fmc.h"
#include "soc.h"
#include "snapshot.h"
#include <stdio.h>
#include <stdlib.h>

static unsigned passed, failed;
#define CHECK(c, msg) do { \
    if (c) passed++; else { failed++; printf("FAIL %s:%d: %s\n", __func__, __LINE__, msg); } \
} while (0)

static void prepare_bank(s5l_fmc_t *f) {
    s5l_fmc_reset(f);
    s5l_fmc_write(f, S5L_FMC_REG_CONTROL, S5L_FMC_CONTROL_RESET);
    s5l_fmc_write(f, S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_RESET);
    s5l_fmc_write(f, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_RESET);
}

static void test_controller_reset_self_clears(void) {
    s5l_fmc_t f = {0};
    s5l_fmc_write(&f, S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_RESET);
    s5l_fmc_write(&f, S5L_FMC_REG_CONTROL, S5L_FMC_CONTROL_RESET);
    CHECK(s5l_fmc_read(&f, S5L_FMC_REG_CONTROL) == 0u,
          "controller reset must clear the self-clearing reset request");
    CHECK(s5l_fmc_read(&f, S5L_FMC_REG_STATUS) == 0u,
          "controller reset must clear stale status");
    CHECK(f.config == 0u && f.selected_bank == 0xffu,
          "controller reset must clear configuration and bank selection");
}

static void test_bank_reset_status_and_w1c(void) {
    s5l_fmc_t f = {0};
    prepare_bank(&f);
    CHECK(s5l_fmc_read(&f, S5L_FMC_REG_STATUS) == S5L_FMC_STATUS_BANK0_READY,
          "NAND reset should report the measured bank-0 ready bit");
    s5l_fmc_write(&f, S5L_FMC_REG_STATUS, 0xff0u);
    CHECK(s5l_fmc_read(&f, S5L_FMC_REG_STATUS) == 0u,
          "bank-ready status should acknowledge with W1C");
}

static void test_real_read_id_sequence(void) {
    s5l_fmc_t f = {0};
    prepare_bank(&f);
    CHECK(s5l_fmc_read(&f, S5L_FMC_REG_STATUS) == S5L_FMC_STATUS_BANK0_READY,
          "bank 0 was not discovered");
    s5l_fmc_write(&f, S5L_FMC_REG_STATUS, 0xff0u);
    s5l_fmc_write(&f, S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_BANK0);
    s5l_fmc_write(&f, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ_ID);
    s5l_fmc_write(&f, S5L_FMC_REG_ADDR_COUNT, 0u);
    s5l_fmc_write(&f, S5L_FMC_REG_ADDRESS, 0u);
    s5l_fmc_write(&f, S5L_FMC_REG_CONTROL, S5L_FMC_CONTROL_ADDR_START);
    CHECK(s5l_fmc_read(&f, S5L_FMC_REG_STATUS) == S5L_FMC_STATUS_ADDR_DONE,
          "READ ID address phase did not complete");
    s5l_fmc_write(&f, S5L_FMC_REG_STATUS, S5L_FMC_STATUS_ADDR_DONE);
    s5l_fmc_write(&f, S5L_FMC_REG_DATA_COUNT, 3u);
    s5l_fmc_write(&f, S5L_FMC_REG_CONTROL, S5L_FMC_CONTROL_READ_ID);
    CHECK(s5l_fmc_read(&f, S5L_FMC_REG_STATUS) == S5L_FMC_STATUS_DATA_READY,
          "READ ID data phase did not complete");
    CHECK(s5l_fmc_read(&f, S5L_FMC_REG_FIFO) == S5L_FMC_NAND_ID,
          "READ ID returned the wrong four bytes");
    s5l_fmc_write(&f, S5L_FMC_REG_STATUS, S5L_FMC_STATUS_DATA_READY);
    CHECK(s5l_fmc_read(&f, S5L_FMC_REG_STATUS) == 0u,
          "data-ready status did not acknowledge");
    CHECK(f.rejected == 0u, "valid reset/READ ID sequence was rejected");
}

static void test_invalid_sequence_fails_closed(void) {
    s5l_fmc_t f = {0};
    s5l_fmc_write(&f, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ_ID);
    s5l_fmc_write(&f, S5L_FMC_REG_CONTROL, S5L_FMC_CONTROL_ADDR_START);
    s5l_fmc_write(&f, S5L_FMC_REG_CONTROL, S5L_FMC_CONTROL_READ_ID);
    CHECK((s5l_fmc_read(&f, S5L_FMC_REG_STATUS) &
           (S5L_FMC_STATUS_ADDR_DONE | S5L_FMC_STATUS_DATA_READY)) == 0u,
          "unsupported sequence must not claim transfer completion");
    CHECK(f.rejected >= 3u, "unsupported operations should be counted");
    CHECK(s5l_fmc_read(&f, S5L_FMC_REG_FIFO) == 0xffffffffu,
          "empty NAND data bus should read high");
}

static void test_reset_aborts_inflight_read(void) {
    s5l_fmc_t f = {0};
    prepare_bank(&f);
    s5l_fmc_write(&f, S5L_FMC_REG_STATUS, 0xff0u);
    s5l_fmc_write(&f, S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_BANK0);
    s5l_fmc_write(&f, S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ_ID);
    s5l_fmc_write(&f, S5L_FMC_REG_ADDR_COUNT, 0u);
    s5l_fmc_write(&f, S5L_FMC_REG_ADDRESS, 0u);
    s5l_fmc_write(&f, S5L_FMC_REG_CONTROL, S5L_FMC_CONTROL_ADDR_START);
    s5l_fmc_write(&f, S5L_FMC_REG_STATUS, S5L_FMC_STATUS_ADDR_DONE);
    s5l_fmc_write(&f, S5L_FMC_REG_DATA_COUNT, 3u);
    s5l_fmc_write(&f, S5L_FMC_REG_CONTROL, S5L_FMC_CONTROL_READ_ID);
    s5l_fmc_write(&f, S5L_FMC_REG_CONTROL, S5L_FMC_CONTROL_RESET);
    CHECK(s5l_fmc_read(&f, S5L_FMC_REG_STATUS) == 0u,
          "reset must discard pending transfer status");
    CHECK(s5l_fmc_read(&f, S5L_FMC_REG_FIFO) == 0xffffffffu,
          "reset must discard pending FIFO data");
}

static void test_machine_mmio_and_snapshot(void) {
    s5l8900_t m;
    if (!s5l8900_init_soc(&m, 0x08000000u, 16u << 20)) {
        CHECK(false, "could not initialize machine for FMC bus test");
        return;
    }
    const uint32_t base = S5L8900_FMC_BASE;
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_CONTROL, S5L_FMC_CONTROL_RESET);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_RESET);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_RESET);
    CHECK(m.bus.read32(m.bus.ctx, base + S5L_FMC_REG_STATUS) ==
          S5L_FMC_STATUS_BANK0_READY, "machine bus did not route FMC reset status");

    uint8_t *saved = NULL;
    size_t saved_len = 0;
    snapshot_status_t st = snapshot_save_mem(&m, &saved, &saved_len);
    CHECK(st == SNAP_OK && saved && saved_len != 0u,
          "FMC machine state did not save to a checkpoint");
    if (st == SNAP_OK && saved) {
        m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_STATUS, 0xff0u);
        CHECK(snapshot_load_mem(&m, saved, saved_len) == SNAP_OK,
              "FMC machine state did not restore from a checkpoint");
        CHECK(m.bus.read32(m.bus.ctx, base + S5L_FMC_REG_STATUS) ==
              S5L_FMC_STATUS_BANK0_READY,
              "checkpoint did not preserve FMC status");
    }
    free(saved);

    /* Continue the unchanged register sequence and checkpoint with the ID
     * sitting unread in the data FIFO. Restore must preserve both the status
     * latch and the exact next word the guest is waiting to consume. */
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_STATUS, 0xff0u);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_CONFIG, S5L_FMC_CONFIG_BANK0);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_COMMAND, S5L_FMC_COMMAND_READ_ID);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_ADDR_COUNT, 0u);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_ADDRESS, 0u);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_ADDR_START);
    CHECK(m.bus.read32(m.bus.ctx, base + S5L_FMC_REG_STATUS) ==
          S5L_FMC_STATUS_ADDR_DONE, "machine FMC address phase failed");
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_STATUS,
                  S5L_FMC_STATUS_ADDR_DONE);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_DATA_COUNT, 3u);
    m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_CONTROL,
                  S5L_FMC_CONTROL_READ_ID);
    CHECK(m.bus.read32(m.bus.ctx, base + S5L_FMC_REG_STATUS) ==
          S5L_FMC_STATUS_DATA_READY, "machine FMC data phase failed");

    saved = NULL;
    saved_len = 0;
    st = snapshot_save_mem(&m, &saved, &saved_len);
    CHECK(st == SNAP_OK && saved && saved_len != 0u,
          "mid-READ-ID snapshot could not be saved");
    if (st == SNAP_OK && saved) {
        CHECK(m.bus.read32(m.bus.ctx, base + S5L_FMC_REG_FIFO) ==
              S5L_FMC_NAND_ID, "pre-restore READ ID FIFO returned wrong data");
        m.bus.write32(m.bus.ctx, base + S5L_FMC_REG_STATUS,
                      S5L_FMC_STATUS_DATA_READY);
        CHECK(snapshot_load_mem(&m, saved, saved_len) == SNAP_OK,
              "mid-READ-ID snapshot did not restore");
        CHECK(m.bus.read32(m.bus.ctx, base + S5L_FMC_REG_STATUS) ==
              S5L_FMC_STATUS_DATA_READY,
              "mid-READ-ID status was not restored");
        CHECK(m.bus.read32(m.bus.ctx, base + S5L_FMC_REG_FIFO) ==
              S5L_FMC_NAND_ID,
              "restored READ ID FIFO did not return the pending ID word");
    }
    free(saved);
    s5l8900_free(&m);
}

int main(void) {
    test_controller_reset_self_clears();
    test_bank_reset_status_and_w1c();
    test_real_read_id_sequence();
    test_invalid_sequence_fails_closed();
    test_reset_aborts_inflight_read();
    test_machine_mmio_and_snapshot();
    printf("FMC: %u passed, %u failed\n", passed, failed);
    return failed ? 1 : 0;
}
