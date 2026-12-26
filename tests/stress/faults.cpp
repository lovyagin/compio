#define COMPIO_STRESS_REAL_CALLS
#include "faulty_calls.h"
#include "faults.hpp"

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <new>

namespace {

std::atomic<bool> armed{false}, triggered{false};
std::atomic<long> left{0};
unsigned kinds_now = 0;
bool sticky_now = false;
int error_now = 0;
thread_local bool in_test = false;

bool hit(unsigned kind) {
    if (!armed.load(std::memory_order_acquire) || !(kinds_now & kind)) return false;
    if (kind == faults::memory && in_test) return false;
    if (triggered.load() && !sticky_now) return false;
    if (left.fetch_sub(1) > 0) return false;
    if (triggered.exchange(true) && !sticky_now) return false;
    errno = error_now;
    return true;
}

} // namespace

namespace faults {

void arm(unsigned kinds, long countdown, bool sticky, int error) {
    kinds_now = kinds;
    sticky_now = sticky;
    error_now = error;
    left = countdown;
    triggered = false;
    armed.store(true, std::memory_order_release);
}

void disarm() { armed = false; }
void rearm() { armed.store(true, std::memory_order_release); }
bool fired() { return triggered; }
void test_thread() { in_test = true; }
library_call::library_call() { in_test = false; }
library_call::~library_call() { in_test = true; }

} // namespace faults

size_t stress_fwrite(const void *data, size_t size, size_t count, FILE *stream) {
    if (stream != stdout && stream != stderr && hit(faults::write)) {
        const int error = errno;
        const size_t written = count > 1 ? fwrite(data, size, count / 2, stream) : 0;
        errno = error;
        return written;
    }
    return fwrite(data, size, count, stream);
}

size_t stress_fread(void *data, size_t size, size_t count, FILE *stream) {
    return hit(faults::read) ? 0 : fread(data, size, count, stream);
}

int stress_fflush(FILE *stream) {
    if (stream != stdout && stream != stderr && hit(faults::flush)) return EOF;
    return fflush(stream);
}

int stress_seek(FILE *stream, int64_t offset, int whence) {
    if (hit(faults::seek)) return -1;
#ifdef _WIN32
    return _fseeki64(stream, offset, whence);
#else
    return fseeko(stream, static_cast<off_t>(offset), whence);
#endif
}

int stress_sync(int descriptor) {
    if (hit(faults::sync)) return -1;
#ifdef _WIN32
    return _commit(descriptor);
#else
    return fsync(descriptor);
#endif
}

int stress_truncate(int descriptor, int64_t size) {
    if (hit(faults::truncate)) return -1;
#ifdef _WIN32
    return _chsize_s(descriptor, size);
#else
    return ftruncate(descriptor, static_cast<off_t>(size));
#endif
}

void *operator new(size_t size) {
    if (!hit(faults::memory)) {
        if (void *p = std::malloc(size ? size : 1)) return p;
    }
    throw std::bad_alloc();
}
void *operator new[](size_t size) { return operator new(size); }
void *operator new(size_t size, const std::nothrow_t &) noexcept {
    return hit(faults::memory) ? nullptr : std::malloc(size ? size : 1);
}
void *operator new[](size_t size, const std::nothrow_t &tag) noexcept { return operator new(size, tag); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, size_t) noexcept { std::free(p); }
void operator delete[](void *p, size_t) noexcept { std::free(p); }
