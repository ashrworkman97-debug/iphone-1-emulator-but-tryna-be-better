#include "nand_sparse.h"
#include <stdlib.h>
#include <string.h>

struct nand_sparse_page {
    uint32_t index;
    struct nand_sparse_page *next;
    uint8_t bytes[];
};

static size_t hash_page(uint32_t page, size_t mask) {
    uint32_t x = page;
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return (size_t)x & mask;
}

static nand_sparse_page_t *find_page(const nand_sparse_t *n, uint32_t page) {
    if (!n || !n->buckets || !n->bucket_count) return NULL;
    size_t slot = hash_page(page, n->bucket_count - 1u);
    for (nand_sparse_page_t *p = n->buckets[slot]; p; p = p->next)
        if (p->index == page) return p;
    return NULL;
}

static void maybe_grow(nand_sparse_t *n) {
    if (n->allocated_pages <= n->bucket_count * 3u / 4u ||
        n->bucket_count > SIZE_MAX / (2u * sizeof *n->buckets)) return;
    size_t count = n->bucket_count * 2u;
    nand_sparse_page_t **b = calloc(count, sizeof *b);
    if (!b) return;
    for (size_t i = 0; i < n->bucket_count; i++) {
        nand_sparse_page_t *p = n->buckets[i];
        while (p) {
            nand_sparse_page_t *next = p->next;
            size_t slot = hash_page(p->index, count - 1u);
            p->next = b[slot];
            b[slot] = p;
            p = next;
        }
    }
    free(n->buckets);
    n->buckets = b;
    n->bucket_count = count;
}

static void unlink_page(nand_sparse_t *n, uint32_t page) {
    size_t slot = hash_page(page, n->bucket_count - 1u);
    nand_sparse_page_t **link = &n->buckets[slot];
    while (*link) {
        if ((*link)->index == page) {
            nand_sparse_page_t *old = *link;
            *link = old->next;
            free(old);
            n->allocated_pages--;
            return;
        }
        link = &(*link)->next;
    }
}

static bool is_all_erased(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) if (p[i] != 0xffu) return false;
    return true;
}

static uint64_t fingerprint_bytes(uint64_t h, const uint8_t *p,
                                   size_t length) {
    for (size_t i = 0; i < length; i++) {
        h ^= p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static uint64_t fingerprint_u32(uint64_t h, uint32_t value) {
    uint8_t bytes[4] = {
        (uint8_t)value, (uint8_t)(value >> 8),
        (uint8_t)(value >> 16), (uint8_t)(value >> 24)
    };
    return fingerprint_bytes(h, bytes, sizeof bytes);
}

static uint64_t geometry_fingerprint(uint32_t page_size, uint32_t spare_size,
                                     uint32_t pages_per_block,
                                     uint32_t block_count) {
    uint64_t h = UINT64_C(14695981039346656037);
    h = fingerprint_u32(h, UINT32_C(0x47454f4d)); /* "GEOM" */
    h = fingerprint_u32(h, page_size);
    h = fingerprint_u32(h, spare_size);
    h = fingerprint_u32(h, pages_per_block);
    h = fingerprint_u32(h, block_count);
    return h;
}

/* XOR-composable contributions make insert, program, erase and bad-block
 * updates O(page-size) or O(1) without walking the entire sparse address space.
 * This is a consistency identifier, not a cryptographic authenticity check. */
static uint64_t page_fingerprint(const nand_sparse_t *n,
                                 const nand_sparse_page_t *page) {
    if (!n || !page) return 0u;
    uint64_t h = UINT64_C(14695981039346656037);
    h = fingerprint_u32(h, UINT32_C(0x50414745)); /* "PAGE" */
    h = fingerprint_u32(h, page->index);
    return fingerprint_bytes(h, page->bytes,
                              (size_t)n->page_size + n->spare_size);
}

static uint64_t bad_block_fingerprint(uint32_t block) {
    uint64_t h = UINT64_C(14695981039346656037);
    h = fingerprint_u32(h, UINT32_C(0x42414421)); /* "BAD!" */
    return fingerprint_u32(h, block);
}


bool nand_sparse_init(nand_sparse_t *n, uint32_t page_size,
                      uint32_t spare_size, uint32_t pages_per_block,
                      uint32_t block_count) {
    if (!n) return false;
    memset(n, 0, sizeof *n);
    if (!page_size || !pages_per_block || !block_count) return false;
    uint64_t pages = (uint64_t)pages_per_block * block_count;
    uint64_t page_bytes = (uint64_t)page_size + spare_size;
    /* Only one page is materialized at a time. Do not reject a multi-gigabyte
     * geometry because its theoretical dense byte count exceeds size_t (that
     * is precisely what sparse backing is meant to avoid on wasm32). */
    if (pages > UINT32_MAX || page_bytes > SIZE_MAX) return false;

    n->bad = calloc(block_count, 1u);
    n->buckets = calloc(256u, sizeof *n->buckets);
    if (!n->bad || !n->buckets) {
        nand_sparse_free(n);
        return false;
    }
    n->page_size = page_size;
    n->spare_size = spare_size;
    n->pages_per_block = pages_per_block;
    n->block_count = block_count;
    n->total_pages = (uint32_t)pages;
    n->bucket_count = 256u;
    n->fingerprint = geometry_fingerprint(page_size, spare_size,
                                          pages_per_block, block_count);
    return true;
}

void nand_sparse_free(nand_sparse_t *n) {
    if (!n) return;
    if (n->buckets) {
        for (size_t i = 0; i < n->bucket_count; i++) {
            nand_sparse_page_t *p = n->buckets[i];
            while (p) {
                nand_sparse_page_t *next = p->next;
                free(p);
                p = next;
            }
        }
    }
    free(n->buckets);
    free(n->bad);
    memset(n, 0, sizeof *n);
}

uint32_t nand_sparse_total_pages(const nand_sparse_t *n) {
    return n ? n->total_pages : 0u;
}

size_t nand_sparse_allocated_pages(const nand_sparse_t *n) {
    return n ? n->allocated_pages : 0u;
}

size_t nand_sparse_page_indices(const nand_sparse_t *n, uint32_t *out,
                                size_t capacity) {
    if (!n || !n->buckets) return 0u;
    size_t count = 0u;
    for (size_t i = 0u; i < n->bucket_count; i++) {
        for (const nand_sparse_page_t *p = n->buckets[i]; p; p = p->next) {
            if (out && count < capacity) out[count] = p->index;
            count++;
        }
    }
    return count;
}

uint64_t nand_sparse_fingerprint(const nand_sparse_t *n) {
    return n ? n->fingerprint : 0u;
}

nand_status_t nand_sparse_read_bytes(const nand_sparse_t *n, uint32_t page,
                                     uint32_t offset, uint8_t *out,
                                     size_t length) {
    if (!n || !n->buckets || page >= n->total_pages ||
        (length && !out)) return NAND_ERR_RANGE;
    uint64_t total = (uint64_t)n->page_size + n->spare_size;
    if ((uint64_t)offset > total || (uint64_t)length > total - offset)
        return NAND_ERR_RANGE;
    if (!length) return NAND_OK;

    nand_sparse_page_t *p = find_page(n, page);
    size_t done = 0;
    while (done < length) {
        uint64_t at = (uint64_t)offset + done;
        size_t segment;
        const uint8_t *source = NULL;
        if (at < n->page_size) {
            segment = n->page_size - (size_t)at;
            if (p) source = p->bytes + (size_t)at;
        } else {
            size_t spare_at = (size_t)(at - n->page_size);
            segment = n->spare_size - spare_at;
            if (p) source = p->bytes + n->page_size + spare_at;
        }
        if (segment > length - done) segment = length - done;
        if (source) memcpy(out + done, source, segment);
        else memset(out + done, 0xff, segment);
        done += segment;
    }
    return NAND_OK;
}

nand_status_t nand_sparse_read_page(const nand_sparse_t *n, uint32_t page,
                                    uint8_t *data, uint8_t *spare) {
    if (!n || !n->buckets || page >= n->total_pages) return NAND_ERR_RANGE;
    if (data) {
        nand_status_t st = nand_sparse_read_bytes(n, page, 0u, data, n->page_size);
        if (st != NAND_OK) return st;
    }
    if (spare && n->spare_size) {
        nand_status_t st = nand_sparse_read_bytes(n, page, n->page_size,
                                                  spare, n->spare_size);
        if (st != NAND_OK) return st;
    }
    return NAND_OK;
}

nand_status_t nand_sparse_program_page(nand_sparse_t *n, uint32_t page,
                                       const uint8_t *data,
                                       const uint8_t *spare) {
    if (!n || !n->buckets || !n->bad || page >= n->total_pages)
        return NAND_ERR_RANGE;
    uint32_t block = page / n->pages_per_block;
    if (n->bad[block]) return NAND_ERR_BAD_BLOCK;

    nand_sparse_page_t *p = find_page(n, page);
    uint64_t old_fingerprint = page_fingerprint(n, p);
    const uint8_t *old_data = p ? p->bytes : NULL;
    const uint8_t *old_spare = p ? p->bytes + n->page_size : NULL;
    if (data) {
        for (uint32_t i = 0; i < n->page_size; i++) {
            uint8_t old = old_data ? old_data[i] : 0xffu;
            if ((old & data[i]) != data[i]) return NAND_ERR_NOT_ERASED;
        }
    }
    if (spare && n->spare_size) {
        for (uint32_t i = 0; i < n->spare_size; i++) {
            uint8_t old = old_spare ? old_spare[i] : 0xffu;
            if ((old & spare[i]) != spare[i]) return NAND_ERR_NOT_ERASED;
        }
    }

    bool needs_page = (data && !is_all_erased(data, n->page_size)) ||
                      (spare && n->spare_size &&
                       !is_all_erased(spare, n->spare_size));
    if (!p && !needs_page) return NAND_OK;
    if (!p) {
        size_t bytes = (size_t)n->page_size + n->spare_size;
        if (bytes > SIZE_MAX - sizeof *p) return NAND_ERR_NOMEM;
        p = malloc(sizeof *p + bytes);
        if (!p) return NAND_ERR_NOMEM;
        p->index = page;
        memset(p->bytes, 0xff, bytes);
        size_t slot = hash_page(page, n->bucket_count - 1u);
        p->next = n->buckets[slot];
        n->buckets[slot] = p;
        n->allocated_pages++;
        maybe_grow(n);
    }

    if (data)
        for (uint32_t i = 0; i < n->page_size; i++) p->bytes[i] &= data[i];
    if (spare && n->spare_size)
        for (uint32_t i = 0; i < n->spare_size; i++)
            p->bytes[n->page_size + i] &= spare[i];

    uint64_t new_fingerprint = 0u;
    if (is_all_erased(p->bytes, (size_t)n->page_size + n->spare_size)) {
        unlink_page(n, page);
    } else {
        new_fingerprint = page_fingerprint(n, p);
    }
    n->fingerprint ^= old_fingerprint ^ new_fingerprint;
    return NAND_OK;
}

nand_status_t nand_sparse_erase_block(nand_sparse_t *n, uint32_t block) {
    if (!n || !n->buckets || !n->bad || block >= n->block_count)
        return NAND_ERR_RANGE;
    if (n->bad[block]) return NAND_ERR_BAD_BLOCK;
    uint32_t first = block * n->pages_per_block;
    uint32_t end = first + n->pages_per_block;
    for (size_t i = 0; i < n->bucket_count; i++) {
        nand_sparse_page_t **link = &n->buckets[i];
        while (*link) {
            nand_sparse_page_t *p = *link;
            if (p->index >= first && p->index < end) {
                *link = p->next;
                n->fingerprint ^= page_fingerprint(n, p);
                free(p);
                n->allocated_pages--;
            } else {
                link = &p->next;
            }
        }
    }
    return NAND_OK;
}

void nand_sparse_mark_bad(nand_sparse_t *n, uint32_t block) {
    if (n && n->bad && block < n->block_count && !n->bad[block]) {
        n->bad[block] = 1u;
        n->fingerprint ^= bad_block_fingerprint(block);
    }
}

bool nand_sparse_is_bad(const nand_sparse_t *n, uint32_t block) {
    return n && n->bad && block < n->block_count && n->bad[block] != 0u;
}
