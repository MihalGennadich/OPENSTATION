#pragma once

// POSIX bits that the daemon sources use and that the Windows host toolchain
// (zig c++ / mingw-w64 headers) lacks. Only for host unit tests: include with
// `-include daemon/tests/host_posix_shims.hpp` (see daemon/tests/run_tests.sh).
// The station build (NDK, POSIX) never sees this file.
#if defined(_WIN32)

#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <direct.h>
#include <io.h>
#include <stdio.h>

#include <ctime>

inline struct tm* localtime_r(const std::time_t* t, struct tm* out) {
    struct tm* r = std::localtime(t);
    if (r && out) *out = *r;
    return (r && out) ? out : nullptr;
}

inline struct tm* gmtime_r(const std::time_t* t, struct tm* out) {
    struct tm* r = std::gmtime(t);
    if (r && out) *out = *r;
    return (r && out) ? out : nullptr;
}

inline int mkdir(const char* path, int /*mode*/) {
    return _mkdir(path);
}

inline int fsync(int fd) {
    return _commit(fd);
}

#endif
