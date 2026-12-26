/**
 * @file compio.h
 * @brief Public API for the compression library.
 *
 * This header file provides the main interface for working with compressed
 * archives and files. It includes functions for opening, reading, writing,
 * and managing files within compressed archives.
 *
 * The library is designed to facilitate efficient file operations
 * in compressed environments, with support for various compression formats
 * and seamless integration into user applications.
 *
 * @par Error Handling:
 * Functions indicate success/failure via return values or errno:
 * - Functions returning int: COMPIO_SUCCESS (0) on success, COMPIO_ERROR (-1) on error
 * - Functions returning uint64_t: return value on success, 0 on error (check errno)
 * - Functions returning pointers: non-NULL on success, NULL on error (check errno)
 *
 * After an error, check errno for specific error codes:
 * - ENOENT: File/archive not found
 * - EACCES: Permission denied
 * - ENOBUFS: Buffer too small or archive full
 * - EINVAL: Invalid argument or corrupted data
 * - EIO: I/O error (disk error, corruption detected)
 * - EEXIST: File already exists (when creating)
 *
 * @par Thread Safety:
 * Archive handles must be protected during open/close operations.
 * Once initialized, concurrent reads/writes to different files are safe.
 * See individual function documentation for detailed thread-safety semantics.
 *
 * @par Transactions & Atomicity:
 * All write operations (compio_write, compio_insert, compio_erase) are backed
 * by a Write-Ahead Log (WAL) for crash resilience. A series of operations can
 * be grouped into one WAL transaction with compio_begin_batch()/compio_end_batch().
 *
 * @par Crash Recovery:
 * If the program crashes, a .wal file may exist alongside the archive.
 * Upon next open (compio_open_archive), WAL recovery is automatic: the committed
 * operations are executed again and published; uncommitted ones are dropped.
 *
 * @par Write Errors:
 * Modified blocks are written when they leave the cache or at a flush, so a block
 * that cannot be written is reported by the next compio_flush() or
 * compio_close_archive(). If the journal cannot be written, further changes fail
 * with EIO until a flush succeeds.
 *
 * @par Out of Memory:
 * No C++ exception leaves the library. A call that runs out of memory fails with ENOMEM, and since
 * it may have stopped halfway, further reads and changes fail with EIO: aborting the transaction or
 * opening the archive again returns to the last good state.
 */

#ifndef COMPIO_COMPIO_H
#define COMPIO_COMPIO_H

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define COMPIO_MAX_FILES 4096        /**< Default expected number of files (memory reserved for the files table) */
#define COMPIO_MAX_FILES_LIMIT 10000000 /**< Hard upper bound on the number of files in an archive (10M) */
#define COMPIO_FNAME_MAX_SIZE 4096 /**< Longest file name plus the terminating null byte; names are stored with their own length */

#define COMPIO_ERROR (-1)
#define COMPIO_SUCCESS 0

#ifdef __cplusplus
extern "C" {
#endif

#define COMPIO_MAGIC_NUMBER 0x4F504D43 /**< Archive signature ("CMPO" on disk); the same for every format version */

/**
 * @name Feature flags
 * The archive header carries three 64-bit flag words. A version that adds an optional
 * on-disk feature defines a bit and sets it in archives that use the feature; a version
 * that does not know the bit reacts as follows:
 * - COMPAT: ignores it, the archive stays fully usable.
 * - RO_COMPAT: opens the archive read-only; opening for writing fails with errno = EROFS.
 * - INCOMPAT: refuses to open it; compio_open_archive fails with errno = ENOTSUP.
 *
 * The *_SUPPORTED masks are the bits this version understands.
 * @{
 */
/** Several index entries may point at one stored block (compio_config::deduplicate). A version
 * that does not count the references would free a block that other entries still use. Set when
 * the first block is shared. */
#define COMPIO_INCOMPAT_SHARED_BLOCKS 1ULL
/** Some blocks were rearranged before compression (compio_config::byte_shuffle). Set with the first such
 * block, cleared by a compio_recompress() that leaves none. */
#define COMPIO_INCOMPAT_SHUFFLED_BLOCKS 2ULL
#define COMPIO_COMPAT_SUPPORTED 0ULL
#define COMPIO_RO_COMPAT_SUPPORTED 0ULL
#define COMPIO_INCOMPAT_SUPPORTED (COMPIO_INCOMPAT_SHARED_BLOCKS | COMPIO_INCOMPAT_SHUFFLED_BLOCKS)
/** @} */

/**
 * @brief What the codec of new blocks is chosen for
 *
 * With a goal other than COMPIO_GOAL_NONE every file is probed now and then: one block is packed
 * with several built-in codecs, and the one that suits the goal best packs the blocks that follow.
 * Data that no codec shrinks enough is stored as is.
 */
typedef enum {
    COMPIO_GOAL_NONE = 0,     /**< Use compio_config::compressor for every block (default) */
    COMPIO_GOAL_FAST = 1,     /**< Speed first: stored, LZ4 or Zstandard 1 */
    COMPIO_GOAL_BALANCED = 2, /**< Size for a moderate price: stored, LZ4 or Zstandard 1 */
    COMPIO_GOAL_SMALL = 3     /**< Size first: stored, Zstandard 1 or 5, or zlib 6 */
} compio_compression_goal;

/**
 * @brief Checksum algorithm types
 */
typedef enum {
    COMPIO_CHECKSUM_FNV1A = 0, /**< FNV-1a 32-bit (legacy default) */
    COMPIO_CHECKSUM_CRC32C = 1 /**< CRC32C (hardware accelerated where available) */
} compio_checksum_type;

/**
 * @brief Compression algorithm types
 */
typedef enum {
    COMPIO_COMPRESS_DUMMY = 1, /**< No compression (dummy) */
    COMPIO_COMPRESS_ZLIB = 2,  /**< ZLIB compression */
    COMPIO_COMPRESS_LZ4 = 3,   /**< LZ4 compression */
    COMPIO_COMPRESS_ZSTD = 4,  /**< Zstandard compression */
    COMPIO_COMPRESS_BROTLI = 5, /**< Brotli compression */
    /**
     * @brief First identifier for user-supplied compressors
     *
     * The archive header records the identifier, and opening an archive with a compressor of
     * another identifier fails with EINVAL. Give each external algorithm, and each incompatible
     * version of one, its own value from COMPIO_COMPRESS_CUSTOM up to INT32_MAX, e.g.
     * (compio_compression_type)(COMPIO_COMPRESS_CUSTOM + 1). Values below it are reserved for
     * built-in compressors; 0 is invalid.
     */
    COMPIO_COMPRESS_CUSTOM = 0x10000
} compio_compression_type;

/**
 * @brief Compressor interface
 */
typedef struct compio_compressor {
    /**
     * @brief Compress src_size of bytes from src buffer into dst buffer.
     * On success, return 0 and write real size of compressed data into
     * dst_size. If dst buffer is too small, return non-zero code and set errno =
     * ENOBUFS.
     */
    int (*compress)(const struct compio_compressor* comp, void *dst, uint64_t *dst_size, const void *src, uint64_t src_size);

    /**
     * @brief Decompress src_size of bytes, that was previously
     * compressed with the same compressor, from src buffer into dst buffer. On
     * success, return 0 and write real size of decompressed data into dst_size.
     * If dst buffer is too small, return non-zero code and set errno = ENOBUFS.
     */
    int (*decompress)(const struct compio_compressor* comp, void *dst, uint64_t *dst_size, const void *src, uint64_t src_size);

    /**
     * @brief Get size of buffer, that needs to be provided to function compress()
     *
     */
    uint64_t (*get_bufsize)(const struct compio_compressor* comp, uint64_t src_size);

    /**
     * @brief Compression type, that will be saved in archive header (see compio_compression_type
     * for possible values)
     *
     */
    compio_compression_type compression_type;

    /**
     * @brief Compression level
     */
    int level;
} compio_compressor;

/**
 * @brief Test compressor, keeps data exactly the same
 *
 * @param result Pointer to compressor structure to initialize
 */
void compio_build_dummy_compressor(compio_compressor *result);

/**
 * @brief ZLIB compressor
 *
 * @param result Pointer to compressor structure to initialize
 */
void compio_build_zlib_compressor(compio_compressor *result);

/**
 * @brief ZLIB compressor with explicit compression level
 *
 * @param result Pointer to compressor structure to initialize
 * @param level Compression level (0 = no compression, 1 = fastest, 9 = best compression,
 *              Z_DEFAULT_COMPRESSION = default balance)
 */
void compio_build_zlib_compressor_with_level(compio_compressor *result, int level);

/**
 * @brief LZ4 compressor - very fast compression/decompression
 *
 * @param result Pointer to compressor structure to initialize
 */
void compio_build_lz4_compressor(compio_compressor *result);

/**
 * @brief LZ4 compressor with explicit acceleration level
 *
 * @param result Pointer to compressor structure to initialize
 * @param level Acceleration factor (1 = default speed/ratio balance, higher = faster but lower
 *              compression ratio)
 */
void compio_build_lz4_compressor_with_level(compio_compressor *result, int level);

/**
 * @brief Zstandard (zstd) compressor - modern efficient compression
 *
 * @param result Pointer to compressor structure to initialize
 */
void compio_build_zstd_compressor(compio_compressor *result);

/**
 * @brief Zstandard (zstd) compressor with explicit compression level
 *
 * @param result Pointer to compressor structure to initialize
 * @param level Compression level (1 = fastest, 22 = best compression, default = 5)
 */
void compio_build_zstd_compressor_with_level(compio_compressor *result, int level);

/**
 * @brief Brotli compressor - high compression ratio
 *
 * @param result Pointer to compressor structure to initialize
 */
void compio_build_brotli_compressor(compio_compressor *result);

/**
 * @brief Brotli compressor with explicit compression level
 *
 * @param result Pointer to compressor structure to initialize
 * @param level Compression level (0 = fastest, 11 = best compression, default = 5)
 */
void compio_build_brotli_compressor_with_level(compio_compressor *result, int level);

/**
 * @brief Build compressor based on compression type
 *
 * This is a helper function that automatically initializes the appropriate
 * compressor based on the compression type. Useful for auto-detecting
 * compression type from archive headers.
 *
 * @param result Pointer to compressor structure to initialize
 * @param type Compression type to use
 * @return COMPIO_SUCCESS, or COMPIO_ERROR with errno = ENOTSUP when type is not a built-in
 *         compressor (custom compressors must be supplied by the caller)
 */
int compio_build_compressor_by_type(compio_compressor *result, compio_compression_type type);

/**
 * @brief Memory allocation strategies for managing free blocks in archive
 */
typedef enum {
    COMPIO_ALLOC_FIRST_FIT, /**< First-fit allocation strategy */
    COMPIO_ALLOC_BEST_FIT,  /**< Best-fit allocation strategy */
    COMPIO_ALLOC_WORST_FIT, /**< Worst-fit allocation strategy */
    COMPIO_ALLOC_NEXT_FIT   /**< Next-fit allocation strategy */
} compio_allocation_strategy;

/**
 * @brief WAL synchronization mode
 *
 * What survives a process kill (SIGKILL) and a power loss. Every mode leaves a
 * consistent archive after both: a torn write is never replayed, and an archive
 * never opens in a half-published state.
 *
 * | mode   | SIGKILL                                  | power loss                                          |
 * |--------|------------------------------------------|-----------------------------------------------------|
 * | ALWAYS | every committed operation                | every committed operation                           |
 * | NORMAL | every committed operation                | operations since the last flush, batch end or close may be lost |
 * | OFF    | operations since the last flush, batch end or close may be lost | as SIGKILL |
 *
 * compio_open_file() does not commit the creation of a file by itself: it becomes durable with
 * the operation, flush or close that follows.
 *
 * A new archive has a header from its creation, in NORMAL mode without a sync: a power cut
 * before its first flush or close can leave it unopenable. With OFF a kill can do that too.
 *
 * A failed fsync of the archive or the journal makes the archive refuse further
 * writes (errno EIO) and publish nothing; reopening recovers the last durable state.
 */
typedef enum {
    COMPIO_WAL_SYNC_ALWAYS = 0,    /**< fsync after every transaction (strict durability) */
    COMPIO_WAL_SYNC_NORMAL = 1,    /**< write to OS buffer, fsync only on checkpoint/close/flush (default) */
    COMPIO_WAL_SYNC_OFF = 2        /**< do not fsync WAL on commit; checkpoint/close/flush may still fsync (dangerous, for testing/temp files) */
} compio_wal_sync_mode;

/**
 * @brief Configuration structure for archive creation
 *
 * Contains all settings for archive behavior including compression,
 * indexing, caching, and memory allocation strategies.
 */
typedef struct {
    compio_compressor compressor; /**< Compressor for data blocks */
    compio_compression_goal compression_goal; /**< Choose the codec of new blocks by their data instead
                                       of using compressor for all of them (default:
                                       COMPIO_GOAL_NONE). The compressor still packs the files table
                                       and is the one checked on open. Any reader can open the
                                       archive: every block names its codec. Not stored in the
                                       archive. */
    bool byte_shuffle; /**< Let compression_goal also try every codec on rearranged data (default: false;
                            needs a goal). The bytes of an array of numbers or records are grouped by
                            their place in a row and replaced by differences between rows, which
                            shrinks measurements, coordinates and images that no codec shrinks as
                            they are. The row width, 2 to 64 bytes, is found from the data; text and
                            programs are recognised and packed as before. Unpacking LZ4 blocks takes
                            up to twice as long. The first such block sets
                            COMPIO_INCOMPAT_SHUFFLED_BLOCKS in the archive: versions without this
                            option refuse to open it. */
    bool allow_compressor_change; /**< Opening an archive written with another compressor (default:
                                       false, the open fails with EINVAL). When true, the compressor
                                       above compresses the blocks written from now on and is recorded
                                       in the header at the next publication; stored blocks keep their
                                       codec. Blocks of a custom codec need compio_register_compressor()
                                       before they are read. */

    int b_tree_degree;       /**< B-Tree branching factor (typically 3-10). Set to 0 to auto-detect on open. */
    int block_size;          /**< Block size for splitting files (in bytes). Set to 0 to auto-detect on open. */
    int block_size__minimum; /** Minimum size of an uncompressed block */
    int block_size__maximum; /** Maximum size of an uncompressed block: at least twice block_size, at most 256 MiB */

    int cache_size__nodes;  /**< Maximum B-tree nodes kept in memory */
    int cache_size__blocks; /**< Maximum storage blocks kept in memory */
    int compression_threads; /**< Threads that compress the blocks of one write-back and decompress
                                  the blocks a sequential read reads ahead (default: 0 = one per
                                  hardware thread; 1 = the calling thread only). The blocks are
                                  placed, indexed and cached in order by the calling thread. An
                                  external compressor (COMPIO_COMPRESS_CUSTOM and above) is always
                                  called from one thread. */

    bool deduplicate; /**< Store equal blocks once (default: false). Appended data is cut into blocks
                           by its content, 1/4 to 4 times block_size each, so that a copy of a file
                           with bytes inserted or removed still consists mostly of the same blocks.
                           A block is compared with the blocks written since the archive was opened;
                           earlier ones are not searched. Pays off for versions and copies, not for a
                           single file. Not stored in the archive, but the first shared block sets
                           COMPIO_INCOMPAT_SHARED_BLOCKS in it. */
    compio_allocation_strategy allocation_strategy; /**< Free block selection strategy (default: best fit) */
    bool fill_holes_with_zeros;      /**< Give the storage under freed regions back to the filesystem
                                          (default: false). A hole is punched (Linux: fallocate,
                                          macOS: F_PUNCHHOLE, Windows: sparse file with zeroed
                                          ranges), which makes the container a sparse file: its
                                          size stays the same while its disk usage shrinks. Where
                                          the platform or the filesystem cannot do that, the region
                                          is overwritten with zeros instead. */
    uint8_t fragmentation_threshold; /**< Compact the archive when free regions take more than this
                                        percentage of the container (default: 30; 100 disables
                                        automatic compaction). Checked when the archive is closed
                                        and at every header publication (compio_flush,
                                        compio_end_batch, a checkpoint at wal_max_size_bytes or
                                        reserved_space_threshold); a
                                        publication counts only space that stayed free since the
                                        previous one. compio_defragment() compacts regardless of it. */
    uint8_t reserved_space_threshold; /**< Publish the header when old copies of rewritten blocks take
                                        more than this percentage of the container (default: 0 = no
                                        such limit). The copies the published header refers to cannot
                                        be reused before the next publication, so between two of them
                                        the container can grow to about twice its size (50%). Checked
                                        after each write, insert and erase, with or without the WAL,
                                        once the copies take at least 1 MB; inside
                                        compio_begin_batch() it waits for compio_end_batch(). Not
                                        stored in the archive. */
    uint64_t defrag_step_bytes; /**< Most bytes of blocks that one automatic compaction moves
                                     (default: 0 = no limit). A compaction that stops at the
                                     budget continues at the next publication until it is done;
                                     it bounds the pause of one flush, not the total work. Applies
                                     to the compaction at a publication (compio_flush,
                                     compio_end_batch); closing the archive and compio_defragment()
                                     compact everything. Not stored in the archive. */
    int max_files; /**< Expected number of files; memory for that many entries is reserved
                        (default: COMPIO_MAX_FILES, 0 = default). Not a limit and not stored in
                        the archive: the table grows up to COMPIO_MAX_FILES_LIMIT files. */
    uint64_t wal_max_size_bytes; /**< WAL size in bytes that forces a flush with header publication, which
                                      truncates the WAL (default: 64 MB, 0 = unlimited). Checked after each
                                      write, insert and erase; inside compio_begin_batch() it waits for
                                      compio_end_batch(). */
    compio_checksum_type checksum_type; /**< Checksum algorithm for data blocks */
    compio_wal_sync_mode wal_sync_mode; /**< WAL synchronization mode */
    int auto_batch_size; /**< Number of sequential operations grouped into one WAL transaction
                              (0 = disabled, default: 8). An automatic batch does not flush or
                              publish the header; compio_begin_batch() ends it first. */
    bool enable_wal; /**< Maintain the write-ahead log (default: true). When false, writes go
                          straight to the archive with no journaling: maximum write throughput, but
                          NO crash safety for what this session writes. Intended for scratch/throwaway
                          archives or benchmarking the cost of journaling itself. A journal that an
                          earlier session left is recovered first, as with true. */
} compio_config;

/**
 * @brief Default configuration
 *
 * @param result Pointer to config structure to initialize with defaults
 */
void compio_build_default_config(compio_config *result);

/**
 * @brief Get compression type from header of existing archive
 *
 * The header is the one compio_open_archive() would use, so the archive opens with this type.
 *
 * @param fp Path to archive file
 * @param t Pointer to compression_type to receive the result
 * @return COMPIO_SUCCESS on success, COMPIO_ERROR on failure (errno = EINVAL: empty or not an archive)
 */
int compio_get_compression_type(const char *fp, compio_compression_type *t);

/**
 * @brief Opened archive
 */
typedef struct compio_archive compio_archive;

/**
 * @brief Opened file inside of an archive (opaque pointer)
 *
 * Represents an open file handle for reading/writing within a compio_archive.
 * See compio_open_file() to open a file.
 *
 * @par Thread Safety:
 * A file handle cannot be safely used by multiple threads simultaneously.
 * Each thread should have its own file handle (via compio_open_file).
 * However, multiple threads CAN read from or write to DIFFERENT files
 * within the same archive simultaneously.
 */
typedef struct compio_file compio_file;

/**
 * @brief Opens an archive for reading or writing
 *
 * Opens an existing archive or creates a new one. Supports modes similar to fopen().
 * Initializes internal structures including B-tree index, file table, and WAL.
 *
 * @param[in] fp Archive file path (filesystem path)
 * @param[in] mode File open mode. Supported modes:
 *   - "r":   Read-only (archive must exist)
 *   - "r+":  Read-write (archive must exist)
 *   - "w":   Create new (truncate if exists)
 *   - "w+":  Create new (truncate if exists)
 *   - "a":   Append (create if not exists)
 *   - "a+":  Append (create if not exists)
 * @param[in] c Configuration pointer (see compio_config). If NULL, defaults are used.
 *            For auto-detection of block_size and b_tree_degree, set to 0 (Smart Open).
 * @return Pointer to compio_archive on success, NULL on error (check errno). An invalid
 *         configuration (EINVAL) leaves an existing archive as it is in every mode.
 *
 * @par Thread Safety:
 * The returned archive handle should be protected by external synchronization
 * when calling compio_open_archive/compio_close_archive. However, once files
 * are opened, concurrent operations are safe:
 * - Multiple threads can read different files simultaneously
 * - Multiple threads can write different files simultaneously
 * - A single file cannot be read/written by multiple threads concurrently
 *
 * @par One Writer or Many Readers:
 * An archive open for writing cannot be opened again, by this process or another one, and an
 * archive open for reading cannot be opened for writing: the call fails with EBUSY. The lock goes
 * away with the process. Filesystems without locks do not have this protection.
 *
 * @par WAL Recovery:
 * If a .wal file exists alongside the archive, recovery is attempted automatically.
 * Committed operations are executed again, which needs the same compressors as
 * writing them did; uncommitted ones are dropped. That needs write access: with mode "r" the
 * call fails with EROFS while there is something to recover.
 *
 * The .wal file lies beside the archive itself, also when the archive is opened through a symbolic
 * link. Do not rename or move an open archive, and do not open it through different hard links:
 * the journal is found by the name of the archive.
 *
 * @par Smart Open (auto-detection):
 * When config->block_size or config->b_tree_degree are 0, they are auto-detected
 * from the archive header. Useful when opening archives with non-default parameters.
 * The configuration itself is not changed. For an existing archive, block size limits that do
 * not fit its block size are extended: the minimum to at most block_size, the maximum to at
 * least twice block_size.
 *
 * @see compio_close_archive()
 * @see compio_open_file()
 * @see compio_config
 */
compio_archive *compio_open_archive(const char *fp, const char *mode, const compio_config *c);

/**
 * @brief Opens a file inside an archive
 *
 * Opens or creates a file with the given name within the archive.
 * Returns a file handle for subsequent read/write operations.
 *
 * @param[in] name Internal filename (at most COMPIO_FNAME_MAX_SIZE - 1 characters;
 *                 longer names fail with errno = ENAMETOOLONG)
 * @param[in] archive Opened archive handle
 * @return Pointer to compio_file on success, NULL on error
 *
 * @par Thread Safety:
 * Multiple threads can call compio_open_file on the same archive simultaneously,
 * but each returned file handle must be used by only one thread.
 * If multiple threads need to access the same filename, each must call
 * compio_open_file separately to get their own handle.
 *
 * @see compio_close_file()
 */
compio_file *compio_open_file(const char *name, compio_archive *archive);

/**
 * @brief Writes data to a file
 *
 * Appends data at current file position. File position advances by the number
 * of bytes successfully written.
 *
 * @param[in] ptr Pointer to data to write. Must not be NULL if size > 0.
 * @param[in] size Number of bytes to write
 * @param[in,out] file Opened file handle (file position updated)
 * @return Number of bytes successfully written. May be less than size on error.
 *         Returns 0 on error; check errno for details.
 *
 * @par Performance:
 * O(log N) in archive size (B-tree lookup). Sequential writes are optimized via
 * internal caching, so multiple sequential writes are faster than random writes.
 *
 * @par Thread Safety:
 * NOT thread-safe. Do not call compio_write on the same file handle from
 * multiple threads concurrently. Each thread must have its own file handle.
 *
 * @par Atomicity:
 * Partial writes are possible if the archive is full or disk error occurs.
 * Caller should check return value and retry if needed.
 *
 * @see compio_read(), compio_seek()
 */
uint64_t compio_write(const void *ptr, uint64_t size, compio_file *file);

/**
 * @brief Reads data from a file
 *
 * Reads up to `size` bytes from current file position. File position advances
 * by the number of bytes successfully read.
 *
 * @param[out] ptr Pointer to buffer to receive data. Must not be NULL if size > 0.
 * @param[in] size Number of bytes to read
 * @param[in,out] file Opened file handle (file position updated)
 * @return Number of bytes successfully read. Less than size if EOF reached or error.
 *         Returns 0 on error or EOF; check errno or compio_tell() to distinguish.
 *
 * @par Performance:
 * O(log N) in archive size (B-tree lookup). Sequential reads are highly optimized
 * via leaf caching, providing near-sequential disk I/O performance.
 *
 * @par Thread Safety:
 * Multiple threads CAN call compio_read on different file handles (different files)
 * concurrently. However, compio_read on the SAME file handle is NOT thread-safe.
 *
 * @par Consistency:
 * Reads see all committed writes (from compio_write). Uncommitted data is not visible.
 *
 * @see compio_write(), compio_seek()
 */
uint64_t compio_read(void *ptr, uint64_t size, compio_file *file);

/**
 * @brief Inserts data into file, shifting existing data forward
 *
 * Inserts `size` bytes at current file position, shifting all data after the
 * insertion point forward. File size increases by `size`. File position advances
 * past the inserted data.
 *
 * @param[in] ptr Pointer to data to insert. Must not be NULL if size > 0.
 * @param[in] size Number of bytes to insert
 * @param[in,out] file Opened file handle (file position updated)
 * @return Number of bytes successfully inserted. May be less than size on error.
 *         Returns 0 on error; check errno.
 *
 * @par Performance:
 * O(N log N) where N is the number of blocks after insertion point.
 * Expensive operation - avoid if possible; consider append (compio_write) instead.
 *
 * @par Thread Safety:
 * NOT thread-safe. Do not call on same file handle from multiple threads.
 *
 * @par Atomicity:
 * Insertion is atomic at the transaction level (WAL-backed).
 *
 * @see compio_erase(), compio_write()
 */
uint64_t compio_insert(const void *ptr, uint64_t size, compio_file *file);

/**
 * @brief Erases data from file, shifting remaining data backward
 *
 * Removes `size` bytes at current file position, shifting all data after the
 * erased region backward. File size decreases by `size`. File position remains
 * at the start of the erased region (pointing to next data).
 *
 * @param[in] size Number of bytes to erase
 * @param[in,out] file Opened file handle (file position updated)
 * @return Number of bytes successfully erased. May be less than size if EOF or error.
 *         Returns 0 on error; check errno.
 *
 * @par Performance:
 * O(N log N) where N is the number of blocks after erased region.
 * Expensive operation - avoid if possible.
 *
 * @par Thread Safety:
 * NOT thread-safe. Do not call on same file handle from multiple threads.
 *
 * @par Atomicity:
 * Erasure is atomic at the transaction level (WAL-backed).
 *
 * @see compio_insert(), compio_seek()
 */
uint64_t compio_erase(uint64_t size, compio_file *file);

typedef enum { COMPIO_SEEK_SET, COMPIO_SEEK_CUR, COMPIO_SEEK_END } compio_seek_mode;

/**
 * @brief Sets file position
 *
 * Moves the file pointer to a new position for subsequent read/write operations.
 *
 * @param[in,out] file Opened file handle
 * @param[in] offset Offset in bytes (can be negative)
 * @param[in] origin Reference point for offset:
 *   - COMPIO_SEEK_SET (0): Offset from beginning of file
 *   - COMPIO_SEEK_CUR (1): Offset from current position
 *   - COMPIO_SEEK_END (2): Offset from end of file (negative for before EOF)
 * @return COMPIO_SUCCESS (0) on success
 * @retval COMPIO_ERROR (-1) on error (invalid origin, seeking before BOF, etc.)
 *         Check errno for details
 *
 * @par Behavior:
 * - Seeking past EOF is allowed (next write will extend file)
 * - Seeking before BOF fails with EINVAL
 *
 * @see compio_tell()
 */
int compio_seek(compio_file *file, int64_t offset, uint8_t origin);

/**
 * @brief Gets current file position
 *
 * @param[in] file Opened file handle
 * @return Current position in bytes (offset from start of file)
 *
 * @note Always succeeds (cannot fail)
 *
 * @see compio_seek()
 */
uint64_t compio_tell(compio_file *file);

/**
 * @brief Gets total file size
 *
 * @param[in] file Opened file handle
 * @return File size in bytes (0 if empty or error)
 *
 * @note Always succeeds
 *
 * @see compio_get_size()
 */
uint64_t compio_get_size(compio_file *file);

/**
 * @brief Flushes all cached data to disk
 *
 * Forces all buffered changes to be written to the underlying archive file and
 * synced to the filesystem. Ensures durability of all prior operations. The
 * caches keep their contents, so reads after a flush do not go back to the file.
 *
 * @param[in] archive Opened archive handle
 * @return COMPIO_SUCCESS once the changes are durable, COMPIO_ERROR otherwise
 *
 * Inside a transaction or an explicit batch success only means the data was written out:
 * nothing is published before the commit or the end of the batch.
 *
 * @par Thread Safety:
 * Can be called concurrently with read/write operations, but should not be
 * called concurrently by multiple threads (only one flush at a time).
 *
 * @par Performance:
 * Expensive operation (involves fsync). Use sparingly in performance-critical code.
 *
 * @note Does NOT close files or archive - use compio_close_file/compio_close_archive for that
 *
 * @see compio_close_archive()
 */
int compio_flush(compio_archive *archive);

/**
 * @brief Removes a file from the archive
 *
 * Permanently removes the file with the given name and reclaims its storage space.
 * Handles that are still open stay without a file: their size is 0 and other calls fail with ENOENT,
 * also after another file was created under the name. They still have to be closed.
 *
 * @param[in] archive Opened archive handle
 * @param[in] name Internal filename to remove
 * @return COMPIO_SUCCESS (0) on success
 * @retval COMPIO_ERROR (-1) on error
 *
 * @par Error Codes (check errno):
 * - ENOENT: File does not exist
 * - EROFS: The archive is open for reading only
 * - EIO: I/O error
 *
 * @par Thread Safety:
 * Do not remove a file that is currently open in another thread.
 *
 * @par Performance:
 * O(1) average case (swap-remove strategy). Fast operation.
 *
 * @see compio_open_file()
 */
int compio_remove_file(compio_archive *archive, const char *name);

/**
 * @brief Closes an opened file
 *
 * Closes the file and frees associated resources. File data is not lost
 * (use compio_remove_file to delete the file from archive).
 *
 * @param[in] file Opened file handle
 * @return COMPIO_SUCCESS (0) on success
 * @retval COMPIO_ERROR (-1) on error
 *
 * @par Thread Safety:
 * Do not close a file from one thread while another thread is reading/writing it.
 *
 * @note After close, the file handle is invalid and must not be reused
 *
 * @see compio_open_file()
 */
int compio_close_file(compio_file *file);

/**
 * @brief Closes the archive
 *
 * Closes the archive, flushing all buffered data and syncing metadata to disk.
 * Files should be closed before. A handle left open can then only be passed to compio_close_file().
 *
 * @param[in] archive Opened archive handle
 * @return COMPIO_SUCCESS (0) on success
 * @retval COMPIO_ERROR (-1) on error (check errno)
 *
 * @par Thread Safety:
 * Do not call while other threads are performing read/write operations.
 * Must serialize access to the archive handle.
 *
 * @par Behavior:
 * - Flushes all cached data to disk
 * - Syncs WAL checkpoint (if applicable)
 * - Closes the archive file
 *
 * @note After close, the archive handle is invalid and must not be reused
 * @note Any WAL file is preserved for potential recovery on next open
 *
 * @see compio_open_archive()
 */
int compio_close_archive(compio_archive *archive);

/**
 * @brief Feature flags recorded in the archive header
 *
 * @param archive Opened archive
 * @param compat Receives the COMPAT flag word (may be NULL)
 * @param ro_compat Receives the RO_COMPAT flag word (may be NULL)
 * @param incompat Receives the INCOMPAT flag word (may be NULL)
 * @return COMPIO_SUCCESS, or COMPIO_ERROR with errno = EINVAL for a NULL archive
 */
int compio_get_features(compio_archive *archive, uint64_t *compat, uint64_t *ro_compat, uint64_t *incompat);

/**
 * @brief Statistics about allocator fragmentation
 */
typedef struct compio_fragmentation_stats {
    size_t num_free_regions;      /**< Number of separate free regions */
    size_t total_free_bytes;       /**< Total free space in bytes */
    size_t largest_free_region;    /**< Size of largest contiguous free block */
    size_t smallest_free_region;   /**< Size of smallest free block */
    double avg_free_region_size;   /**< Average size of free regions */
    uint8_t fragmentation_percent; /**< Share of the container taken by free regions, in percent
                                        (0-100): the space a compaction would give back */
} compio_fragmentation_stats;

/**
 * @brief Get detailed fragmentation statistics from archive allocator
 *
 * This function provides insight into the internal state of the block allocator:
 * how much of the container is free and how that space is split into regions.
 * fragmentation_percent is the value compared with fragmentation_threshold.
 *
 * @param archive opened archive
 * @param stats pointer to structure to fill with statistics
 * @return COMPIO_SUCCESS on success, COMPIO_ERROR on failure
 */
int compio_get_fragmentation_stats(compio_archive *archive, compio_fragmentation_stats *stats);

/**
 * @brief Defragment the archive, compacting data blocks and reclaiming free space.
 *
 * Runs a full compaction immediately (regardless of the configured fragmentation
 * threshold): data blocks, index nodes and the files table are moved towards the
 * start of the container and the file is truncated. Only the allocator state
 * referenced by the last published header stays in place, so a gap in front of it
 * may remain. Open files stay usable: their cached index entries are dropped.
 * Any active WAL batch must be ended before compaction; otherwise it fails with
 * errno set to EBUSY.
 *
 * @param archive opened archive (write mode)
 * @return COMPIO_SUCCESS on success, COMPIO_ERROR on failure
 */
int compio_defragment(compio_archive *archive);

/**
 * @brief Pack new blocks with another compressor
 *
 * Blocks written from now on use the compressor; blocks already stored keep the codec they were
 * written with and stay readable as long as the codec is built in or registered with
 * compio_register_compressor(). The archive records the compressor's compression_type, so that it
 * has to be passed again when the archive is reopened. Cached blocks that are not written yet
 * are packed with the new compressor too. Turns compio_config::compression_goal off.
 *
 * @param archive opened archive (write mode)
 * @param compressor compressor to use; its type must be built in or >= COMPIO_COMPRESS_CUSTOM
 * @return COMPIO_SUCCESS on success, COMPIO_ERROR on failure (errno: EINVAL, EROFS)
 */
int compio_set_compressor(compio_archive *archive, const compio_compressor *compressor);

/**
 * @brief Make blocks written by an external compressor readable
 *
 * Built-in algorithms need no registration. A block written by an unregistered external
 * compressor fails to read (errno = ENOTSUP).
 *
 * @param archive opened archive
 * @param compressor compressor that decodes the blocks of its compression_type
 * @return COMPIO_SUCCESS on success, COMPIO_ERROR on failure (errno = EINVAL)
 */
int compio_register_compressor(compio_archive *archive, const compio_compressor *compressor);

/**
 * @brief Rewrite blocks that use another codec than the current compressor
 *
 * Compresses every such block again with the compressor set by compio_set_compressor() (or given
 * at open) and publishes the result. Blocks stored uncompressed stay as they are. With a
 * compio_config::compression_goal every block is packed again with the codec chosen for it. The old copies
 * are reclaimed by the next compaction. Without compio_config::byte_shuffle no shuffled block is left and
 * COMPIO_INCOMPAT_SHUFFLED_BLOCKS is cleared. Open files stay usable; no WAL batch may be active
 * (errno = EBUSY).
 *
 * @param archive opened archive (write mode)
 * @param rewritten receives the number of rewritten blocks; may be NULL
 * @return COMPIO_SUCCESS on success, COMPIO_ERROR on failure
 */
int compio_recompress(compio_archive *archive, uint64_t *rewritten);

/**
 * @brief Begin a batch of write operations
 *
 * Starts a batch transaction that defers WAL commits until compio_end_batch().
 * All write/insert/erase operations between begin and end are logged to WAL
 * but durability depends on the configured WAL sync mode at end_batch().
 * Batches can be nested; only the outermost end_batch triggers commit.
 *
 * @param archive opened archive (write mode)
 * @return COMPIO_SUCCESS on success, COMPIO_ERROR on failure
 */
int compio_begin_batch(compio_archive *archive);

/**
 * @brief End a batch of write operations
 *
 * Commits all buffered WAL operations. Durability behavior depends on
 * the configured wal_sync_mode: ALWAYS performs fsync, NORMAL only fflush,
 * OFF skips both. If this is the outermost batch, performs the commit.
 * 
 * @param archive opened archive (write mode)
 * @return COMPIO_SUCCESS on success, COMPIO_ERROR on failure
 */
int compio_end_batch(compio_archive *archive);

/**
 * @brief Start a transaction over the whole archive
 *
 * Everything any thread does to the archive until compio_commit_transaction()
 * belongs to the transaction: after a crash the archive holds either all of it
 * or none of it, and compio_abort_transaction() drops all of it. There is no
 * isolation: other threads see the changes as they are made.
 *
 * Pending changes made before the call are published first. Inside a
 * transaction compio_flush() writes data out but publishes nothing, and
 * compio_defragment() and compio_recompress() fail with EBUSY. Batches may be
 * opened inside; they must be closed before the commit. The journal is not
 * truncated until the commit, so its size is bounded only by the transaction.
 *
 * @param archive opened archive (write mode)
 * @return COMPIO_SUCCESS on success, COMPIO_ERROR on failure
 *         (EBUSY: a transaction or a batch is already open)
 */
int compio_begin_transaction(compio_archive *archive);

/**
 * @brief Make the changes of the transaction durable
 *
 * Publishes the header over the transaction's data. If the publication fails
 * the transaction is over and its changes stay pending like those of a failed
 * compio_flush().
 *
 * @param archive opened archive (write mode)
 * @return COMPIO_SUCCESS on success, COMPIO_ERROR on failure
 *         (EINVAL: no transaction is open; EBUSY: a batch opened inside is still open)
 */
int compio_commit_transaction(compio_archive *archive);

/**
 * @brief Drop every change made since compio_begin_transaction()
 *
 * The archive returns to the state the transaction started from. Open files
 * stay usable: their size is taken from the restored files table and the
 * cursor is moved back to the end if it lay past it. Operations on a file the
 * transaction created fail with ENOENT. Closing the archive with a transaction
 * open aborts it.
 *
 * @param archive opened archive (write mode)
 * @return COMPIO_SUCCESS on success, COMPIO_ERROR on failure (EINVAL: no transaction is open)
 */
int compio_abort_transaction(compio_archive *archive);

/**
 * @brief Repairs/recovers data from a corrupted archive
 *
 * Follows the index of the current header. Only what a damaged index no longer reaches is looked for
 * in the whole file, by the signatures and checksums of blocks and index nodes.
 *
 * @param[in] path Path to the archive; it is not changed
 * @param[in] output_dir Directory for the recovered files, created if it does not exist
 * @return Number of recovered files (>= 0); a file whose blocks are lost in part counts, one that is
 *         too large for the file system is left out
 * @retval COMPIO_ERROR (-1) on fatal error: the archive cannot be read or uses an external
 *         compressor, or a file cannot be written (errno = ENOSPC on a full disk)
 *
 * @par What is recovered
 * - An undamaged index gives every file exactly. Blocks that fail their checksum leave a hole of zeros.
 * - Blocks outside of a damaged index are assigned by the file and the position they carry. After
 *   insertions and removals such a position may be stale, so the order of these blocks is a guess.
 * - Without a valid header the files are called file_ID, and files of an earlier state of the
 *   archive may appear.
 *
 * @par Names
 * Only the last component of a name is used. When it is taken already, or belongs to the archive or its
 * journal, the file id is appended. Other files of the directory are overwritten.
 *
 * @par Limitations
 * The journal is not read: operations that only the .wal file holds are recovered by opening the
 * archive, not by this function. The archive must not be open. The whole file is scanned.
 *
 * @see compio_open_archive()
 */
int compio_repair(const char *path, const char *output_dir);

/**
 * @brief Check if auto-batching is currently active for a file
 *
 * @param file File handle
 * @return 1 if auto-batching is active, 0 if not
 */
int compio_is_auto_batching(compio_file *file);

/**
 * @brief Get the current operation counter used for auto-batching for a file
 *
 * This returns the logical counter of write-like operations that the
 * auto-batching logic uses to decide when to start, extend, or end batches.
 * The counter may be non-zero even when auto-batching is not currently
 * active (see compio_is_auto_batching()), for example for pre-batch
 * sequential operations or when auto-batching is disabled.
 *
 * @param file File handle
 * @return Current logical operation counter used by the auto-batching logic
 */
int compio_get_auto_batch_count(compio_file *file);

#ifdef __cplusplus
}
#endif

#endif // COMPIO_COMPIO_H
