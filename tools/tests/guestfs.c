#include "../iphone1_guestfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RAM_BYTES (2u * 1024u * 1024u)
#define DISK_OFFSET 0x20000u
#define BLOCK_SIZE 4096u
#define BLOCK_COUNT 128u
#define DISK_BYTES ((size_t)BLOCK_SIZE * BLOCK_COUNT)

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void volume_header(uint8_t *p, uint32_t flags)
{
    memset(p, 0, 512u);
    p[0] = 'H'; p[1] = 'X';
    put16(p + 2u, 5u);
    put32(p + 4u, flags);
    put32(p + 40u, BLOCK_SIZE);
    put32(p + 44u, BLOCK_COUNT);
    for (unsigned i = 0u; i < 32u; i++)
        p[80u + i] = (uint8_t)(i * 7u + 3u);
}

static bool check(bool condition, const char *message)
{
    if (!condition) fprintf(stderr, "FAIL %s\n", message);
    return condition;
}

int main(void)
{
    uint8_t *ram = (uint8_t *)calloc(1u, RAM_BYTES);
    iphone1_guest_volume_t found;
    if (!ram) return 2;

    bool ok = true;
    ok &= check(!iphone1_guest_volume_find(ram, RAM_BYTES, &found),
                "empty RAM has no guest root volume");

    volume_header(ram + DISK_OFFSET + 1024u, 0u);
    volume_header(ram + DISK_OFFSET + DISK_BYTES - 1024u, 0x100u);
    ok &= check(iphone1_guest_volume_find(ram, RAM_BYTES, &found),
                "valid HFSX primary and alternate headers are found");
    ok &= check(found.offset == DISK_OFFSET && found.size == DISK_BYTES &&
                 found.allocation_block_size == BLOCK_SIZE &&
                 found.allocation_block_count == BLOCK_COUNT,
                 "volume geometry is returned exactly");

    ram[DISK_OFFSET + DISK_BYTES - 1024u + 80u] ^= 0x80u;
    ok &= check(!iphone1_guest_volume_find(ram, RAM_BYTES, &found),
                "alternate header with another volume identity is rejected");
    ram[DISK_OFFSET + DISK_BYTES - 1024u + 80u] ^= 0x80u;

    ram[DISK_OFFSET + 1024u] = 'X';
    ok &= check(!iphone1_guest_volume_find(ram, RAM_BYTES, &found),
                "invalid primary signature is rejected");

    /* A plausible primary header without room for its complete image fails. */
    size_t truncated_offset = RAM_BYTES - 0x10000u;
    volume_header(ram + truncated_offset + 1024u, 0u);
    put32(ram + truncated_offset + 1024u + 44u, 4096u);
    ok &= check(!iphone1_guest_volume_find(ram, RAM_BYTES, &found),
                "truncated volume is rejected");

    free(ram);
    if (ok) puts("PASS guest HFSX RAM-disk locator tests");
    return ok ? 0 : 1;
}
