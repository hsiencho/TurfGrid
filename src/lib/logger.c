#include "logger.h"

#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static LogLevel g_min_level = LOG_INFO;

void log_set_level(LogLevel level) {
    g_min_level = level;
}

void log_msg(LogLevel level, const char *tag, const char *fmt, ...) {
    if (level < g_min_level) return;

    const char *lvl_str = "INFO ";
    const char *color   = "\033[32m"; /* Green */
    switch (level) {
        case LOG_DEBUG: lvl_str = "DEBUG"; color = "\033[36m"; break;
        case LOG_INFO:  lvl_str = "INFO "; color = "\033[32m"; break;
        case LOG_WARN:  lvl_str = "WARN "; color = "\033[33m"; break;
        case LOG_ERROR: lvl_str = "ERROR"; color = "\033[31m"; break;
        case LOG_SEC:   lvl_str = "SEC  "; color = "\033[35m"; break;
    }

    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    char ts[16];
    strftime(ts, sizeof(ts), "%H:%M:%S", &tm_now);

    /* flockfile ensures atomic line output across threads & forked processes */
    flockfile(stdout);
    fprintf(stdout, "%s[%s] [%s] [PID:%d] [%s]\033[0m ",
            color, ts, lvl_str, (int)getpid(), tag);

    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);

    fputc('\n', stdout);
    fflush(stdout);
    funlockfile(stdout);
}
