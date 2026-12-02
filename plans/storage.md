# Move filesystem storage out of guest RAM

## Recommended boundary

Run the genuine 1A543a flash stack over an emulated FMC controller and raw NAND
backing. Do not write a second host implementation of Apple's FTL. The firmware
already contains `AppleNANDFTL`, including VFL/FTL initialization, formatting
and block-device publication. The missing emulator boundary is below it.

This is larger than attaching an HFSX image to the existing raw NAND helper.
The first implementation gate should be one bank's reset and READ ID transaction,
validated against the real driver's behavior. It should not claim filesystem
support or change the default starting phone yet.

## What exists

| Component | Evidence and current limitation |
| --- | --- |
| Raw NAND | `nand_sparse_t` now represents the full two-bank, 4 GiB-class geometry with implicit erased pages, lazy data/OOB pages, 1-to-0 programming, erase and bad-block state. The older dense `nand_t` remains for small tests. |
| NAND persistence | `storage.c` now has transactional sparse file and memory-image APIs. The browser stores the NAND image beside its checkpoint in one IndexedDB record and exports both as `.iphone`. Native frontend startup/save wiring remains. |
| Guest controller | The M68 machine owns a sparse NAND store, routes FMC read/program/erase FIFO transactions to it, and includes transfer state in snapshot v45. Page transactions are based on the related S5L driver and remain unvalidated by an unchanged iPhone OS boot. |
| Host VFL/FTL | Absent, explicitly deferred by `nand.h`. Raw page tests are not guest storage integration tests. |
| Guest stack | Kernel prelink personalities include `AppleS5L8900XFMC`, `IOFlashStorage`, `AppleNANDFTL`, `IOBlockStorageDriver`, partition schemes and `IOMediaBSDClient`. |
| Boot path | `bringup_os1.c` copies the entire RAM disk into DRAM and places subsequent boot reservations above it. The workaround consumes wired guest memory. |

The inherited `md_bridge.c` and `md_raw_bridge.c` also provide host-backed
memory-disk transfer mechanisms, but their documented ABI requires replacing
audited guest instructions with Thumb SVC patches. They are not an eligible
shortcut under this project's unchanged-Apple-binary rule. Reusing their generic
backing abstractions does not remove the need for a genuine guest device boundary.

The stock matching chain is `AppleARMIODevice` (`fmc,s5l8900x`) → FMC →
`IOFlashStorageDevice` named `disk` → `AppleNANDFTL` → block storage/IOMedia →
partition scheme and BSD disk nodes. The device tree describes FMC at physical
`0x38a00000`, size `0x1000`, IRQ 20, DMA FIFO address `0x38a00080`, and a disk
bank mask `0x0f`. These are taken from the shipped M68 device tree, not inferred
from later phones.

The prelinked bundle contains both FMC and higher-probe-score ADM-FMC
personalities. The current real boot selects the ordinary FMC path: it prints
`AppleS5L8900XFMC::start` and executes its reset and READ ID helpers. A mandatory
ADM microcode implementation is therefore not the first blocker on this boot.

## Native probe: the first missing behavior

The unchanged current core, clean compact RAM disk and 300 million guest
instructions produce this trace:

| Instruction | Access | Meaning demonstrated by guest code |
| ---: | --- | --- |
| 131,769,952 | write `0x800` to FMC `+0x04` | Controller reset request. |
| 131,769,956 / 959 | read `+0x04` → 0 | Driver waits for reset bit `0x800` to clear. |
| 131,769,996 | write `0x779ff` to `+0x00` | Controller/bank selection setup. |
| 131,770,001 | write `0xff` to `+0x08` | NAND reset command. |
| 144,240,269 | read `+0x48` → 0 | Driver samples bank reset completion after its delay. |
| 144,240,275 | write `0xff0` to `+0x48` | Acknowledge the bank-completion bits. |

The guest reports `no NAND flash banks are ready`. Disassembly at
`0xc0420208` shows the reset helper shifting status bits 4–11 into a bank mask.
The missing status therefore prevents bank discovery before any flash page
data or FTL metadata is accessed.

A separate **diagnostic-only** bus wrapper responds with bank 0's completion
bit (`0x10`) after command `0xff`. The unchanged guest then proceeds to:

1. Select bank 0 (`+0x00 = 0x77803`).
2. Issue READ ID (`+0x08 = 0x90`).
3. Set address count/address (`+0x2c = 0`, `+0x0c = 0`).
4. Start the address cycle (`+0x04 = 1`).
5. Poll status `+0x48` for bit `0x04`, then time out because the probe does not
   implement address completion.

This is a positive discovery gate, not a functioning NAND model. The wrapper is
kept under `.context/storage/fmc-probe.c`; it is not compiled into production.
`probe.err` and `probe-serial.log` contain the unchanged-core run;
`reset-probe.log` contains the one-bank diagnostic response.

Further static evidence in `_fmcReadID` (`0xc0420d74`) gives the next bounded
transaction: address completion is W1C bit `0x04`; `+0x30 = 3` requests four
bytes; `+0x04 = 0x7e2` starts the read; status bit `0x08` marks data ready; the
driver reads the word from `+0x80` and acknowledges completion. Its bundled
`device-info-list` contains supported IDs, including `0x9551d3ec`. Geometry
must be confirmed from the selected entry and the driver's published properties;
the raw helper's default page/block constants are not sufficient evidence.

## FMC and sparse NAND connection landed

The M68 machine now owns a two-bank sparse NAND device with 2,048-byte data
pages, 64-byte spare/OOB areas, 128 pages per block, and 8,192 blocks per bank.
Erased pages consume no per-page allocation. FMC reads at `0x38a00080` now
pull actual bytes from this backing instead of returning a hard-coded page
pattern. Bank selection maps the same row into the corresponding bank's half
of the sparse physical page space.

The measured 1A543a reset and READ ID transaction remains intact. Its selected
READ ID value is `0x2555d5ec`, recorded for original iPhone1,1 NAND in the
October 1, 2007 IORegistry capture
([source](https://pastebin.ca/722364)). The page-read side now supports the
S5L-family sequence READ (0x00), five address cycles through ADDR0/ADDR1,
READ2 (0x30), GET STATUS (0x70), then data-out through the FMC FIFO. Main data
and spare/OOB are separate transfers (0x800 and 0x40 bytes), matching the
transaction structure in the related S5L8700 Rockbox NAND driver
([driver source](https://github.com/Rockbox/rockbox/blob/master/firmware/target/arm/s5l8700/ipodnano2g/nand-nano2g.c)).
That reference confirms the address packing, command sequence, ready bit
(0x40), DMA FIFO use, and separate main/spare transfers for the S5L family; it
is not a substitute for validating the exact iPhone1,1 1A543a driver.

The PL080 engine can drain the FMC FIFO into guest DRAM and feed main/OOB bytes
from guest DRAM into the write FIFO. The tested transfer direction/flow settings
are peripheral-to-memory for reads and memory-to-peripheral for writes. The S5L
reference toggles `FMCTRL0_ENABLEDMA` (0x400) in the bank configuration around
DMA, clears both FIFOs (0xC0) after data-out reads, and clears the read FIFO
(0x80) after data-in writes. Program-confirm commits the staged page via the raw
NAND one-way bit-programming rules; erase-confirm erases the containing block.
The erase address uses `FMADDR0` with two address cycles and deliberately does
not depend on a stale `FMADDR1` value. Program/erase status polling returns
0x40 (ready) or 0x41 (fail) and the `READ (0x00)` command exits status mode.

Native FMC tests cover separate main/OOB DMA transfers in both directions,
in-flight program-buffer checkpoint restore, incomplete-program rejection,
program-confirm readback, block-erase readback, stale-high-address handling,
bad-block status, two-bank mapping, and media-identity mismatch on restore.
FMC page address, bank, read/write FIFO progress, and the in-flight 2,112-byte
program buffer are included in snapshot version 45. The sparse NAND pointer
and committed flash contents remain host-owned and are not copied into
CPU/device checkpoints; snapshot GEOM carries NAND geometry and a content
fingerprint and rejects a different live medium before restoring the CPU.

This is a **raw NAND transaction path**, not a completed disk. It does not yet
implement the 1A543a ECC engine, persistent sparse NAND backing, Apple VFL/FTL
initialization, block-device publication, or a mounted filesystem. The page
read/program/erase sequence and DMA configuration are derived from the related
S5L family driver and still need exact validation against unchanged iPhone1,1
1A543a execution. Full CMake/CTest and a guest boot through real page reads are
not yet verified.

## Implementation gates

1. **Unchanged-guest validation of FMC reads.** Run 1A543a past bank discovery,
   compare the actual page command/address/control sequence with the model, and
   verify its PL080 transfers land the expected main and OOB bytes in guest RAM.
   The related S5L8700 reference is evidence for the protocol family, not proof
   of identical 8900 timing and register semantics.
2. **Unchanged-guest write/erase validation and ECC.** Compare the exact
   1A543a program and erase command sequences, FIFO controls, status bits and
   failure behavior against this family-derived implementation. Reproduce the
   1A543a ECC path and results; do not treat the related S5L8700 reference as
   proof that 8900 ECC registers or timings are identical.
3. **Guest creates its own metadata.** The binary contains `nand-erase` and
   `nand-enable-reformat` boot-argument paths and a warning to use PurpleRestore
   for blank NAND. On a separate disposable device, investigate whether the
   genuine formatting path can construct VFL/FTL metadata and publish block
   media. Presence of these strings does not prove automatic formatting works.
   If it requires restore software, that becomes an explicit dependency instead
   of guessing on-flash metadata. The raw erase/program commands now exist in
   the FMC model; they must be validated against the actual guest's command and
   status sequence before any filesystem-formatting claim.
4. **Filesystem on disk.** After real block I/O and formatting work, create the
   partition/filesystem layout expected by the actual driver and stock fstab.
   First mount a secondary filesystem while booting the known RAM disk; write,
   flush, reboot and verify a file. Then cold boot root from disk and remove the
   large RAM-disk reservation. Measure guest free/wired memory and repeat real
   app workflows. Do not infer `/dev/disk0s1` readiness merely from an FMC ID.

## Sparse NAND and FMC connection

The M68 machine owns a two-bank `nand_sparse_t` with 2,048-byte data pages,
64-byte OOB areas, 128 pages per block, and 8,192 blocks per bank. Erased pages
are implicit. Programmed pages are allocated lazily; program enforces the NAND
1-to-0 rule, block erase frees the affected entries, and bad-block marks are
retained. The older dense `nand_t` API remains available for small tests.

The FMC is connected to this device through the existing machine MMIO bus.
Page reads feed real data and OOB bytes through the FMC FIFO, and PL080 DMA
moves them into guest DRAM. Page program accepts guest DMA data into a staged
2,112-byte page buffer and commits only on program-confirm. Block erase changes
raw NAND only on erase-confirm. The FMC's in-flight read/write state is included
in snapshot version 45.

The snapshot GEOM section now records NAND geometry and a deterministic media
fingerprint covering programmed data, OOB, and bad-block marks. A machine
checkpoint is rejected before CPU restore if the live NAND differs from the
media it was saved with. The core keeps media host-owned rather than embedding
multi-gigabytes in the CPU snapshot. Without a paired disk image, a fresh machine
starts erased; the browser now restores the paired image before loading the
checkpoint.

The reset/READ-ID sequence is measured from 1A543a. Page read, program and
erase sequencing is derived from the related S5L controller family; it remains
unverified against the exact 1A543a driver. ECC, native CLI/frontend auto-load
and auto-save, Apple VFL/FTL initialization, block-device publication, and a
mounted filesystem remain future work. The existing dense `storage.c` container
is not a suitable multi-gigabyte sparse backing format.

## Backing and persistence constraints

The core now exposes a native sparse NAND image format through
`storage_save_sparse_nand()` and `storage_load_sparse_nand()`. It writes only
materialized page/OOB records plus bad-block indices, sorted by physical index.
The versioned header stores geometry and the media fingerprint; the payload
has an integrity checksum. Loading builds a separate sparse device, rejects
duplicate/noncanonical records, checks exact EOF and fingerprint, and only then
replaces the live sparse device. Saving uses the existing same-directory
temporary-file/atomic-replace path. Native round-trip, bad-block, checksum
corruption, and transactional-load tests are included.

The browser frontend now captures the sparse NAND image synchronously beside
the CPU/device snapshot, then writes both into the same IndexedDB record. On
startup it imports NAND before snapshot restore so the media fingerprint check
runs against the matching flash. Export produces a single \`.iphone\` file with
both components; import restores both, and raw v39 snapshots remain importable
as erased-media legacy saves. The browser currently caps the complete backup at
512 MiB. The native CLI/frontend still needs to call the sparse save/load APIs
at startup and shutdown. Do not use the dense whole-image container for the
physical device or regress to eager multi-gigabyte allocation.

A CPU/device checkpoint carries NAND geometry and the committed-media
fingerprint and refuses to load against a different live medium. The browser
stores its sparse image and checkpoint together in one IndexedDB record and
restores media before CPU state. This is an atomic paired save at the frontend
record level; it is not a content-addressed, immutable NAND generation system.
A native frontend must follow the same ordering and keep a previous valid
checkpoint/media pair. Include any in-flight controller/DMA state in
checkpoints. Existing v39 RAM-disk profiles remain loadable as erased NAND and
must not silently acquire a different disk geometry.

Compaction is the verified current mitigation. This storage work removes its
6.125 MiB free-space constraint only after real block I/O and persistence gates
pass. It is independent of CPU throughput work and should not delay current
browser speed experiments.

## Newly reproduced Z1 checkpoint limitation

The isolated Wi-Fi checkpoint test exposed a limitation in the existing v39 touchscreen serializer: it writes receive/packet lengths but clears them on load, and omits the receive buffer and device uptime. The captured, deselected controller had `rx_len=8`; fresh loading changed it to zero before execution. Actual next-byte and touch timestamp controls demonstrate that the omitted fields can affect subsequent behavior. Existing Home/persistence gates do not cover every mid-transaction save boundary.

[The failed checkpoint and diagnosis](https://github.com/kelindi/iphone-1/releases/tag/traces-archive) (`docs/traces/sdio-checkpoint/README.md` in the traces archive) remain preserved. A private, versioned Wi-Fi research package is being extended with complete Z1 state and exact fresh-load comparison; this does not repair the production snapshot format. Before release claims cover arbitrary save instants, add a versioned production representation for the missing state, retain old-save compatibility, and test real selected/deselected SPI transactions plus touch timestamps/velocity after restore. Do not hide this limitation by normalizing compared bytes.
