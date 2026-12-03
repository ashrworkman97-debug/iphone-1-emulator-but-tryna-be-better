#include "iphone1_guestfs.h"

#include <string.h>

#define GUEST_RAMDISK_ALIGNMENT 0x10000u
#define HFSX_SIGNATURE "HX"
#define HFSX_VERSION 5u
#define HFS_MIN_BLOCK_SIZE 512u
#define HFS_MAX_BLOCK_SIZE 65536u

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static bool power_of_two(uint32_t value)
{
    return value && (value & (value - 1u)) == 0u;
}

static bool candidate_matches(const uint8_t *ram, size_t ram_size,
                              size_t offset, iphone1_guest_volume_t *out)
{
    const uint8_t *primary;
    const uint8_t *alternate;
    uint32_t block_size, block_count;
    uint64_t volume_size;

    if (offset > ram_size || ram_size - offset < 1024u + 512u) return false;
    primary = ram + offset + 1024u;
    if (memcmp(primary, HFSX_SIGNATURE, 2u) != 0 ||
        be16(primary + 2u) != HFSX_VERSION) return false;

    block_size = be32(primary + 40u);
    block_count = be32(primary + 44u);
    if (block_size < HFS_MIN_BLOCK_SIZE || block_size > HFS_MAX_BLOCK_SIZE ||
        !power_of_two(block_size) || block_count < 2u) return false;

    volume_size = (uint64_t)block_size * (uint64_t)block_count;
    if (volume_size > (uint64_t)(ram_size - offset) ||
        volume_size < 1024u + 512u) return false;

    /* HFS+ stores its alternate volume header 1 KiB before the volume end.
     * Primary and alternate headers can differ in mutable fields (mount flags,
     * timestamps), so compare identity and geometry, not the whole structure. */
    alternate = ram + offset + (size_t)volume_size - 1024u;
    if (memcmp(alternate, HFSX_SIGNATURE, 2u) != 0 ||
        be16(alternate + 2u) != HFSX_VERSION ||
        be32(alternate + 40u) != block_size ||
        be32(alternate + 44u) != block_count ||
        memcmp(primary + 80u, alternate + 80u, 32u) != 0) return false;

    if (out) {
        out->offset = offset;
        out->size = (size_t)volume_size;
        out->allocation_block_size = block_size;
        out->allocation_block_count = block_count;
    }
    return true;
}

bool iphone1_guest_volume_find(const uint8_t *ram, size_t ram_size,
                               iphone1_guest_volume_t *out)
{
    if (!ram || !out || ram_size < 0x10000u) return false;
    memset(out, 0, sizeof *out);

    /* bringup_os1.c aligns the root RAM disk to 64 KiB. Checking those
     * boundaries avoids a byte-by-byte scan of the 256 MiB guest RAM. Requiring
     * both matching HFSX headers prevents random data from being accepted. */
    for (size_t offset = 0u;
         offset <= ram_size - 1024u - 512u; offset += 0x10000u) {
        if (candidate_matches(ram, ram_size, offset, out)) return true;
    }
    return false;
}
