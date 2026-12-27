#ifndef HOST_SHIORI_H
#define HOST_SHIORI_H

#include <stddef.h>
#include <stdint.h>
#include <SDL2/SDL.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum ShioriStatus {
    SHIORI_STATUS_NONE     = 0,
    SHIORI_STATUS_PLAYING  = 1,
    SHIORI_STATUS_FINISHED = 2,
    SHIORI_STATUS_STALLED  = 3,
    SHIORI_STATUS_DROPPED  = 4
} ShioriStatus;

typedef struct ShioriEntry {
    char game_key[256];
    uint64_t total_seconds;
    uint32_t sessions;
    char last_played[24];
    char vndb_id[24];         /* e.g. "v3144" */
    char vndb_title[256];
    int vndb_length_min;      /* average length in minutes, 0 if unknown */
    int vndb_rating_x10;      /* e.g. 87 => 8.7, 0 if unknown */
    int user_status;          /* ShioriStatus */
    char walkthrough_url[384];
} ShioriEntry;

/* Initialize Shiori library & playtime storage under <nro_dir>/data/shiori. */
void host_shiori_init(const char *nro_dir);

/* Flush pending playtime and clean up sockets (if lazily initialized). */
void host_shiori_shutdown(void);

/* Look up cached entry for game_key (returns 1 if found, 0 otherwise). */
int host_shiori_get_entry(const char *game_key, ShioriEntry *out);

/* Format a short summary string for the launcher menu (e.g. "12h 34m (31%) | v3144"). */
void host_shiori_format_card_badge(const char *game_key, char *out, size_t out_size);

/* Reading-time session tracking (call from run_game_session). */
void host_shiori_session_begin(const char *game_key);
void host_shiori_session_tick(uint64_t now_ms, int paused);
void host_shiori_session_end(void);

/*
 * Interactive full-screen Shiori overlay (Walkthrough + VNDB Link & Playtime).
 * initial_tab: 0 = Walkthrough, 1 = VNDB & Stats.
 */
void host_shiori_run_overlay(SDL_Renderer *ren,
                             SDL_GameController **pad_io,
                             SDL_JoystickID *pad_id_io,
                             const char *game_key,
                             int initial_tab);

#ifdef __cplusplus
}
#endif

#endif /* HOST_SHIORI_H */
