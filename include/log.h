#ifndef LOG_H
#define LOG_H

#if defined(__GNUC__) || defined(__clang__)
#define LOG_PRINTF_FMT(fmt_idx, args_idx) __attribute__((format(printf, fmt_idx, args_idx)))
#else
#define LOG_PRINTF_FMT(fmt_idx, args_idx)
#endif

/*
 * Thread-safe logging helpers with timestamps.
 */
void log_info(const char *fmt, ...) LOG_PRINTF_FMT(1, 2);
void log_error(const char *fmt, ...) LOG_PRINTF_FMT(1, 2);

#endif /* LOG_H */
