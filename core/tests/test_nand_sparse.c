#include "nand_sparse.h"
#include <stdio.h>
#include <string.h>

static int pass, fail;
#define CHECK(x) do { if (x) pass++; else { fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static void test_erased_is_implicit(void) {
    nand_sparse_t n;
    CHECK(nand_sparse_init(&n, 2048, 64, 128, 8192));
    CHECK(nand_sparse_total_pages(&n) == 1048576u);
    CHECK(nand_sparse_allocated_pages(&n) == 0u);
    uint8_t data[2048], spare[64];
    CHECK(nand_sparse_read_page(&n, 1000000u, data, spare) == NAND_OK);
    bool erased = true;
    for (size_t i = 0; i < sizeof data; i++) if (data[i] != 0xffu) erased = false;
    for (size_t i = 0; i < sizeof spare; i++) if (spare[i] != 0xffu) erased = false;
    CHECK(erased);
    CHECK(nand_sparse_allocated_pages(&n) == 0u);
    nand_sparse_free(&n);

    /* A 4 GB-class physical profile is cheap to instantiate while erased. */
    CHECK(nand_sparse_init(&n, 2048, 64, 128, 16384));
    CHECK(nand_sparse_total_pages(&n) == 2097152u);
    CHECK(nand_sparse_allocated_pages(&n) == 0u);
    nand_sparse_free(&n);
}

static void test_program_read_and_erase(void) {
    nand_sparse_t n;
    CHECK(nand_sparse_init(&n, 64, 8, 4, 4));
    uint8_t data[64], spare[8], back[64], spare_back[8];
    for (unsigned i = 0; i < sizeof data; i++) data[i] = (uint8_t)(0xffu ^ i);
    for (unsigned i = 0; i < sizeof spare; i++) spare[i] = (uint8_t)(0xf0u ^ i);
    CHECK(nand_sparse_program_page(&n, 5, data, spare) == NAND_OK);
    CHECK(nand_sparse_allocated_pages(&n) == 1u);
    CHECK(nand_sparse_read_page(&n, 5, back, spare_back) == NAND_OK);
    CHECK(memcmp(data, back, sizeof data) == 0);
    CHECK(memcmp(spare, spare_back, sizeof spare) == 0);
    memset(back, 0xff, sizeof back);
    CHECK(nand_sparse_program_page(&n, 5, back, NULL) == NAND_ERR_NOT_ERASED);
    memset(back, 0, sizeof back);
    CHECK(nand_sparse_program_page(&n, 5, back, NULL) == NAND_OK);
    CHECK(nand_sparse_erase_block(&n, 1) == NAND_OK);
    CHECK(nand_sparse_allocated_pages(&n) == 0u);
    CHECK(nand_sparse_read_page(&n, 5, back, spare_back) == NAND_OK);
    bool erased = true;
    for (size_t i = 0; i < sizeof back; i++) if (back[i] != 0xffu) erased = false;
    for (size_t i = 0; i < sizeof spare_back; i++) if (spare_back[i] != 0xffu) erased = false;
    CHECK(erased);
    nand_sparse_free(&n);
}

static void test_byte_ranges_cross_data_and_oob(void) {
    nand_sparse_t n;
    CHECK(nand_sparse_init(&n, 16, 4, 4, 2));
    uint8_t data[16], spare[4], out[8];
    for (unsigned i = 0; i < sizeof data; i++) data[i] = (uint8_t)(0x80u + i);
    for (unsigned i = 0; i < sizeof spare; i++) spare[i] = (uint8_t)(0x40u + i);
    CHECK(nand_sparse_program_page(&n, 1, data, spare) == NAND_OK);
    CHECK(nand_sparse_read_bytes(&n, 1, 12u, out, sizeof out) == NAND_OK);
    CHECK(memcmp(out, data + 12, 4) == 0);
    CHECK(memcmp(out + 4, spare, 4) == 0);
    CHECK(nand_sparse_read_bytes(&n, 1, 18u, out, 4u) == NAND_OK);
    CHECK(memcmp(out, spare + 2, 2) == 0 && out[2] == 0xffu);
    CHECK(nand_sparse_read_bytes(&n, 1, 20u, out, 1u) == NAND_ERR_RANGE);
    nand_sparse_free(&n);
}

static void test_range_bad_and_empty_program(void) {
    nand_sparse_t n;
    CHECK(nand_sparse_init(&n, 64, 8, 4, 4));
    uint8_t ones[64], ones_oob[8];
    memset(ones, 0xff, sizeof ones);
    memset(ones_oob, 0xff, sizeof ones_oob);
    CHECK(nand_sparse_program_page(&n, 0, ones, ones_oob) == NAND_OK);
    CHECK(nand_sparse_allocated_pages(&n) == 0u);
    CHECK(nand_sparse_read_page(&n, 16, ones, NULL) == NAND_ERR_RANGE);
    CHECK(nand_sparse_program_page(&n, 16, ones, NULL) == NAND_ERR_RANGE);
    CHECK(nand_sparse_erase_block(&n, 4) == NAND_ERR_RANGE);
    nand_sparse_mark_bad(&n, 2);
    CHECK(nand_sparse_is_bad(&n, 2));
    CHECK(nand_sparse_program_page(&n, 8, ones, NULL) == NAND_ERR_BAD_BLOCK);
    CHECK(nand_sparse_erase_block(&n, 2) == NAND_ERR_BAD_BLOCK);
    nand_sparse_free(&n);
}

static void test_media_fingerprint_tracks_committed_content(void) {
    nand_sparse_t a, b;
    CHECK(nand_sparse_init(&a, 64, 8, 4, 4));
    CHECK(nand_sparse_init(&b, 64, 8, 4, 4));
    uint64_t erased = nand_sparse_fingerprint(&a);
    CHECK(erased != 0u);
    CHECK(nand_sparse_fingerprint(&b) == erased,
          "same geometry and erased contents need the same identity");

    uint8_t data[64], spare[8];
    memset(data, 0xf0, sizeof data);
    memset(spare, 0xe0, sizeof spare);
    CHECK(nand_sparse_program_page(&a, 5u, data, spare) == NAND_OK);
    uint64_t programmed = nand_sparse_fingerprint(&a);
    CHECK(programmed != erased,
          "programming a sparse page must change the media identity");
    CHECK(nand_sparse_fingerprint(&b) == erased,
          "programming one device must not change another device's identity");

    CHECK(nand_sparse_program_page(&b, 5u, data, spare) == NAND_OK);
    CHECK(nand_sparse_fingerprint(&b) == programmed,
          "identical page contents must have an identical media identity");
    CHECK(nand_sparse_erase_block(&a, 1u) == NAND_OK);
    CHECK(nand_sparse_fingerprint(&a) == erased,
          "erasing the only programmed block must restore the erased identity");

    nand_sparse_mark_bad(&a, 2u);
    uint64_t bad = nand_sparse_fingerprint(&a);
    CHECK(bad != erased,
          "factory bad-block state must participate in media identity");
    nand_sparse_mark_bad(&a, 2u);
    CHECK(nand_sparse_fingerprint(&a) == bad,
          "marking an already-bad block must not change identity twice");
    CHECK(nand_sparse_fingerprint(&b) == programmed,
          "bad-block state is per-device");
    nand_sparse_free(&a);
    nand_sparse_free(&b);
}

static void test_hash_growth_and_collisions(void) {
    nand_sparse_t n;
    CHECK(nand_sparse_init(&n, 8, 0, 8, 64));
    uint8_t d[8], back[8];
    for (uint32_t p = 0; p < 220; p++) {
        memset(d, (int)(p % 255u), sizeof d);
        CHECK(nand_sparse_program_page(&n, p * 2u, d, NULL) == NAND_OK);
    }
    CHECK(nand_sparse_allocated_pages(&n) == 220u);
    for (uint32_t p = 0; p < 220; p++) {
        memset(d, (int)(p % 255u), sizeof d);
        CHECK(nand_sparse_read_page(&n, p * 2u, back, NULL) == NAND_OK);
        CHECK(memcmp(d, back, sizeof d) == 0);
    }
    CHECK(nand_sparse_erase_block(&n, 0) == NAND_OK);
    CHECK(nand_sparse_allocated_pages(&n) == 216u);
    nand_sparse_free(&n);
}

int main(void) {
    test_erased_is_implicit();
    test_program_read_and_erase();
    test_byte_ranges_cross_data_and_oob();
    test_range_bad_and_empty_program();
    test_hash_growth_and_collisions();
    test_media_fingerprint_tracks_committed_content();
    printf("Sparse NAND: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
