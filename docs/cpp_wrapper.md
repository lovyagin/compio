# C++ Wrapper API

## Overview

Modern C++ interface with RAII, stream operators, and type safety. Header-only wrapper over C API.

## Quick Start

```cpp
#include "compio.hpp"

compio::Archive archive("data.compio", "w+");
auto file = archive.open_file("data.bin");

int value = 42;
file << value;  // Write
file.seek(0, COMPIO_SEEK_SET);
file >> value;  // Read
```

## API Reference

### Config

Fluent configuration builder:

```cpp
compio::Config config;
config.set_block_size(4096)
      .set_btree_degree(5)
      .set_compressor(compio::compressors::lz4());
```

**Methods**: `set_block_size()`, `set_btree_degree()`, `set_cache_nodes()`, `set_cache_blocks()`, `set_compressor()`, `set_compression_goal()`, `set_byte_shuffle()`, `set_deduplicate()`, `set_allocation_strategy()`, `set_fill_holes()`, `set_fragmentation_threshold()`, `set_reserved_space_threshold()`, `set_block_size_limits()`, `set_compression_threads()`, `set_defrag_step_bytes()`, `set_max_files()`, `set_checksum_type()`, `set_allow_compressor_change()`, `set_enable_wal()`, `set_wal_sync_mode()`, `set_wal_max_size()`, `set_auto_batch_size()`

Every field of `compio_config` has a setter; `compio.h` describes what each one does.

### Archive

RAII archive management:

```cpp
compio::Archive archive("file.compio", "w+", config);
auto file = archive.open_file("name.bin");
archive.remove_file("old.bin");
archive.flush();  // throws if the changes could not be made durable
```

Also: `defragment()`, `set_compressor()`, `register_compressor()`, `recompress()`, `fragmentation_stats()`, `features()`, `close()`. The destructor closes the archive too, but only `close()` can report a failure.

### Transaction and Batch

A `Transaction` is aborted at the end of the scope unless it was committed:

```cpp
{
    compio::Transaction tx(archive);
    file.write(data, size);
    archive.remove_file("old.bin");
    tx.commit();  // without it, or after an exception, nothing of the above remains
}
```

A `Batch` groups operations into one journal transaction and is committed at the end of the scope. It cannot be undone:

```cpp
{
    compio::Batch batch(archive);
    for (const auto& record : records) file << record;
    batch.end();  // optional: reports a failure, which the destructor cannot
}
```

Neither may outlive the archive object. The same calls without a scope are `begin_transaction()`, `commit_transaction()`, `abort_transaction()`, `begin_batch()` and `end_batch()`.

### File

Stream-based I/O:

```cpp
// Stream operators (any trivially copyable type)
file << value;
file >> value;

// Raw I/O
file.write(data, size);
file.read(buffer, size);

// Positioning
file.seek(offset, origin);
uint64_t pos = file.tell();
```

`write()`, `read()`, `insert()` and `erase()` return the number of bytes like the C functions, and do not throw when it is smaller than asked for. The stream operators throw.

## Supported Types

Works with any trivially copyable type. The bytes are stored as they are in memory, padding and
byte order included:
```cpp
struct Point { double x, y, z; };
Point p{1.0, 2.0, 3.0};
file << p;  // Binary serialization
```

## Compressors

```cpp
compio::compressors::dummy();   // None
compio::compressors::zlib();    // Standard
compio::compressors::lz4();     // Fast
compio::compressors::zstd();    // Balanced
compio::compressors::brotli();  // High ratio
compio::compressors::zstd(1);   // Every one but dummy also takes a level
```

An archive opens with the compressor it was written with:

```cpp
auto type = compio::compression_type("file.compio");
compio::Archive archive("file.compio", "r",
                        compio::Config().set_compressor(compio::compressors::by_type(type)));
```

## Repair

```cpp
int files = compio::repair("damaged.compio", "recovered");
```

## C API

`archive.get()` and `file.get()` return the handles for the functions of `compio.h`. The objects keep owning them.

## Error Handling

```cpp
try {
    compio::Archive archive("file.compio", "w+");
    // ...
} catch (const compio::Exception& e) {
    std::cerr << e.what() << std::endl;
    if (e.code() == ENOENT) { /* errno of the failed call, 0 if it gave none */ }
}
```

## Example

See `examples/cpp_wrapper_example.cpp` for complete usage demonstration.
