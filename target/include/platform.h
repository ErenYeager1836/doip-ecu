/* platform.h - small time/logging helpers shared by target programs. */
#ifndef DOIP_ECU_PLATFORM_H
#define DOIP_ECU_PLATFORM_H

#include <stdint.h>

/* Monotonic time in milliseconds. */
uint64_t doip_now_ms(void);

/* Initialize logging. On QNX this also registers a slog2 buffer. */
void doip_log_init(const char *name);

/* Log a timestamped line to stderr/stdout and, on QNX, to slog2. */
void doip_log(const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

#endif /* DOIP_ECU_PLATFORM_H */
