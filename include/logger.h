#ifndef PLAYDEN_LOGGER_H
#define PLAYDEN_LOGGER_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LOG_LEVEL_INFO  = 0,
    LOG_LEVEL_WARN  = 1,
    LOG_LEVEL_ERROR = 2
} log_level_t;

int logger_init(const char *log_path, size_t max_bytes);
void logger_shutdown(void);

void logger_log(log_level_t level, const char *tag, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* Reads up to (buf_size - 1) bytes from the tail of app.log (NUL-terminated).
 * Returns number of bytes copied, or -1 on error. */
int logger_read_tail(char *buf, size_t buf_size);

#define LOG_INFO(tag, ...)  logger_log(LOG_LEVEL_INFO,  (tag), __VA_ARGS__)
#define LOG_WARN(tag, ...)  logger_log(LOG_LEVEL_WARN,  (tag), __VA_ARGS__)
#define LOG_ERROR(tag, ...) logger_log(LOG_LEVEL_ERROR, (tag), __VA_ARGS__)

#ifdef __cplusplus
}
#endif

#endif /* PLAYDEN_LOGGER_H */
