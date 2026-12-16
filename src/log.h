// Minimal timestamped logging to stdout.
#pragma once

#include <sys/time.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <ctime>

inline void log_v(char level, const char* fmt, va_list ap) {
    timeval tv;
    gettimeofday(&tv, nullptr);
    time_t secs = tv.tv_sec;
    tm local;
    localtime_r(&secs, &local);
    char ts[32];
    strftime(ts, sizeof(ts), "%d %b %Y %H:%M:%S", &local);
    std::printf("%d:%c %s.%03d ", static_cast<int>(getpid()), level, ts,
                static_cast<int>(tv.tv_usec / 1000));
    std::vprintf(fmt, ap);
    std::printf("\n");
    std::fflush(stdout);
}

#if defined(__GNUC__)
#define LOG_PRINTF_FMT __attribute__((format(printf, 1, 2)))
#else
#define LOG_PRINTF_FMT
#endif

inline void log_info(const char* fmt, ...) LOG_PRINTF_FMT;
inline void log_warn(const char* fmt, ...) LOG_PRINTF_FMT;
inline void log_error(const char* fmt, ...) LOG_PRINTF_FMT;

inline void log_info(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_v('*', fmt, ap);
    va_end(ap);
}

inline void log_warn(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_v('#', fmt, ap);
    va_end(ap);
}

inline void log_error(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_v('!', fmt, ap);
    va_end(ap);
}
