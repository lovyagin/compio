# Library Architecture

## Overview

The compio library provides compressed archive functionality with multiple compression algorithms, block-based storage, and efficient memory management.

## Core Components

### 1. Archive Header

The archive header stores metadata including:
- Magic number (file signature, the same for every format version)
- Feature flags (see [Compatibility](#compatibility))
- B-Tree root address
- Address, size and checksum of the files table (name, size and id of every file)
- Allocator state (offset and size)
- Block size and B-Tree degree
- **Compression type** - identifies which compression algorithm was used

### 2. Compression System

#### Supported Algorithms
- **ZLIB** - Balanced compression
- **LZ4** - Default, fast compression/decompression
- **Zstandard** - Modern efficient compression
- **Brotli** - High compression ratio
- **Dummy** - No compression

#### Compression Type Persistence
The compressor identifier is stored in the archive header as the `compression_type` field.
Built-in compressors use identifiers 1..5; values up to `COMPIO_COMPRESS_CUSTOM - 1` are
reserved for future built-ins, and custom compressors take identifiers from
`COMPIO_COMPRESS_CUSTOM` (0x10000) up. When an existing archive is opened, the identifier of the
supplied compressor must equal the stored one, otherwise opening fails with `EINVAL`. The library
cannot adopt the compressor from the header, because only the caller has the code of a custom
one; `compio_build_compressor_by_type` builds the matching built-in compressor.

#### Compressor per block
The header field names the compressor of *new* blocks. Every block records the codec that packed
it (`0` = stored as is, otherwise a `compression_type`), so one archive can hold blocks of several
algorithms. `compio_set_compressor` switches the algorithm for new blocks while the archive is
open. Opening an archive with a compressor other than the one in the header fails with `EINVAL`
unless `allow_compressor_change` is set in the config; then the config compressor packs the new
blocks and replaces the header field at the next publication (a read-only open leaves the header
as it is). `compio_recompress` rewrites the blocks of other codecs with the current one; a block
stored uncompressed stays as it is. Blocks of a built-in codec are decoded without any setup. A
block of an external codec needs `compio_register_compressor` after the archive is opened (a
block whose codec is unknown fails to read with `ENOTSUP`). A compressed block also carries a
checksum of its uncompressed bytes, so a compressor that decodes to something else than it
encoded is detected on read even if the stored bytes are intact.

#### Codec chosen by the data
With `compression_goal` set, the config compressor packs only the files table, and the codec of
each new block is chosen by the data of its file. The first block of a file and then every 4th,
8th and so on up to every 64th block is a probe: it is packed with all candidates of the goal.
The price of a candidate is the time it takes to pack and unpack a block plus the time to move the
packed bytes. The first part is a constant per codec, the second assumes 200, 30 or 2 MiB/s for
`FAST`, `BALANCED` and `SMALL`. The candidate with the lowest price, averaged over the last few
probes, packs the blocks that follow, so a single odd block does not switch the codec. A block that
its codec does not shrink is stored and brings the next probe forward; while blocks are stored
without trying, at least every 9th one is a probe. No clock is read, so the same writes with the
same number of compression threads give the same archive.

#### Shuffled blocks
Compressors look for repeated byte strings, and arrays of binary numbers have few: the slowly
changing bytes of neighbouring values are separated by bytes that look random. With `byte_shuffle`
set, a probe also packs a rearranged copy of the block with every codec of the goal. The block is
seen as rows of `width` bytes; each byte is replaced by its difference (modulo 256) to the byte one
row above, and the bytes of each column are stored together, first column first. Bytes after the
last whole row stay as they are.

The width is the distance from 2 to 64 at which the bytes of a 2 KiB sample repeat most often. If
fewer than one byte in eight repeats, as in most text and machine code, the rearranged copy is not
tried. Between probes the width of the last probe is used, and a block that does not repeat at that
distance is packed without shuffling and brings the next probe forward.

The price: blocks packed with LZ4 take up to twice as long to unpack, a probe takes longer, and the
archive cannot be opened by versions that do not know the feature. For that reason the option is
off by default.

### 3. Storage System

#### Block-based Storage
Files are split into blocks of variable size: `block_size` (default 16 KiB) is the
target used when incoming data is cut into blocks, and inserts and erases keep
every block between `block_size__minimum` and `block_size__maximum`. Each block is:
- Compressed independently
- Stored with metadata (codec, stored size, original size, owner back-reference, checksums)
- Indexed in B-Tree by (file id, position)

#### Shared blocks
With `deduplicate` set, equal blocks are stored once and several index entries point at the same
address. Two things make this work:
- **Cutting by content.** Appended data is cut where a rolling hash of the last 64 bytes has a
  certain pattern, into blocks of 1/4 to 4 times `block_size` (within the minimum and maximum).
  After an insertion or a removal the cuts fall into the same places again, so only the blocks
  around the change differ. Blocks of a fixed size would all differ from there on.
- **Sharing.** Before a block is written, its content is looked up by hash among the blocks
  written since the archive was opened. The found block is read back and compared, so a hash
  collision costs time but no data. Its codec must be one the block would be stored with.

The number of entries that point at a block is kept in memory only. It is counted from the index
when an archive with shared blocks is opened, and the space of a
block is freed when its last entry goes. Compaction moves a shared block once and updates every
entry. The journal needs no records of its own: replayed writes find their duplicates again. The
owner key inside a shared block names the entry that wrote it, so in such an archive a block of
another file is not reported as misplaced, and `compio_repair` can give a shared block to all its
owners only while the index is readable.

An archive written without `deduplicate` is converted by opening it with the option and calling
`compio_recompress`, which writes every block again. The blocks keep their cuts, so equal files are
shared, and shifted copies are not.

The first shared block sets `COMPIO_INCOMPAT_SHARED_BLOCKS` in the header. An archive that has never
shared a block stays readable by earlier versions, even if it was written with `deduplicate`.

#### Block Allocator
Manages free space in the archive file with strategies:
- **First-fit** - Use first suitable block
- **Best-fit** - Use smallest suitable block (default)
- **Worst-fit** - Use largest suitable block
- **Next-fit** - Continue from last position

Free regions are kept in memory in two ordered indexes, by offset and by size, and are
saved in the archive on flush and close. Releasing a region and allocating with best fit
or worst fit take logarithmic time in the number of free regions; first fit and next fit
walk the regions in address order. Adjacent free regions are merged as soon as they appear.
Fragmentation is the share of the archive taken by free regions. It is checked at every
header publication (`compio_flush`, `compio_end_batch`, a checkpoint at `wal_max_size_bytes`
or `reserved_space_threshold`)
and on close. Space freed since the previous publication is still referenced by the durable
header and is reused by the following writes, so a publication counts only space that stayed
free over a whole interval; close counts all free space. When the share exceeds
`fragmentation_threshold`, the archive is compacted. Compaction never writes into space
that the last published header still references: starting from the highest address, each
data block, B-tree node (copied along its path from the root), the files table and the
allocator state moves into the lowest free region below it that fits. The space it leaves
becomes free once a header without the old references is published, so compaction runs in
rounds that each end in a checkpoint, and the container is cut behind the last live byte
after the final one. A crash at any point leaves the archive as of the last checkpoint. A
gap smaller than every item above it can remain.

Between two publications the old copy of every rewritten block stays reserved for the durable
header, so rewriting a whole archive in one interval takes twice its size. A block written
after the publication is released at once when it is rewritten, which is why it is not more.
`reserved_space_threshold` bounds this: once the old copies take a larger share of the
container, the header is published and the following writes reuse their space. The container
then settles at a steady share of free space instead of being compacted, so it can be larger
after close than without the limit.

With `fill_holes_with_zeros` freed regions are returned to the filesystem by hole punching (Linux, macOS, Windows).

### 4. Indexing (B-Tree)

B-Tree index maps (file id, block position) → (storage address, block size).
- Configurable degree (branching factor)
- An insertion or removal shifts the positions of all blocks behind it by a number stored next to
  the child pointers, so it changes one path from the root and none of those blocks
- Cached nodes for performance
- Persistent on disk

### 5. Caching

Two caches, both sized in entries:
- **Node cache** (`cache_size__nodes`) - B-Tree nodes, LRU
- **Block cache** (`cache_size__blocks`) - uncompressed blocks, 2Q with a ghost queue;
  one budget shared by all files of the archive

A modified block is compressed and written when it leaves the cache or on `compio_flush`.
A flush writes what is modified and keeps both caches warm.

### 6. Crash Safety

Nothing the durable header references is overwritten before the next header is
durable: data blocks, index nodes, the files table and the allocator state are
written to fresh space, and space freed since the last publication is reused only
after the next one. A crash therefore returns the state of the last published
header (`compio_flush`, `compio_end_batch`, close, or an automatic checkpoint).

With the write-ahead log enabled, every operation also appends itself to the
journal: the file name, the position and the bytes written or inserted (or the
length erased). Modified blocks stay in the cache and are compressed only when
they leave it or at a publication, so a small write costs its own bytes in the
journal, not a rewrite of the block it touches. Outside a batch each operation
commits its record; automatic batches commit when they end. On open, recovery
re-executes the committed operations on the published state and publishes the
result, so every completed operation survives a crash. An explicit batch is
atomic: it is lost as a whole unless its end completed. A crash during recovery
changes nothing, because recovery publishes only at its end.

Two consequences for error handling. A block that cannot be written (a full
disk) is reported by the next flush, not by the call that modified it; the
operation stays in the journal. If the journal itself cannot be written, the
operation is lost to recovery, so every further change fails with `EIO` until a
flush publishes the archive and empties the journal.

Journals of earlier versions, which hold block and node images, are still
replayed. An earlier version refuses to open an archive with a journal of this
one and leaves both untouched.

#### Transactions
`compio_begin_transaction` publishes the pending changes and opens a transaction
over the whole archive; every operation of any thread until
`compio_commit_transaction` belongs to it, without isolation. Inside it no header
is published (`compio_flush` only writes data out), with or without the
write-ahead log, so a crash returns the state the transaction started from.
`compio_abort_transaction` returns to that state without a crash: it drops the
cached blocks and nodes with their unwritten changes, reloads the published
header, rebuilds the allocator, index and block reader from it, truncates the
journal and cuts off what the transaction appended past the container end. Open
files take their size from the restored files table. Closing the archive with a
transaction open aborts it. Compaction and recompression wait for the end of the
transaction (`EBUSY`).

## Data Flow

### Write Operation
1. Find the blocks of the range in the index, split new data into blocks
2. Change the blocks in the cache
3. Append the operation to the journal

Later, when a block leaves the cache or at a publication:

4. Compress it
5. Allocate fresh space and write it there
6. Update the B-Tree index

### Read Operation
1. Query B-Tree for block addresses
2. Take the blocks that are in the cache
3. Read the others and decompress them with the codec each block names
4. Return requested data range
5. Keep the blocks in the cache; sequential reads also read ahead

## File Format

Two header slots start the file, at offsets 0 and 4096, so that each owns a whole sector and a
power failure while one is rewritten cannot damage the other. A slot uses its first 256 bytes;
the one with the larger valid `sequence_id` is current. All integers are little endian. The slot
layout is fixed for good: what a later version adds goes into the reserved bytes under a feature
flag. The data area starts at 8192.

```
[Header slot] x 2
  - magic_number (4 bytes, 0x4F504D43, "CMPO")
  - checksum (32 bytes, SHA-256 of the signature and of every byte of the slot after this field)
  - sequence_id (8 bytes)
  - index_root (8 bytes)
  - file_size (8 bytes)
  - allocator_state_offset (8 bytes)
  - allocator_state_size (8 bytes)
  - compression_type (4 bytes)
  - block_size (4 bytes)
  - b_tree_degree (4 bytes)
  - files_table_addr (8 bytes, 0 when there are no files)
  - files_table_size (8 bytes, stored size)
  - files_count (8 bytes)
  - files_table_checksum (4 bytes, CRC32C of the stored bytes)
  - files_table_encoding (4 bytes, 0 = plain, otherwise the built-in compression type that packed it)
  - compat_flags, ro_compat_flags, incompat_flags (8 bytes each)
  - reserved (112 bytes, zero until a feature defines it)

[Files Table] stored as is, or as its plain size (8 bytes) followed by the plain table packed
with the archive's compressor, when that is built-in and makes it shorter. A custom compressor
is never used, so the table is readable before any compressor is registered.
Plain form: one record per file
  - name_len (2 bytes, 1..COMPIO_FNAME_MAX_SIZE - 1)
  - size (8 bytes)
  - file_id (8 bytes)
  - name (name_len bytes, no terminator)

[Allocator State]
  - number of free regions (8 bytes), then offset and size of each (16 bytes)
  - offset and size of the spare place for the next state (16 bytes)
  - checksum (4 bytes, CRC32C of all bytes before it)

[B-Tree Node]
  - signature (1 byte, 68), is_leaf (1 byte, 0 or 1), num_keys (4 bytes)
  - keys, values, then children and key additions (inner nodes only)
  - checksum (4 bytes, CRC32C of all bytes before it)

[Storage Block]
  - signature (1 byte, 175 = FNV-1a checksums, 176 = CRC32C checksums)
  - codec (4 bytes, 0 = stored as is, otherwise a compression_type; for a built-in type
    bits 8-15 hold the row width of a shuffled block, 0 = not shuffled)
  - size (8 bytes, stored), original_size (8 bytes)
  - owning key (16 bytes: file id and the position the block was written at; insertions and
    removals in front of it change only the index), lets the index be rebuilt from blocks
  - checksum (4 bytes, over the owning key and the stored bytes)
  - data_checksum (4 bytes, over the uncompressed bytes; 0 for a stored block)
  - stored bytes
```

## Compatibility

The signature never changes. What a version may add is announced by feature flags in the
header, three 64-bit words that differ in what an older version has to do with a bit it does
not know:

| Word | Meaning of an unknown bit | Older version |
|------|---------------------------|---------------|
| `compat_flags` | optional data, ignorable | opens the archive normally and keeps the bit when it rewrites the header |
| `ro_compat_flags` | writing without understanding it could damage the data | opens read-only; read-write opening fails with `EROFS` |
| `incompat_flags` | the layout cannot be read without it | refuses to open: `compio_open_archive` returns `NULL`, `errno = ENOTSUP` |

The check runs before the journal is replayed, so an archive that a version does not fully
understand is never modified by it. `compio_get_features` returns the three words of an open
archive; the `COMPIO_*_SUPPORTED` masks in `compio.h` list the bits a build understands.

The checksum covers the reserved bytes, and a rewrite carries them over unchanged, so a field
defined there later survives an older version's read-write open.

Two optional features exist, each set in the header that publishes the first block that needs it:
`COMPIO_INCOMPAT_SHARED_BLOCKS` (bit 0 of `incompat_flags`, see [Shared blocks](#shared-blocks)) and
`COMPIO_INCOMPAT_SHUFFLED_BLOCKS` (bit 1, see [Shuffled blocks](#shuffled-blocks)), which a
`compio_recompress` without `byte_shuffle` clears, as it leaves no such block. Everything else is the
base format, which has no flags. A feature:

1. takes the next free bit of the word that matches its failure mode;
2. is set only in archives that use it, so an archive that does not stays readable by older versions;
3. in the version that adds it, an archive without the bit keeps working and only the functions
   that need the feature fail (`errno = ENOTSUP`);
4. is switched on for an existing archive by an explicit choice, a config option or a migration,
   and the bit is published in the same header as the first data that needs it; an open alone never
   sets it.

An incompatible change to the header slot itself is not possible by design; it would need a
new signature, that is a different format.
