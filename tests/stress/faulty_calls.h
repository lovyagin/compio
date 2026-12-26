// Included ahead of every library source of the compio_faulty target: the calls that reach
// the disk go through functions that can be told to fail. Works with any compiler, unlike
// the --wrap option of the linker.
#ifndef COMPIO_STRESS_FAULTY_CALLS_H_
#define COMPIO_STRESS_FAULTY_CALLS_H_

#include <cstdint>
#include <cstdio>
// Pulled in before the macros below, which must not rename what they declare.
#include <filesystem>
#include <fstream>
#include <iostream>
#ifdef _WIN32
#include <io.h>
#else
#include <sys/types.h>
#include <unistd.h>
#endif

size_t stress_fwrite(const void *data, size_t size, size_t count, FILE *stream);
size_t stress_fread(void *data, size_t size, size_t count, FILE *stream);
int stress_fflush(FILE *stream);
int stress_seek(FILE *stream, int64_t offset, int whence);
int stress_sync(int descriptor);
int stress_truncate(int descriptor, int64_t size);

#ifndef COMPIO_STRESS_REAL_CALLS
#define fwrite stress_fwrite
#define fread stress_fread
#define fflush stress_fflush
#ifdef _WIN32
#define _fseeki64 stress_seek
#define _commit stress_sync
#define _chsize_s stress_truncate
#else
#define fseeko stress_seek
#define fsync stress_sync
#define ftruncate stress_truncate
#endif
#endif

#endif // COMPIO_STRESS_FAULTY_CALLS_H_
