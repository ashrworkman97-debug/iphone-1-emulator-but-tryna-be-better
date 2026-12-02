/*
 * MT9D112 camera sensor: register-level I2C and snapshot tests.
 */
#include "board.h"
#include "snapshot.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int passed, failed;
#define CHECK(c, ...) do { \
    if (c) passed++; \
    else { failed++; printf("  FAIL %s:%d: ", __func__, __LINE__); \
           printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static void expect_event(s5l_i2c_t *bus, uint32_t event) {
    uint32_t pending = s5l_i2c_read(bus, I2C_INT);
    CHECK((pending & event) != 0u, "I2C pending=%08x missing=%08x", pending, event);
    s5l_i2c_write(bus, I2C_INT, event);
}

static void begin_transaction(s5l_i2c_t *bus, uint8_t address, bool read) {
    uint32_t mode = read ? I2C_STAT_MODE_MRX : I2C_STAT_MODE_MTX;
    s5l_i2c_write(bus, I2C_STAT, mode | I2C_STAT_ENABLE);
    s5l_i2c_write(bus, I2C_DS, (uint32_t)address << 1);
    s5l_i2c_write(bus, I2C_STAT, mode | I2C_STAT_ENABLE | I2C_STAT_START);
    expect_event(bus, I2C_INT_BYTE);
}

static void send_byte(s5l_i2c_t *bus, uint8_t byte) {
    s5l_i2c_write(bus, I2C_DS, byte);
    s5l_i2c_write(bus, I2C_CON, I2C_CON_ACKEN | I2C_CON_RESUME);
    expect_event(bus, I2C_INT_BYTE);
}

static void stop_transaction(s5l_i2c_t *bus) {
    s5l_i2c_write(bus, I2C_STAT, I2C_STAT_MODE_MRX | I2C_STAT_ENABLE);
    expect_event(bus, I2C_INT_STOP);
}

static void set_pointer(s5l_i2c_t *bus, uint16_t reg) {
    begin_transaction(bus, MT9D112_I2C_ADDR, false);
    send_byte(bus, (uint8_t)(reg >> 8));
    send_byte(bus, (uint8_t)reg);
    stop_transaction(bus);
}

static void write_word(s5l_i2c_t *bus, uint16_t reg, uint16_t value) {
    begin_transaction(bus, MT9D112_I2C_ADDR, false);
    send_byte(bus, (uint8_t)(reg >> 8));
    send_byte(bus, (uint8_t)reg);
    send_byte(bus, (uint8_t)(value >> 8));
    send_byte(bus, (uint8_t)value);
    stop_transaction(bus);
}

static void read_bytes(s5l_i2c_t *bus, uint16_t reg, uint8_t *out, unsigned count) {
    set_pointer(bus, reg);
    begin_transaction(bus, MT9D112_I2C_ADDR, true);
    for (unsigned i = 0; i < count; i++) {
        uint32_t con = I2C_CON_RESUME;
        if (i + 1u < count) con |= I2C_CON_ACKEN;
        s5l_i2c_write(bus, I2C_CON, con);
        expect_event(bus, I2C_INT_BYTE);
        out[i] = (uint8_t)s5l_i2c_read(bus, I2C_DS);
    }
    stop_transaction(bus);
}

static uint16_t read_word(s5l_i2c_t *bus, uint16_t reg) {
    uint8_t out[2] = {0};
    read_bytes(bus, reg, out, sizeof out);
    return (uint16_t)((uint16_t)out[0] << 8) | out[1];
}

static bool setup_m68(s5l8900_t *machine) {
    const s5l_board_t *board = s5l_board_find("m68");
    return board && s5l_board_init(board, machine, 1u << 16);
}

static void gpio_fsel(s5l8900_t *machine, unsigned group, unsigned bit,
                       unsigned function) {
    uint32_t value = (group << 16) | (bit << 8) | function;
    machine->bus.write32(machine->bus.ctx,
                         S5L8900_GPIO_BASE + S5L_GPIO_FSEL, value);
}

static void camera_power_up(s5l8900_t *machine) {
    /* /arm-io/camin lists four clock gates. OpeniBoot's clock_gate_switch()
     * selects CL2_GATES for these IDs, with a cleared bit meaning ON. */
    uint32_t gates = machine->bus.read32(machine->bus.ctx,
                         S5L8900_CLOCK_BASE + S5L8900_CLOCK_CL2_GATES);
    machine->bus.write32(machine->bus.ctx,
                         S5L8900_CLOCK_BASE + S5L8900_CLOCK_CL2_GATES,
                         gates & ~MT9D112_CLOCK_GATE_MASK);
    /* The iPhone device tree assigns power-domain 3 to camin@1700000.
     * ONCTRL uses write-one-to-clear to ungate that domain. */
    machine->bus.write32(machine->bus.ctx,
                         S5L8900_POWER_BASE + POWER_ONCTRL,
                         MT9D112_POWER_MASK);
    /* OpeniBoot's original S5L8900 camera_setup() sequence:
     * MCLK alternate function, sensor GPIO power on, standby asserted, reset asserted,
     * then release standby/reset. The original bootloader waits 1 ms at each
     * transition; the guest owns those delays, so this register-level test
     * exercises the same pin order without sleeping the host. */
    gpio_fsel(machine, MT9D112_GPIO_MCLK >> 8u,
              MT9D112_GPIO_MCLK & 0xffu, 0x02u);
    gpio_fsel(machine, MT9D112_GPIO_POWER_ON >> 8u,
              MT9D112_GPIO_POWER_ON & 0xffu, 0x0fu);
    gpio_fsel(machine, MT9D112_GPIO_STANDBY >> 8u,
              MT9D112_GPIO_STANDBY & 0xffu, 0x0fu);
    gpio_fsel(machine, MT9D112_GPIO_RESET >> 8u,
              MT9D112_GPIO_RESET & 0xffu, 0x0eu);
    gpio_fsel(machine, MT9D112_GPIO_STANDBY >> 8u,
              MT9D112_GPIO_STANDBY & 0xffu, 0x0eu);
    gpio_fsel(machine, MT9D112_GPIO_RESET >> 8u,
              MT9D112_GPIO_RESET & 0xffu, 0x0fu);
}

static void test_real_sensor_is_attached_on_i2c1(void) {
    s5l8900_t machine;
    memset(&machine, 0, sizeof machine);
    if (!setup_m68(&machine)) {
        CHECK(false, "could not initialize M68 board");
        s5l8900_free(&machine);
        return;
    }
    if (!machine.camera_sensor) {
        CHECK(false, "M68 board did not attach camera sensor");
        s5l8900_free(&machine);
        return;
    }
    CHECK(machine.i2c[1].slave_count == 1u, "I2C1 slave count=%u", machine.i2c[1].slave_count);
    CHECK(machine.i2c[1].slaves[0].addr == MT9D112_I2C_ADDR,
          "sensor address=%02x", machine.i2c[1].slaves[0].addr);
    CHECK(machine.i2c[1].slaves[0].ctx == machine.camera_sensor,
          "I2C callback does not point at this machine's sensor");
    CHECK(!machine.camera_sensor->domain_on &&
          !machine.camera_sensor->clock_gates_on &&
          !s5l_mt9d112_ready(machine.camera_sensor),
          "camera domain, clocks, or sensor were on before camera power-up");
    begin_transaction(&machine.i2c[1], MT9D112_I2C_ADDR, false);
    CHECK(machine.i2c[1].nak, "unpowered camera sensor ACKed its address");
    machine.bus.write32(machine.bus.ctx, S5L8900_I2C1_BASE + I2C_STAT,
                        I2C_STAT_MODE_MRX | I2C_STAT_ENABLE);
    machine.bus.write32(machine.bus.ctx, S5L8900_I2C1_BASE + I2C_INT,
                        I2C_INT_ALL);
    camera_power_up(&machine);
    CHECK(s5l_mt9d112_ready(machine.camera_sensor),
          "OpeniBoot GPIO/MCLK sequence did not power up sensor");
    CHECK(machine.camera_sensor->domain_on &&
          machine.camera_sensor->domain_changes == 1u &&
          machine.camera_sensor->clock_gates_on,
          "camera power domain 3 or four clock gates did not enable");
    CHECK(machine.camera_sensor->power_edges == 1u &&
          machine.camera_sensor->standby_edges == 2u &&
          machine.camera_sensor->reset_edges == 1u &&
          machine.camera_sensor->clock_changes == 1u,
          "camera GPIO sequence counters were p=%llu s=%llu r=%llu c=%llu",
          (unsigned long long)machine.camera_sensor->power_edges,
          (unsigned long long)machine.camera_sensor->standby_edges,
          (unsigned long long)machine.camera_sensor->reset_edges,
          (unsigned long long)machine.camera_sensor->clock_changes);
    CHECK(read_word(&machine.i2c[1], MT9D112_REG_CHIP_VERSION) == MT9D112_CHIP_VERSION,
          "MT9D112 model ID did not read 0x1580 after power-up");
    CHECK(read_word(&machine.i2c[1], MT9D112_REG_I2C_ID) == 0x7a78u,
          "MT9D112 I2C identity did not read 0x7a78");
    CHECK(!s5l_mt9d112_parallel_enabled(machine.camera_sensor),
          "parallel port enabled at sensor reset");
    CHECK(!s5l_mt9d112_streaming(machine.camera_sensor),
          "sensor streaming at reset");
    machine.bus.write32(machine.bus.ctx,
                        S5L8900_POWER_BASE + POWER_OFFCTRL,
                        MT9D112_POWER_MASK);
    CHECK(!s5l_mt9d112_ready(machine.camera_sensor),
          "camera stayed ready after power-domain 3 was gated");
    machine.bus.write32(machine.bus.ctx,
                        S5L8900_POWER_BASE + POWER_ONCTRL,
                        MT9D112_POWER_MASK);
    uint32_t gates = machine.bus.read32(machine.bus.ctx,
                        S5L8900_CLOCK_BASE + S5L8900_CLOCK_CL2_GATES);
    machine.bus.write32(machine.bus.ctx,
                        S5L8900_CLOCK_BASE + S5L8900_CLOCK_CL2_GATES,
                        gates | (1u << 0x15u));
    CHECK(!machine.camera_sensor->clock_gates_on &&
          !s5l_mt9d112_ready(machine.camera_sensor),
          "camera stayed ready with the MCLK gate disabled");
    begin_transaction(&machine.i2c[1], MT9D112_I2C_ADDR, false);
    CHECK(machine.i2c[1].nak,
          "sensor ACKed I2C after one required camera clock gate was disabled");

    s5l8900_free(&machine);
}

static void test_register_words_auto_increment_and_controls(void) {
    s5l8900_t machine;
    memset(&machine, 0, sizeof machine);
    if (!setup_m68(&machine)) {
        CHECK(false, "could not initialize M68 board");
        s5l8900_free(&machine);
        return;
    }
    if (!machine.camera_sensor) {
        CHECK(false, "M68 board did not attach camera sensor");
        s5l8900_free(&machine);
        return;
    }
    s5l_i2c_t *bus = &machine.i2c[1];
    camera_power_up(&machine);

    write_word(bus, 0x4000u, 0x1357u);
    write_word(bus, 0x4002u, 0x2468u);
    uint8_t sequence[4] = {0};
    read_bytes(bus, 0x4000u, sequence, sizeof sequence);
    CHECK(sequence[0] == 0x13u && sequence[1] == 0x57u &&
          sequence[2] == 0x24u && sequence[3] == 0x68u,
          "16-bit sequential register transfer was %02x %02x %02x %02x",
          sequence[0], sequence[1], sequence[2], sequence[3]);

    write_word(bus, MT9D112_REG_RESET_CONTROL,
               MT9D112_RESET_DEFAULT | MT9D112_PARALLEL_ENABLE |
               MT9D112_STREAM_ENABLE);
    CHECK(s5l_mt9d112_parallel_enabled(machine.camera_sensor),
          "parallel data output did not enable from register 0x301a");
    CHECK(s5l_mt9d112_streaming(machine.camera_sensor),
          "sensor streaming did not enable from register 0x301a");

    write_word(bus, MT9D112_REG_CHIP_VERSION, 0x0000u);
    CHECK(read_word(bus, MT9D112_REG_CHIP_VERSION) == MT9D112_CHIP_VERSION,
          "read-only model ID was overwritten");
    CHECK(machine.camera_sensor->ignored_writes == 1u,
          "ignored write counter=%llu",
          (unsigned long long)machine.camera_sensor->ignored_writes);
    s5l8900_free(&machine);
}

static void test_sensor_configuration_survives_snapshot(void) {
    s5l8900_t src, dst;
    memset(&src, 0, sizeof src);
    memset(&dst, 0, sizeof dst);
    bool src_ok = setup_m68(&src);
    bool dst_ok = setup_m68(&dst);
    CHECK(src_ok, "source M68 init failed");
    CHECK(dst_ok, "destination M68 init failed");
    if (!src_ok || !dst_ok || !src.camera_sensor || !dst.camera_sensor) {
        s5l8900_free(&src); s5l8900_free(&dst);
        return;
    }
    camera_power_up(&src);
    write_word(&src.i2c[1], 0x4000u, 0xa55au);
    uint8_t *snapshot = NULL;
    size_t length = 0;
    snapshot_status_t saved = snapshot_save_mem(&src, &snapshot, &length);
    CHECK(saved == SNAP_OK, "sensor snapshot save failed: %s",
          snapshot_strerror(saved));
    if (saved != SNAP_OK) {
        free(snapshot);
        s5l8900_free(&src); s5l8900_free(&dst);
        return;
    }
    camera_power_up(&dst);
    write_word(&dst.i2c[1], 0x4000u, 0x1111u);
    uint8_t *live_frame = malloc(MT9D112_HOST_FRAME_BYTES);
    CHECK(live_frame != NULL, "could not allocate live webcam frame");
    if (live_frame) {
        memset(live_frame, 0x5au, MT9D112_HOST_FRAME_BYTES);
        CHECK(s5l_mt9d112_set_host_frame(dst.camera_sensor, live_frame,
                  MT9D112_HOST_FRAME_WIDTH, MT9D112_HOST_FRAME_HEIGHT),
              "could not attach live webcam frame before restore");
    }
    snapshot_status_t loaded = snapshot_load_mem(&dst, snapshot, length);
    CHECK(loaded == SNAP_OK, "sensor snapshot restore failed: %s",
          snapshot_strerror(loaded));
    CHECK(dst.camera_sensor->regs[0x4000u >> 1] == 0xa55au,
          "sensor register did not restore");
    CHECK(s5l_mt9d112_ready(dst.camera_sensor) &&
          dst.camera_sensor->domain_on &&
          dst.camera_sensor->clock_gates_on &&
          dst.camera_sensor->domain_changes == 1u &&
          dst.camera_sensor->power_edges == 1u &&
          dst.camera_sensor->standby_edges == 2u &&
          dst.camera_sensor->reset_edges == 1u &&
          dst.camera_sensor->clock_changes == 1u,
          "sensor GPIO/MCLK state did not restore from snapshot");
    const uint8_t *restored_live_frame =
        s5l_mt9d112_host_frame(dst.camera_sensor);
    CHECK(live_frame && restored_live_frame &&
          memcmp(restored_live_frame, live_frame, MT9D112_HOST_FRAME_BYTES) == 0 &&
          s5l_mt9d112_host_frame_sequence(dst.camera_sensor) == 1u,
          "guest snapshot restore overwrote transient live webcam input");
    CHECK(dst.i2c[1].slaves[0].ctx == dst.camera_sensor &&
          dst.i2c[1].slaves[0].ctx != src.camera_sensor,
          "snapshot copied source camera callback pointer");
    CHECK(dst.clock.regs[S5L8900_CLOCK_CL2_GATES >> 2] ==
          src.clock.regs[S5L8900_CLOCK_CL2_GATES >> 2],
          "snapshot did not restore CL2 clock-gate register");
    CHECK(dst.clock.regs[S5L8900_CLOCK_CL3_GATES >> 2] ==
          src.clock.regs[S5L8900_CLOCK_CL3_GATES >> 2],
          "snapshot did not restore CL3 clock-gate register");
    free(live_frame);
    free(snapshot);
    s5l8900_free(&src);
    s5l8900_free(&dst);
}

static void test_host_webcam_frame_is_owned_by_the_sensor(void) {
    s5l8900_t machine;
    memset(&machine, 0, sizeof machine);
    if (!setup_m68(&machine) || !machine.camera_sensor) {
        CHECK(false, "could not initialize M68 camera sensor");
        s5l8900_free(&machine);
        return;
    }

    uint8_t *frame = malloc(MT9D112_HOST_FRAME_BYTES);
    if (!frame) {
        CHECK(false, "could not allocate test frame");
        s5l8900_free(&machine);
        return;
    }
    for (unsigned i = 0; i < MT9D112_HOST_FRAME_BYTES; i++)
        frame[i] = (uint8_t)((i * 29u + 17u) & 0xffu);

    s5l_mt9d112_t *sensor = machine.camera_sensor;
    CHECK(s5l_mt9d112_host_frame(sensor) == NULL,
          "sensor unexpectedly has a webcam frame at reset");
    CHECK(s5l_mt9d112_host_frame_sequence(sensor) == 0u,
          "sensor frame sequence did not reset to zero");
    CHECK(!s5l_mt9d112_output_active(sensor),
          "sensor output active before power-up and stream setup");

    CHECK(s5l_mt9d112_set_host_frame(sensor, frame,
              MT9D112_HOST_FRAME_WIDTH, MT9D112_HOST_FRAME_HEIGHT),
          "sensor refused a valid 320x240 host frame");
    const uint8_t *stored = s5l_mt9d112_host_frame(sensor);
    CHECK(stored != NULL && stored != frame,
          "sensor did not retain its own copy of the host frame");
    CHECK(stored && memcmp(stored, frame, MT9D112_HOST_FRAME_BYTES) == 0,
          "sensor's retained frame differs from the webcam frame");
    CHECK(s5l_mt9d112_host_frame_sequence(sensor) == 1u,
          "first host frame sequence was not one");
    CHECK(!s5l_mt9d112_output_active(sensor),
          "host frame alone incorrectly enabled a powered-off sensor");

    CHECK(!s5l_mt9d112_set_host_frame(sensor, frame,
              MT9D112_HOST_FRAME_WIDTH - 1u, MT9D112_HOST_FRAME_HEIGHT),
          "sensor accepted a frame with incorrect width");
    CHECK(!s5l_mt9d112_set_host_frame(sensor, NULL,
              MT9D112_HOST_FRAME_WIDTH, MT9D112_HOST_FRAME_HEIGHT),
          "sensor accepted a null frame");
    CHECK(s5l_mt9d112_host_frame_sequence(sensor) == 1u,
          "rejected frames changed the sequence");

    camera_power_up(&machine);
    write_word(&machine.i2c[1], MT9D112_REG_RESET_CONTROL,
               MT9D112_RESET_DEFAULT | MT9D112_PARALLEL_ENABLE |
               MT9D112_STREAM_ENABLE);
    CHECK(s5l_mt9d112_output_active(sensor),
          "powered sensor with parallel stream enabled did not expose its frame");

    for (unsigned i = 0; i < MT9D112_HOST_FRAME_BYTES; i++)
        frame[i] = (uint8_t)((i * 7u + 91u) & 0xffu);
    CHECK(s5l_mt9d112_set_host_frame(sensor, frame,
              MT9D112_HOST_FRAME_WIDTH, MT9D112_HOST_FRAME_HEIGHT),
          "sensor refused the next webcam frame");
    stored = s5l_mt9d112_host_frame(sensor);
    CHECK(stored && memcmp(stored, frame, MT9D112_HOST_FRAME_BYTES) == 0,
          "sensor did not replace the previous image with the latest frame");
    CHECK(s5l_mt9d112_host_frame_sequence(sensor) == 2u,
          "second host frame sequence was not two");
    CHECK(s5l_mt9d112_output_active(sensor),
          "new webcam frame stopped an otherwise active sensor stream");

    s5l_mt9d112_clear_host_frame(sensor);
    CHECK(s5l_mt9d112_host_frame(sensor) == NULL,
          "clearing webcam permission left a frame exposed");
    CHECK(!s5l_mt9d112_output_active(sensor),
          "sensor output remained active after host frame was cleared");
    CHECK(s5l_mt9d112_host_frame_sequence(sensor) == 2u,
          "clearing host input altered the frame sequence");
    free(frame);
    s5l8900_free(&machine);
}

int main(void) {
    printf("MT9D112 I2C camera sensor tests\n");
    test_real_sensor_is_attached_on_i2c1();
    test_register_words_auto_increment_and_controls();
    test_sensor_configuration_survives_snapshot();
    test_host_webcam_frame_is_owned_by_the_sensor();
    printf("  %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
