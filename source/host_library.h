#ifndef HOST_LIBRARY_H
#define HOST_LIBRARY_H

#include <stddef.h>
#include <stdint.h>
#include <SDL2/SDL.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum LibraryStatus {
    LIBRARY_STATUS_NONE     = 0,
    LIBRARY_STATUS_PLAYING  = 1,
    LIBRARY_STATUS_FINISHED = 2,
    LIBRARY_STATUS_STALLED  = 3,
    LIBRARY_STATUS_DROPPED  = 4
} LibraryStatus;

typedef struct LibraryEntry {
    char game_key[256];
    uint64_t total_seconds;
    uint32_t sessions;
    char last_played[24];
    char vndb_id[24];         /* e.g. "v3144" */
    char vndb_title[256];
    char vndb_alttitle[256];  /* original Japanese title from VNDB */
    int vndb_length_min;      /* average length in minutes, 0 if unknown */
    int vndb_rating_x100;     /* e.g. 867 => 8.67/10, 0 if unknown */
    int user_status;          /* LibraryStatus */
    char walkthrough_url[384];
} LibraryEntry;

/* Initialize Library storage under <nro_dir>/data/library. */
void host_library_init(const char *nro_dir);

/* Flush pending playtime, index session screenshots, and clean up sockets. */
void host_library_shutdown(void);

/* Look up cached entry for game_key (returns 1 if found, 0 otherwise). */
int host_library_get_entry(const char *game_key, LibraryEntry *out);

/* Format a short summary string for the launcher menu (e.g. "12h 34m (31%) | v3144"). */
void host_library_format_card_badge(const char *game_key, char *out, size_t out_size);

/* Reading-time & native Switch Capture-button screenshot session tracking. */
void host_library_session_begin(const char *game_key);
void host_library_session_tick(uint64_t now_ms, int paused);
void host_library_session_end(void);

/*
 * Interactive full-screen Library overlay (Walkthrough + VNDB & Stats + Album).
 * initial_tab: 0 = Walkthrough, 1 = VNDB & Stats, 2 = Album.
 */
void host_library_run_overlay(SDL_Renderer *ren,
                              SDL_GameController **pad_io,
                              SDL_JoystickID *pad_id_io,
                              const char *game_key,
                              int initial_tab);

#ifdef __cplusplus
}
#endif

#endif /* HOST_LIBRARY_H */
