/*
 * S5LBox — persistent storage backing (see storage.h for why this exists).
 *
 * The container is deliberately simple and self-describing: a magic, a version,
 * and the geometry the image was written with. Restoring into a device of a
 * different shape is refused rather than silently reinterpreted, because a
 * misread NAND image is exactly the kind of failure that looks like a guest
 * bug for days.
 *
 * Copyright (c) 2026 j0shua-SYSON. MIT licensed.
 */
#include "storage.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define STORAGE_MAGIC   0x334f4956u   /* "VIO3" */
#define STORAGE_VERSION 1u
#define HEADER_WORDS    8u            /* magic, version, 4 geometry, 2 reserved */
/* v1 originally wrote zero in the reserved flag word and no trailer. New
 * writers set bit 0 and append an eight-byte hash. New readers accept exact
 * legacy files; old readers ignore both the flag and trailer, so this adds
 * integrity without making existing consumers unable to restore new images. */
#define STORAGE_FLAG_CHECKSUM 1u
#define STORAGE_KNOWN_FLAGS   STORAGE_FLAG_CHECKSUM

#define STORAGE_FNV64_OFFSET 14695981039346656037ull
#define STORAGE_FNV64_PRIME  1099511628211ull

const char *storage_strerror(storage_status_t st) {
    switch (st) {
        case STORAGE_OK:            return "ok";
        case STORAGE_ERR_IO:        return "could not read or write the file";
        case STORAGE_ERR_FORMAT:    return "not an S5LBox storage image";
        case STORAGE_ERR_VERSION:   return "image written by an incompatible version";
        case STORAGE_ERR_GEOMETRY:  return "image geometry does not match the device";
        case STORAGE_ERR_TRUNCATED: return "image is shorter than its header promises";
        case STORAGE_ERR_CHECKSUM:  return "storage image failed its integrity checksum";
        case STORAGE_ERR_TRAILING:  return "storage image has trailing or reserved data";
        case STORAGE_ERR_NOMEM:     return "out of memory while staging storage image";
        default:                    return "unknown error";
    }
}

static bool wr32(FILE *f, uint32_t v) {
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    return fwrite(b, 1, 4, f) == 4;
}
static bool rd32(FILE *f, uint32_t *v) {
    uint8_t b[4];
    if (fread(b, 1, 4, f) != 4) return false;
    *v = (uint32_t)b[0] | ((uint32_t)b[1] << 8)
       | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    return true;
}

static bool wr64(FILE *f, uint64_t v) {
    return wr32(f, (uint32_t)v) && wr32(f, (uint32_t)(v >> 32));
}

static bool rd64(FILE *f, uint64_t *v) {
    uint32_t lo, hi;
    if (!rd32(f, &lo) || !rd32(f, &hi)) return false;
    *v = (uint64_t)lo | ((uint64_t)hi << 32);
    return true;
}

static uint64_t hash_bytes(uint64_t h, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= STORAGE_FNV64_PRIME; }
    return h;
}

static storage_status_t require_eof(FILE *f) {
    int c = fgetc(f);
    if (c != EOF) return STORAGE_ERR_TRAILING;
    return ferror(f) ? STORAGE_ERR_IO : STORAGE_OK;
}

static char *storage_temp_path(const char *path, const void *tag) {
    size_t n = strlen(path);
    if (n > SIZE_MAX - 40u) return NULL;
    char *tmp = malloc(n + 40u);
    if (!tmp) return NULL;
    snprintf(tmp, n + 40u, "%s.tmp.%p", path, tag);
    return tmp;
}

static bool storage_replace_file(const char *tmp, const char *path) {
#ifdef _WIN32
    return MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING |
                                  MOVEFILE_WRITE_THROUGH) != 0;
#else
    return rename(tmp, path) == 0;
#endif
}

static storage_status_t finish_atomic_save(FILE *f, char *tmp,
                                           const char *path, bool ok) {
    if (fclose(f) != 0) ok = false;
    if (ok && !storage_replace_file(tmp, path)) ok = false;
    if (!ok) remove(tmp);
    free(tmp);
    return ok ? STORAGE_OK : STORAGE_ERR_IO;
}

storage_status_t storage_save_nand(const nand_t *n, const char *path) {
    if (!n || !n->data || !n->bad ||
        (n->spare_size && !n->spare) || !path) return STORAGE_ERR_IO;
    for (uint32_t i = 0; i < n->block_count; i++)
        if (n->bad[i] > 1u) return STORAGE_ERR_FORMAT;

    char *tmp = storage_temp_path(path, n);
    if (!tmp) return STORAGE_ERR_NOMEM;
    FILE *f = fopen(tmp, "wb");
    if (!f) { free(tmp); return STORAGE_ERR_IO; }

    uint32_t pages = nand_total_pages(n);
    size_t dbytes = (size_t)pages * n->page_size;
    size_t sbytes = (size_t)pages * n->spare_size;
    uint64_t hash = STORAGE_FNV64_OFFSET;
    hash = hash_bytes(hash, n->data, dbytes);
    if (sbytes) hash = hash_bytes(hash, n->spare, sbytes);
    hash = hash_bytes(hash, n->bad, n->block_count);

    bool ok = wr32(f, STORAGE_MAGIC) && wr32(f, STORAGE_VERSION)
           && wr32(f, n->page_size) && wr32(f, n->spare_size)
           && wr32(f, n->pages_per_block) && wr32(f, n->block_count)
           && wr32(f, STORAGE_FLAG_CHECKSUM) && wr32(f, 0);

    if (ok) ok = fwrite(n->data, 1, dbytes, f) == dbytes;
    if (ok && sbytes) ok = fwrite(n->spare, 1, sbytes, f) == sbytes;
    if (ok) ok = fwrite(n->bad, 1, n->block_count, f) == n->block_count;
    if (ok) ok = wr64(f, hash);

    /* Complete a sibling file before replacing the only good checkpoint. */
    return finish_atomic_save(f, tmp, path, ok);
}

storage_status_t storage_load_nand(nand_t *n, const char *path) {
    if (!n || !n->data || !n->bad ||
        (n->spare_size && !n->spare) || !path) return STORAGE_ERR_IO;

    FILE *f = fopen(path, "rb");
    if (!f) return STORAGE_ERR_IO;

    uint32_t hdr[HEADER_WORDS];
    for (unsigned i = 0; i < HEADER_WORDS; i++) {
        if (!rd32(f, &hdr[i])) {
            storage_status_t st = ferror(f) ? STORAGE_ERR_IO : STORAGE_ERR_TRUNCATED;
            fclose(f);
            return st;
        }
    }
    if (hdr[0] != STORAGE_MAGIC)   { fclose(f); return STORAGE_ERR_FORMAT; }
    if (hdr[1] != STORAGE_VERSION) { fclose(f); return STORAGE_ERR_VERSION; }
    if ((hdr[6] & ~STORAGE_KNOWN_FLAGS) != 0 || hdr[7] != 0) {
        fclose(f);
        return STORAGE_ERR_TRAILING;
    }

    /* Refuse a geometry mismatch instead of reading the bytes anyway. */
    if (hdr[2] != n->page_size || hdr[3] != n->spare_size ||
        hdr[4] != n->pages_per_block || hdr[5] != n->block_count) {
        fclose(f);
        return STORAGE_ERR_GEOMETRY;
    }

    uint32_t pages = nand_total_pages(n);
    size_t dbytes = (size_t)pages * n->page_size;
    size_t sbytes = (size_t)pages * n->spare_size;
    uint8_t *data = malloc(dbytes);
    uint8_t *spare = sbytes ? malloc(sbytes) : NULL;
    uint8_t *bad = malloc(n->block_count);
    if (!data || (sbytes && !spare) || !bad) {
        free(data); free(spare); free(bad); fclose(f);
        return STORAGE_ERR_NOMEM;
    }

    storage_status_t st = STORAGE_OK;
    if (fread(data, 1, dbytes, f) != dbytes ||
        (sbytes && fread(spare, 1, sbytes, f) != sbytes) ||
        fread(bad, 1, n->block_count, f) != n->block_count) {
        st = ferror(f) ? STORAGE_ERR_IO : STORAGE_ERR_TRUNCATED;
    }

    uint64_t recorded = 0;
    if (st == STORAGE_OK && (hdr[6] & STORAGE_FLAG_CHECKSUM)) {
        if (!rd64(f, &recorded))
            st = ferror(f) ? STORAGE_ERR_IO : STORAGE_ERR_TRUNCATED;
        if (st == STORAGE_OK) {
            uint64_t hash = STORAGE_FNV64_OFFSET;
            hash = hash_bytes(hash, data, dbytes);
            if (sbytes) hash = hash_bytes(hash, spare, sbytes);
            hash = hash_bytes(hash, bad, n->block_count);
            if (hash != recorded) st = STORAGE_ERR_CHECKSUM;
        }
    }
    if (st == STORAGE_OK) {
        for (uint32_t i = 0; i < n->block_count; i++) {
            if (bad[i] > 1u) {
                st = STORAGE_ERR_FORMAT;
                break;
            }
        }
    }
    if (st == STORAGE_OK) st = require_eof(f);
    if (fclose(f) != 0 && st == STORAGE_OK) st = STORAGE_ERR_IO;

    if (st == STORAGE_OK) {
        memcpy(n->data, data, dbytes);
        if (sbytes) memcpy(n->spare, spare, sbytes);
        memcpy(n->bad, bad, n->block_count);
    }
    free(data); free(spare); free(bad);
    return st;
}


/* --------------------------------------------------------- sparse NAND --- */

#define STORAGE_SPARSE_MAGIC   0x31534e56u /* "VNS1" */
#define STORAGE_SPARSE_VERSION 1u
#define STORAGE_SPARSE_HEADER_WORDS 10u

static int compare_page_index(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static bool sparse_write_hashed(FILE *f, const void *bytes, size_t length,
                                uint64_t *hash) {
    if (length && fwrite(bytes, 1, length, f) != length) return false;
    *hash = hash_bytes(*hash, (const uint8_t *)bytes, length);
    return true;
}

static bool sparse_read_hashed(FILE *f, void *bytes, size_t length,
                               uint64_t *hash) {
    if (length && fread(bytes, 1, length, f) != length) return false;
    *hash = hash_bytes(*hash, (const uint8_t *)bytes, length);
    return true;
}

static bool sparse_write_u32(FILE *f, uint32_t value, uint64_t *hash) {
    uint8_t bytes[4] = {
        (uint8_t)value, (uint8_t)(value >> 8),
        (uint8_t)(value >> 16), (uint8_t)(value >> 24)
    };
    return sparse_write_hashed(f, bytes, sizeof bytes, hash);
}

static bool sparse_read_u32(FILE *f, uint32_t *value, uint64_t *hash) {
    uint8_t bytes[4];
    if (!sparse_read_hashed(f, bytes, sizeof bytes, hash)) return false;
    *value = (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
             ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
    return true;
}

storage_status_t storage_save_sparse_nand(const nand_sparse_t *n,
                                          const char *path) {
    if (!n || !n->buckets || !n->bad || !path)
        return STORAGE_ERR_IO;
    if (n->allocated_pages > UINT32_MAX) return STORAGE_ERR_FORMAT;

    size_t page_count = nand_sparse_page_indices(n, NULL, 0u);
    if (page_count != n->allocated_pages || page_count > UINT32_MAX ||
        page_count > SIZE_MAX / sizeof(uint32_t))
        return STORAGE_ERR_FORMAT;

    uint32_t *indices = page_count
        ? malloc(page_count * sizeof *indices) : NULL;
    size_t page_bytes = (size_t)n->page_size + n->spare_size;
    uint8_t *page = page_bytes ? malloc(page_bytes) : NULL;
    if ((page_count && !indices) || (page_bytes && !page)) {
        free(indices); free(page);
        return STORAGE_ERR_NOMEM;
    }

    if (page_count &&
        nand_sparse_page_indices(n, indices, page_count) != page_count) {
        free(indices); free(page);
        return STORAGE_ERR_FORMAT;
    }
    if (page_count > 1u)
        qsort(indices, page_count, sizeof *indices, compare_page_index);

    uint32_t bad_count = 0u;
    for (uint32_t block = 0u; block < n->block_count; block++) {
        if (n->bad[block] > 1u) {
            free(indices); free(page);
            return STORAGE_ERR_FORMAT;
        }
        if (n->bad[block]) bad_count++;
    }

    char *tmp = storage_temp_path(path, n);
    if (!tmp) {
        free(indices); free(page);
        return STORAGE_ERR_NOMEM;
    }
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        free(tmp); free(indices); free(page);
        return STORAGE_ERR_IO;
    }

    uint32_t header[STORAGE_SPARSE_HEADER_WORDS] = {
        STORAGE_SPARSE_MAGIC, STORAGE_SPARSE_VERSION,
        n->page_size, n->spare_size, n->pages_per_block, n->block_count,
        (uint32_t)page_count, bad_count, STORAGE_FLAG_CHECKSUM, 0u
    };
    bool ok = true;
    for (unsigned i = 0u; i < STORAGE_SPARSE_HEADER_WORDS && ok; i++)
        ok = wr32(f, header[i]);
    uint64_t fingerprint = nand_sparse_fingerprint(n);
    if (ok) ok = wr64(f, fingerprint);

    uint64_t hash = STORAGE_FNV64_OFFSET;
    for (size_t i = 0u; i < page_count && ok; i++) {
        uint32_t index = indices[i];
        if (index >= n->total_pages ||
            (i && indices[i - 1u] >= index)) {
            ok = false;
            break;
        }
        ok = nand_sparse_read_page(n, index, page,
                                   n->spare_size ? page + n->page_size : NULL)
          == NAND_OK;
        if (ok) ok = sparse_write_u32(f, index, &hash);
        if (ok) ok = sparse_write_hashed(f, page, page_bytes, &hash);
    }

    for (uint32_t block = 0u; block < n->block_count && ok; block++)
        if (n->bad[block]) ok = sparse_write_u32(f, block, &hash);
    if (ok) ok = wr64(f, hash);

    free(indices);
    free(page);
    return finish_atomic_save(f, tmp, path, ok);
}

storage_status_t storage_load_sparse_nand(nand_sparse_t *n,
                                          const char *path) {
    if (!n || !n->buckets || !n->bad || !path)
        return STORAGE_ERR_IO;
    FILE *f = fopen(path, "rb");
    if (!f) return STORAGE_ERR_IO;

    uint32_t header[STORAGE_SPARSE_HEADER_WORDS];
    storage_status_t status = STORAGE_OK;
    for (unsigned i = 0u; i < STORAGE_SPARSE_HEADER_WORDS; i++) {
        if (!rd32(f, &header[i])) {
            status = ferror(f) ? STORAGE_ERR_IO : STORAGE_ERR_TRUNCATED;
            break;
        }
    }

    if (status == STORAGE_OK && header[0] != STORAGE_SPARSE_MAGIC)
        status = STORAGE_ERR_FORMAT;
    if (status == STORAGE_OK && header[1] != STORAGE_SPARSE_VERSION)
        status = STORAGE_ERR_VERSION;
    if (status == STORAGE_OK &&
        (header[8] != STORAGE_FLAG_CHECKSUM || header[9] != 0u))
        status = STORAGE_ERR_FORMAT;
    if (status == STORAGE_OK &&
        (header[2] != n->page_size || header[3] != n->spare_size ||
         header[4] != n->pages_per_block || header[5] != n->block_count))
        status = STORAGE_ERR_GEOMETRY;
    if (status == STORAGE_OK &&
        (header[6] > nand_sparse_total_pages(n) ||
         header[7] > n->block_count))
        status = STORAGE_ERR_FORMAT;

    uint64_t expected_fingerprint = 0u;
    if (status == STORAGE_OK && !rd64(f, &expected_fingerprint))
        status = ferror(f) ? STORAGE_ERR_IO : STORAGE_ERR_TRUNCATED;

    nand_sparse_t loaded;
    memset(&loaded, 0, sizeof loaded);
    if (status == STORAGE_OK &&
        !nand_sparse_init(&loaded, header[2], header[3],
                          header[4], header[5]))
        status = STORAGE_ERR_NOMEM;

    size_t page_bytes = (size_t)n->page_size + n->spare_size;
    uint8_t *page = status == STORAGE_OK && page_bytes
                  ? malloc(page_bytes) : NULL;
    if (status == STORAGE_OK && page_bytes && !page)
        status = STORAGE_ERR_NOMEM;

    uint64_t hash = STORAGE_FNV64_OFFSET;
    uint32_t previous_index = 0u;
    for (uint32_t i = 0u; status == STORAGE_OK && i < header[6]; i++) {
        uint32_t index = 0u;
        if (!sparse_read_u32(f, &index, &hash) ||
            !sparse_read_hashed(f, page, page_bytes, &hash)) {
            status = ferror(f) ? STORAGE_ERR_IO : STORAGE_ERR_TRUNCATED;
            break;
        }
        if (index >= loaded.total_pages ||
            (i && index <= previous_index)) {
            status = STORAGE_ERR_FORMAT;
            break;
        }
        previous_index = index;
        size_t before = nand_sparse_allocated_pages(&loaded);
        nand_status_t st = nand_sparse_program_page(
            &loaded, index, page,
            loaded.spare_size ? page + loaded.page_size : NULL);
        if (st == NAND_ERR_NOMEM) status = STORAGE_ERR_NOMEM;
        else if (st != NAND_OK) status = STORAGE_ERR_FORMAT;
        else if (nand_sparse_allocated_pages(&loaded) != before + 1u)
            status = STORAGE_ERR_FORMAT; /* reject duplicate/all-erased records */
    }

    uint32_t previous_bad = 0u;
    for (uint32_t i = 0u; status == STORAGE_OK && i < header[7]; i++) {
        uint32_t block = 0u;
        if (!sparse_read_u32(f, &block, &hash)) {
            status = ferror(f) ? STORAGE_ERR_IO : STORAGE_ERR_TRUNCATED;
            break;
        }
        if (block >= loaded.block_count || (i && block <= previous_bad)) {
            status = STORAGE_ERR_FORMAT;
            break;
        }
        previous_bad = block;
        nand_sparse_mark_bad(&loaded, block);
    }

    uint64_t recorded_hash = 0u;
    if (status == STORAGE_OK && !rd64(f, &recorded_hash))
        status = ferror(f) ? STORAGE_ERR_IO : STORAGE_ERR_TRUNCATED;
    if (status == STORAGE_OK && hash != recorded_hash)
        status = STORAGE_ERR_CHECKSUM;
    if (status == STORAGE_OK &&
        nand_sparse_fingerprint(&loaded) != expected_fingerprint)
        status = STORAGE_ERR_CHECKSUM;
    if (status == STORAGE_OK) status = require_eof(f);
    if (fclose(f) != 0 && status == STORAGE_OK) status = STORAGE_ERR_IO;
    free(page);

    if (status == STORAGE_OK) {
        nand_sparse_free(n);
        *n = loaded;
        memset(&loaded, 0, sizeof loaded);
    }
    nand_sparse_free(&loaded);
    return status;
}


/* --------------------------------------------------- sparse NAND memory --- */

static void memory_write_u32(uint8_t *out, size_t *offset, uint32_t value) {
    out[(*offset)++] = (uint8_t)value;
    out[(*offset)++] = (uint8_t)(value >> 8);
    out[(*offset)++] = (uint8_t)(value >> 16);
    out[(*offset)++] = (uint8_t)(value >> 24);
}

static uint32_t memory_read_u32(const uint8_t *bytes, size_t *offset) {
    uint32_t value = (uint32_t)bytes[*offset] |
        ((uint32_t)bytes[*offset + 1u] << 8) |
        ((uint32_t)bytes[*offset + 2u] << 16) |
        ((uint32_t)bytes[*offset + 3u] << 24);
    *offset += 4u;
    return value;
}

static void memory_write_u64(uint8_t *out, size_t *offset, uint64_t value) {
    memory_write_u32(out, offset, (uint32_t)value);
    memory_write_u32(out, offset, (uint32_t)(value >> 32));
}

static uint64_t memory_read_u64(const uint8_t *bytes, size_t *offset) {
    uint32_t low = memory_read_u32(bytes, offset);
    uint32_t high = memory_read_u32(bytes, offset);
    return (uint64_t)low | ((uint64_t)high << 32);
}

storage_status_t storage_encode_sparse_nand(const nand_sparse_t *n,
                                            uint8_t **out, size_t *out_size) {
    if (!out || !out_size) return STORAGE_ERR_IO;
    *out = NULL;
    *out_size = 0u;
    if (!n || !n->buckets || !n->bad) return STORAGE_ERR_IO;

    size_t page_count = nand_sparse_page_indices(n, NULL, 0u);
    if (page_count != n->allocated_pages || page_count > UINT32_MAX ||
        page_count > SIZE_MAX / sizeof(uint32_t))
        return STORAGE_ERR_FORMAT;

    uint32_t *indices = page_count
        ? malloc(page_count * sizeof *indices) : NULL;
    if (page_count && !indices) return STORAGE_ERR_NOMEM;
    if (page_count &&
        nand_sparse_page_indices(n, indices, page_count) != page_count) {
        free(indices);
        return STORAGE_ERR_FORMAT;
    }
    if (page_count > 1u)
        qsort(indices, page_count, sizeof *indices, compare_page_index);

    uint32_t bad_count = 0u;
    for (uint32_t block = 0u; block < n->block_count; block++) {
        if (n->bad[block] > 1u) {
            free(indices);
            return STORAGE_ERR_FORMAT;
        }
        if (n->bad[block]) bad_count++;
    }

    uint64_t page_bytes = (uint64_t)n->page_size + n->spare_size;
    uint64_t record_bytes = 4u + page_bytes;
    uint64_t total = 48u + 8u; /* header + fingerprint + hash trailer */
    if (page_count && record_bytes >
        (UINT64_MAX - total) / page_count) {
        free(indices);
        return STORAGE_ERR_NOMEM;
    }
    total += (uint64_t)page_count * record_bytes;
    if ((uint64_t)bad_count * 4u > UINT64_MAX - total) {
        free(indices);
        return STORAGE_ERR_NOMEM;
    }
    total += (uint64_t)bad_count * 4u;
    if (total > SIZE_MAX) {
        free(indices);
        return STORAGE_ERR_NOMEM;
    }

    uint8_t *bytes = malloc((size_t)total);
    if (!bytes) {
        free(indices);
        return STORAGE_ERR_NOMEM;
    }
    size_t offset = 0u;
    const uint32_t header[STORAGE_SPARSE_HEADER_WORDS] = {
        STORAGE_SPARSE_MAGIC, STORAGE_SPARSE_VERSION,
        n->page_size, n->spare_size, n->pages_per_block, n->block_count,
        (uint32_t)page_count, bad_count, STORAGE_FLAG_CHECKSUM, 0u
    };
    for (unsigned i = 0u; i < STORAGE_SPARSE_HEADER_WORDS; i++)
        memory_write_u32(bytes, &offset, header[i]);
    memory_write_u64(bytes, &offset, nand_sparse_fingerprint(n));

    uint64_t hash = STORAGE_FNV64_OFFSET;
    size_t page_size = (size_t)page_bytes;
    uint8_t *page = page_size ? malloc(page_size) : NULL;
    if (page_size && !page) {
        free(indices);
        free(bytes);
        return STORAGE_ERR_NOMEM;
    }
    bool ok = true;
    for (size_t i = 0u; i < page_count && ok; i++) {
        uint32_t index = indices[i];
        if (index >= n->total_pages || (i && indices[i - 1u] >= index)) {
            ok = false;
            break;
        }
        ok = nand_sparse_read_page(n, index, page,
                                   n->spare_size ? page + n->page_size : NULL)
             == NAND_OK;
        if (!ok) break;
        memory_write_u32(bytes, &offset, index);
        memcpy(bytes + offset, page, page_size);
        offset += page_size;
        hash = hash_bytes(hash, bytes + offset - page_size - 4u,
                          page_size + 4u);
    }
    for (uint32_t block = 0u; block < n->block_count && ok; block++) {
        if (n->bad[block]) {
            size_t record_start = offset;
            memory_write_u32(bytes, &offset, block);
            hash = hash_bytes(hash, bytes + record_start, 4u);
        }
    }
    if (ok && offset + 8u == (size_t)total) {
        memory_write_u64(bytes, &offset, hash);
    } else {
        ok = false;
    }
    free(page);
    free(indices);
    if (!ok || offset != (size_t)total) {
        free(bytes);
        return STORAGE_ERR_FORMAT;
    }
    *out = bytes;
    *out_size = offset;
    return STORAGE_OK;
}

storage_status_t storage_decode_sparse_nand(nand_sparse_t *n,
                                            const uint8_t *bytes,
                                            size_t length) {
    if (!n || !n->buckets || !n->bad || !bytes)
        return STORAGE_ERR_IO;
    if (length < 56u) return STORAGE_ERR_TRUNCATED;

    size_t offset = 0u;
    uint32_t header[STORAGE_SPARSE_HEADER_WORDS];
    for (unsigned i = 0u; i < STORAGE_SPARSE_HEADER_WORDS; i++)
        header[i] = memory_read_u32(bytes, &offset);

    if (header[0] != STORAGE_SPARSE_MAGIC) return STORAGE_ERR_FORMAT;
    if (header[1] != STORAGE_SPARSE_VERSION) return STORAGE_ERR_VERSION;
    if (header[8] != STORAGE_FLAG_CHECKSUM || header[9] != 0u)
        return STORAGE_ERR_FORMAT;
    if (header[2] != n->page_size || header[3] != n->spare_size ||
        header[4] != n->pages_per_block || header[5] != n->block_count)
        return STORAGE_ERR_GEOMETRY;
    if (header[6] > nand_sparse_total_pages(n) ||
        header[7] > n->block_count)
        return STORAGE_ERR_FORMAT;

    uint64_t expected_fingerprint = memory_read_u64(bytes, &offset);
    uint64_t page_bytes = (uint64_t)n->page_size + n->spare_size;
    uint64_t record_bytes = 4u + page_bytes;
    uint64_t expected_length = 48u + 8u;
    if (header[6] && record_bytes >
        (UINT64_MAX - expected_length) / header[6])
        return STORAGE_ERR_FORMAT;
    expected_length += (uint64_t)header[6] * record_bytes;
    if ((uint64_t)header[7] * 4u > UINT64_MAX - expected_length)
        return STORAGE_ERR_FORMAT;
    expected_length += (uint64_t)header[7] * 4u;
    if (expected_length > length) return STORAGE_ERR_TRUNCATED;
    if (expected_length < length) return STORAGE_ERR_TRAILING;

    nand_sparse_t loaded;
    memset(&loaded, 0, sizeof loaded);
    if (!nand_sparse_init(&loaded, header[2], header[3],
                          header[4], header[5]))
        return STORAGE_ERR_NOMEM;

    storage_status_t status = STORAGE_OK;
    uint32_t previous_index = 0u;
    uint64_t hash = STORAGE_FNV64_OFFSET;
    size_t page_size = (size_t)page_bytes;
    for (uint32_t i = 0u; i < header[6] && status == STORAGE_OK; i++) {
        size_t record_start = offset;
        uint32_t index = memory_read_u32(bytes, &offset);
        if (index >= loaded.total_pages || (i && index <= previous_index)) {
            status = STORAGE_ERR_FORMAT;
            break;
        }
        previous_index = index;
        const uint8_t *page = bytes + offset;
        offset += page_size;
        hash = hash_bytes(hash, bytes + record_start, page_size + 4u);
        size_t before = nand_sparse_allocated_pages(&loaded);
        nand_status_t st = nand_sparse_program_page(
            &loaded, index, page,
            loaded.spare_size ? page + loaded.page_size : NULL);
        if (st == NAND_ERR_NOMEM) status = STORAGE_ERR_NOMEM;
        else if (st != NAND_OK) status = STORAGE_ERR_FORMAT;
        else if (nand_sparse_allocated_pages(&loaded) != before + 1u)
            status = STORAGE_ERR_FORMAT;
    }

    uint32_t previous_bad = 0u;
    for (uint32_t i = 0u; i < header[7] && status == STORAGE_OK; i++) {
        size_t record_start = offset;
        uint32_t block = memory_read_u32(bytes, &offset);
        hash = hash_bytes(hash, bytes + record_start, 4u);
        if (block >= loaded.block_count || (i && block <= previous_bad)) {
            status = STORAGE_ERR_FORMAT;
            break;
        }
        previous_bad = block;
        nand_sparse_mark_bad(&loaded, block);
    }

    if (status == STORAGE_OK) {
        uint64_t recorded_hash = memory_read_u64(bytes, &offset);
        if (offset != length || hash != recorded_hash)
            status = STORAGE_ERR_CHECKSUM;
    }
    if (status == STORAGE_OK &&
        nand_sparse_fingerprint(&loaded) != expected_fingerprint)
        status = STORAGE_ERR_CHECKSUM;
    if (status == STORAGE_OK) {
        nand_sparse_free(n);
        *n = loaded;
        memset(&loaded, 0, sizeof loaded);
    }
    nand_sparse_free(&loaded);
    return status;
}

/* --------------------------------------------------------------- NOR ---- */

#define STORAGE_NOR_MAGIC 0x524f4e56u   /* "VNOR" */

storage_status_t storage_save_nor(const s5l_nor_t *n, const char *path) {
    if (!n || !n->data || !path) return STORAGE_ERR_IO;

    char *tmp = storage_temp_path(path, n);
    if (!tmp) return STORAGE_ERR_NOMEM;
    FILE *f = fopen(tmp, "wb");
    if (!f) { free(tmp); return STORAGE_ERR_IO; }

    uint64_t hash = hash_bytes(STORAGE_FNV64_OFFSET, n->data, n->size);
    bool ok = wr32(f, STORAGE_NOR_MAGIC) && wr32(f, STORAGE_VERSION)
           && wr32(f, n->size) && wr32(f, STORAGE_FLAG_CHECKSUM);
    if (ok) ok = fwrite(n->data, 1, n->size, f) == n->size;
    if (ok) ok = wr64(f, hash);

    return finish_atomic_save(f, tmp, path, ok);
}

storage_status_t storage_load_nor(s5l_nor_t *n, const char *path) {
    if (!n || !n->data || !path) return STORAGE_ERR_IO;

    FILE *f = fopen(path, "rb");
    if (!f) return STORAGE_ERR_IO;

    uint32_t hdr[4];
    for (unsigned i = 0; i < 4; i++) {
        if (!rd32(f, &hdr[i])) {
            storage_status_t st = ferror(f) ? STORAGE_ERR_IO : STORAGE_ERR_TRUNCATED;
            fclose(f);
            return st;
        }
    }
    if (hdr[0] != STORAGE_NOR_MAGIC) { fclose(f); return STORAGE_ERR_FORMAT; }
    if (hdr[1] != STORAGE_VERSION)   { fclose(f); return STORAGE_ERR_VERSION; }
    if (hdr[2] != n->size)           { fclose(f); return STORAGE_ERR_GEOMETRY; }
    if ((hdr[3] & ~STORAGE_KNOWN_FLAGS) != 0) {
        fclose(f);
        return STORAGE_ERR_TRAILING;
    }

    uint8_t *data = malloc(n->size);
    if (!data) { fclose(f); return STORAGE_ERR_NOMEM; }
    storage_status_t st = fread(data, 1, n->size, f) == n->size
                        ? STORAGE_OK
                        : (ferror(f) ? STORAGE_ERR_IO : STORAGE_ERR_TRUNCATED);

    uint64_t recorded = 0;
    if (st == STORAGE_OK && (hdr[3] & STORAGE_FLAG_CHECKSUM)) {
        if (!rd64(f, &recorded))
            st = ferror(f) ? STORAGE_ERR_IO : STORAGE_ERR_TRUNCATED;
        if (st == STORAGE_OK &&
            hash_bytes(STORAGE_FNV64_OFFSET, data, n->size) != recorded)
            st = STORAGE_ERR_CHECKSUM;
    }
    if (st == STORAGE_OK) st = require_eof(f);
    if (fclose(f) != 0 && st == STORAGE_OK) st = STORAGE_ERR_IO;
    if (st != STORAGE_OK) { free(data); return st; }

    /* Contents changed underneath the directory, so rebuild it. */
    memcpy(n->data, data, n->size);
    free(data);
    s5l_nor_scan(n);
    return STORAGE_OK;
}
