#include "logger.h"
#include "playden_trophies.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#if PLAYDEN_PLATFORM_PS5
#include <ps5/klog.h>
#endif

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_log_path[PLAYDEN_PATH_MAX] = "";
static size_t g_log_max_bytes = PLAYDEN_LOG_MAX_BYTES;
static bool g_log_ready = false;

static const char *level_to_str(log_level_t level) {
    switch (level) {
        case LOG_LEVEL_WARN:  return "WARN";
        case LOG_LEVEL_ERROR: return "ERROR";
        case LOG_LEVEL_INFO:
        default:              return "INFO";
    }
}

static void rotate_if_needed_locked(void) {
    struct stat st;
    if (g_log_path[0] == '\0') return;
    if (stat(g_log_path, &st) != 0) return;
    if ((size_t)st.st_size < g_log_max_bytes) return;

    char backup_path[PLAYDEN_PATH_MAX + 8];
    int n = snprintf(backup_path, sizeof(backup_path), "%s.1", g_log_path);
    if (n > 0 && (size_t)n < sizeof(backup_path)) {
        (void)remove(backup_path);
        (void)rename(g_log_path, backup_path);
    }
}

int logger_init(const char *log_path, size_t max_bytes) {
    if (!log_path || log_path[0] == '\0') return -1;

    pthread_mutex_lock(&g_log_lock);
    snprintf(g_log_path, sizeof(g_log_path), "%s", log_path);
    g_log_max_bytes = (max_bytes > 4096u) ? max_bytes : PLAYDEN_LOG_MAX_BYTES;
    g_log_ready = true;
    rotate_if_needed_locked();

    FILE *f = fopen(g_log_path, "a");
    if (!f) {
        g_log_ready = false;
        pthread_mutex_unlock(&g_log_lock);
        return -1;
    }
    fclose(f);
    pthread_mutex_unlock(&g_log_lock);
    return 0;
}

void logger_shutdown(void) {
    pthread_mutex_lock(&g_log_lock);
    g_log_ready = false;
    g_log_path[0] = '\0';
    pthread_mutex_unlock(&g_log_lock);
}

void logger_log(log_level_t level, const char *tag, const char *fmt, ...) {
    char msg[1536];
    va_list args;
    va_start(args, fmt);
    if (fmt) {
        vsnprintf(msg, sizeof(msg), fmt, args);
    } else {
        msg[0] = '\0';
    }
    va_end(args);

    time_t now = time(NULL);
    struct tm tm_buf;
    char ts[32];
    if (gmtime_r(&now, &tm_buf) != NULL) {
        strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_buf);
    } else {
        snprintf(ts, sizeof(ts), "0000-00-00 00:00:00");
    }

    const char *safe_tag = (tag && tag[0] != '\0') ? tag : "APP";
    const char *lvl = level_to_str(level);

#if PLAYDEN_PLATFORM_PS5
    klog_printf("[PlaydenTrophies][%s][%s] %s\n", lvl, safe_tag, msg);
#endif

    pthread_mutex_lock(&g_log_lock);
    if (g_log_ready && g_log_path[0] != '\0') {
        rotate_if_needed_locked();
        FILE *f = fopen(g_log_path, "a");
        if (f) {
            fprintf(f, "[%s] [%s] [%s] %s\n", ts, lvl, safe_tag, msg);
            (void)fflush(f);
            fclose(f);
        }
    }
    pthread_mutex_unlock(&g_log_lock);
}

int logger_read_tail(char *buf, size_t buf_size) {
    if (!buf || buf_size == 0) return -1;
    buf[0] = '\0';

    pthread_mutex_lock(&g_log_lock);
    if (!g_log_ready || g_log_path[0] == '\0') {
        pthread_mutex_unlock(&g_log_lock);
        return 0;
    }

    FILE *f = fopen(g_log_path, "rb");
    if (!f) {
        pthread_mutex_unlock(&g_log_lock);
        return 0;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        pthread_mutex_unlock(&g_log_lock);
        return -1;
    }

    long file_len = ftell(f);
    if (file_len < 0) {
        fclose(f);
        pthread_mutex_unlock(&g_log_lock);
        return -1;
    }

    size_t max_read = buf_size - 1u;
    size_t to_read = ((size_t)file_len > max_read) ? max_read : (size_t)file_len;
    long start_off = file_len - (long)to_read;
    if (start_off > 0) {
        (void)fseek(f, start_off, SEEK_SET);
    } else {
        (void)fseek(f, 0, SEEK_SET);
    }

    size_t got = (to_read > 0) ? fread(buf, 1, to_read, f) : 0;
    fclose(f);
    pthread_mutex_unlock(&g_log_lock);

    buf[got] = '\0';

    /* If we started mid-line due to truncation, trim up to the next newline for clean UTF-8 output */
    if (start_off > 0 && got > 0) {
        char *nl = strchr(buf, '\n');
        if (nl && nl[1] != '\0') {
            size_t rem = strlen(nl + 1);
            memmove(buf, nl + 1, rem + 1);
            got = rem;
        }
    }

    return (int)got;
}
