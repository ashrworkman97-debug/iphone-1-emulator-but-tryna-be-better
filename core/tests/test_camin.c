/*
 * S5L8900 CAMIN register aperture tests.
 *
 * These tests pin the recovered 1A543a MMIO window and make sure register
 * programming is no longer dropped as an unmapped access. They do not claim
 * that pixel DMA or capture-completion interrupts are implemented.
 */
#include "board.h"
#include "snapshot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned passed, failed;
#define CHECK(condition, ...) do { \
    if (condition) passed++; \
    else { failed++; printf("  FAIL %s:%d: ", __func__, __LINE__); \
           printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static bool setup_m68(s5l8900_t *machine) {
    const s5l_board_t *board = s5l_board_find("m68");
    return board && s5l_board_init(board, machine, 1u << 16);
}

static void test_camin_window_and_registers(void) {
    s5l8900_t machine;
    memset(&machine, 0, sizeof machine);
    if (!setup_m68(&machine)) {
        CHECK(false, "could not initialize M68 board");
        s5l8900_free(&machine);
        return;
    }

    const s5l_window_t *conflict =
        s5l8900_ram_conflict(S5L8900_CAMIN_BASE, S5L8900_DEV_SIZE);
    CHECK(conflict && conflict->base == S5L8900_CAMIN_BASE,
          "CAMIN is absent from the SoC device windows");

    s5l_window_t windows[64];
    unsigned count = s5l8900_windows(&machine, windows, 64u);
    bool found = false;
    for (unsigned i = 0; i < count && i < 64u; i++) {
        if (windows[i].base == S5L8900_CAMIN_BASE &&
            windows[i].size == S5L8900_DEV_SIZE &&
            strcmp(windows[i].name, "camin") == 0)
            found = true;
    }
    CHECK(found, "CAMIN window was not named in the live machine map");

    static const struct { uint32_t off, value; } samples[] = {
        {0x000u, 0x39701000u},
        {0x004u, 0xf000f000u},
        {0x008u, 0x00000028u},
        {0x064u, 0x10203040u},
        {0x0b8u, 0x50607080u},
        {0x0c0u, 0x80000000u},
        {0x0fcu, 0x00000001u},
        {0x128u, 0x00000021u},
        {0x15cu, 0x00000100u}
    };
    uint64_t unmapped_reads = machine.unmapped_reads;
    uint64_t unmapped_writes = machine.unmapped_writes;
    for (unsigned i = 0; i < sizeof samples / sizeof samples[0]; i++) {
        machine.bus.write32(machine.bus.ctx,
            S5L8900_CAMIN_BASE + samples[i].off, samples[i].value);
        uint32_t actual = machine.bus.read32(machine.bus.ctx,
            S5L8900_CAMIN_BASE + samples[i].off);
        CHECK(actual == samples[i].value,
              "CAMIN +%03x read %08x, expected %08x",
              samples[i].off, actual, samples[i].value);
    }
    CHECK(machine.unmapped_reads == unmapped_reads &&
          machine.unmapped_writes == unmapped_writes,
          "known CAMIN accesses fell through to the unmapped bus");
    CHECK(machine.camin.reads == sizeof samples / sizeof samples[0] &&
          machine.camin.writes == sizeof samples / sizeof samples[0],
          "CAMIN counters reads=%llu writes=%llu",
          (unsigned long long)machine.camin.reads,
          (unsigned long long)machine.camin.writes);

    /* The recovered driver touches through +0x15c. The rest of the declared
     * 4 KiB resource is deliberately counted as unknown, not made up. */
    machine.bus.write32(machine.bus.ctx,
                        S5L8900_CAMIN_BASE + 0x160u, 0xfeedfaceu);
    CHECK(machine.bus.read32(machine.bus.ctx,
                             S5L8900_CAMIN_BASE + 0x160u) == 0u,
          "unknown CAMIN register returned invented data");
    CHECK(machine.camin.unknown_reads == 1u &&
          machine.camin.unknown_writes == 1u &&
          machine.camin.unknown_off_count == 1u &&
          machine.camin.unknown_off[0] == 0x160u,
          "unknown CAMIN access was not recorded");

    s5l8900_free(&machine);
}

static void test_camin_registers_survive_snapshot(void) {
    s5l8900_t source, restored;
    memset(&source, 0, sizeof source);
    memset(&restored, 0, sizeof restored);
    bool source_ok = setup_m68(&source);
    bool restored_ok = setup_m68(&restored);
    CHECK(source_ok, "source M68 initialization failed");
    CHECK(restored_ok, "restore M68 initialization failed");
    if (!source_ok || !restored_ok) {
        s5l8900_free(&source);
        s5l8900_free(&restored);
        return;
    }

    source.bus.write32(source.bus.ctx, S5L8900_CAMIN_BASE + 0x04u, 0xf000f000u);
    source.bus.write32(source.bus.ctx, S5L8900_CAMIN_BASE + 0x64u, 0x12345678u);
    source.bus.write32(source.bus.ctx, S5L8900_CAMIN_BASE + 0xb8u, 0x90abcdefu);
    source.bus.write32(source.bus.ctx, S5L8900_CAMIN_BASE + 0x15cu, 0x100u);
    source.bus.read32(source.bus.ctx, S5L8900_CAMIN_BASE + 0x160u);

    uint8_t *bytes = NULL;
    size_t length = 0u;
    snapshot_status_t status = snapshot_save_mem(&source, &bytes, &length);
    CHECK(status == SNAP_OK, "CAMIN snapshot save failed: %s",
          snapshot_strerror(status));
    if (status == SNAP_OK) {
        status = snapshot_load_mem(&restored, bytes, length);
        CHECK(status == SNAP_OK, "CAMIN snapshot restore failed: %s",
              snapshot_strerror(status));
    }
    free(bytes);

    if (status == SNAP_OK) {
        static const struct { uint32_t off, value; } expected[] = {
            {0x004u, 0xf000f000u},
            {0x064u, 0x12345678u},
            {0x0b8u, 0x90abcdefu},
            {0x15cu, 0x00000100u}
        };
        for (unsigned i = 0; i < sizeof expected / sizeof expected[0]; i++) {
            uint32_t actual = restored.bus.read32(restored.bus.ctx,
                S5L8900_CAMIN_BASE + expected[i].off);
            CHECK(actual == expected[i].value,
                  "restored CAMIN +%03x=%08x, expected %08x",
                  expected[i].off, actual, expected[i].value);
        }
        CHECK(restored.camin.unknown_reads == 1u &&
              restored.camin.unknown_off_count == 1u &&
              restored.camin.unknown_off[0] == 0x160u,
              "CAMIN unknown-access diagnostics did not survive snapshot");
    }

    s5l8900_free(&source);
    s5l8900_free(&restored);
}

int main(void) {
    test_camin_window_and_registers();
    test_camin_registers_survive_snapshot();
    printf("CAMIN: %u passed, %u failed\n", passed, failed);
    return failed ? 1 : 0;
}
