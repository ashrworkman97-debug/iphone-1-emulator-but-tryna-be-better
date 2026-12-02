/*
 * Micron MT9D112 image sensor used by the original iPhone.
 *
 * The model implements the sensor's two-wire register protocol and the
 * documented identity/default registers. Unimplemented tuning registers are
 * retained as 16-bit storage so the guest's initialization script can be
 * inspected and replayed. This is the sensor, not the S5L8900 CIF receiver:
 * parallel pixel capture is deliberately handled by a separate device model.
 */
#include "soc.h"

#include <stdlib.h>
#include <string.h>

static uint16_t *reg_slot(s5l_mt9d112_t *sensor, uint16_t address) {
    if (!sensor || !sensor->regs) return NULL;
    return &sensor->regs[(address & 0xfffeu) >> 1];
}

uint16_t s5l_mt9d112_peek(const s5l_mt9d112_t *sensor, uint16_t reg) {
    if (!sensor || !sensor->regs) return 0xffffu;
    return sensor->regs[(reg & 0xfffeu) >> 1];
}

void s5l_mt9d112_reset(s5l_mt9d112_t *sensor) {
    if (!sensor || !sensor->regs) return;
    memset(sensor->regs, 0, MT9D112_REGISTER_WORDS * sizeof sensor->regs[0]);
    sensor->regs[MT9D112_REG_CHIP_VERSION >> 1] = MT9D112_CHIP_VERSION;
    sensor->regs[MT9D112_REG_RESET_CONTROL >> 1] = MT9D112_RESET_DEFAULT;
    sensor->regs[0x3026u >> 1] = 0xff8fu;
    sensor->regs[MT9D112_REG_I2C_ID >> 1] = 0x7a78u;
    sensor->regs[0x3202u >> 1] = 0x0009u;
    sensor->regs[0x3204u >> 1] = 0x0001u;
    sensor->reg_addr = 0u;
    sensor->address_high = 0u;
    sensor->write_high = 0u;
    sensor->byte_phase = 0u;
    sensor->reading = false;
    sensor->read_low = false;
    sensor->pointer_valid = false;
    sensor->transactions = 0u;
    sensor->bytes_written = 0u;
    sensor->bytes_read = 0u;
    sensor->ignored_writes = 0u;
}

bool s5l_mt9d112_init(s5l_mt9d112_t *sensor) {
    if (!sensor) return false;
    memset(sensor, 0, sizeof *sensor);
    sensor->regs = calloc(MT9D112_REGISTER_WORDS, sizeof sensor->regs[0]);
    if (!sensor->regs) return false;
    s5l_mt9d112_reset(sensor);
    return true;
}

void s5l_mt9d112_free(s5l_mt9d112_t *sensor) {
    if (!sensor) return;
    free(sensor->regs);
    memset(sensor, 0, sizeof *sensor);
}

static bool mt9d112_start(void *ctx, bool read) {
    s5l_mt9d112_t *sensor = ctx;
    if (!sensor || !sensor->regs) return false;
    sensor->reading = read;
    sensor->byte_phase = 0u;
    sensor->read_low = false;
    sensor->transactions++;
    return true;
}

static bool mt9d112_write(void *ctx, uint8_t byte) {
    s5l_mt9d112_t *sensor = ctx;
    if (!sensor || !sensor->regs || sensor->reading) return false;
    sensor->bytes_written++;
    switch (sensor->byte_phase) {
        case 0:
            sensor->address_high = byte;
            sensor->byte_phase = 1u;
            return true;
        case 1:
            sensor->reg_addr = (uint16_t)((uint16_t)sensor->address_high << 8) |
                               (uint16_t)byte;
            sensor->pointer_valid = true;
            sensor->byte_phase = 2u;
            return true;
        case 2:
            sensor->write_high = byte;
            sensor->byte_phase = 3u;
            return true;
        case 3: {
            uint16_t value = (uint16_t)((uint16_t)sensor->write_high << 8) |
                             (uint16_t)byte;
            if (sensor->reg_addr == MT9D112_REG_CHIP_VERSION ||
                sensor->reg_addr == MT9D112_REG_I2C_ID) {
                sensor->ignored_writes++;
            } else {
                uint16_t *slot = reg_slot(sensor, sensor->reg_addr);
                if (!slot) return false;
                *slot = value;
            }
            sensor->reg_addr = (uint16_t)(sensor->reg_addr + 2u);
            sensor->byte_phase = 2u;
            return true;
        }
        default:
            return false;
    }
}

static uint8_t mt9d112_read(void *ctx) {
    s5l_mt9d112_t *sensor = ctx;
    if (!sensor || !sensor->regs || !sensor->reading ||
        !sensor->pointer_valid) return 0xffu;
    uint16_t value = s5l_mt9d112_peek(sensor, sensor->reg_addr);
    sensor->bytes_read++;
    if (!sensor->read_low) {
        sensor->read_low = true;
        return (uint8_t)(value >> 8);
    }
    sensor->read_low = false;
    sensor->reg_addr = (uint16_t)(sensor->reg_addr + 2u);
    return (uint8_t)value;
}

static void mt9d112_stop(void *ctx) {
    s5l_mt9d112_t *sensor = ctx;
    if (!sensor) return;
    sensor->reading = false;
    sensor->read_low = false;
}

void s5l_mt9d112_bind(s5l_mt9d112_t *sensor, s5l_i2c_slave_t *slave) {
    if (!slave) return;
    memset(slave, 0, sizeof *slave);
    slave->addr = MT9D112_I2C_ADDR;
    slave->ctx = sensor;
    slave->start = mt9d112_start;
    slave->write = mt9d112_write;
    slave->read = mt9d112_read;
    slave->stop = mt9d112_stop;
}

bool s5l_mt9d112_parallel_enabled(const s5l_mt9d112_t *sensor) {
    return (s5l_mt9d112_peek(sensor, MT9D112_REG_PARALLEL) &
            MT9D112_PARALLEL_ENABLE) != 0u;
}

bool s5l_mt9d112_streaming(const s5l_mt9d112_t *sensor) {
    return (s5l_mt9d112_peek(sensor, MT9D112_REG_RESET_CONTROL) &
            MT9D112_STREAM_ENABLE) != 0u;
}
