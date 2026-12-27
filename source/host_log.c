#define _POSIX_C_SOURCE 200809L

#include "host_log.h"

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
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

static int dir_exists_local(const char *path) {
    struct stat st;
    return (path && path[0] && stat(path, &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
}

static void canonicalize_sdmc_dir(const char *in, char *out, size_t out_size) {
    char tmp[512];
    size_t j = 0;
    if (!in) { out[0] = '\0'; return; }
    while (*in == ' ' || *in == '\t' || *in == '"') in++;
    size_t len = strlen(in);
    while (len > 0 && (in[len - 1] == ' ' || in[len - 1] == '\t' || in[len - 1] == '"')) len--;
    for (size_t i = 0; i < len && j + 1 < sizeof(tmp); ++i) {
        char c = (in[i] == '\\') ? '/' : in[i];
        tmp[j++] = c;
    }
    tmp[j] = '\0';

    /* Strip duplicate leading slashes after sdmc: */
    char norm[528];
    if (strncmp(tmp, "sdmc:", 5) == 0) {
        const char *rest = tmp + 5;
        while (*rest == '/') rest++;
        snprintf(norm, sizeof(norm), "sdmc:/%s", rest);
    } else if (tmp[0] == '/') {
        const char *rest = tmp;
        while (*rest == '/') rest++;
        snprintf(norm, sizeof(norm), "sdmc:/%s", rest);
    } else {
        copy_str(norm, sizeof(norm), tmp);
    }

    size_t nlen = strlen(norm);
    while (nlen > 6 && norm[nlen - 1] == '/') {
        norm[--nlen] = '\0';
    }
    copy_str(out, out_size, norm);
}

void host_log_resolve_nro_dir(const char *argv0, const char *fallback_dir, char *out_dir, size_t out_size) {
    if (!out_dir || out_size == 0) return;
    const char *fb = (fallback_dir && fallback_dir[0]) ? fallback_dir : "sdmc:/switch/openbgi";
    char candidate[512];
    candidate[0] = '\0';

    if (argv0 && argv0[0] != '\0') {
        char clean[512];
        canonicalize_sdmc_dir(argv0, clean, sizeof(clean));
        char *sep = strrchr(clean, '/');
        if (sep && sep > clean) {
            *sep = '\0';
            canonicalize_sdmc_dir(clean, candidate, sizeof(candidate));
        }
    }

    if (candidate[0] == '\0' || strncmp(candidate, "sdmc:/", 6) != 0) {
        char cwd[512];
        if (getcwd(cwd, sizeof(cwd)) != NULL && cwd[0] != '\0') {
            canonicalize_sdmc_dir(cwd, candidate, sizeof(candidate));
        }
    }

    if (candidate[0] != '\0' && strncmp(candidate, "sdmc:/", 6) == 0 && dir_exists_local(candidate)) {
        char cand_games[640];
        char fb_games[640];
        snprintf(cand_games, sizeof(cand_games), "%s/BGI_games", candidate);
        snprintf(fb_games, sizeof(fb_games), "%s/BGI_games", fb);
        /* If launched from another folder (e.g., Sphaira/DBI in /switch/) while games live in sdmc:/switch/openbgi/BGI_games, use the canonical folder */
        if (!dir_exists_local(cand_games) && dir_exists_local(fb_games)) {
            copy_str(out_dir, out_size, fb);
            return;
        }
        copy_str(out_dir, out_size, candidate);
        return;
    }

    copy_str(out_dir, out_size, fb);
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
    const char *base = (nro_dir && nro_dir[0]) ? nro_dir : "sdmc:/switch/openbgi";
    char log_path[1024];
    char prev_path[1024];
    snprintf(log_path, sizeof(log_path), "%s/openbgi_crashlog.txt", base);
    snprintf(prev_path, sizeof(prev_path), "%s/openbgi_crashlog_prev.txt", base);

    /* Preserve the previous session log so a crash under Sphaira/DBI is not
     * overwritten if the user later launches from hbmenu. */
    (void)remove(prev_path);
    (void)rename(log_path, prev_path);

    g_log_closed = 0;
    g_log_fp = fopen(log_path, "w");
    if (!g_log_fp) {
        g_log_fp = fopen("sdmc:/openbgi_crashlog.txt", "w");
    }
    if (!g_log_fp) return;

    /* Buffer runtime output in RAM (16 KB) so stderr diagnostics never stall
     * FAT32 mid-frame; fsync() is called at startup milestones, crash signals, and shutdown. */
    setvbuf(g_log_fp, NULL, _IOFBF, 16384);

    /* Redirect stderr only (leave stdout untouched for launcher/nxlink compatibility). */
    int log_fd = fileno(g_log_fp);
    if (log_fd >= 0 && log_fd != STDERR_FILENO) {
        (void)dup2(log_fd, STDERR_FILENO);
        setvbuf(stderr, NULL, _IOLBF, 4096);
    }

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

    host_log_printf("=== OpenBGI Switch V45 session start (%s) ===", tbuf);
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

void host_log_flush(void) {
    flush_hard();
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
