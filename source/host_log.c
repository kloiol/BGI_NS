#define _POSIX_C_SOURCE 200809L

#include "host_log.h"

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static FILE *g_log_fp = NULL;
static int g_log_closed = 0;

static void copy_str(char *dst, size_t dst_size, const char *src) {
    if (!dst || dst_size == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= dst_size) len = dst_size - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

void host_log_resolve_nro_dir(const char *argv0, const char *fallback_dir, char *out_dir, size_t out_size) {
    if (!out_dir || out_size == 0) return;
    if (argv0 && argv0[0] != '\0') {
        const char *slash = strrchr(argv0, '/');
        const char *bslash = strrchr(argv0, '\\');
        const char *sep = slash;
        if (bslash && (!sep || bslash > sep)) sep = bslash;
        if (sep && sep > argv0) {
            size_t len = (size_t)(sep - argv0);
            if (len >= out_size) len = out_size - 1;
            memcpy(out_dir, argv0, len);
            out_dir[len] = '\0';
            return;
        }
    }
    copy_str(out_dir, out_size, fallback_dir ? fallback_dir : "sdmc:/switch/openbgi");
}

static void flush_hard(void) {
    fflush(stderr);
    fflush(stdout);
    if (g_log_fp) {
        fflush(g_log_fp);
        (void)fsync(fileno(g_log_fp));
    }
}

static void on_atexit_log(void) {
    if (!g_log_closed && g_log_fp) {
        host_log_printf("=== Process exiting via atexit ===");
        flush_hard();
    }
}

static void on_crash_signal(int sig) {
    if (g_log_fp) {
        fprintf(g_log_fp, "\n!!! FATAL SIGNAL %d CAUGHT !!!\n", sig);
        flush_hard();
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

void host_log_init(const char *nro_dir) {
    char log_path[1024];
    snprintf(log_path, sizeof(log_path), "%s/openbgi_crashlog.txt",
             (nro_dir && nro_dir[0]) ? nro_dir : "sdmc:/switch/openbgi");

    g_log_closed = 0;
    g_log_fp = fopen(log_path, "w");
    if (!g_log_fp) {
        g_log_fp = fopen("sdmc:/openbgi_crashlog.txt", "w");
    }
    if (!g_log_fp) return;

    /* Buffer runtime output in RAM (16 KB) so stderr diagnostics never stall
     * FAT32 mid-frame; fsync() is reserved for crash signals and shutdown. */
    setvbuf(g_log_fp, NULL, _IOFBF, 16384);

    (void)dup2(fileno(g_log_fp), STDERR_FILENO);
    (void)dup2(fileno(g_log_fp), STDOUT_FILENO);
    setvbuf(stderr, NULL, _IOLBF, 4096);
    setvbuf(stdout, NULL, _IOLBF, 4096);

    atexit(on_atexit_log);
    signal(SIGABRT, on_crash_signal);
    signal(SIGSEGV, on_crash_signal);
    signal(SIGILL, on_crash_signal);
    signal(SIGFPE, on_crash_signal);

    time_t now = time(NULL);
    struct tm tm_now;
    char tbuf[64] = "unknown-time";
    if (localtime_r(&now, &tm_now) != NULL) {
        strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tm_now);
    }

    host_log_printf("=== OpenBGI Switch V26 session start (%s) ===", tbuf);
    host_log_printf("Log path: %s", log_path);
}

void host_log_printf(const char *fmt, ...) {
    if (!g_log_fp || !fmt) return;
    struct timespec ts;
    long ms = 0;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        ms = (long)(ts.tv_sec * 1000L + ts.tv_nsec / 1000000L);
    }
    fprintf(g_log_fp, "[%08ld ms] ", ms);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log_fp, fmt, ap);
    va_end(ap);
    fputc('\n', g_log_fp);
    fflush(g_log_fp);
}

void host_log_shutdown(const char *reason) {
    if (g_log_closed) return;
    host_log_printf("=== OpenBGI Switch session end (%s) ===", reason ? reason : "normal");
    g_log_closed = 1;
    if (g_log_fp) {
        flush_hard();
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
}
