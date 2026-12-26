<div align="center">

[![CI](https://img.shields.io/github/actions/workflow/status/lovyagin/compio/ci.yml?branch=main&style=for-the-badge&label=CI&labelColor=45475a)](https://github.com/lovyagin/compio/actions) [![DOCS](https://img.shields.io/badge/DOCS-DOXYGEN-b4befe?style=for-the-badge&labelColor=45475a)](https://lovyagin.github.io/compio/) [![LICENSE](https://img.shields.io/badge/LICENSE-GPLV3-f38ba8?style=for-the-badge&logo=gnu&logoColor=1e1e2e&labelColor=45475a)](https://github.com/lovyagin/compio/blob/develop/LICENSE)

</div>

# Compio

Compio is a library that stores many named files in a single archive with transparent block
compression. Data is split into blocks that are compressed independently and indexed by a B-tree,
so reads, writes, inserts and erases touch only the blocks they need.

- **Random access** to compressed data, including insert and erase in the middle of a file
- **Per-block compression**: ZLIB, LZ4, Zstandard, Brotli or a custom codec, applied in parallel
- **Crash safety**: write-ahead log, atomic header publication, checksums on every block and index node
- **Transactions** that group several writes into one atomic step
- **Space management**: different allocation strategies, automatic compaction and defragmentation
- **Thread-safe**, with C and C++ APIs; builds on Linux, macOS and Windows

## Building

Requires Git, CMake 3.15+ and a C++17 compiler. Dependencies are built by the bundled
[vcpkg](https://github.com/microsoft/vcpkg) submodule (on Linux and macOS it needs `curl`, `zip`, `unzip`, `tar`).

```bash
git clone --recurse-submodules https://github.com/lovyagin/compio
cd compio
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build --build-config Release
```

To use the libraries of the system instead (zlib, lz4, zstd, brotli; GoogleTest and Google Benchmark for the tests
and benchmarks), pass an empty `-DCMAKE_TOOLCHAIN_FILE=`. `-DCMAKE_PREFIX_PATH=...` adds other places to look in.

### Using it from another project

Install the library with `cmake --install build --prefix <where>`, then:

```cmake
find_package(compio 1.0 CONFIG REQUIRED)
target_link_libraries(app PRIVATE compio::compio)
```

Or add the sources with `add_subdirectory(compio)`; only the library is built then. Both need the dependencies
(zlib, lz4, zstd, brotli) where CMake finds them. The project has to enable C++, even if it only
calls the C API.

`COMPIO_BUILD_TESTS`, `COMPIO_BUILD_BENCHMARKS`, `COMPIO_BUILD_EXAMPLES` and `COMPIO_BUILD_TOOLS` turn the other parts
on and off.

## Usage

```c
#include <compio.h>

compio_config config;
compio_build_default_config(&config);

compio_archive *archive = compio_open_archive("data.compio", "w+", &config);
compio_file *file = compio_open_file("notes.txt", archive);

compio_write("hello, compio", 13, file);

char buffer[13];
compio_seek(file, 0, COMPIO_SEEK_SET);
compio_read(buffer, sizeof buffer, file);

compio_close_file(file);
compio_close_archive(archive);
```

```cpp
#include <compio.hpp>

compio::Archive archive("data.compio", "w+");
auto file = archive.open_file("notes.txt");

int value = 42;
file << value;                  // write
file.seek(0, COMPIO_SEEK_SET);
file >> value;                  // read
```

See [`docs/`](https://github.com/lovyagin/compio/tree/develop/docs) and
[`examples/`](https://github.com/lovyagin/compio/tree/develop/examples) for more.

## License

This project is licensed under the GNU General Public License v3.0. See the [LICENSE](https://github.com/lovyagin/compio/blob/develop/LICENSE) file for details.
