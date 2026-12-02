/*
 * S5LBox — persistent storage backing.
 *
 * Why this exists: a jailbreak is fundamentally a *persistent* modification to
 * the guest's storage. Installing Cydia, remounting / read-write, keeping your
 * changes, and above all demonstrating an *untethered* jailbreak that survives
 * a reboot — none of that is possible if guest writes evaporate when the
 * emulator exits. Booting from a RAM disk alone would wipe the jailbreak every
 * launch.
 *
 * This module saves and restores device contents to a host file. It gives full
 * persistence WITHOUT requiring Apple's proprietary FTL on-flash format: the
 * bytes are ours to store however we like, and the guest sees a device whose
 * state survives. Apple's real VFL/FTL remains future work for authentic
 * jailbreak-tool research (see nand.h).
 *
 * Dense NAND keeps its original full-image container for small test devices.
 * Large physical NAND uses a sparse page container: only programmed data/OOB
 * pages and bad-block records are written, with geometry, media fingerprint,
 * payload checksum and exact-length validation. Sparse loads build a separate
 * device and swap it in only after every record validates; saves replace a
 * completed same-directory temporary file so a failed write cannot destroy
 * the previous good image.
 *
 * Only stdio is used, so the core stays portable; the caller supplies the path
 * and therefore owns all platform policy (on iOS, the app's Documents dir).
 *
 * Copyright (c) 2026 j0shua-SYSON. MIT licensed.
 */
#ifndef S5LBOX_STORAGE_H
#define S5LBOX_STORAGE_H

#include <stdbool.h>
#include <stdint.h>
#include "nand.h"
#include "nand_sparse.h"
#include "soc.h"

typedef enum {
    STORAGE_OK = 0,
    STORAGE_ERR_IO,           /* could not open/read/write the file        */
    STORAGE_ERR_FORMAT,       /* not one of our images                     */
    STORAGE_ERR_VERSION,      /* written by an incompatible version        */
    STORAGE_ERR_GEOMETRY,     /* geometry does not match the target device */
    STORAGE_ERR_TRUNCATED,    /* file shorter than its header promises     */
    STORAGE_ERR_CHECKSUM,     /* persisted bytes failed their integrity hash */
    STORAGE_ERR_TRAILING,     /* bytes follow the one complete image       */
    STORAGE_ERR_NOMEM
} storage_status_t;

/* Write the NAND's contents (data, spare and bad-block map) to `path`. */
storage_status_t storage_save_nand(const nand_t *n, const char *path);

/*
 * Restore into an already-initialised NAND. The device's geometry must match
 * the one recorded in the file, otherwise STORAGE_ERR_GEOMETRY is returned and
 * the device is left untouched.
 */
storage_status_t storage_load_nand(nand_t *n, const char *path);

/*
 * Sparse NAND persistence for the physical M68 device. The container stores
 * only materialized pages, their OOB bytes, and bad-block marks; erased pages
 * remain implicit. Loading is transactional and requires matching geometry.
 */
storage_status_t storage_save_sparse_nand(const nand_sparse_t *n,
                                          const char *path);
storage_status_t storage_load_sparse_nand(nand_sparse_t *n,
                                          const char *path);

/* In-memory sparse image transport for browser IndexedDB and backup export.
 * The returned buffer is owned by the caller and must be freed with free().
 * Decode validates completely before replacing the destination medium. */
storage_status_t storage_encode_sparse_nand(const nand_sparse_t *n,
                                            uint8_t **out, size_t *out_size);
storage_status_t storage_decode_sparse_nand(nand_sparse_t *n,
                                            const uint8_t *bytes,
                                            size_t length);

/*
 * NOR persistence. An untethered jailbreak on this SoC (24kpwn) persists its
 * payload in NOR, so flash changes must survive a relaunch just as NAND
 * changes do.
 */
storage_status_t storage_save_nor(const s5l_nor_t *n, const char *path);
storage_status_t storage_load_nor(s5l_nor_t *n, const char *path);

const char *storage_strerror(storage_status_t st);

#endif /* S5LBOX_STORAGE_H */
