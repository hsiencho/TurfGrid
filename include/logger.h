#ifndef TURF_LOGGER_H
#define TURF_LOGGER_H

typedef enum {
    LOG_DEBUG = 0,
    LOG_INFO  = 1,
    LOG_WARN  = 2,
    LOG_ERROR = 3,
    LOG_SEC   = 4   /* Security & Audit events */
} LogLevel;

void log_set_level(LogLevel level);
void log_msg(LogLevel level, const char *tag, const char *fmt, ...);

#define LOGI(tag, ...) log_msg(LOG_INFO,  tag, __VA_ARGS__)
#define LOGW(tag, ...) log_msg(LOG_WARN,  tag, __VA_ARGS__)
#define LOGE(tag, ...) log_msg(LOG_ERROR, tag, __VA_ARGS__)
#define LOGS(tag, ...) log_msg(LOG_SEC,   tag, __VA_ARGS__)

#endif /* TURF_LOGGER_H */
