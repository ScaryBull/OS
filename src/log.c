#include "log.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>

static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER;

static void log_vprintf(FILE *stream, const char *level, const char *fmt, va_list args) {
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    char time_buf[16];
    strftime(time_buf, sizeof(time_buf), "%H:%M:%S", &tm_now);

    pthread_mutex_lock(&g_log_mutex);
    fprintf(stream, "[%s] [%s] ", time_buf, level);
    vfprintf(stream, fmt, args);
    fputc('\n', stream);
    fflush(stream);
    pthread_mutex_unlock(&g_log_mutex);
}

void log_info(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    log_vprintf(stdout, "INFO", fmt, args);
    va_end(args);
}

void log_error(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    log_vprintf(stderr, "ERROR", fmt, args);
    va_end(args);
}
