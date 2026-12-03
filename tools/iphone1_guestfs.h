#ifndef IPHONE1_GUESTFS_H
#define IPHONE1_GUESTFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    size_t offset;
    size_t size;
    uint32_t allocation_block_size;
    uint32_t allocation_block_count;
} iphone1_guest_volume_t;

/* Locate the HFSX RAM disk loaded by the OS 1.0 boot path. The boot code
 * aligns the RAM disk to 64 KiB; both volume headers and the complete volume
 * must fit in guest RAM. No guest bytes are modified. */
bool iphone1_guest_volume_find(const uint8_t *ram, size_t ram_size,
                               iphone1_guest_volume_t *out);

#endif
