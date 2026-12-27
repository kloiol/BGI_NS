#ifndef HOST_LOG_H
#define HOST_LOG_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Extracts the directory containing the running .nro from argv[0]
 * (falling back to fallback_dir if argv[0] has no directory component).
 */
void host_log_resolve_nro_dir(const char *argv0,
                              const char *fallback_dir,
                              char *out_dir,
                              size_t out_size);

/*
 * Opens <nro_dir>/openbgi_crashlog.txt, redirects stderr/stdout into it,
 * registers signal/atexit handlers, and writes an initial session header.
 */
void host_log_init(const char *nro_dir);

/* Writes a timestamped line and immediately flushes + fsyncs to SD card. */
void host_log_printf(const char *fmt, ...);

/* Explicitly flushes and fsyncs the log to SD card (used at startup milestones). */
void host_log_flush(void);

/* Flushes and closes the log cleanly. */
void host_log_shutdown(const char *reason);

#ifdef __cplusplus
}
#endif

#endif /* HOST_LOG_H */
