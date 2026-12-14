/* platform.c - time and logging helpers (QNX slog2 + stderr, or host stderr). */
#define _POSIX_C_SOURCE 200809L
#include "platform.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#ifdef __QNX__
#include <sys/slog2.h>
static slog2_buffer_t g_slog_buffer;
static int g_slog_ready;
#endif

uint64_t doip_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000l);
}

void doip_log_init(const char *name)
{
#ifdef __QNX__
    slog2_buffer_set_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.num_buffers = 1;
    cfg.buffer_set_name = name;
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "main";
    cfg.buffer_config[0].num_pages = 16;
    if (slog2_register(&cfg, &g_slog_buffer, 0) == 0) {
        (void)slog2_set_default_buffer(g_slog_buffer);
        g_slog_ready = 1;
    }
#else
    (void)name;
#endif
}

void doip_log(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    uint64_t ms = doip_now_ms();
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if ((size_t)n >= sizeof(buf)) {
        buf[sizeof(buf) - 1u] = '\0';
    }
    fprintf(stderr, "[%llu.%03llu] %s\n",
            (unsigned long long)(ms / 1000ull),
            (unsigned long long)(ms % 1000ull), buf);
    fflush(stderr);
#ifdef __QNX__
    if (g_slog_ready) {
        (void)slog2c(g_slog_buffer, 0, SLOG2_INFO, buf);
    }
#endif
}
