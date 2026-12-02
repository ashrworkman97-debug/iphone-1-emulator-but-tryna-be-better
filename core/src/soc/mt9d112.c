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
    sensor->power_on = false;
    sensor->standby = false;
    sensor->reset_released = false;
    sensor->clock_enabled = false;
    sensor->domain_on = false;
    sensor->clock_gates_on = false;
    sensor->domain_changes = 0u;
    sensor->power_edges = 0u;
    sensor->standby_edges = 0u;
    sensor->reset_edges = 0u;
    sensor->clock_changes = 0u;
    sensor->transactions = 0u;
    sensor->bytes_written = 0u;
    sensor->bytes_read = 0u;
    sensor->ignored_writes = 0u;
    s5l_mt9d112_clear_host_frame(sensor);
}

bool s5l_mt9d112_init(s5l_mt9d112_t *sensor) {
    if (!sensor) return false;
    memset(sensor, 0, sizeof *sensor);
    sensor->regs = calloc(MT9D112_REGISTER_WORDS, sizeof sensor->regs[0]);
    sensor->host_frame = calloc(MT9D112_HOST_FRAME_BYTES, 1u);
    if (!sensor->regs || !sensor->host_frame) {
        free(sensor->regs);
        free(sensor->host_frame);
        memset(sensor, 0, sizeof *sensor);
        return false;
    }
    s5l_mt9d112_reset(sensor);
    return true;
}

void s5l_mt9d112_free(s5l_mt9d112_t *sensor) {
    if (!sensor) return;
    free(sensor->regs);
    free(sensor->host_frame);
    memset(sensor, 0, sizeof *sensor);
}

static bool mt9d112_start(void *ctx, bool read) {
    s5l_mt9d112_t *sensor = ctx;
    if (!s5l_mt9d112_ready(sensor)) return false;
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

/* GPIO levels and the MCLK pin mux are physical board signals. OpeniBoot's
 * S5L8900 camera setup documents their exact pin IDs and ordering:
 * power-on 0x605, standby 0xA01, reset 0xA02, MCLK function 0xA00. */
bool s5l_mt9d112_ready(const s5l_mt9d112_t *sensor) {
    return sensor && sensor->regs && sensor->domain_on &&
           sensor->clock_gates_on && sensor->power_on &&
           !sensor->standby && sensor->reset_released &&
           sensor->clock_enabled;
}

bool s5l_mt9d112_output_active(const s5l_mt9d112_t *sensor) {
    return s5l_mt9d112_ready(sensor) &&
           s5l_mt9d112_parallel_enabled(sensor) &&
           s5l_mt9d112_streaming(sensor) &&
           sensor->host_frame_ready && sensor->host_frame != NULL;
}


/* The browser camera is the external optical source for this emulated sensor.
 * Keep only the newest frame, as a live sensor does; the CIF receiver will
 * consume it on its own pixel/DMA schedule once that guest-visible block is
 * implemented. The host frame is deliberately not part of snapshots. */
bool s5l_mt9d112_set_host_frame(s5l_mt9d112_t *sensor,
                                 const uint8_t *rgba,
                                 unsigned width, unsigned height) {
    if (!sensor || !sensor->regs || !sensor->host_frame || !rgba ||
        width != MT9D112_HOST_FRAME_WIDTH ||
        height != MT9D112_HOST_FRAME_HEIGHT)
        return false;
    memcpy(sensor->host_frame, rgba, MT9D112_HOST_FRAME_BYTES);
    sensor->host_frame_ready = true;
    if (sensor->host_frame_sequence != UINT64_MAX)
        sensor->host_frame_sequence++;
    return true;
}

void s5l_mt9d112_clear_host_frame(s5l_mt9d112_t *sensor) {
    if (!sensor) return;
    if (sensor->host_frame)
        memset(sensor->host_frame, 0, MT9D112_HOST_FRAME_BYTES);
    sensor->host_frame_ready = false;
}

const uint8_t *s5l_mt9d112_host_frame(const s5l_mt9d112_t *sensor) {
    return sensor && sensor->host_frame && sensor->host_frame_ready
               ? sensor->host_frame : NULL;
}

uint64_t s5l_mt9d112_host_frame_sequence(const s5l_mt9d112_t *sensor) {
    return sensor ? sensor->host_frame_sequence : 0u;
}

void s5l_mt9d112_power_domain(s5l_mt9d112_t *sensor, bool enabled) {
    if (!sensor || sensor->domain_on == enabled) return;
    sensor->domain_on = enabled;
    sensor->domain_changes++;
}

void s5l_mt9d112_clock_gates(s5l_mt9d112_t *sensor, uint32_t cl2_gates) {
    if (!sensor) return;
    sensor->clock_gates_on =
        (cl2_gates & MT9D112_CLOCK_GATE_MASK) == 0u;
}

void s5l_mt9d112_power_pin(void *ctx, bool level) {
    s5l_mt9d112_t *sensor = ctx;
    if (!sensor || sensor->power_on == level) return;
    sensor->power_on = level;
    sensor->power_edges++;
}

void s5l_mt9d112_standby_pin(void *ctx, bool level) {
    s5l_mt9d112_t *sensor = ctx;
    if (!sensor || sensor->standby == level) return;
    sensor->standby = level;
    sensor->standby_edges++;
}

void s5l_mt9d112_reset_pin(void *ctx, bool level) {
    s5l_mt9d112_t *sensor = ctx;
    if (!sensor || sensor->reset_released == level) return;
    sensor->reset_released = level;
    sensor->reset_edges++;
    if (!level && sensor->regs) {
        /* Asserted reset returns the sensor register bank to its documented
         * defaults, but it does not rewrite the external GPIO/clock state. */
        memset(sensor->regs, 0,
               MT9D112_REGISTER_WORDS * sizeof sensor->regs[0]);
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
    }
}

void s5l_mt9d112_clock_function(s5l_mt9d112_t *sensor, unsigned function) {
    if (!sensor) return;
    bool enabled = function == 1u;
    if (sensor->clock_enabled != enabled) {
        sensor->clock_enabled = enabled;
        sensor->clock_changes++;
    }
}
