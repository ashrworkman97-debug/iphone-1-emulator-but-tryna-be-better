/*
 * Sparse raw NAND backing for large S5L8900 flash devices.
 *
 * Erased pages are implicit (all bytes read as 0xff). Only programmed pages
 * consume host memory. The existing dense nand_t API remains available for
 * callers that need a simple contiguous test image.
 */
#ifndef S5LBOX_NAND_SPARSE_H
#define S5LBOX_NAND_SPARSE_H

#include "nand.h"
#include <stddef.h>
#include <stdint.h>

typedef struct nand_sparse_page nand_sparse_page_t;

typedef struct {
    uint32_t page_size;
    uint32_t spare_size;
    uint32_t pages_per_block;
    uint32_t block_count;
    uint32_t total_pages;
    uint8_t *bad;
    nand_sparse_page_t **buckets;
    size_t bucket_count;
    size_t allocated_pages;
    uint64_t fingerprint; /* geometry + committed page/OOB + bad-block contents */
} nand_sparse_t;

bool nand_sparse_init(nand_sparse_t *n, uint32_t page_size,
                      uint32_t spare_size, uint32_t pages_per_block,
                      uint32_t block_count);
void nand_sparse_free(nand_sparse_t *n);
uint32_t nand_sparse_total_pages(const nand_sparse_t *n);
size_t nand_sparse_allocated_pages(const nand_sparse_t *n);
/* Return the number of materialized pages and optionally collect their indices. */
size_t nand_sparse_page_indices(const nand_sparse_t *n, uint32_t *out,
                                size_t capacity);
/* Stable content identity for matching CPU/device checkpoints to this media. */
uint64_t nand_sparse_fingerprint(const nand_sparse_t *n);

nand_status_t nand_sparse_read_page(const nand_sparse_t *n, uint32_t page,
                                    uint8_t *data, uint8_t *spare);
nand_status_t nand_sparse_read_bytes(const nand_sparse_t *n, uint32_t page,
                                     uint32_t offset, uint8_t *out,
                                     size_t length);
nand_status_t nand_sparse_program_page(nand_sparse_t *n, uint32_t page,
                                       const uint8_t *data,
                                       const uint8_t *spare);
nand_status_t nand_sparse_erase_block(nand_sparse_t *n, uint32_t block);
void nand_sparse_mark_bad(nand_sparse_t *n, uint32_t block);
bool nand_sparse_is_bad(const nand_sparse_t *n, uint32_t block);

#endif /* S5LBOX_NAND_SPARSE_H */
