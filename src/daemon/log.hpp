#pragma once

#include <cstdarg>
#include <cstdio>
#include <ctime>

// Timestamped line on stderr.
inline void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

inline void log(const char* fmt, ...)
{
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    tm local{};
    localtime_r(&ts.tv_sec, &local);
    std::fprintf(stderr, "%02d:%02d:%02d.%03ld ", local.tm_hour, local.tm_min, local.tm_sec, ts.tv_nsec / 1000000);
    va_list args;
    va_start(args, fmt);
    std::vfprintf(stderr, fmt, args);
    va_end(args);
    std::fputc('\n', stderr);
}
