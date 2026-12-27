#define _POSIX_C_SOURCE 200809L

#include "host_library.h"
#include "host_files.h"
#include "host_font.h"
#include "host_log.h"
#include "host_cp932.h"

#include <ctype.h>
#include <dirent.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <switch.h>

#ifdef HAVE_LIBCURL
#include <curl/curl.h>
#endif

#ifdef HAVE_LIBJPEG
#include <jpeglib.h>
#include <setjmp.h>
#endif

#define LIBRARY_MAX_ENTRIES 128
#define LIBRARY_W 1280
#define LIBRARY_H 720
#define WT_MAX_LINES 1024
#define WT_LINE_CAP 128
#define VNDB_MAX_RESULTS 6

#define ALBUM_MAX_ITEMS 512
#define ALBUM_INDEX_MAX 1024
#define ALBUM_COLS 3
#define ALBUM_ROWS 2
#define ALBUM_PER_PAGE (ALBUM_COLS * ALBUM_ROWS)
#define ALBUM_CACHE_SLOTS 12

typedef enum AlbumSource {
    ALBUM_SRC_GAME   = 0,
    ALBUM_SRC_ALL    = 1,
    ALBUM_SRC_SWITCH = 2
} AlbumSource;

typedef enum WtSource {
    WT_SRC_AUTO       = 0,
    WT_SRC_NOOKGAMING = 1,
    WT_SRC_SEIYA      = 2,
    WT_SRC_SEARCH     = 3,
    WT_SRC_LOCAL      = 4
} WtSource;

#define WT_PICK_MAX 12
typedef struct WtPickItem {
    char title[192];
    char url[384];
    uint8_t is_nook;
} WtPickItem;

typedef struct LibraryVndbResult {
    char id[24];
    char title[256];
    char alttitle[256];
    int length_min;
    int rating_x100;
} LibraryVndbResult;

typedef struct WtLine {
    char text[WT_LINE_CAP];
    uint8_t is_header;    /* 1 = route/section heading (can be spoiler-hidden) */
    uint8_t is_checkable; /* 1 = choice/action step that can be ticked */
    uint8_t checked;      /* 1 = ticked by user */
} WtLine;

typedef struct AlbumItem {
    char path[768];
    char name[128];
    uint8_t deletable; /* 1 = inside OpenBGI screenshots dir; 0 = Switch system Album */
} AlbumItem;

typedef struct AlbumLink {
    char game_key[256];
    char path[768];
} AlbumLink;

typedef struct ThumbSlot {
    char path[768];
    SDL_Texture *tex;
    int w;
    int h;
    uint64_t last_used;
} ThumbSlot;

static char g_nro_dir[512];
static char g_lib_dir[640];
static char g_wt_user_dir[640];
static char g_shots_dir[640];
static char g_lib_path[704];
static char g_token_path[704];
static char g_album_index_path[704];
static char g_switch_album_root[512] = "sdmc:/Nintendo/Album";

static LibraryEntry g_entries[LIBRARY_MAX_ENTRIES];
static int g_entry_count = 0;
static int g_lib_ready = 0;

static AlbumLink *g_album_links = NULL;
static int g_album_link_count = 0;

/* Active reading & Capture-button screenshot session state */
static int g_sess_idx = -1;
static uint64_t g_sess_last_ms = 0;
static uint64_t g_sess_accum_ms = 0;
static uint64_t g_sess_last_save_ms = 0;
static time_t g_sess_start_time = 0;
static char g_sess_start_stamp[20] = "";

/* Lazy network initialization (never called offline or at boot) */
static int g_net_inited = 0;

static void copy_str(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void sanitize_key(const char *in, char *out, size_t cap) {
    if (!out || cap == 0) return;
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 1 < cap; ++i) {
        unsigned char c = (unsigned char)in[i];
        if (isalnum(c) || c == '_' || c == '-') {
            out[j++] = (char)tolower(c);
        } else if (c == ' ' || c == '.') {
            out[j++] = '_';
        }
    }
    if (j == 0 && cap > 1) {
        out[j++] = 'g';
    }
    out[j] = '\0';
}

static void format_today(char *out, size_t cap) {
    time_t now = time(NULL);
    struct tm tm_now;
    if (localtime_r(&now, &tm_now) != NULL) {
        strftime(out, cap, "%Y-%m-%d", &tm_now);
    } else {
        copy_str(out, cap, "unknown");
    }
}

static void format_duration(uint64_t secs, char *out, size_t cap) {
    uint64_t mins = secs / 60;
    uint64_t hrs = mins / 60;
    mins %= 60;
    if (hrs > 0) {
        snprintf(out, cap, "%lluh %02llum", (unsigned long long)hrs, (unsigned long long)mins);
    } else if (mins > 0) {
        snprintf(out, cap, "%llum", (unsigned long long)mins);
    } else if (secs > 0) {
        snprintf(out, cap, "<1m");
    } else {
        snprintf(out, cap, "0m");
    }
}

static const char *status_name(int st) {
    switch (st) {
        case LIBRARY_STATUS_PLAYING:  return "PLAYING";
        case LIBRARY_STATUS_FINISHED: return "FINISHED";
        case LIBRARY_STATUS_STALLED:  return "STALLED";
        case LIBRARY_STATUS_DROPPED:  return "DROPPED";
        default:                      return "NONE";
    }
}

static const char *wt_source_btn_label(WtSource src) {
    switch (src) {
        case WT_SRC_AUTO:       return "SRC: AUTO (SHIORI)";
        case WT_SRC_NOOKGAMING: return "SRC: NOOKGAMING";
        case WT_SRC_SEIYA:      return "SRC: SEIYA (EN)";
        case WT_SRC_SEARCH:     return "SRC: FIND / URL";
        case WT_SRC_LOCAL:      return "SRC: LOCAL TXT";
        default:                return "SRC: AUTO (SHIORI)";
    }
}

static const char *album_source_name(AlbumSource src) {
    switch (src) {
        case ALBUM_SRC_GAME:   return "THIS GAME";
        case ALBUM_SRC_ALL:    return "ALL VN SHOTS";
        case ALBUM_SRC_SWITCH: return "SWITCH ALBUM";
        default:               return "THIS GAME";
    }
}

static void sanitize_tsv_field(const char *in, char *out, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 1 < cap; ++i) {
        char c = in[i];
        if (c == '\t' || c == '\r' || c == '\n') c = ' ';
        out[j++] = c;
    }
    out[j] = '\0';
}

static int find_or_create_entry(const char *game_key, int create) {
    if (!game_key || game_key[0] == '\0') return -1;
    for (int i = 0; i < g_entry_count; ++i) {
        if (strcmp(g_entries[i].game_key, game_key) == 0) {
            return i;
        }
    }
    if (!create || g_entry_count >= LIBRARY_MAX_ENTRIES) return -1;
    LibraryEntry *e = &g_entries[g_entry_count];
    memset(e, 0, sizeof(*e));
    copy_str(e->game_key, sizeof(e->game_key), game_key);
    return g_entry_count++;
}

static void library_save_db(void) {
    if (!g_lib_ready || g_lib_path[0] == '\0') return;
    char tmp_path[720];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_lib_path);
    FILE *fp = fopen(tmp_path, "wb");
    if (!fp) return;
    fprintf(fp, "# OpenBGI Switch Library v2\n");
    for (int i = 0; i < g_entry_count; ++i) {
        const LibraryEntry *e = &g_entries[i];
        char k[256], t[256], u[384], alt[256];
        sanitize_tsv_field(e->game_key, k, sizeof(k));
        sanitize_tsv_field(e->vndb_title, t, sizeof(t));
        sanitize_tsv_field(e->walkthrough_url, u, sizeof(u));
        sanitize_tsv_field(e->vndb_alttitle, alt, sizeof(alt));
        fprintf(fp, "%s\t%llu\t%u\t%s\t%s\t%s\t%d\t%d\t%d\t%s\t%s\n",
                k,
                (unsigned long long)e->total_seconds,
                (unsigned)e->sessions,
                e->last_played[0] ? e->last_played : "-",
                e->vndb_id[0] ? e->vndb_id : "-",
                t[0] ? t : "-",
                e->vndb_length_min,
                e->vndb_rating_x100,
                e->user_status,
                u[0] ? u : "-",
                alt[0] ? alt : "-");
    }
    fclose(fp);
    (void)remove(g_lib_path);
    (void)rename(tmp_path, g_lib_path);
}

static void library_load_db(void) {
    g_entry_count = 0;
    FILE *fp = fopen(g_lib_path, "rb");
    if (!fp) return;
    char line[1536];
    while (fgets(line, sizeof(line), fp) != NULL && g_entry_count < LIBRARY_MAX_ENTRIES) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        char *cols[11];
        int nc = 0;
        char *p = line;
        while (nc < 11) {
            cols[nc++] = p;
            char *tab = strchr(p, '\t');
            if (!tab) break;
            *tab = '\0';
            p = tab + 1;
        }
        if (nc < 4 || cols[0][0] == '\0') continue;
        LibraryEntry *e = &g_entries[g_entry_count++];
        memset(e, 0, sizeof(*e));
        copy_str(e->game_key, sizeof(e->game_key), cols[0]);
        e->total_seconds = strtoull(cols[1], NULL, 10);
        e->sessions = (uint32_t)strtoul(cols[2], NULL, 10);
        if (strcmp(cols[3], "-") != 0) copy_str(e->last_played, sizeof(e->last_played), cols[3]);
        if (nc > 4 && strcmp(cols[4], "-") != 0) copy_str(e->vndb_id, sizeof(e->vndb_id), cols[4]);
        if (nc > 5 && strcmp(cols[5], "-") != 0) copy_str(e->vndb_title, sizeof(e->vndb_title), cols[5]);
        if (nc > 6) e->vndb_length_min = atoi(cols[6]);
        if (nc > 7) {
            int rv = atoi(cols[7]);
            if (rv > 0 && rv <= 10) rv *= 100;
            else if (rv > 10 && rv <= 100) rv *= 10;
            e->vndb_rating_x100 = rv;
        }
        if (nc > 8) e->user_status = atoi(cols[8]);
        if (nc > 9 && strcmp(cols[9], "-") != 0) copy_str(e->walkthrough_url, sizeof(e->walkthrough_url), cols[9]);
        if (nc > 10 && strcmp(cols[10], "-") != 0) copy_str(e->vndb_alttitle, sizeof(e->vndb_alttitle), cols[10]);
    }
    fclose(fp);
}


static void album_index_save(void) {
    if (!g_lib_ready || !g_album_links || g_album_index_path[0] == '\0') return;
    char tmp_path[720];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_album_index_path);
    FILE *fp = fopen(tmp_path, "wb");
    if (!fp) return;
    fprintf(fp, "# OpenBGI Switch Album Index v1\n");
    for (int i = 0; i < g_album_link_count; ++i) {
        char k[256], p[768];
        sanitize_tsv_field(g_album_links[i].game_key, k, sizeof(k));
        sanitize_tsv_field(g_album_links[i].path, p, sizeof(p));
        fprintf(fp, "%s\t%s\n", k, p);
    }
    fclose(fp);
    (void)remove(g_album_index_path);
    (void)rename(tmp_path, g_album_index_path);
}

static void album_index_load(void) {
    g_album_link_count = 0;
    if (!g_album_links) {
        g_album_links = (AlbumLink *)calloc(ALBUM_INDEX_MAX, sizeof(AlbumLink));
    }
    if (!g_album_links) return;
    FILE *fp = fopen(g_album_index_path, "rb");
    if (!fp) return;
    char line[1100];
    while (fgets(line, sizeof(line), fp) != NULL && g_album_link_count < ALBUM_INDEX_MAX) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        char *tab = strchr(line, '\t');
        if (!tab || tab == line || tab[1] == '\0') continue;
        *tab = '\0';
        AlbumLink *lk = &g_album_links[g_album_link_count++];
        copy_str(lk->game_key, sizeof(lk->game_key), line);
        copy_str(lk->path, sizeof(lk->path), tab + 1);
    }
    fclose(fp);
}

static int album_index_has(const char *game_key, const char *path) {
    if (!g_album_links) return 0;
    for (int i = 0; i < g_album_link_count; ++i) {
        if (strcmp(g_album_links[i].game_key, game_key) == 0 &&
            strcmp(g_album_links[i].path, path) == 0) {
            return 1;
        }
    }
    return 0;
}

static int is_14digit_stamp(const char *s) {
    if (!s) return 0;
    for (int i = 0; i < 14; ++i) {
        if (!isdigit((unsigned char)s[i])) return 0;
    }
    return 1;
}

static int has_img_ext_simple(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot) return 0;
    return (strcmp(dot, ".jpg") == 0 || strcmp(dot, ".JPG") == 0 ||
            strcmp(dot, ".jpeg") == 0 || strcmp(dot, ".JPEG") == 0 ||
            strcmp(dot, ".bmp") == 0 || strcmp(dot, ".BMP") == 0);
}

/*
 * Horizon OS intercepts the physical Switch Capture button at the system level
 * and writes screenshots to sdmc:/Nintendo/Album/YYYY/MM/DD/YYYYMMDDHHMMSS00-*.jpg.
 * Scan today's (and yesterday's) Album folder for any captures taken during the
 * active VN session and link them to this game automatically.
 */
static int dir_exists_local(const char *path) {
    struct stat st;
    return (path && path[0] && stat(path, &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
}

static void detect_switch_album_root(char *out, size_t cap) {
    copy_str(out, cap, "sdmc:/Nintendo/Album");

    /* 1. Check Atmosphere emuMMC config (sdmc:/emuMMC/emummc.ini) */
    FILE *fp = fopen("sdmc:/emuMMC/emummc.ini", "rb");
    if (fp) {
        int enabled = 0;
        char npath[384] = "";
        char line[512];
        while (fgets(line, sizeof(line), fp) != NULL) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '#' || *p == ';' || *p == '[') continue;
            size_t len = strlen(p);
            while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == '\n' || p[len - 1] == ' ' || p[len - 1] == '\t')) {
                p[--len] = '\0';
            }
            char *eq = strchr(p, '=');
            if (!eq) continue;
            *eq = '\0';
            char *k = p;
            char *v = eq + 1;
            size_t kl = strlen(k);
            while (kl > 0 && (k[kl - 1] == ' ' || k[kl - 1] == '\t')) k[--kl] = '\0';
            while (*v == ' ' || *v == '\t') v++;
            if (strcmp(k, "enabled") == 0) {
                enabled = atoi(v);
            } else if (strcmp(k, "nintendo_path") == 0 && v[0]) {
                copy_str(npath, sizeof(npath), v);
            }
        }
        fclose(fp);
        if (enabled && npath[0]) {
            const char *rel = npath;
            while (*rel == '/') rel++;
            char cand[512];
            if (strncmp(rel, "sdmc:", 5) == 0) {
                snprintf(cand, sizeof(cand), "%s/Album", rel);
            } else {
                snprintf(cand, sizeof(cand), "sdmc:/%s/Album", rel);
            }
            if (dir_exists_local(cand)) {
                copy_str(out, cap, cand);
                host_log_printf("Library detected emuMMC Album via emummc.ini: '%s'", out);
                return;
            }
        }
    }

    /* 2. Probe sdmc:/emuMMC/<slot>/Nintendo/Album if emummc.ini didn't resolve */
    DIR *ed = opendir("sdmc:/emuMMC");
    if (ed) {
        struct dirent *ent;
        while ((ent = readdir(ed)) != NULL) {
            if (ent->d_name[0] == '.') continue;
            char cand[512];
            snprintf(cand, sizeof(cand), "sdmc:/emuMMC/%s/Nintendo/Album", ent->d_name);
            if (dir_exists_local(cand)) {
                copy_str(out, cap, cand);
                closedir(ed);
                host_log_printf("Library detected emuMMC Album via scan: '%s'", out);
                return;
            }
        }
        closedir(ed);
    }

    /* 3. Fall back to sysMMC sdmc:/Nintendo/Album */
    host_log_printf("Library using default Switch Album root: '%s' (exists=%d)",
                    out, dir_exists_local(out));
}

static void library_index_session_captures(void) {
    if (!g_lib_ready || !g_album_links || g_sess_idx < 0 || g_sess_idx >= g_entry_count) return;
    const char *game_key = g_entries[g_sess_idx].game_key;
    time_t now = time(NULL);
    time_t days[2] = { now, now - 86400 };
    int added = 0;

    for (int d_i = 0; d_i < 2; ++d_i) {
        struct tm tm_d;
        if (localtime_r(&days[d_i], &tm_d) == NULL) continue;
        char day_dir[128];
        snprintf(day_dir, sizeof(day_dir), "%s/%04d/%02d/%02d", g_switch_album_root,
                 tm_d.tm_year + 1900, tm_d.tm_mon + 1, tm_d.tm_mday);
        DIR *dir = opendir(day_dir);
        if (!dir) continue;
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL && g_album_link_count < ALBUM_INDEX_MAX) {
            if (ent->d_name[0] == '.' || !has_img_ext_simple(ent->d_name)) continue;
            char full[768];
            snprintf(full, sizeof(full), "%s/%s", day_dir, ent->d_name);
            int match = 0;
            if (g_sess_start_stamp[0] != '\0' && is_14digit_stamp(ent->d_name)) {
                if (strncmp(ent->d_name, g_sess_start_stamp, 14) >= 0) match = 1;
            }
            if (!match && g_sess_start_time > 0) {
                struct stat st;
                if (stat(full, &st) == 0 && st.st_mtime >= g_sess_start_time - 2) match = 1;
            }
            if (match && !album_index_has(game_key, full)) {
                AlbumLink *lk = &g_album_links[g_album_link_count++];
                copy_str(lk->game_key, sizeof(lk->game_key), game_key);
                copy_str(lk->path, sizeof(lk->path), full);
                added++;
            }
        }
        closedir(dir);
    }
    if (added > 0) {
        album_index_save();
        host_log_printf("Library auto-indexed %d Switch Capture screenshot(s) for '%s'", added, game_key);
    }
}

void host_library_init(const char *nro_dir) {
    const char *base = (nro_dir && nro_dir[0]) ? nro_dir : "sdmc:/switch/openbgi";
    copy_str(g_nro_dir, sizeof(g_nro_dir), base);
    snprintf(g_lib_dir, sizeof(g_lib_dir), "%s/data/library", g_nro_dir);
    snprintf(g_wt_user_dir, sizeof(g_wt_user_dir), "%s/walkthroughs", g_nro_dir);
    snprintf(g_shots_dir, sizeof(g_shots_dir), "%s/screenshots", g_nro_dir);
    snprintf(g_lib_path, sizeof(g_lib_path), "%s/library.tsv", g_lib_dir);
    snprintf(g_token_path, sizeof(g_token_path), "%s/vndb_token.txt", g_lib_dir);
    snprintf(g_album_index_path, sizeof(g_album_index_path), "%s/album_index.tsv", g_lib_dir);

    (void)host_files_ensure_dir(g_lib_dir);
    (void)host_files_ensure_dir(g_wt_user_dir);
    (void)host_files_ensure_dir(g_shots_dir);
    g_lib_ready = 1;
    library_load_db();
    album_index_load();
    detect_switch_album_root(g_switch_album_root, sizeof(g_switch_album_root));
    host_log_printf("Library initialized: %d tracked VN(s) from '%s'", g_entry_count, g_lib_path);
}

void host_library_shutdown(void) {
    host_library_session_end();
    free(g_album_links);
    g_album_links = NULL;
    g_album_link_count = 0;
    if (g_net_inited) {
#ifdef HAVE_LIBCURL
        curl_global_cleanup();
#endif
        socketExit();
        g_net_inited = 0;
    }
}

int host_library_get_entry(const char *game_key, LibraryEntry *out) {
    int idx = find_or_create_entry(game_key, 0);
    if (idx < 0) return 0;
    if (out) *out = g_entries[idx];
    return 1;
}

void host_library_format_card_badge(const char *game_key, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    int idx = find_or_create_entry(game_key, 0);
    if (idx < 0) return;
    const LibraryEntry *e = &g_entries[idx];
    char dur[32];
    format_duration(e->total_seconds, dur, sizeof(dur));

    char pct[24] = "";
    if (e->vndb_length_min > 0 && e->total_seconds > 0) {
        int p = (int)((e->total_seconds * 100ULL) / ((uint64_t)e->vndb_length_min * 60ULL));
        if (p > 100) p = 100;
        snprintf(pct, sizeof(pct), " (%d%%)", p);
    }

    if (e->vndb_id[0] != '\0') {
        snprintf(out, out_size, "%s%s | %s", dur, pct, e->vndb_id);
    } else if (e->total_seconds > 0) {
        snprintf(out, out_size, "READ: %s", dur);
    }
}

void host_library_session_begin(const char *game_key) {
    if (!g_lib_ready) return;
    int idx = find_or_create_entry(game_key, 1);
    if (idx < 0) return;
    g_sess_idx = idx;
    g_entries[idx].sessions++;
    format_today(g_entries[idx].last_played, sizeof(g_entries[idx].last_played));
    if (g_entries[idx].user_status == LIBRARY_STATUS_NONE) {
        g_entries[idx].user_status = LIBRARY_STATUS_PLAYING;
    }
    g_sess_last_ms = SDL_GetTicks64();
    g_sess_accum_ms = 0;
    g_sess_last_save_ms = g_sess_last_ms;
    g_sess_start_time = time(NULL);
    g_sess_start_stamp[0] = '\0';
    {
        struct tm tm_s;
        if (localtime_r(&g_sess_start_time, &tm_s) != NULL) {
            strftime(g_sess_start_stamp, sizeof(g_sess_start_stamp), "%Y%m%d%H%M%S", &tm_s);
        }
    }
    library_save_db();
}

void host_library_session_tick(uint64_t now_ms, int paused) {
    if (g_sess_idx < 0 || g_sess_idx >= g_entry_count) return;
    if (g_sess_last_ms == 0 || paused) {
        g_sess_last_ms = now_ms;
        return;
    }
    if (now_ms > g_sess_last_ms) {
        uint64_t dt = now_ms - g_sess_last_ms;
        /* Ignore sleep/resume jumps larger than 5 seconds */
        if (dt <= 5000ULL) {
            g_sess_accum_ms += dt;
            if (g_sess_accum_ms >= 1000ULL) {
                uint64_t add_s = g_sess_accum_ms / 1000ULL;
                g_sess_accum_ms %= 1000ULL;
                g_entries[g_sess_idx].total_seconds += add_s;
            }
        }
    }
    g_sess_last_ms = now_ms;
    if (now_ms - g_sess_last_save_ms >= 60000ULL) {
        g_sess_last_save_ms = now_ms;
        library_save_db();
    }
}

void host_library_session_end(void) {
    if (g_sess_idx < 0) return;
    library_index_session_captures();
    if (g_sess_accum_ms >= 500ULL && g_sess_idx < g_entry_count) {
        g_entries[g_sess_idx].total_seconds++;
    }
    g_sess_accum_ms = 0;
    g_sess_last_ms = 0;
    g_sess_start_time = 0;
    g_sess_start_stamp[0] = '\0';
    g_sess_idx = -1;
    library_save_db();
}

/* =========================================================================
 * Screenshot Capture & Album Image Decoding (libjpeg-turbo + SDL BMP)
 * ========================================================================= */

#ifdef HAVE_LIBJPEG
typedef struct LibJpegErr {
    struct jpeg_error_mgr pub;
    jmp_buf env;
} LibJpegErr;

static void lib_jpeg_error_exit(j_common_ptr cinfo) {
    LibJpegErr *err = (LibJpegErr *)cinfo->err;
    longjmp(err->env, 1);
}

static SDL_Texture *load_jpeg_texture(SDL_Renderer *ren, const char *path, int thumb_mode, int *out_w, int *out_h) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;

    struct jpeg_decompress_struct cinfo;
    LibJpegErr jerr;
    uint8_t *rgba = NULL;
    uint8_t *row_buf = NULL;
    SDL_Texture *tex = NULL;

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = lib_jpeg_error_exit;
    if (setjmp(jerr.env)) {
        free(row_buf);
        free(rgba);
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return NULL;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return NULL;
    }

    cinfo.out_color_space = JCS_RGB;
    if (thumb_mode) {
        cinfo.scale_num = 1;
        cinfo.scale_denom = (cinfo.image_width >= 960) ? 4 : 2;
        cinfo.dct_method = JDCT_IFAST;
    }
    jpeg_start_decompress(&cinfo);

    int w = (int)cinfo.output_width;
    int h = (int)cinfo.output_height;
    int comps = cinfo.output_components;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) {
        jpeg_finish_decompress(&cinfo);
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return NULL;
    }

    row_buf = (uint8_t *)malloc((size_t)w * (size_t)comps);
    rgba = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    if (row_buf && rgba) {
        for (int y = 0; y < h; ++y) {
            JSAMPROW rp = row_buf;
            jpeg_read_scanlines(&cinfo, &rp, 1);
            uint32_t *dst = (uint32_t *)(rgba + (size_t)y * (size_t)w * 4u);
            if (comps == 3) {
                for (int x = 0; x < w; ++x) {
                    uint32_t r = row_buf[x * 3 + 0];
                    uint32_t g = row_buf[x * 3 + 1];
                    uint32_t b = row_buf[x * 3 + 2];
                    dst[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
                }
            } else {
                for (int x = 0; x < w; ++x) {
                    uint32_t v = row_buf[x];
                    dst[x] = 0xFF000000u | (v << 16) | (v << 8) | v;
                }
            }
        }
        tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, w, h);
        if (tex) {
            SDL_SetTextureScaleMode(tex, SDL_ScaleModeLinear);
            SDL_UpdateTexture(tex, NULL, rgba, w * 4);
            if (out_w) *out_w = w;
            if (out_h) *out_h = h;
        }
    }

    free(row_buf);
    free(rgba);
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    fclose(fp);
    return tex;
}
#endif /* HAVE_LIBJPEG */

static int has_img_ext(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot) return 0;
    if (strcmp(dot, ".bmp") == 0 || strcmp(dot, ".BMP") == 0) return 1;
#ifdef HAVE_LIBJPEG
    if (strcmp(dot, ".jpg") == 0 || strcmp(dot, ".JPG") == 0 ||
        strcmp(dot, ".jpeg") == 0 || strcmp(dot, ".JPEG") == 0) {
        return 1;
    }
#endif
    return 0;
}

static int is_jpeg_path(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return 0;
    return (strcmp(dot, ".jpg") == 0 || strcmp(dot, ".JPG") == 0 ||
            strcmp(dot, ".jpeg") == 0 || strcmp(dot, ".JPEG") == 0);
}

static SDL_Texture *album_load_image_tex(SDL_Renderer *ren, const char *path, int thumb_mode, int *out_w, int *out_h) {
    if (is_jpeg_path(path)) {
#ifdef HAVE_LIBJPEG
        return load_jpeg_texture(ren, path, thumb_mode, out_w, out_h);
#else
        (void)ren; (void)thumb_mode; (void)out_w; (void)out_h;
        return NULL;
#endif
    }
    SDL_Surface *surf = SDL_LoadBMP(path);
    if (!surf) return NULL;
    if (out_w) *out_w = surf->w;
    if (out_h) *out_h = surf->h;
    SDL_Texture *tex = SDL_CreateTextureFromSurface(ren, surf);
    if (tex) SDL_SetTextureScaleMode(tex, SDL_ScaleModeLinear);
    SDL_FreeSurface(surf);
    return tex;
}

static void album_scan_dir_rec(const char *dir_path,
                               int depth,
                               uint8_t deletable,
                               AlbumItem *items,
                               int *count_io,
                               int max_items) {
    if (depth > 4 || *count_io >= max_items) return;
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && *count_io < max_items) {
        if (ent->d_name[0] == '.') continue;
        char child[768];
        snprintf(child, sizeof(child), "%s/%s", dir_path, ent->d_name);
        struct stat st;
        if (stat(child, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            album_scan_dir_rec(child, depth + 1, deletable, items, count_io, max_items);
        } else if (S_ISREG(st.st_mode) && has_img_ext(ent->d_name)) {
            AlbumItem *it = &items[(*count_io)++];
            copy_str(it->path, sizeof(it->path), child);
            copy_str(it->name, sizeof(it->name), ent->d_name);
            it->deletable = deletable;
        }
    }
    closedir(d);
}

static int cmp_album_desc(const void *a, const void *b) {
    const AlbumItem *ia = (const AlbumItem *)a;
    const AlbumItem *ib = (const AlbumItem *)b;
    /* Newest first (filenames begin with YYYYMMDD...) */
    return strcmp(ib->name, ia->name);
}

static int album_has_item_path(const AlbumItem *items, int count, const char *path) {
    for (int i = 0; i < count; ++i) {
        if (strcmp(items[i].path, path) == 0) return 1;
    }
    return 0;
}

static int album_scan(AlbumSource src, const char *game_key, AlbumItem *items, int max_items) {
    int count = 0;
    if (src == ALBUM_SRC_GAME || src == ALBUM_SRC_ALL) {
        if (g_sess_idx >= 0) {
            library_index_session_captures();
        }
        if (g_album_links) {
            for (int i = 0; i < g_album_link_count && count < max_items; ++i) {
                if (src == ALBUM_SRC_GAME && (!game_key || strcmp(g_album_links[i].game_key, game_key) != 0)) {
                    continue;
                }
                struct stat st;
                if (stat(g_album_links[i].path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
                if (album_has_item_path(items, count, g_album_links[i].path)) continue;
                const char *bn = strrchr(g_album_links[i].path, '/');
                bn = bn ? (bn + 1) : g_album_links[i].path;
                AlbumItem *it = &items[count++];
                copy_str(it->path, sizeof(it->path), g_album_links[i].path);
                copy_str(it->name, sizeof(it->name), bn);
                it->deletable = 0;
            }
        }
        if (src == ALBUM_SRC_GAME) {
            char gdir[768];
            snprintf(gdir, sizeof(gdir), "%s/%s", g_shots_dir, (game_key && game_key[0]) ? game_key : "unknown");
            album_scan_dir_rec(gdir, 0, 1, items, &count, max_items);
        } else {
            album_scan_dir_rec(g_shots_dir, 0, 1, items, &count, max_items);
        }
    } else {
        album_scan_dir_rec(g_switch_album_root, 0, 0, items, &count, max_items);
    }
    if (count > 1) {
        qsort(items, (size_t)count, sizeof(AlbumItem), cmp_album_desc);
    }
    host_log_printf("Album scan src=%s root='%s' -> %d item(s)", album_source_name(src), g_switch_album_root, count);
    return count;
}

static void thumb_cache_clear(ThumbSlot cache[ALBUM_CACHE_SLOTS]) {
    for (int i = 0; i < ALBUM_CACHE_SLOTS; ++i) {
        if (cache[i].tex) {
            SDL_DestroyTexture(cache[i].tex);
            cache[i].tex = NULL;
        }
        cache[i].path[0] = '\0';
        cache[i].w = 0;
        cache[i].h = 0;
        cache[i].last_used = 0;
    }
}

static SDL_Texture *thumb_cache_get(SDL_Renderer *ren,
                                    ThumbSlot cache[ALBUM_CACHE_SLOTS],
                                    const char *path,
                                    uint64_t tick,
                                    int *out_w,
                                    int *out_h) {
    int free_idx = -1;
    int lru_idx = 0;
    for (int i = 0; i < ALBUM_CACHE_SLOTS; ++i) {
        if (cache[i].path[0] && strcmp(cache[i].path, path) == 0) {
            cache[i].last_used = tick;
            if (out_w) *out_w = cache[i].w;
            if (out_h) *out_h = cache[i].h;
            return cache[i].tex;
        }
        if (!cache[i].path[0] && free_idx < 0) free_idx = i;
        if (cache[i].last_used < cache[lru_idx].last_used) lru_idx = i;
    }
    int slot = (free_idx >= 0) ? free_idx : lru_idx;
    if (cache[slot].tex) {
        SDL_DestroyTexture(cache[slot].tex);
        cache[slot].tex = NULL;
    }
    copy_str(cache[slot].path, sizeof(cache[slot].path), path);
    cache[slot].w = 0;
    cache[slot].h = 0;
    cache[slot].last_used = tick;
    cache[slot].tex = album_load_image_tex(ren, path, 1, &cache[slot].w, &cache[slot].h);
    if (out_w) *out_w = cache[slot].w;
    if (out_h) *out_h = cache[slot].h;
    return cache[slot].tex;
}

static SDL_Rect fit_aspect(int src_w, int src_h, SDL_Rect box) {
    if (src_w <= 0 || src_h <= 0 || box.w <= 0 || box.h <= 0) return box;
    float sx = (float)box.w / (float)src_w;
    float sy = (float)box.h / (float)src_h;
    float sc = (sx < sy) ? sx : sy;
    SDL_Rect r;
    r.w = (int)((float)src_w * sc + 0.5f);
    r.h = (int)((float)src_h * sc + 0.5f);
    r.x = box.x + (box.w - r.w) / 2;
    r.y = box.y + (box.h - r.h) / 2;
    return r;
}

/* =========================================================================
 * Networking Helpers (lazy init + libcurl)
 * ========================================================================= */

#ifdef HAVE_LIBCURL
typedef struct MemBuf {
    char *data;
    size_t len;
    size_t cap;
} MemBuf;

static size_t curl_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata) {
    size_t n = size * nmemb;
    MemBuf *mb = (MemBuf *)userdata;
    if (!mb || n == 0) return 0;
    if (mb->len + n + 1 > 2 * 1024 * 1024) {
        return 0; /* 2 MB safety cap */
    }
    if (mb->len + n + 1 > mb->cap) {
        size_t ncap = mb->cap ? mb->cap * 2 : 16384;
        while (ncap < mb->len + n + 1) ncap *= 2;
        char *nb = (char *)realloc(mb->data, ncap);
        if (!nb) return 0;
        mb->data = nb;
        mb->cap = ncap;
    }
    memcpy(mb->data + mb->len, ptr, n);
    mb->len += n;
    mb->data[mb->len] = '\0';
    return n;
}

static int library_net_ensure(char *err_out, size_t err_cap) {
    if (g_net_inited) return 1;
    Result rc = socketInitializeDefault();
    if (R_FAILED(rc)) {
        snprintf(err_out, err_cap, "NETWORK INIT FAILED (0x%x)", (unsigned)rc);
        return 0;
    }
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        socketExit();
        snprintf(err_out, err_cap, "CURL INIT FAILED");
        return 0;
    }
    g_net_inited = 1;
    return 1;
}

static int library_http_request(const char *url,
                                const char *method,
                                const char *body,
                                const char *auth_header,
                                char **out_text,
                                long *out_code,
                                char *err_out,
                                size_t err_cap) {
    if (out_text) *out_text = NULL;
    if (out_code) *out_code = 0;
    if (!library_net_ensure(err_out, err_cap)) return 0;

    CURL *curl = curl_easy_init();
    if (!curl) {
        snprintf(err_out, err_cap, "CURL HANDLE FAILED");
        return 0;
    }

    MemBuf mb;
    memset(&mb, 0, sizeof(mb));
    struct curl_slist *hdrs = NULL;
    hdrs = curl_slist_append(hdrs, "User-Agent: OpenBGI-Switch-Library/1.0");
    if (method && strcmp(method, "POST_FORM") == 0) {
        hdrs = curl_slist_append(hdrs, "Content-Type: application/x-www-form-urlencoded;charset=utf-8");
    } else if (body) {
        hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    }
    if (auth_header && auth_header[0]) {
        hdrs = curl_slist_append(hdrs, auth_header);
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &mb);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);

    if (method && (strcmp(method, "POST") == 0 || strcmp(method, "POST_FORM") == 0)) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body ? body : "");
    } else if (method && strcmp(method, "PATCH") == 0) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PATCH");
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body ? body : "");
    }

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    if (out_code) *out_code = code;
    if (res != CURLE_OK) {
        free(mb.data);
        snprintf(err_out, err_cap, "HTTP ERR: %s", curl_easy_strerror(res));
        return 0;
    }
    if (out_text) {
        *out_text = mb.data ? mb.data : strdup("");
    } else {
        free(mb.data);
    }
    return 1;
}
#endif /* HAVE_LIBCURL */

/* --- JSON parsing helpers for VNDB Kana API v2 --- */

#ifdef HAVE_LIBCURL
static void json_escape(const char *in, char *out, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 2 < cap; ++i) {
        char c = in[i];
        if (c == '"' || c == '\\') {
            out[j++] = '\\';
            out[j++] = c;
        } else if ((unsigned char)c >= 32) {
            out[j++] = c;
        }
    }
    out[j] = '\0';
}

static size_t append_utf8_cp(char *out, size_t j, size_t cap, uint32_t cp) {
    if (cp < 0x80) {
        if (j + 1 < cap) out[j++] = (char)cp;
    } else if (cp < 0x800) {
        if (j + 2 < cap) {
            out[j++] = (char)(0xC0 | (cp >> 6));
            out[j++] = (char)(0x80 | (cp & 0x3F));
        }
    } else if (cp < 0x10000) {
        if (j + 3 < cap) {
            out[j++] = (char)(0xE0 | (cp >> 12));
            out[j++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[j++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    return j;
}

static const char *json_extract_str(const char *obj, const char *obj_end, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(obj, pat);
    if (!p || p >= obj_end) return NULL;
    p += strlen(pat);
    while (p < obj_end && (*p == ' ' || *p == ':' || *p == '\t')) p++;
    if (p >= obj_end || *p != '"') return NULL;
    p++;
    size_t j = 0;
    while (p < obj_end && *p && *p != '"') {
        if (*p == '\\' && p + 1 < obj_end) {
            p++;
            if (*p == 'n') {
                if (j + 1 < cap) out[j++] = ' ';
            } else if (*p == 'u' && p + 4 < obj_end &&
                       isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2]) &&
                       isxdigit((unsigned char)p[3]) && isxdigit((unsigned char)p[4])) {
                char hx[5] = { p[1], p[2], p[3], p[4], '\0' };
                uint32_t cp = (uint32_t)strtoul(hx, NULL, 16);
                j = append_utf8_cp(out, j, cap, cp);
                p += 4;
            } else {
                if (j + 1 < cap) out[j++] = *p;
            }
            p++;
        } else {
            if (j + 1 < cap) out[j++] = *p;
            p++;
        }
    }
    out[j] = '\0';
    return p;
}

static int json_extract_int(const char *obj, const char *obj_end, const char *key, int *out_val) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(obj, pat);
    if (!p || p >= obj_end) return 0;
    p += strlen(pat);
    while (p < obj_end && (*p == ' ' || *p == ':' || *p == '\t')) p++;
    if (p >= obj_end || (*p != '-' && !isdigit((unsigned char)*p))) return 0;
    double dv = strtod(p, NULL);
    if (out_val) *out_val = (int)(dv + 0.5);
    return 1;
}

static int json_extract_double(const char *obj, const char *obj_end, const char *key, double *out_val) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(obj, pat);
    if (!p || p >= obj_end) return 0;
    p += strlen(pat);
    while (p < obj_end && (*p == ' ' || *p == ':' || *p == '\t')) p++;
    if (p >= obj_end || (*p != '-' && !isdigit((unsigned char)*p))) return 0;
    double dv = strtod(p, NULL);
    if (out_val) *out_val = dv;
    return 1;
}
#endif /* HAVE_LIBCURL */

static int library_vndb_search(const char *query,
                               LibraryVndbResult *out,
                               int max_out,
                               char *err_out,
                               size_t err_cap) {
#ifndef HAVE_LIBCURL
    (void)query; (void)out; (void)max_out;
    snprintf(err_out, err_cap, "BUILT WITHOUT LIBCURL");
    return -1;
#else
    if (!query || !query[0]) {
        snprintf(err_out, err_cap, "EMPTY SEARCH QUERY");
        return -1;
    }
    char esc[256];
    json_escape(query, esc, sizeof(esc));
    char body[512];
    if (query[0] == 'v' && isdigit((unsigned char)query[1])) {
        snprintf(body, sizeof(body),
                 "{\"filters\":[\"id\",\"=\",\"%s\"],\"fields\":\"id,title,alttitle,length_minutes,rating\",\"results\":%d}",
                 esc, max_out);
    } else {
        snprintf(body, sizeof(body),
                 "{\"filters\":[\"search\",\"=\",\"%s\"],\"fields\":\"id,title,alttitle,length_minutes,rating\",\"results\":%d}",
                 esc, max_out);
    }

    char *resp = NULL;
    long code = 0;
    if (!library_http_request("https://api.vndb.org/kana/vn", "POST", body, NULL,
                              &resp, &code, err_out, err_cap)) {
        return -1;
    }
    if (code < 200 || code >= 300 || !resp) {
        free(resp);
        snprintf(err_out, err_cap, "VNDB HTTP %ld", code);
        return -1;
    }

    int count = 0;
    const char *p = strstr(resp, "\"results\"");
    if (p) p = strchr(p, '[');
    while (p && count < max_out) {
        const char *o1 = strchr(p, '{');
        if (!o1) break;
        int depth = 0;
        const char *o2 = o1;
        bool in_str = false;
        while (*o2) {
            if (*o2 == '"' && (o2 == o1 || o2[-1] != '\\')) in_str = !in_str;
            if (!in_str) {
                if (*o2 == '{') depth++;
                else if (*o2 == '}') {
                    depth--;
                    if (depth == 0) break;
                }
            }
            o2++;
        }
        if (depth != 0) break;

        LibraryVndbResult r;
        memset(&r, 0, sizeof(r));
        if (json_extract_str(o1, o2, "id", r.id, sizeof(r.id)) &&
            json_extract_str(o1, o2, "title", r.title, sizeof(r.title))) {
            (void)json_extract_str(o1, o2, "alttitle", r.alttitle, sizeof(r.alttitle));
            int lmin = 0;
            double rat_d = 0.0;
            if (json_extract_int(o1, o2, "length_minutes", &lmin)) r.length_min = lmin;
            if (json_extract_double(o1, o2, "rating", &rat_d)) {
                /* VNDB rating is 10.00..100.00 (e.g. 86.72 => 8.67/10 => 867) */
                r.rating_x100 = (int)(rat_d * 10.0 + 0.5);
            }
            out[count++] = r;
        }
        p = o2 + 1;
    }

    free(resp);
    if (count == 0) {
        snprintf(err_out, err_cap, "NO VNDB MATCHES FOR '%s'", query);
    }
    return count;
#endif
}

static int library_vndb_sync_status(const LibraryEntry *e, char *msg_out, size_t msg_cap) {
#ifndef HAVE_LIBCURL
    (void)e;
    snprintf(msg_out, msg_cap, "BUILT WITHOUT LIBCURL");
    return 0;
#else
    if (!e || !e->vndb_id[0]) {
        snprintf(msg_out, msg_cap, "LINK A VNDB ENTRY FIRST");
        return 0;
    }
    FILE *fp = fopen(g_token_path, "rb");
    if (!fp) {
        snprintf(msg_out, msg_cap, "PUT TOKEN IN data/library/vndb_token.txt");
        return 0;
    }
    char tok[128] = "";
    if (fgets(tok, sizeof(tok), fp) == NULL) tok[0] = '\0';
    fclose(fp);
    size_t tl = strlen(tok);
    while (tl > 0 && (tok[tl - 1] == '\n' || tok[tl - 1] == '\r' || tok[tl - 1] == ' ')) {
        tok[--tl] = '\0';
    }
    if (tl < 8) {
        snprintf(msg_out, msg_cap, "VNDB TOKEN TOO SHORT");
        return 0;
    }

    int label_id = e->user_status;
    if (label_id < 1 || label_id > 4) label_id = 1; /* default Playing */

    char url[128];
    char auth[160];
    char body[64];
    snprintf(url, sizeof(url), "https://api.vndb.org/kana/ulist/%s", e->vndb_id);
    snprintf(auth, sizeof(auth), "Authorization: Token %s", tok);
    snprintf(body, sizeof(body), "{\"labels_set\":[%d]}", label_id);

    long code = 0;
    char *resp = NULL;
    int ok = library_http_request(url, "PATCH", body, auth, &resp, &code, msg_out, msg_cap);
    free(resp);
    if (!ok) return 0;
    if (code >= 200 && code < 300) {
        snprintf(msg_out, msg_cap, "SYNCED %s -> %s TO VNDB!", e->vndb_id, status_name(label_id));
        return 1;
    }
    snprintf(msg_out, msg_cap, "VNDB SYNC HTTP %ld (CHECK TOKEN PERMS)", code);
    return 0;
#endif
}

/* --- Switch software keyboard helper --- */

static int library_swkbd_prompt(const char *header, const char *initial, char *out, size_t cap) {
    SwkbdConfig kbd;
    if (R_FAILED(swkbdCreate(&kbd, 0))) return 0;
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetHeaderText(&kbd, header);
    if (initial && initial[0]) swkbdConfigSetInitialText(&kbd, initial);
    swkbdConfigSetStringLenMax(&kbd, (u32)(cap > 128 ? 128 : cap - 1));
    Result rc = swkbdShow(&kbd, out, cap);
    swkbdClose(&kbd);
    return R_SUCCEEDED(rc) && out[0] != '\0';
}

/* --- Walkthrough storage, checkboxes, and NookGaming online fetch --- */

static void wt_paths_for_game(const char *game_key,
                              char *user_txt, size_t ucap,
                              char *cache_txt, size_t ccap,
                              char *chk_path, size_t kcap) {
    char safe[128];
    sanitize_key(game_key, safe, sizeof(safe));
    snprintf(user_txt, ucap, "%s/%s.txt", g_wt_user_dir, game_key);
    snprintf(cache_txt, ccap, "%s/wt_%s.txt", g_lib_dir, safe);
    snprintf(chk_path, kcap, "%s/wt_%s.chk", g_lib_dir, safe);
}

static void wt_save_checks(const char *chk_path, const WtLine *lines, int count) {
    FILE *fp = fopen(chk_path, "wb");
    if (!fp) return;
    for (int i = 0; i < count; ++i) {
        if (lines[i].checked) fprintf(fp, "%d\n", i);
    }
    fclose(fp);
}

static void wt_load_checks(const char *chk_path, WtLine *lines, int count) {
    FILE *fp = fopen(chk_path, "rb");
    if (!fp) return;
    char buf[32];
    while (fgets(buf, sizeof(buf), fp) != NULL) {
        int idx = atoi(buf);
        if (idx >= 0 && idx < count) {
            lines[idx].checked = 1;
        }
    }
    fclose(fp);
}

static int wt_load_file(const char *path, WtLine *lines, int max_lines) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;
    int count = 0;
    char raw[512];
    while (fgets(raw, sizeof(raw), fp) != NULL && count < max_lines) {
        size_t len = strlen(raw);
        while (len > 0 && (raw[len - 1] == '\n' || raw[len - 1] == '\r' || raw[len - 1] == ' ')) {
            raw[--len] = '\0';
        }
        const char *p = raw;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0') continue;

        WtLine *ln = &lines[count++];
        memset(ln, 0, sizeof(*ln));
        if (p[0] == '#' || (p[0] == '=' && p[1] == '=')) {
            while (*p == '#' || *p == '=' || *p == ' ') p++;
            ln->is_header = 1;
            ln->is_checkable = 0;
        } else {
            if (p[0] == '-' && p[1] == ' ') p += 2;
            else if (p[0] == '*' && p[1] == ' ') p += 2;
            ln->is_header = 0;
            ln->is_checkable = 1;
        }
        copy_str(ln->text, sizeof(ln->text), p);
    }
    fclose(fp);
    return count;
}

#ifdef HAVE_LIBCURL
static void url_encode_query(const char *in, char *out, size_t cap) {
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 4 < cap; ++i) {
        unsigned char c = (unsigned char)in[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.') {
            out[j++] = (char)c;
        } else if (c == ' ') {
            out[j++] = '+';
        } else {
            out[j++] = '%';
            out[j++] = hex[(c >> 4) & 0xF];
            out[j++] = hex[c & 0xF];
        }
    }
    out[j] = '\0';
}

static void decode_html_entities(char *s) {
    char *r = s, *w = s;
    while (*r) {
        if (*r == '&') {
            if (strncmp(r, "&amp;", 5) == 0) { *w++ = '&'; r += 5; continue; }
            if (strncmp(r, "&lt;", 4) == 0) { *w++ = '<'; r += 4; continue; }
            if (strncmp(r, "&gt;", 4) == 0) { *w++ = '>'; r += 4; continue; }
            if (strncmp(r, "&quot;", 6) == 0) { *w++ = '"'; r += 6; continue; }
            if (strncmp(r, "&#8217;", 7) == 0 || strncmp(r, "&#039;", 6) == 0 || strncmp(r, "&apos;", 6) == 0) {
                *w++ = '\'';
                r = strchr(r, ';') + 1;
                continue;
            }
            if (strncmp(r, "&#8220;", 7) == 0 || strncmp(r, "&#8221;", 7) == 0) {
                *w++ = '"'; r += 7; continue;
            }
            if (strncmp(r, "&#8211;", 7) == 0 || strncmp(r, "&#8212;", 7) == 0) {
                *w++ = '-'; r += 7; continue;
            }
            if (strncmp(r, "&nbsp;", 6) == 0) { *w++ = ' '; r += 6; continue; }
        }
        *w++ = *r++;
    }
    *w = '\0';
}

static void normalize_utf8_ascii(char *s) {
    unsigned char *r = (unsigned char *)s;
    unsigned char *w = (unsigned char *)s;
    while (*r) {
        if (r[0] == 0xE2 && r[1] == 0x80) {
            if (r[2] == 0x98 || r[2] == 0x99) { *w++ = '\''; r += 3; continue; }
            if (r[2] == 0x9C || r[2] == 0x9D) { *w++ = '"';  r += 3; continue; }
            if (r[2] == 0x93 || r[2] == 0x94) { *w++ = '-';  r += 3; continue; }
            if (r[2] == 0xA6) { *w++ = '.'; *w++ = '.'; *w++ = '.'; r += 3; continue; }
            if (r[2] == 0xA2) { *w++ = '-'; r += 3; continue; }
        }
        if (r[0] == 0xC2 && r[1] == 0xA0) { *w++ = ' '; r += 2; continue; }
        if (*r >= 32 && *r < 127) {
            *w++ = *r++;
        } else if (*r == '\n') {
            *w++ = *r++;
        } else {
            r++;
        }
    }
    *w = '\0';
}

static int ci_starts_with(const char *s, const char *prefix) {
    while (*prefix) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return 0;
        s++;
        prefix++;
    }
    return 1;
}

static const char *ci_strstr(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return hay;
    for (const char *p = hay; *p; ++p) {
        if (tolower((unsigned char)*p) == tolower((unsigned char)*needle)) {
            if (ci_starts_with(p, needle)) return p;
        }
    }
    return NULL;
}

/* General HTML walkthrough parser (supports NookGaming, Steam Guides, Fuwanovel, generic pages) */
static int parse_guide_html_to_file(const char *html, const char *out_path) {
    if (!html || !out_path) return 0;
    const char *start = strstr(html, "guide subSections");
    if (!start) start = strstr(html, "entry-content");
    if (!start) start = strstr(html, "post-content");
    if (!start) start = strstr(html, "ipsComment_content");
    if (!start) start = strstr(html, "<article");
    if (!start) start = strstr(html, "<main");
    if (!start) start = strstr(html, "<body");
    if (!start) start = html;

    const char *end = strstr(start, "sharedaddy");
    if (!end) end = strstr(start, "guideComments");
    if (!end) end = strstr(start, "</article>");
    if (!end) end = strstr(start, "</main>");
    if (!end) end = start + strlen(start);

    FILE *fp = fopen(out_path, "wb");
    if (!fp) return 0;

    int written = 0;
    const char *p = start;
    while (p < end && written < WT_MAX_LINES) {
        if (*p == '<') {
            /* Skip <script>, <style>, <nav>, <header>, <footer>, <svg> blocks completely */
            if (ci_starts_with(p, "<script")) {
                const char *cl = ci_strstr(p, "</script>");
                p = cl ? cl + 9 : end;
                continue;
            }
            if (ci_starts_with(p, "<style")) {
                const char *cl = ci_strstr(p, "</style>");
                p = cl ? cl + 8 : end;
                continue;
            }
            if (ci_starts_with(p, "<nav")) {
                const char *cl = ci_strstr(p, "</nav>");
                p = cl ? cl + 6 : end;
                continue;
            }
            if (ci_starts_with(p, "<svg")) {
                const char *cl = ci_strstr(p, "</svg>");
                p = cl ? cl + 6 : end;
                continue;
            }

            int is_hdr = 0, is_item = 0;
            const char *gt = strchr(p, '>');
            if (!gt || gt >= end) break;

            if ((p[1] == 'h' || p[1] == 'H') && (p[2] >= '1' && p[2] <= '4')) {
                is_hdr = 1;
            } else if ((p[1] == 'l' || p[1] == 'L') && (p[2] == 'i' || p[2] == 'I') &&
                       (p[3] == '>' || p[3] == ' ')) {
                is_item = 1;
            } else if ((p[1] == 'p' || p[1] == 'P') && (p[2] == '>' || p[2] == ' ')) {
                is_item = 1;
            } else if (ci_starts_with(p, "<div")) {
                /* Steam Guides use <div class="subSectionTitle"> and <div class="subSectionDesc"> */
                size_t tlen = (size_t)(gt - p);
                if (tlen < 256) {
                    char tag[256];
                    memcpy(tag, p, tlen);
                    tag[tlen] = '\0';
                    if (strstr(tag, "subSectionTitle")) is_hdr = 1;
                    else if (strstr(tag, "subSectionDesc")) is_item = 1;
                }
            }

            p = gt + 1;
            if (!is_hdr && !is_item) continue;

            char buf[2048];
            size_t j = 0;
            bool in_tag = false;
            while (p < end && j + 2 < sizeof(buf)) {
                if (*p == '<') {
                    if (p[1] == '/' &&
                        ((is_hdr && (p[2] == 'h' || p[2] == 'H' || ci_starts_with(p, "</div>"))) ||
                         (is_item && (p[2] == 'l' || p[2] == 'L' || p[2] == 'p' || p[2] == 'P' || ci_starts_with(p, "</div>"))))) {
                        const char *cl = strchr(p, '>');
                        p = cl ? cl + 1 : end;
                        break;
                    }
                    if (ci_starts_with(p, "<br")) {
                        buf[j++] = '\n';
                    }
                    in_tag = true;
                } else if (*p == '>') {
                    in_tag = false;
                } else if (!in_tag) {
                    unsigned char c = (unsigned char)*p;
                    if (c == '\r' || c == '\t') c = ' ';
                    buf[j++] = (char)c;
                }
                p++;
            }
            buf[j] = '\0';
            decode_html_entities(buf);
            normalize_utf8_ascii(buf);

            char *line = buf;
            while (line && *line && written < WT_MAX_LINES) {
                char *nl = strchr(line, '\n');
                if (nl) *nl = '\0';
                while (*line == ' ') line++;
                size_t ll = strlen(line);
                while (ll > 0 && line[ll - 1] == ' ') line[--ll] = '\0';
                if (ll >= 2 && ll < 220) {
                    if (is_hdr) {
                        fprintf(fp, "## %s\n", line);
                    } else {
                        fprintf(fp, "- %s\n", line);
                    }
                    written++;
                }
                line = nl ? nl + 1 : NULL;
            }
        } else {
            p++;
        }
    }
    fclose(fp);
    return written;
}

/* Unescape JSON string value starting right after the opening quote */
static char *json_dup_unescaped_str(const char *p) {
    if (!p) return NULL;
    size_t cap = 4096, len = 0;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    while (*p && *p != '"') {
        if (len + 8 >= cap) {
            cap *= 2;
            char *nb = (char *)realloc(out, cap);
            if (!nb) { free(out); return NULL; }
            out = nb;
        }
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') out[len++] = '\n';
            else if (*p == 'r') out[len++] = '\r';
            else if (*p == 't') out[len++] = ' ';
            else if (*p == 'u' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2]) &&
                     isxdigit((unsigned char)p[3]) && isxdigit((unsigned char)p[4])) {
                char hx[5] = { p[1], p[2], p[3], p[4], '\0' };
                long cp = strtol(hx, NULL, 16);
                if (cp >= 32 && cp < 127) out[len++] = (char)cp;
                else if (cp == 0x2018 || cp == 0x2019) out[len++] = '\'';
                else if (cp == 0x201C || cp == 0x201D) out[len++] = '"';
                else if (cp == 0x2013 || cp == 0x2014) out[len++] = '-';
                p += 4;
            } else {
                out[len++] = *p;
            }
            p++;
        } else {
            out[len++] = *p++;
        }
    }
    out[len] = '\0';
    return out;
}

static void draw_busy_banner(SDL_Renderer *ren, const char *line1, const char *line2) {
    if (!ren) return;
    SDL_Rect box = { 190, 290, 900, 140 };
    host_ui_fill_rect(ren, box, 15, 23, 42, 248);
    host_ui_outline_rect(ren, box, 3, 96, 165, 250, 255);
    if (line1 && line1[0]) {
        host_ui_draw_text(ren, box.x + 28, box.y + 34, 3, 248, 250, 252, line1, 36);
    }
    if (line2 && line2[0]) {
        host_ui_draw_text(ren, box.x + 28, box.y + 84, 2, 125, 211, 252, line2, 58);
    }
    SDL_RenderPresent(ren);
}

static void url_encode_utf8(const char *in, char *out, size_t cap) {
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 4 < cap; ++i) {
        unsigned char c = (unsigned char)in[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out[j++] = (char)c;
        } else {
            out[j++] = '%';
            out[j++] = hex[(c >> 4) & 0xF];
            out[j++] = hex[c & 0xF];
        }
    }
    out[j] = '\0';
}

static int has_non_ascii(const char *s) {
    if (!s) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (*p >= 0x80) return 1;
    }
    return 0;
}

static int is_valid_utf8_sample(const char *s, size_t max_check) {
    const unsigned char *p = (const unsigned char *)s;
    size_t i = 0;
    int saw_non_ascii = 0;
    while (p[i] && i < max_check) {
        unsigned char c = p[i];
        if (c < 0x80) {
            i++;
        } else if ((c & 0xE0) == 0xC0) {
            if ((p[i + 1] & 0xC0) != 0x80) return 0;
            saw_non_ascii = 1;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            if ((p[i + 1] & 0xC0) != 0x80 || (p[i + 2] & 0xC0) != 0x80) return 0;
            saw_non_ascii = 1;
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            if ((p[i + 1] & 0xC0) != 0x80 || (p[i + 2] & 0xC0) != 0x80 || (p[i + 3] & 0xC0) != 0x80) return 0;
            saw_non_ascii = 1;
            i += 4;
        } else {
            return 0;
        }
    }
    return saw_non_ascii ? 1 : 2;
}

/*
 * Mirrors Shiori's decode(bytes, encoding_rs::EUC_JP):
 * inspects the first 2048 bytes for charset= and defaults to EUC-JP (not Shift-JIS)
 * when the page is non-UTF-8 without an explicit Shift-JIS declaration.
 */
static char *decode_html_to_utf8(const char *raw) {
    if (!raw) return NULL;
    size_t raw_len = strlen(raw);
    char head_buf[2049];
    size_t hlen = raw_len < 2048 ? raw_len : 2048;
    memcpy(head_buf, raw, hlen);
    head_buf[hlen] = '\0';

    int mode = 0; /* 0 = auto, 1 = utf8, 2 = sjis, 3 = eucjp */
    const char *cs = ci_strstr(head_buf, "charset=");
    if (cs) {
        cs += 8;
        while (*cs == ' ' || *cs == '"' || *cs == '\'') cs++;
        if (ci_starts_with(cs, "utf-8") || ci_starts_with(cs, "utf8")) mode = 1;
        else if (ci_starts_with(cs, "shift_jis") || ci_starts_with(cs, "shift-jis") ||
                 ci_starts_with(cs, "sjis") || ci_starts_with(cs, "x-sjis") ||
                 ci_starts_with(cs, "cp932") || ci_starts_with(cs, "windows-31j")) mode = 2;
        else if (ci_starts_with(cs, "euc-jp") || ci_starts_with(cs, "euc_jp") ||
                 ci_starts_with(cs, "eucjp")) mode = 3;
    }
    if (mode == 0) {
        int u = is_valid_utf8_sample(raw, raw_len < 16384 ? raw_len : 16384);
        if (u == 1 || u == 2) mode = 1;
        else mode = 3; /* Shiori default: EUC-JP */
    }

    if (mode == 1) return strdup(raw);
    size_t out_cap = raw_len * 3 + 64;
    char *utf8 = (char *)malloc(out_cap);
    if (!utf8) return NULL;
    if (mode == 2) {
        host_cp932_to_utf8(raw, raw_len, utf8, out_cap);
    } else {
        host_eucjp_to_utf8(raw, raw_len, utf8, out_cap);
    }
    return utf8;
}

static void resolve_url_https(const char *base_url, const char *rel, char *out, size_t cap) {
    if (!rel || !out || cap == 0) return;
    while (*rel == ' ' || *rel == '\t' || *rel == '\r' || *rel == '\n') rel++;
    if (strncmp(rel, "https://", 8) == 0) {
        copy_str(out, cap, rel);
    } else if (strncmp(rel, "http://", 7) == 0) {
        snprintf(out, cap, "https://%s", rel + 7);
    } else if (strncmp(rel, "//", 2) == 0) {
        snprintf(out, cap, "https:%s", rel);
    } else if (rel[0] == '/') {
        const char *scheme = strstr(base_url, "://");
        const char *slash = scheme ? strchr(scheme + 3, '/') : NULL;
        size_t host_len = slash ? (size_t)(slash - base_url) : strlen(base_url);
        char host[256];
        if (host_len >= sizeof(host)) host_len = sizeof(host) - 1;
        memcpy(host, base_url, host_len);
        host[host_len] = '\0';
        snprintf(out, cap, "%s%s", host, rel);
    } else {
        const char *last_slash = strrchr(base_url, '/');
        size_t dir_len = last_slash ? (size_t)(last_slash - base_url + 1) : strlen(base_url);
        char dir[384];
        if (dir_len >= sizeof(dir)) dir_len = sizeof(dir) - 1;
        memcpy(dir, base_url, dir_len);
        dir[dir_len] = '\0';
        snprintf(out, cap, "%s%s", dir, rel);
    }
    if (strncmp(out, "http://", 7) == 0) {
        char tmp[512];
        snprintf(tmp, sizeof(tmp), "https://%s", out + 7);
        copy_str(out, cap, tmp);
    }
}

/* Follows up to 3 HTML <meta http-equiv="refresh" content="...;url=..."> redirects like Shiori */
static int library_http_fetch_follow_meta(const char *url,
                                          char **out_text,
                                          long *out_code,
                                          char *final_url,
                                          size_t final_cap,
                                          char *err_out,
                                          size_t err_cap) {
    char cur_url[512];
    copy_str(cur_url, sizeof(cur_url), url);
    for (int hop = 0; hop < 4; ++hop) {
        char *body = NULL;
        long code = 0;
        if (!library_http_request(cur_url, "GET", NULL, NULL, &body, &code, err_out, err_cap)) {
            return 0;
        }
        if (code >= 200 && code < 300 && body) {
            char head[4097];
            size_t blen = strlen(body);
            size_t hlen = blen < 4096 ? blen : 4096;
            memcpy(head, body, hlen);
            head[hlen] = '\0';
            const char *m = head;
            char next_rel[384] = "";
            while ((m = ci_strstr(m, "<meta")) != NULL) {
                const char *gt = strchr(m, '>');
                if (!gt) break;
                char tag[512];
                size_t tlen = (size_t)(gt - m);
                if (tlen >= sizeof(tag)) tlen = sizeof(tag) - 1;
                memcpy(tag, m, tlen);
                tag[tlen] = '\0';
                if (ci_strstr(tag, "refresh")) {
                    const char *up = ci_strstr(tag, "url=");
                    if (up) {
                        up += 4;
                        while (*up == ' ' || *up == '"' || *up == '\'') up++;
                        size_t j = 0;
                        while (*up && *up != '"' && *up != '\'' && *up != ';' && *up != ' ' &&
                               j + 1 < sizeof(next_rel)) {
                            next_rel[j++] = *up++;
                        }
                        next_rel[j] = '\0';
                        break;
                    }
                }
                m = gt + 1;
            }
            if (next_rel[0] && hop < 3) {
                char resolved[512];
                resolve_url_https(cur_url, next_rel, resolved, sizeof(resolved));
                if (strcmp(resolved, cur_url) != 0) {
                    free(body);
                    copy_str(cur_url, sizeof(cur_url), resolved);
                    continue;
                }
            }
        }
        if (final_url && final_cap > 0) copy_str(final_url, final_cap, cur_url);
        if (out_code) *out_code = code;
        if (out_text) *out_text = body;
        else free(body);
        return 1;
    }
    snprintf(err_out, err_cap, "TOO MANY META REDIRECTS");
    return 0;
}

static void trim_utf8_marks(char *s) {
    if (!s) return;
    char *p = s;
    while (*p) {
        unsigned char c = (unsigned char)*p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ':' || c == '|') {
            p++;
        } else if (c == 0xE3 && (unsigned char)p[1] == 0x80 && (unsigned char)p[2] == 0x80) {
            p += 3; /* U+3000 */
        } else if (c == 0xEF && (unsigned char)p[1] == 0xBC && (unsigned char)p[2] == 0x9A) {
            p += 3; /* ： */
        } else if (c == 0xE2 && (unsigned char)p[1] == 0x94 &&
                   ((unsigned char)p[2] == 0x82 || (unsigned char)p[2] == 0x81)) {
            p += 3; /* │ or ━ */
        } else if (c == 0xE2 && (unsigned char)p[1] == 0x87 && (unsigned char)p[2] == 0x92) {
            p += 3; /* ⇒ */
        } else {
            break;
        }
    }
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t len = strlen(s);
    while (len > 0) {
        unsigned char c = (unsigned char)s[len - 1];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ':' || c == '|') {
            s[--len] = '\0';
        } else if (len >= 3 && (unsigned char)s[len - 3] == 0xE3 &&
                   (unsigned char)s[len - 2] == 0x80 && (unsigned char)s[len - 1] == 0x80) {
            len -= 3; s[len] = '\0';
        } else if (len >= 3 && (unsigned char)s[len - 3] == 0xEF &&
                   (unsigned char)s[len - 2] == 0xBC && (unsigned char)s[len - 1] == 0x9A) {
            len -= 3; s[len] = '\0';
        } else if (len >= 3 && (unsigned char)s[len - 3] == 0xE2 &&
                   (unsigned char)s[len - 2] == 0x94 &&
                   ((unsigned char)s[len - 1] == 0x82 || (unsigned char)s[len - 1] == 0x81)) {
            len -= 3; s[len] = '\0';
        } else if (len >= 3 && (unsigned char)s[len - 3] == 0xE2 &&
                   (unsigned char)s[len - 2] == 0x87 && (unsigned char)s[len - 1] == 0x92) {
            len -= 3; s[len] = '\0';
        } else {
            break;
        }
    }
}

/* --- Shiori title folding, subtitle stripping & scoring --- */

static uint32_t utf8_next_cp(const char **pp) {
    const unsigned char *p = (const unsigned char *)(*pp);
    if (!*p) return 0;
    if (*p < 0x80) {
        *pp += 1;
        return *p;
    } else if ((*p & 0xE0) == 0xC0 && p[1]) {
        uint32_t cp = ((uint32_t)(p[0] & 0x1F) << 6) | (uint32_t)(p[1] & 0x3F);
        *pp += 2;
        return cp;
    } else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
        uint32_t cp = ((uint32_t)(p[0] & 0x0F) << 12) |
                      ((uint32_t)(p[1] & 0x3F) << 6) |
                      (uint32_t)(p[2] & 0x3F);
        *pp += 3;
        return cp;
    } else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
        uint32_t cp = ((uint32_t)(p[0] & 0x07) << 18) |
                      ((uint32_t)(p[1] & 0x3F) << 12) |
                      ((uint32_t)(p[2] & 0x3F) << 6) |
                      (uint32_t)(p[3] & 0x3F);
        *pp += 4;
        return cp;
    }
    *pp += 1;
    return '?';
}

static size_t utf8_char_count(const char *s) {
    size_t n = 0;
    const char *p = s;
    while (*p) {
        (void)utf8_next_cp(&p);
        n++;
    }
    return n;
}

static void shiori_fold(const char *text, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!text) return;
    size_t j = 0;
    int depth = 0;
    const char *p = text;
    while (*p && j + 4 < cap) {
        uint32_t cp = utf8_next_cp(&p);
        if (cp >= 0xFF01 && cp <= 0xFF5E) cp -= 0xFEE0;
        if (cp == '(' || cp == 0xFF08 || cp == 0x3010 || cp == 0xFF3B || cp == '[') {
            depth++;
            continue;
        }
        if (cp == ')' || cp == 0xFF09 || cp == 0x3011 || cp == 0xFF3D || cp == ']') {
            if (depth > 0) depth--;
            continue;
        }
        if (depth > 0) continue;
        if (cp < 0x80) {
            if (isalnum((int)cp)) {
                out[j++] = (char)tolower((int)cp);
            }
        } else if ((cp >= 0x3040 && cp <= 0x30FF) ||
                   (cp >= 0x3400 && cp <= 0x9FFF) ||
                   cp == 0x3005 || cp == 0x30FC) {
            j = append_utf8_cp(out, j, cap, cp);
        }
    }
    out[j] = '\0';

    static const char *const noise[] = {
        "pc\xE7\x89\x88",                                         /* pc版 */
        "steam\xE7\x89\x88\xE5\xAF\xBE\xE5\xBF\x9C",             /* steam版対応 */
        "steam\xE7\x89\x88",                                      /* steam版 */
        "forwindowspc",
        "windows\xE7\x89\x88",                                    /* windows版 */
        "dl\xE7\x89\x88",                                         /* dl版 */
        "\xE3\x83\x91\xE3\x83\x83\xE3\x82\xB1\xE3\x83\xBC\xE3\x82\xB8\xE7\x89\x88", /* パッケージ版 */
        "\xE9\x80\x9A\xE5\xB8\xB8\xE7\x89\x88",                   /* 通常版 */
        "\xE5\xAE\x8C\xE5\x85\xA8\xE7\x89\x88"                    /* 完全版 */
    };
    size_t ol = strlen(out);
    for (size_t i = 0; i < sizeof(noise) / sizeof(noise[0]); ++i) {
        size_t nl = strlen(noise[i]);
        if (ol > nl && strcmp(out + ol - nl, noise[i]) == 0) {
            out[ol - nl] = '\0';
            ol -= nl;
        }
    }
}

static void shiori_head(const char *text, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!text) return;
    const char *cut = text + strlen(text);
    static const char *const seps[] = {
        "\xE3\x80\x9C", /* 〜 */
        "\xEF\xBD\x9E", /* ～ */
        "\xE2\x80\x95", /* ― */
        "~",
        " -"
    };
    for (size_t i = 0; i < sizeof(seps) / sizeof(seps[0]); ++i) {
        const char *f = strstr(text, seps[i]);
        if (f && f < cut) cut = f;
    }
    char sub[256];
    size_t slen = (size_t)(cut - text);
    if (slen >= sizeof(sub)) slen = sizeof(sub) - 1;
    memcpy(sub, text, slen);
    sub[slen] = '\0';
    shiori_fold(sub, out, cap);
}

static int shiori_score(const char *mine_raw, const char *cand_raw) {
    if (!mine_raw || !mine_raw[0] || !cand_raw || !cand_raw[0]) return 0;
    char mine[256], full[256], mine_s[256], full_s[256];
    shiori_fold(mine_raw, mine, sizeof(mine));
    shiori_fold(cand_raw, full, sizeof(full));
    if (!mine[0] || !full[0]) return 0;
    if (strcmp(mine, full) == 0) return 100;

    shiori_head(mine_raw, mine_s, sizeof(mine_s));
    shiori_head(cand_raw, full_s, sizeof(full_s));
    if (mine_s[0] && strcmp(mine_s, full_s) == 0 && utf8_char_count(mine_s) >= 2) return 90;

    size_t ml = strlen(mine), fl = strlen(full);
    if (fl >= ml && strncmp(full, mine, ml) == 0 && utf8_char_count(mine) >= 4) return 70;
    if (ml >= fl && strncmp(mine, full, fl) == 0 && utf8_char_count(full) >= 4) return 60;
    return 0;
}

/* --- Structured walkthrough steps & Shiori POST /translate_a/t translator --- */

typedef enum WtStepKind {
    WT_STEP_ROUTE   = 0,
    WT_STEP_HEADING = 1,
    WT_STEP_CHOICE  = 2,
    WT_STEP_SAVE    = 3,
    WT_STEP_ENDING  = 4,
    WT_STEP_NOTE    = 5
} WtStepKind;

typedef struct WtRawStep {
    uint8_t kind;
    char text[256];
} WtRawStep;

static int wt_add_step(WtRawStep *steps, int *count, int max_steps, uint8_t kind, const char *text) {
    if (!steps || !count || *count >= max_steps || !text || !text[0]) return 0;
    steps[*count].kind = kind;
    copy_str(steps[*count].text, sizeof(steps[*count].text), text);
    (*count)++;
    return 1;
}

static int parse_translate_t_array(const char *json, char **out_items, int expected) {
    if (!json || !out_items || expected <= 0) return 0;
    const char *p = json;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '[') return 0;
    p++;
    int idx = 0;
    while (*p && idx < expected) {
        while (*p == ' ' || *p == ',' || *p == '\r' || *p == '\n' || *p == '\t') p++;
        if (*p == ']' || !*p) break;
        int wrapped_arr = 0;
        if (*p == '[') {
            wrapped_arr = 1;
            p++;
            while (*p == ' ' || *p == '\t') p++;
        }
        if (*p == '"') {
            p++;
            char *s = json_dup_unescaped_str(p);
            out_items[idx++] = s;
            while (*p) {
                if (*p == '\\' && p[1]) { p += 2; continue; }
                if (*p == '"') { p++; break; }
                p++;
            }
        } else {
            break;
        }
        if (wrapped_arr) {
            int depth = 1;
            bool in_str = false;
            while (*p && depth > 0) {
                if (*p == '"' && p[-1] != '\\') in_str = !in_str;
                else if (!in_str) {
                    if (*p == '[') depth++;
                    else if (*p == ']') depth--;
                }
                p++;
            }
        }
    }
    return idx;
}

static void translate_steps_ja_to_en(SDL_Renderer *ren, WtRawStep *steps, int step_count) {
    if (!steps || step_count <= 0) return;

    int *uniq_idx = (int *)malloc((size_t)step_count * sizeof(int));
    char **en_map = (char **)calloc((size_t)step_count, sizeof(char *));
    if (!uniq_idx || !en_map) {
        free(uniq_idx);
        free(en_map);
        return;
    }

    int uniq_count = 0;
    for (int i = 0; i < step_count; ++i) {
        if (!has_non_ascii(steps[i].text)) continue;
        int dup = 0;
        for (int u = 0; u < uniq_count; ++u) {
            if (strcmp(steps[uniq_idx[u]].text, steps[i].text) == 0) {
                dup = 1;
                break;
            }
        }
        if (!dup) uniq_idx[uniq_count++] = i;
    }

    if (uniq_count > 0) {
        const int batch_max_lines = 55;
        const size_t batch_max_chars = 2600;
        int est_batches = (uniq_count + batch_max_lines - 1) / batch_max_lines;
        if (est_batches < 1) est_batches = 1;
        int bnum = 0;

        char *post_body = (char *)malloc(16384);
        char *enc = (char *)malloc(1024);
        char **res_arr = (char **)calloc((size_t)batch_max_lines, sizeof(char *));

        if (post_body && enc && res_arr) {
            int u = 0;
            while (u < uniq_count) {
                int b_start = u;
                size_t blen = 0;
                post_body[0] = '\0';
                while (u < uniq_count && (u - b_start) < batch_max_lines) {
                    url_encode_utf8(steps[uniq_idx[u]].text, enc, 1024);
                    size_t elen = strlen(enc);
                    if (blen > 0 && blen + elen + 4 > batch_max_chars) break;
                    if (blen > 0) post_body[blen++] = '&';
                    post_body[blen++] = 'q';
                    post_body[blen++] = '=';
                    memcpy(post_body + blen, enc, elen);
                    blen += elen;
                    post_body[blen] = '\0';
                    u++;
                }
                int b_cnt = u - b_start;
                bnum++;

                char prog[96];
                snprintf(prog, sizeof(prog), "TRANSLATING SEIYA-SAIGA (%d/%d)...",
                         bnum, est_batches < bnum ? bnum : est_batches);
                draw_busy_banner(ren, "IMPORTING WALKTHROUGH", prog);

                char *resp = NULL;
                long code = 0;
                char err[128] = "";
                if (library_http_request("https://translate.googleapis.com/translate_a/t?client=gtx&sl=ja&tl=en",
                                         "POST_FORM", post_body, NULL, &resp, &code, err, sizeof(err)) &&
                    code >= 200 && code < 300 && resp) {
                    memset(res_arr, 0, (size_t)b_cnt * sizeof(char *));
                    int got = parse_translate_t_array(resp, res_arr, b_cnt);
                    for (int k = 0; k < got; ++k) {
                        if (res_arr[k] && res_arr[k][0]) {
                            en_map[b_start + k] = res_arr[k];
                        } else {
                            free(res_arr[k]);
                        }
                    }
                }
                free(resp);
            }
        }
        free(res_arr);
        free(enc);
        free(post_body);

        for (int i = 0; i < step_count; ++i) {
            if (!has_non_ascii(steps[i].text)) continue;
            for (int u = 0; u < uniq_count; ++u) {
                if (en_map[u] && strcmp(steps[uniq_idx[u]].text, steps[i].text) == 0) {
                    copy_str(steps[i].text, sizeof(steps[i].text), en_map[u]);
                    break;
                }
            }
        }
        for (int u = 0; u < uniq_count; ++u) free(en_map[u]);
    }

    free(en_map);
    free(uniq_idx);
}

static int write_steps_to_cache(const WtRawStep *steps, int step_count, const char *cache_path) {
    if (!steps || step_count <= 0 || !cache_path) return 0;
    FILE *fp = fopen(cache_path, "wb");
    if (!fp) return 0;
    int written = 0;
    for (int i = 0; i < step_count && written < WT_MAX_LINES; ++i) {
        char line[256];
        copy_str(line, sizeof(line), steps[i].text);
        normalize_utf8_ascii(line);
        trim_utf8_marks(line);
        if (!line[0]) continue;
        switch (steps[i].kind) {
            case WT_STEP_ROUTE:
            case WT_STEP_HEADING:
                fprintf(fp, "## %s\n", line);
                break;
            case WT_STEP_SAVE:
                fprintf(fp, "- [SAVE] %s\n", line);
                break;
            case WT_STEP_ENDING:
                fprintf(fp, "- [END] %s\n", line);
                break;
            case WT_STEP_NOTE:
                fprintf(fp, "- (%s)\n", line);
                break;
            case WT_STEP_CHOICE:
            default:
                fprintf(fp, "- %s\n", line);
                break;
        }
        written++;
    }
    fclose(fp);
    return written;
}

/* --- Shiori's exact Seiya-Saiga <table> / #ccffff / checkbox / color parser --- */

static int color_is_red(const char *color) {
    if (!color || !color[0]) return 0;
    if (ci_starts_with(color, "red")) return 1;
    const char *h = (*color == '#') ? color + 1 : color;
    if (strlen(h) == 6 && isxdigit((unsigned char)h[0]) && isxdigit((unsigned char)h[1]) &&
        isxdigit((unsigned char)h[2]) && isxdigit((unsigned char)h[3]) &&
        isxdigit((unsigned char)h[4]) && isxdigit((unsigned char)h[5])) {
        char r[3] = { h[0], h[1], 0 }, g[3] = { h[2], h[3], 0 }, b[3] = { h[4], h[5], 0 };
        long rv = strtol(r, NULL, 16), gv = strtol(g, NULL, 16), bv = strtol(b, NULL, 16);
        return rv >= 0xC0 && gv <= 0x40 && bv <= 0x40;
    }
    return 0;
}

static int color_is_blue(const char *color) {
    if (!color || !color[0]) return 0;
    char lc[32];
    size_t i = 0;
    for (; color[i] && i + 1 < sizeof(lc); ++i) lc[i] = (char)tolower((unsigned char)color[i]);
    lc[i] = '\0';
    return strcmp(lc, "#0000ff") == 0 || strcmp(lc, "#0000cc") == 0 ||
           strcmp(lc, "#0033ff") == 0 || strcmp(lc, "blue") == 0;
}

static void extract_tag_attr(const char *tag, const char *attr, char *out, size_t cap) {
    out[0] = '\0';
    char pat[40];
    snprintf(pat, sizeof(pat), "%s=", attr);
    const char *p = ci_strstr(tag, pat);
    if (!p) return;
    p += strlen(pat);
    char q = (*p == '"' || *p == '\'') ? *p++ : '\0';
    size_t j = 0;
    while (*p && ((q && *p != q) || (!q && *p != ' ' && *p != '>' && *p != ';')) && j + 1 < cap) {
        out[j++] = *p++;
    }
    out[j] = '\0';
}

typedef struct SeiyaCell {
    int is_header;
    char header_text[160];
    WtRawStep *steps;
    int step_count;
    int step_cap;
    int has_choice_or_end;
} SeiyaCell;

static void seiya_cell_add_step(SeiyaCell *cell, uint8_t kind, const char *text) {
    if (!cell || !text || !text[0]) return;
    if (cell->step_count >= cell->step_cap) {
        int ncap = cell->step_cap ? cell->step_cap * 2 : 32;
        if (ncap > 512) ncap = 512;
        if (cell->step_count >= ncap) return;
        WtRawStep *ns = (WtRawStep *)realloc(cell->steps, (size_t)ncap * sizeof(WtRawStep));
        if (!ns) return;
        cell->steps = ns;
        cell->step_cap = ncap;
    }
    cell->steps[cell->step_count].kind = kind;
    copy_str(cell->steps[cell->step_count].text, sizeof(cell->steps[cell->step_count].text), text);
    cell->step_count++;
    if (kind == WT_STEP_CHOICE || kind == WT_STEP_ENDING) cell->has_choice_or_end = 1;
}

static void seiya_cell_free(SeiyaCell *c) {
    if (!c) return;
    free(c->steps);
    memset(c, 0, sizeof(*c));
}

static void seiya_parse_cell_html(const char *html, size_t html_len, SeiyaCell *cell) {
    char color_stack[16][24];
    int cdepth = 0;
    int has_checkbox = 0;
    int in_label = 0;
    int label_has_choice = 0;

    char line_buf[512];
    size_t llen = 0;
    char line_color[24] = "";

    const char *p = html;
    const char *end = html + html_len;

    while (p <= end) {
        int flush = (p == end);
        int next_is_label_end = 0;
        if (p < end && *p == '<') {
            const char *gt = strchr(p, '>');
            if (!gt || gt >= end) { p = end; flush = 1; }
            else {
                char tag[256];
                size_t tlen = (size_t)(gt - p);
                if (tlen >= sizeof(tag)) tlen = sizeof(tag) - 1;
                memcpy(tag, p, tlen);
                tag[tlen] = '\0';

                if (ci_starts_with(tag, "<br") || ci_starts_with(tag, "</p") ||
                    ci_starts_with(tag, "</div") || ci_starts_with(tag, "</li") ||
                    ci_starts_with(tag, "<hr")) {
                    flush = 1;
                } else if (ci_starts_with(tag, "<input") && ci_strstr(tag, "checkbox")) {
                    has_checkbox = 1;
                } else if (ci_starts_with(tag, "<label")) {
                    in_label = 1;
                    label_has_choice = 0;
                } else if (ci_starts_with(tag, "</label")) {
                    flush = 1;
                    next_is_label_end = 1;
                } else if (ci_starts_with(tag, "<font")) {
                    char col[24];
                    extract_tag_attr(tag, "color", col, sizeof(col));
                    if (cdepth < 16) copy_str(color_stack[cdepth++], 24, col);
                } else if (ci_starts_with(tag, "</font")) {
                    if (cdepth > 0) cdepth--;
                } else if (ci_starts_with(tag, "<span")) {
                    char col[24] = "";
                    const char *cp = ci_strstr(tag, "color:");
                    if (cp) {
                        cp += 6;
                        while (*cp == ' ') cp++;
                        size_t k = 0;
                        while (*cp && *cp != ';' && *cp != '"' && *cp != '\'' && *cp != ' ' && k + 1 < sizeof(col)) {
                            col[k++] = *cp++;
                        }
                        col[k] = '\0';
                    }
                    if (cdepth < 16) copy_str(color_stack[cdepth++], 24, col);
                } else if (ci_starts_with(tag, "</span")) {
                    if (cdepth > 0) cdepth--;
                }
                p = gt + 1;
            }
        } else if (p < end) {
            char c = *p++;
            if (c == '\r' || c == '\n' || c == '\t') c = ' ';
            if (llen == 0 && cdepth > 0 && color_stack[cdepth - 1][0]) {
                copy_str(line_color, sizeof(line_color), color_stack[cdepth - 1]);
            }
            if (llen + 2 < sizeof(line_buf)) line_buf[llen++] = c;
            continue;
        }

        if (flush) {
            if (llen > 0) {
                line_buf[llen] = '\0';
                decode_html_entities(line_buf);
                trim_utf8_marks(line_buf);
                if (line_buf[0]) {
                    if (cell->is_header) {
                        if (cell->header_text[0]) {
                            size_t hl = strlen(cell->header_text);
                            if (hl + 2 < sizeof(cell->header_text)) {
                                cell->header_text[hl++] = ' ';
                                copy_str(cell->header_text + hl, sizeof(cell->header_text) - hl, line_buf);
                            }
                        } else {
                            copy_str(cell->header_text, sizeof(cell->header_text), line_buf);
                        }
                    } else if (has_checkbox) {
                        seiya_cell_add_step(cell, WT_STEP_CHOICE, line_buf);
                        has_checkbox = 0;
                        if (in_label) label_has_choice = 1;
                    } else if (in_label && label_has_choice && cell->step_count > 0 &&
                               cell->steps[cell->step_count - 1].kind == WT_STEP_CHOICE) {
                        char *prev = cell->steps[cell->step_count - 1].text;
                        size_t pl = strlen(prev);
                        if (pl + strlen(line_buf) + 4 < 256) {
                            snprintf(prev + pl, 256 - pl, " (%s)", line_buf);
                        }
                    } else if (color_is_blue(line_color)) {
                        seiya_cell_add_step(cell, WT_STEP_ENDING, line_buf);
                    } else if (color_is_red(line_color) || strncmp(line_buf, "\xE2\x97\x86", 3) == 0) { /* ◆ */
                        seiya_cell_add_step(cell, WT_STEP_SAVE, line_buf);
                    } else if (line_color[0] && strncmp(line_buf, "\xE2\x98\x85", 3) == 0) { /* ★ */
                        seiya_cell_add_step(cell, WT_STEP_CHOICE, line_buf);
                    } else if (!line_color[0] && strncmp(line_buf, "\xE2\x96\xA0", 3) == 0) { /* ■ */
                        seiya_cell_add_step(cell, WT_STEP_HEADING, line_buf);
                    } else {
                        seiya_cell_add_step(cell, WT_STEP_NOTE, line_buf);
                    }
                }
                llen = 0;
                line_color[0] = '\0';
            }
            if (next_is_label_end) {
                in_label = 0;
                label_has_choice = 0;
            }
            if (p == end) break;
        }
    }
}

#define SEIYA_MAX_DEPTH 8
#define SEIYA_MAX_COLS  8

static int parse_seiya_shiori(const char *utf8_html, WtRawStep *out_steps, int max_steps) {
    if (!utf8_html || !out_steps || max_steps <= 0) return 0;

    typedef struct RowBuf {
        int has_hdr;
        int col_count;
        SeiyaCell cols[SEIYA_MAX_COLS];
    } RowBuf;

    RowBuf *pending_hdr = (RowBuf *)calloc(SEIYA_MAX_DEPTH, sizeof(RowBuf));
    RowBuf *cur_row = (RowBuf *)calloc(SEIYA_MAX_DEPTH, sizeof(RowBuf));
    if (!pending_hdr || !cur_row) {
        free(pending_hdr);
        free(cur_row);
        return 0;
    }

    int step_count = 0;
    int tdepth = 0;
    int in_cell_depth = 0;
    int cur_cell_is_hdr = 0;
    const char *cell_start = NULL;

    const char *p = utf8_html;
    while (*p && step_count < max_steps) {
        if (*p != '<') { p++; continue; }
        if (ci_starts_with(p, "<script")) {
            const char *cl = ci_strstr(p, "</script>");
            p = cl ? cl + 9 : p + strlen(p);
            continue;
        }
        if (ci_starts_with(p, "<style")) {
            const char *cl = ci_strstr(p, "</style>");
            p = cl ? cl + 8 : p + strlen(p);
            continue;
        }
        const char *gt = strchr(p, '>');
        if (!gt) break;

        if (ci_starts_with(p, "<table")) {
            if (tdepth < SEIYA_MAX_DEPTH - 1) tdepth++;
        } else if (ci_starts_with(p, "</table")) {
            if (tdepth > 0) {
                for (int c = 0; c < SEIYA_MAX_COLS; ++c) {
                    seiya_cell_free(&pending_hdr[tdepth].cols[c]);
                    seiya_cell_free(&cur_row[tdepth].cols[c]);
                }
                pending_hdr[tdepth].has_hdr = 0;
                pending_hdr[tdepth].col_count = 0;
                cur_row[tdepth].has_hdr = 0;
                cur_row[tdepth].col_count = 0;
                tdepth--;
            }
        } else if (ci_starts_with(p, "<tr")) {
            if (tdepth > 0 && tdepth < SEIYA_MAX_DEPTH) {
                for (int c = 0; c < SEIYA_MAX_COLS; ++c) seiya_cell_free(&cur_row[tdepth].cols[c]);
                cur_row[tdepth].has_hdr = 0;
                cur_row[tdepth].col_count = 0;
            }
        } else if ((ci_starts_with(p, "<td") || ci_starts_with(p, "<th")) &&
                   (p[3] == '>' || p[3] == ' ' || p[3] == '\t' || p[3] == '\r' || p[3] == '\n')) {
            if (tdepth > 0 && tdepth < SEIYA_MAX_DEPTH && !cell_start) {
                char tag[256];
                size_t tlen = (size_t)(gt - p);
                if (tlen >= sizeof(tag)) tlen = sizeof(tag) - 1;
                memcpy(tag, p, tlen);
                tag[tlen] = '\0';
                in_cell_depth = tdepth;
                cur_cell_is_hdr = (ci_strstr(tag, "ccffff") != NULL);
                cell_start = gt + 1;
            }
        } else if ((ci_starts_with(p, "</td") || ci_starts_with(p, "</th")) && cell_start && tdepth == in_cell_depth) {
            RowBuf *rb = &cur_row[tdepth];
            if (rb->col_count < SEIYA_MAX_COLS) {
                SeiyaCell *cell = &rb->cols[rb->col_count++];
                memset(cell, 0, sizeof(*cell));
                cell->is_header = cur_cell_is_hdr;
                if (cur_cell_is_hdr) rb->has_hdr = 1;
                seiya_parse_cell_html(cell_start, (size_t)(p - cell_start), cell);
            }
            cell_start = NULL;
        } else if (ci_starts_with(p, "</tr") && tdepth > 0 && tdepth < SEIYA_MAX_DEPTH) {
            if (cell_start && tdepth == in_cell_depth) {
                RowBuf *rb = &cur_row[tdepth];
                if (rb->col_count < SEIYA_MAX_COLS) {
                    SeiyaCell *cell = &rb->cols[rb->col_count++];
                    memset(cell, 0, sizeof(*cell));
                    cell->is_header = cur_cell_is_hdr;
                    if (cur_cell_is_hdr) rb->has_hdr = 1;
                    seiya_parse_cell_html(cell_start, (size_t)(p - cell_start), cell);
                }
                cell_start = NULL;
            }
            RowBuf *rb = &cur_row[tdepth];
            RowBuf *ph = &pending_hdr[tdepth];
            if (rb->has_hdr) {
                for (int c = 0; c < SEIYA_MAX_COLS; ++c) seiya_cell_free(&ph->cols[c]);
                *ph = *rb;
                memset(rb, 0, sizeof(*rb));
            } else if (ph->has_hdr && rb->col_count > 0) {
                int ncols = rb->col_count < ph->col_count ? rb->col_count : ph->col_count;
                for (int c = 0; c < ncols; ++c) {
                    if (rb->cols[c].has_choice_or_end) {
                        const char *rname = ph->cols[c].header_text[0] ? ph->cols[c].header_text : "Route";
                        wt_add_step(out_steps, &step_count, max_steps, WT_STEP_ROUTE, rname);
                        for (int s = 0; s < rb->cols[c].step_count && step_count < max_steps; ++s) {
                            wt_add_step(out_steps, &step_count, max_steps,
                                        rb->cols[c].steps[s].kind, rb->cols[c].steps[s].text);
                        }
                    }
                }
                for (int c = 0; c < SEIYA_MAX_COLS; ++c) {
                    seiya_cell_free(&ph->cols[c]);
                    seiya_cell_free(&rb->cols[c]);
                }
                ph->has_hdr = 0; ph->col_count = 0;
                rb->has_hdr = 0; rb->col_count = 0;
            }
        }
        p = gt + 1;
    }

    for (int d = 0; d < SEIYA_MAX_DEPTH; ++d) {
        for (int c = 0; c < SEIYA_MAX_COLS; ++c) {
            seiya_cell_free(&pending_hdr[d].cols[c]);
            seiya_cell_free(&cur_row[d].cols[c]);
        }
    }
    free(pending_hdr);
    free(cur_row);

    if (step_count == 0) {
        const char *b = ci_strstr(utf8_html, "<body");
        if (b) {
            const char *gt = strchr(b, '>');
            if (gt) b = gt + 1;
        } else {
            b = utf8_html;
        }
        SeiyaCell whole;
        memset(&whole, 0, sizeof(whole));
        seiya_parse_cell_html(b, strlen(b), &whole);
        if (whole.has_choice_or_end) {
            for (int s = 0; s < whole.step_count && step_count < max_steps; ++s) {
                wt_add_step(out_steps, &step_count, max_steps, whole.steps[s].kind, whole.steps[s].text);
            }
        }
        seiya_cell_free(&whole);
    }
    return step_count;
}

/* --- Shiori's exact NookGaming HTML parser --- */

static int nook_is_prompt(const char *t) {
    size_t len = strlen(t);
    return len > 0 && t[len - 1] == ':' && utf8_char_count(t) <= 12;
}

static int nook_ends_route(const char *t) {
    char tmp[128];
    copy_str(tmp, sizeof(tmp), t);
    size_t len = strlen(tmp);
    while (len > 0 && (tmp[len - 1] == ':' || tmp[len - 1] == ' ')) tmp[--len] = '\0';
    for (size_t i = 0; i < len; ++i) tmp[i] = (char)tolower((unsigned char)tmp[i]);
    if (len >= 6 && strcmp(tmp + len - 6, "ending") == 0) return 1;
    if (len >= 4 && strcmp(tmp + len - 4, " end") == 0) return 1;
    if (len >= 5 && strcmp(tmp + len - 5, "route") == 0) return 1;
    return 0;
}

static int parse_nook_shiori(const char *article_html, WtRawStep *out_steps, int max_steps) {
    if (!article_html || !out_steps || max_steps <= 0) return 0;
    const char *cut = strstr(article_html, "data-nook-review-card");
    const char *end = cut ? cut : (article_html + strlen(article_html));

    WtRawStep *route_buf = (WtRawStep *)malloc(256 * sizeof(WtRawStep));
    if (!route_buf) return 0;
    int r_count = 0;
    int r_has_choice = 0;
    char r_name[192] = "Walkthrough";
    int out_count = 0;

    const char *p = article_html;
    while (p < end && out_count < max_steps) {
        if (*p != '<') { p++; continue; }
        if (ci_starts_with(p, "<script") || ci_starts_with(p, "<style") || ci_starts_with(p, "<svg")) {
            const char *cl = ci_strstr(p, "</");
            const char *gt = cl ? strchr(cl, '>') : NULL;
            p = (gt && gt < end) ? gt + 1 : end;
            continue;
        }
        const char *gt = strchr(p, '>');
        if (!gt || gt >= end) break;

        int tag_type = 0;
        if ((p[1] == 'h' || p[1] == 'H') && p[2] >= '2' && p[2] <= '5' && (p[3] == '>' || p[3] == ' ')) {
            tag_type = 1;
        } else if ((p[1] == 'l' || p[1] == 'L') && (p[2] == 'i' || p[2] == 'I') && (p[3] == '>' || p[3] == ' ')) {
            tag_type = 2;
        } else if ((p[1] == 'p' || p[1] == 'P') && (p[2] == '>' || p[2] == ' ')) {
            tag_type = 3;
        }
        p = gt + 1;
        if (!tag_type) continue;

        char text[1024];
        size_t tlen = 0;
        bool in_tag = false;
        int saw_strong = 0;
        int saw_plain_outside_strong = 0;
        int strong_depth = 0;
        while (p < end && tlen + 2 < sizeof(text)) {
            if (*p == '<') {
                if (p[1] == '/' &&
                    ((tag_type == 1 && (p[2] == 'h' || p[2] == 'H')) ||
                     (tag_type == 2 && (p[2] == 'l' || p[2] == 'L')) ||
                     (tag_type == 3 && (p[2] == 'p' || p[2] == 'P')))) {
                    const char *cl = strchr(p, '>');
                    p = (cl && cl < end) ? cl + 1 : end;
                    break;
                }
                if (ci_starts_with(p, "<br")) text[tlen++] = '\n';
                else if (ci_starts_with(p, "<strong") || ci_starts_with(p, "<b>") || ci_starts_with(p, "<b ")) {
                    strong_depth++; saw_strong = 1;
                } else if (ci_starts_with(p, "</strong") || ci_starts_with(p, "</b")) {
                    if (strong_depth > 0) strong_depth--;
                }
                in_tag = true;
            } else if (*p == '>') {
                in_tag = false;
            } else if (!in_tag) {
                char c = *p;
                if (c == '\r' || c == '\t') c = ' ';
                if (c > ' ' && strong_depth == 0) saw_plain_outside_strong = 1;
                text[tlen++] = c;
            }
            p++;
        }
        text[tlen] = '\0';
        decode_html_entities(text);

        char *lp = text;
        while (lp && *lp) {
            char *nl = strchr(lp, '\n');
            if (nl) *nl = '\0';
            trim_utf8_marks(lp);
            if (lp[0]) {
                int bold_only = (tag_type == 3 && saw_strong && !saw_plain_outside_strong);
                if (tag_type == 1 || (bold_only && nook_ends_route(lp) && utf8_char_count(lp) <= 60)) {
                    if (r_has_choice && r_count > 0) {
                        wt_add_step(out_steps, &out_count, max_steps, WT_STEP_ROUTE, r_name);
                        for (int s = 0; s < r_count && out_count < max_steps; ++s) {
                            wt_add_step(out_steps, &out_count, max_steps, route_buf[s].kind, route_buf[s].text);
                        }
                    }
                    copy_str(r_name, sizeof(r_name), lp);
                    r_count = 0;
                    r_has_choice = 0;
                } else if (tag_type == 2) {
                    size_t ll = strlen(lp);
                    uint8_t k = WT_STEP_CHOICE;
                    if (lp[0] == '[' && lp[ll - 1] == ']') {
                        k = ci_strstr(lp, "save") ? WT_STEP_SAVE : WT_STEP_HEADING;
                    }
                    if (k == WT_STEP_CHOICE) r_has_choice = 1;
                    wt_add_step(route_buf, &r_count, 256, k, lp);
                } else if (bold_only) {
                    if (utf8_char_count(lp) <= 60 && !nook_is_prompt(lp)) {
                        wt_add_step(route_buf, &r_count, 256, WT_STEP_HEADING, lp);
                    } else if (!nook_is_prompt(lp)) {
                        wt_add_step(route_buf, &r_count, 256, WT_STEP_NOTE, lp);
                    }
                } else {
                    size_t ll = strlen(lp);
                    if (lp[0] == '[' && lp[ll - 1] == ']') {
                        uint8_t k = ci_strstr(lp, "save") ? WT_STEP_SAVE : WT_STEP_HEADING;
                        wt_add_step(route_buf, &r_count, 256, k, lp);
                    } else if (!nook_is_prompt(lp)) {
                        wt_add_step(route_buf, &r_count, 256, WT_STEP_NOTE, lp);
                    }
                }
            }
            lp = nl ? nl + 1 : NULL;
        }
    }

    if (r_has_choice && r_count > 0) {
        wt_add_step(out_steps, &out_count, max_steps, WT_STEP_ROUTE, r_name);
        for (int s = 0; s < r_count && out_count < max_steps; ++s) {
            wt_add_step(out_steps, &out_count, max_steps, route_buf[s].kind, route_buf[s].text);
        }
    }
    free(route_buf);
    return out_count;
}

/* --- Cached NookGaming & Seiya-Saiga index management (7-day TTL) --- */

static int index_file_is_fresh(const char *path, long max_age_sec) {
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < 128) return 0;
    time_t now = time(NULL);
    return (now - st.st_mtime) < max_age_sec;
}

static int ensure_seiya_index(SDL_Renderer *ren, char *idx_path, size_t cap, char *msg_out, size_t msg_cap) {
    snprintf(idx_path, cap, "%s/seiya_index_v2.tsv", g_lib_dir);
    if (index_file_is_fresh(idx_path, 7 * 86400L)) return 1;

    draw_busy_banner(ren, "SEIYA-SAIGA INDEX", "DOWNLOADING MASTER INDEX (CACHED 7 DAYS)...");
    char *raw = NULL;
    long code = 0;
    char final_url[512] = "";
    if (!library_http_fetch_follow_meta("https://seiya-saiga.com/game/kouryaku.html",
                                        &raw, &code, final_url, sizeof(final_url), msg_out, msg_cap)) {
        return 0;
    }
    if (code < 200 || code >= 300 || !raw) {
        free(raw);
        snprintf(msg_out, msg_cap, "SEIYA INDEX HTTP %ld", code);
        return 0;
    }
    char *utf8 = decode_html_to_utf8(raw);
    free(raw);
    if (!utf8) return 0;

    FILE *fp = fopen(idx_path, "wb");
    if (!fp) { free(utf8); return 0; }
    int count = 0;
    const char *p = utf8;
    while ((p = ci_strstr(p, "<a ")) != NULL) {
        const char *href = ci_strstr(p, "href=");
        const char *gt = strchr(p, '>');
        if (!href || !gt || href > gt) { p += 3; continue; }
        href += 5;
        char q = (*href == '"' || *href == '\'') ? *href++ : '\0';
        const char *he = href;
        while (*he && ((q && *he != q) || (!q && *he != '>' && *he != ' '))) he++;
        size_t hlen = (size_t)(he - href);
        const char *close_a = ci_strstr(gt + 1, "</a>");
        if (!close_a) break;

        if (hlen > 6 && hlen < 256) {
            char hbuf[256];
            memcpy(hbuf, href, hlen);
            hbuf[hlen] = '\0';
            if (strchr(hbuf, '/') && ci_strstr(hbuf, ".html") && !ci_strstr(hbuf, "kouryaku") &&
                strncmp(hbuf, "http", 4) != 0 && hbuf[0] != '.' && hbuf[0] != '#') {
                char tbuf[256];
                size_t tlen = 0;
                bool in_tag = false;
                for (const char *c = gt + 1; c < close_a && tlen + 1 < sizeof(tbuf); ++c) {
                    if (*c == '<') in_tag = true;
                    else if (*c == '>') in_tag = false;
                    else if (!in_tag && *c != '\r' && *c != '\n' && *c != '\t') tbuf[tlen++] = *c;
                }
                tbuf[tlen] = '\0';
                decode_html_entities(tbuf);
                trim_utf8_marks(tbuf);
                if (tbuf[0]) {
                    char full_url[384];
                    resolve_url_https("https://seiya-saiga.com/game/kouryaku.html", hbuf, full_url, sizeof(full_url));
                    fprintf(fp, "%s\t%s\n", tbuf, full_url);
                    count++;
                }
            }
        }
        p = close_a + 4;
    }
    fclose(fp);
    free(utf8);
    if (count == 0) {
        (void)remove(idx_path);
        snprintf(msg_out, msg_cap, "SEIYA INDEX PARSED 0 ENTRIES");
        return 0;
    }
    return 1;
}

static int ensure_nook_index(SDL_Renderer *ren, char *idx_path, size_t cap, char *msg_out, size_t msg_cap) {
    snprintf(idx_path, cap, "%s/nook_index_v2.tsv", g_lib_dir);
    if (index_file_is_fresh(idx_path, 7 * 86400L)) return 1;

    FILE *fp = fopen(idx_path, "wb");
    if (!fp) return 0;
    int total = 0;

    for (int page = 1; page <= 20; ++page) {
        char prog[96];
        snprintf(prog, sizeof(prog), "INDEXING NOOKGAMING PAGE %d (CACHED 7 DAYS)...", page);
        draw_busy_banner(ren, "NOOKGAMING INDEX", prog);

        char api_url[256];
        snprintf(api_url, sizeof(api_url),
                 "https://www.nookgaming.com/wp-json/wp/v2/posts?search=walkthrough&_fields=link,title&per_page=100&page=%d",
                 page);
        char *json = NULL;
        long code = 0;
        char err[128] = "";
        if (!library_http_request(api_url, "GET", NULL, NULL, &json, &code, err, sizeof(err)) ||
            code == 400 || code < 200 || code >= 300 || !json || json[0] != '[') {
            free(json);
            if (page == 1 && total == 0) {
                fclose(fp);
                (void)remove(idx_path);
                copy_str(msg_out, msg_cap, err[0] ? err : "NOOKGAMING INDEX FAILED");
                return 0;
            }
            break;
        }

        int page_posts = 0;
        const char *p = json + 1;
        while (*p) {
            const char *o1 = strchr(p, '{');
            if (!o1) break;
            int depth = 0;
            const char *o2 = o1;
            bool in_str = false;
            while (*o2) {
                if (*o2 == '"' && (o2 == o1 || o2[-1] != '\\')) in_str = !in_str;
                if (!in_str) {
                    if (*o2 == '{') depth++;
                    else if (*o2 == '}') { depth--; if (depth == 0) break; }
                }
                o2++;
            }
            if (depth != 0) break;
            page_posts++;

            char link[384] = "", raw_title[256] = "";
            (void)json_extract_str(o1, o2, "link", link, sizeof(link));
            const char *tp = strstr(o1, "\"title\"");
            if (tp && tp < o2) (void)json_extract_str(tp, o2, "rendered", raw_title, sizeof(raw_title));

            if (link[0] && raw_title[0] && ci_strstr(link, "walkthrough")) {
                decode_html_entities(raw_title);
                const char *wt = ci_strstr(raw_title, "walkthrough");
                char t1[256];
                if (wt) {
                    size_t n1 = (size_t)(wt - raw_title);
                    if (n1 >= sizeof(t1)) n1 = sizeof(t1) - 1;
                    memcpy(t1, raw_title, n1);
                    t1[n1] = '\0';
                } else {
                    copy_str(t1, sizeof(t1), raw_title);
                }
                size_t l1 = strlen(t1);
                while (l1 > 0 && (t1[l1 - 1] == ' ' || t1[l1 - 1] == '-' || t1[l1 - 1] == '|' || t1[l1 - 1] == ':')) {
                    t1[--l1] = '\0';
                }
                normalize_utf8_ascii(t1);
                trim_utf8_marks(t1);
                if (t1[0]) {
                    fprintf(fp, "%s\t%s\n", t1, link);
                    total++;
                }
                if (wt) {
                    const char *bar = strchr(wt, '|');
                    if (bar) {
                        char t2[256];
                        copy_str(t2, sizeof(t2), bar + 1);
                        normalize_utf8_ascii(t2);
                        trim_utf8_marks(t2);
                        if (t2[0]) {
                            fprintf(fp, "%s\t%s\n", t2, link);
                            total++;
                        }
                    }
                }
            }
            p = o2 + 1;
        }
        free(json);
        if (page_posts < 100) break;
    }

    fclose(fp);
    if (total == 0) {
        (void)remove(idx_path);
        return 0;
    }
    return 1;
}

static int find_best_in_index(const char *idx_path,
                              const char *const *names,
                              int name_count,
                              char *url_out,
                              size_t url_cap) {
    FILE *fp = fopen(idx_path, "rb");
    if (!fp) return 0;
    int best_score = 0;
    size_t best_tlen = 9999;
    char best_url[384] = "";

    char line[768];
    while (fgets(line, sizeof(line), fp) != NULL) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = '\0';
        const char *title = line;
        const char *url = tab + 1;
        if (!title[0] || !url[0]) continue;

        int sc = 0;
        for (int i = 0; i < name_count; ++i) {
            int s = shiori_score(names[i], title);
            if (s > sc) sc = s;
        }
        if (sc >= 60) {
            size_t tl = strlen(title);
            if (sc > best_score || (sc == best_score && tl < best_tlen)) {
                best_score = sc;
                best_tlen = tl;
                copy_str(best_url, sizeof(best_url), url);
            }
        }
    }
    fclose(fp);
    if (!best_url[0]) return 0;
    copy_str(url_out, url_cap, best_url);
    return 1;
}

static int search_indexes_for_picker(SDL_Renderer *ren,
                                     const char *query,
                                     WtPickItem *out,
                                     int max_out,
                                     char *msg_out,
                                     size_t msg_cap) {
    char qf[256];
    shiori_fold(query, qf, sizeof(qf));
    if (!qf[0]) {
        snprintf(msg_out, msg_cap, "EMPTY SEARCH QUERY");
        return 0;
    }

    char nook_idx[704], seiya_idx[704];
    int has_nook = ensure_nook_index(ren, nook_idx, sizeof(nook_idx), msg_out, msg_cap);
    int has_seiya = ensure_seiya_index(ren, seiya_idx, sizeof(seiya_idx), msg_out, msg_cap);

    int count = 0;
    const char *paths[2] = { has_nook ? nook_idx : NULL, has_seiya ? seiya_idx : NULL };
    for (int s = 0; s < 2 && count < max_out; ++s) {
        if (!paths[s]) continue;
        FILE *fp = fopen(paths[s], "rb");
        if (!fp) continue;
        char line[768];
        while (fgets(line, sizeof(line), fp) != NULL && count < max_out) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
            char *tab = strchr(line, '\t');
            if (!tab) continue;
            *tab = '\0';
            const char *title = line;
            const char *url = tab + 1;
            char tf[256];
            shiori_fold(title, tf, sizeof(tf));
            if (tf[0] && strstr(tf, qf) != NULL) {
                int dup = 0;
                for (int k = 0; k < count; ++k) {
                    if (strcmp(out[k].url, url) == 0) { dup = 1; break; }
                }
                if (!dup) {
                    copy_str(out[count].title, sizeof(out[count].title), title);
                    copy_str(out[count].url, sizeof(out[count].url), url);
                    out[count].is_nook = (s == 0) ? 1 : 0;
                    count++;
                }
            }
        }
        fclose(fp);
    }
    if (count == 0) {
        snprintf(msg_out, msg_cap, "NO MATCHES FOR '%s'", query);
    }
    return count;
}

/* --- Fetchers for Community, NookGaming, Seiya-Saiga, and Direct URL --- */

static int library_fetch_nook_url(SDL_Renderer *ren,
                                  const char *url,
                                  const char *cache_path,
                                  char *url_out,
                                  size_t url_cap,
                                  char *msg_out,
                                  size_t msg_cap) {
    char slug[256] = "";
    const char *end = url + strlen(url);
    while (end > url && (end[-1] == '/' || end[-1] == ' ')) end--;
    const char *sl = end;
    while (sl > url && sl[-1] != '/') sl--;
    size_t slen = (size_t)(end - sl);
    if (slen > 0 && slen < sizeof(slug)) {
        memcpy(slug, sl, slen);
        slug[slen] = '\0';
    }

    draw_busy_banner(ren, "NOOKGAMING WALKTHROUGH", slug[0] ? slug : url);
    char api_url[512];
    snprintf(api_url, sizeof(api_url),
             "https://www.nookgaming.com/wp-json/wp/v2/posts?slug=%s&_fields=content", slug);

    char *json = NULL;
    long code = 0;
    if (!library_http_request(api_url, "GET", NULL, NULL, &json, &code, msg_out, msg_cap) ||
        code < 200 || code >= 300 || !json) {
        free(json);
        snprintf(msg_out, msg_cap, "NOOKGAMING FETCH HTTP %ld", code);
        return 0;
    }

    const char *cp = strstr(json, "\"content\"");
    if (cp) cp = strstr(cp, "\"rendered\"");
    if (cp) cp = strchr(cp + 10, '"');
    int lines = 0;
    if (cp) {
        char *article_html = json_dup_unescaped_str(cp + 1);
        if (article_html) {
            WtRawStep *steps = (WtRawStep *)malloc((size_t)WT_MAX_LINES * sizeof(WtRawStep));
            if (steps) {
                int sc = parse_nook_shiori(article_html, steps, WT_MAX_LINES);
                if (sc > 0) lines = write_steps_to_cache(steps, sc, cache_path);
                free(steps);
            }
            free(article_html);
        }
    }
    free(json);
    if (lines <= 0) {
        snprintf(msg_out, msg_cap, "NO CHOICES FOUND IN NOOKGAMING POST");
        return 0;
    }
    if (url_out && url_cap > 0) copy_str(url_out, url_cap, url);
    snprintf(msg_out, msg_cap, "LOADED %d LINES FROM NOOKGAMING!", lines);
    return lines;
}

static int library_fetch_seiya_url(SDL_Renderer *ren,
                                   const char *url,
                                   const char *cache_path,
                                   char *url_out,
                                   size_t url_cap,
                                   char *msg_out,
                                   size_t msg_cap) {
    draw_busy_banner(ren, "SEIYA-SAIGA WALKTHROUGH", url);
    char *raw = NULL;
    long code = 0;
    char final_url[512] = "";
    if (!library_http_fetch_follow_meta(url, &raw, &code, final_url, sizeof(final_url), msg_out, msg_cap)) {
        return 0;
    }
    if (code < 200 || code >= 300 || !raw) {
        free(raw);
        snprintf(msg_out, msg_cap, "SEIYA FETCH HTTP %ld", code);
        return 0;
    }
    char *utf8 = decode_html_to_utf8(raw);
    free(raw);
    if (!utf8) {
        snprintf(msg_out, msg_cap, "OUT OF MEMORY DECODING PAGE");
        return 0;
    }

    int lines = 0;
    WtRawStep *steps = (WtRawStep *)malloc((size_t)WT_MAX_LINES * sizeof(WtRawStep));
    if (steps) {
        int sc = parse_seiya_shiori(utf8, steps, WT_MAX_LINES);
        if (sc > 0) {
            translate_steps_ja_to_en(ren, steps, sc);
            lines = write_steps_to_cache(steps, sc, cache_path);
        }
        free(steps);
    }
    free(utf8);

    if (lines <= 0) {
        snprintf(msg_out, msg_cap, "NO WALKTHROUGH STEPS FOUND ON SEIYA PAGE");
        return 0;
    }
    if (url_out && url_cap > 0) copy_str(url_out, url_cap, final_url[0] ? final_url : url);
    snprintf(msg_out, msg_cap, "TRANSLATED %d LINES FROM SEIYA-SAIGA!", lines);
    return lines;
}

static int library_fetch_community(SDL_Renderer *ren,
                                   const char *vndb_id,
                                   const char *cache_path,
                                   char *url_out,
                                   size_t url_cap,
                                   char *msg_out,
                                   size_t msg_cap) {
    if (!vndb_id || vndb_id[0] != 'v' || !isdigit((unsigned char)vndb_id[1])) return 0;
    draw_busy_banner(ren, "COMMUNITY WALKTHROUGH", vndb_id);
    char api_url[256];
    snprintf(api_url, sizeof(api_url), "https://shiori.maia.moe/api/walkthroughs/%s", vndb_id);
    char *json = NULL;
    long code = 0;
    char err[128] = "";
    if (!library_http_request(api_url, "GET", NULL, NULL, &json, &code, err, sizeof(err)) ||
        code < 200 || code >= 300 || !json) {
        free(json);
        return 0;
    }

    int lines = 0;
    const char *gp = strstr(json, "\"guides\"");
    if (gp) gp = strstr(gp, "\"routes\"");
    if (gp) gp = strchr(gp, '[');
    if (gp) {
        WtRawStep *steps = (WtRawStep *)malloc((size_t)WT_MAX_LINES * sizeof(WtRawStep));
        if (steps) {
            int sc = 0;
            int has_choice = 0;
            const char *p = gp + 1;
            while (*p && *p != ']' && sc < WT_MAX_LINES) {
                const char *r1 = strchr(p, '{');
                if (!r1) break;
                int depth = 0;
                const char *r2 = r1;
                bool in_str = false;
                while (*r2) {
                    if (*r2 == '"' && (r2 == r1 || r2[-1] != '\\')) in_str = !in_str;
                    if (!in_str) {
                        if (*r2 == '{') depth++;
                        else if (*r2 == '}') { depth--; if (depth == 0) break; }
                    }
                    r2++;
                }
                if (depth != 0) break;

                char rname[160] = "Route";
                (void)json_extract_str(r1, r2, "name", rname, sizeof(rname));
                const char *sp = strstr(r1, "\"steps\"");
                if (sp && sp < r2) sp = strchr(sp, '[');
                if (sp && sp < r2) {
                    wt_add_step(steps, &sc, WT_MAX_LINES, WT_STEP_ROUTE, rname);
                    const char *q = sp + 1;
                    while (q < r2 && *q && *q != ']' && sc < WT_MAX_LINES) {
                        const char *s1 = strchr(q, '{');
                        if (!s1 || s1 >= r2) break;
                        const char *s2 = strchr(s1, '}');
                        if (!s2 || s2 >= r2) break;
                        char kind[24] = "note", txt[220] = "", hint[96] = "";
                        (void)json_extract_str(s1, s2, "kind", kind, sizeof(kind));
                        (void)json_extract_str(s1, s2, "text", txt, sizeof(txt));
                        (void)json_extract_str(s1, s2, "hint", hint, sizeof(hint));
                        if (txt[0]) {
                            if (hint[0] && strlen(txt) + strlen(hint) + 4 < sizeof(txt)) {
                                size_t tl = strlen(txt);
                                snprintf(txt + tl, sizeof(txt) - tl, " (%s)", hint);
                            }
                            uint8_t k = WT_STEP_NOTE;
                            if (strcmp(kind, "choice") == 0) { k = WT_STEP_CHOICE; has_choice = 1; }
                            else if (strcmp(kind, "save") == 0) k = WT_STEP_SAVE;
                            else if (strcmp(kind, "ending") == 0) k = WT_STEP_ENDING;
                            else if (strcmp(kind, "heading") == 0) k = WT_STEP_HEADING;
                            wt_add_step(steps, &sc, WT_MAX_LINES, k, txt);
                        }
                        q = s2 + 1;
                    }
                }
                p = r2 + 1;
                while (*p == ' ' || *p == ',' || *p == '\r' || *p == '\n') p++;
            }
            if (has_choice && sc > 0) {
                lines = write_steps_to_cache(steps, sc, cache_path);
            }
            free(steps);
        }
    }
    free(json);
    if (lines > 0) {
        if (url_out && url_cap > 0) copy_str(url_out, url_cap, api_url);
        snprintf(msg_out, msg_cap, "LOADED %d LINES FROM COMMUNITY!", lines);
    }
    return lines;
}

static int library_fetch_url_guide(SDL_Renderer *ren,
                                   const char *url,
                                   const char *cache_path,
                                   char *url_out,
                                   size_t url_cap,
                                   char *msg_out,
                                   size_t msg_cap) {
    if (ci_strstr(url, "nookgaming.com")) {
        return library_fetch_nook_url(ren, url, cache_path, url_out, url_cap, msg_out, msg_cap);
    }
    if (ci_strstr(url, "seiya-saiga.com")) {
        return library_fetch_seiya_url(ren, url, cache_path, url_out, url_cap, msg_out, msg_cap);
    }
    draw_busy_banner(ren, "DOWNLOADING WALKTHROUGH", url);
    char *raw = NULL;
    long code = 0;
    char final_url[512] = "";
    if (!library_http_fetch_follow_meta(url, &raw, &code, final_url, sizeof(final_url), msg_out, msg_cap)) {
        return 0;
    }
    if (code < 200 || code >= 300 || !raw) {
        free(raw);
        snprintf(msg_out, msg_cap, "GUIDE FETCH HTTP %ld", code);
        return 0;
    }
    char *utf8 = decode_html_to_utf8(raw);
    free(raw);
    if (!utf8) return 0;
    int lines = parse_guide_html_to_file(utf8, cache_path);
    free(utf8);
    if (lines <= 0) {
        snprintf(msg_out, msg_cap, "NO GUIDE TEXT FOUND ON PAGE");
        return 0;
    }
    if (url_out && url_cap > 0) copy_str(url_out, url_cap, final_url[0] ? final_url : url);
    snprintf(msg_out, msg_cap, "LOADED %d LINES!", lines);
    return lines;
}

static void ensure_vndb_titles(SDL_Renderer *ren, LibraryEntry *entry, const char *game_key) {
    if (!entry || (entry->vndb_title[0] && entry->vndb_alttitle[0])) return;
    const char *vq = entry->vndb_id[0] ? entry->vndb_id :
                     (entry->vndb_title[0] ? entry->vndb_title : game_key);
    draw_busy_banner(ren, "WALKTHROUGH LOOKUP", "CHECKING VNDB TITLES...");
    LibraryVndbResult vr[2];
    char verr[128] = "";
    int vn = library_vndb_search(vq, vr, 2, verr, sizeof(verr));
    if (vn > 0) {
        if (!entry->vndb_id[0]) copy_str(entry->vndb_id, sizeof(entry->vndb_id), vr[0].id);
        if (!entry->vndb_title[0]) copy_str(entry->vndb_title, sizeof(entry->vndb_title), vr[0].title);
        if (!entry->vndb_alttitle[0] && vr[0].alttitle[0]) {
            copy_str(entry->vndb_alttitle, sizeof(entry->vndb_alttitle), vr[0].alttitle);
        }
        if (vr[0].rating_x100 > 0 && strcmp(entry->vndb_id, vr[0].id) == 0) {
            entry->vndb_rating_x100 = vr[0].rating_x100;
        }
        if (entry->vndb_length_min == 0 && vr[0].length_min > 0) {
            entry->vndb_length_min = vr[0].length_min;
        }
    }
}

static int collect_candidate_names(const LibraryEntry *entry, const char *game_key, const char *out[4]) {
    int n = 0;
    if (entry && entry->vndb_alttitle[0]) out[n++] = entry->vndb_alttitle;
    if (entry && entry->vndb_title[0]) out[n++] = entry->vndb_title;
    if (game_key && game_key[0]) out[n++] = game_key;
    return n;
}

static int library_fetch_nookgaming(SDL_Renderer *ren,
                                    LibraryEntry *entry,
                                    const char *game_key,
                                    const char *cache_path,
                                    char *url_out,
                                    size_t url_cap,
                                    char *msg_out,
                                    size_t msg_cap) {
    ensure_vndb_titles(ren, entry, game_key);
    char idx_path[704];
    if (!ensure_nook_index(ren, idx_path, sizeof(idx_path), msg_out, msg_cap)) return 0;
    const char *names[4];
    int nc = collect_candidate_names(entry, game_key, names);
    char found_url[384] = "";
    if (!find_best_in_index(idx_path, names, nc, found_url, sizeof(found_url))) {
        snprintf(msg_out, msg_cap, "NOT ON NOOKGAMING - TRY SEIYA OR FIND/URL");
        return 0;
    }
    return library_fetch_nook_url(ren, found_url, cache_path, url_out, url_cap, msg_out, msg_cap);
}

static int library_fetch_seiya_saiga(SDL_Renderer *ren,
                                     LibraryEntry *entry,
                                     const char *game_key,
                                     const char *cache_path,
                                     char *url_out,
                                     size_t url_cap,
                                     char *msg_out,
                                     size_t msg_cap) {
    ensure_vndb_titles(ren, entry, game_key);
    char idx_path[704];
    if (!ensure_seiya_index(ren, idx_path, sizeof(idx_path), msg_out, msg_cap)) return 0;
    const char *names[4];
    int nc = collect_candidate_names(entry, game_key, names);
    char found_url[384] = "";
    if (!find_best_in_index(idx_path, names, nc, found_url, sizeof(found_url))) {
        snprintf(msg_out, msg_cap, "NOT FOUND ON SEIYA - TRY SRC: FIND / URL");
        return 0;
    }
    return library_fetch_seiya_url(ren, found_url, cache_path, url_out, url_cap, msg_out, msg_cap);
}

static int library_fetch_shiori_auto(SDL_Renderer *ren,
                                     LibraryEntry *entry,
                                     const char *game_key,
                                     const char *cache_path,
                                     char *url_out,
                                     size_t url_cap,
                                     char *src_label_out,
                                     size_t src_label_cap,
                                     char *msg_out,
                                     size_t msg_cap) {
    ensure_vndb_titles(ren, entry, game_key);
    if (entry && entry->vndb_id[0]) {
        int n = library_fetch_community(ren, entry->vndb_id, cache_path, url_out, url_cap, msg_out, msg_cap);
        if (n > 0) {
            copy_str(src_label_out, src_label_cap, "COMMUNITY");
            return n;
        }
    }
    int n = library_fetch_nookgaming(ren, entry, game_key, cache_path, url_out, url_cap, msg_out, msg_cap);
    if (n > 0) {
        copy_str(src_label_out, src_label_cap, "NOOKGAMING");
        return n;
    }
    n = library_fetch_seiya_saiga(ren, entry, game_key, cache_path, url_out, url_cap, msg_out, msg_cap);
    if (n > 0) {
        copy_str(src_label_out, src_label_cap, "SEIYA (EN)");
        return n;
    }
    snprintf(msg_out, msg_cap, "NO AUTO MATCH - USE SRC: FIND / URL TO PICK");
    return 0;
}
#endif /* HAVE_LIBCURL */

/* =========================================================================
 * Interactive Library Overlay UI (Walkthrough + VNDB & Stats + Album)
 * Positional Switch mapping (USE_BUTTON_LABELS=0):
 *   SDL_CONTROLLER_BUTTON_B = Switch A (Confirm)
 *   SDL_CONTROLLER_BUTTON_A = Switch B (Back / Close)
 *   SDL_CONTROLLER_BUTTON_Y = Switch X (Action 1: Fetch / Auto-Link / Delete)
 *   SDL_CONTROLLER_BUTTON_X = Switch Y (Action 2: Spoilers / Status / Album Source)
 * ========================================================================= */

static void try_open_pad(SDL_GameController **pad_io, SDL_JoystickID *pad_id_io) {
    if (!pad_io || *pad_io != NULL) return;
    int n = SDL_NumJoysticks();
    for (int i = 0; i < n; ++i) {
        if (SDL_IsGameController(i)) {
            SDL_GameController *gc = SDL_GameControllerOpen(i);
            if (gc) {
                *pad_io = gc;
                if (pad_id_io) *pad_id_io = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(gc));
                return;
            }
        }
    }
}

void host_library_run_overlay(SDL_Renderer *ren,
                              SDL_GameController **pad_io,
                              SDL_JoystickID *pad_id_io,
                              const char *game_key,
                              int initial_tab) {
    if (!ren || !game_key || !game_key[0]) return;
    if (!g_lib_ready) host_library_init(NULL);

    int eidx = find_or_create_entry(game_key, 1);
    if (eidx < 0) return;
    LibraryEntry *entry = &g_entries[eidx];

    SDL_RenderSetLogicalSize(ren, LIBRARY_W, LIBRARY_H);
    {
        SDL_Event drain;
        while (SDL_PollEvent(&drain)) {}
    }

    /* Walkthrough state */
    WtLine *wt = (WtLine *)calloc(WT_MAX_LINES, sizeof(WtLine));
    int wt_count = 0;
    int wt_sel = 0;
    int wt_scroll = 0;
    int show_spoilers = 0;
    WtSource wt_src = WT_SRC_AUTO;
    WtPickItem wt_picks[WT_PICK_MAX];
    int wt_pick_count = 0;
    int wt_pick_sel = 0;
    char wt_source[64] = "NONE";

    char user_txt[768], cache_txt[768], chk_path[768];
    wt_paths_for_game(game_key, user_txt, sizeof(user_txt),
                      cache_txt, sizeof(cache_txt),
                      chk_path, sizeof(chk_path));

    if (wt) {
        wt_count = wt_load_file(user_txt, wt, WT_MAX_LINES);
        if (wt_count > 0) {
            copy_str(wt_source, sizeof(wt_source), "LOCAL (.txt)");
        } else {
            wt_count = wt_load_file(cache_txt, wt, WT_MAX_LINES);
            if (wt_count > 0) copy_str(wt_source, sizeof(wt_source), "CACHED (NOOKGAMING)");
        }
        if (wt_count > 0) wt_load_checks(chk_path, wt, wt_count);
    }

    /* VNDB state */
    LibraryVndbResult vres[VNDB_MAX_RESULTS];
    int vres_count = 0;
    int vres_sel = 0;

    /* Album state (scanned lazily on first visit to Tab 2) */
    AlbumItem *album = (AlbumItem *)calloc(ALBUM_MAX_ITEMS, sizeof(AlbumItem));
    int album_count = 0;
    int album_loaded = 0;
    AlbumSource album_src = ALBUM_SRC_GAME;
    int album_sel = 0;
    int album_page = 0;
    int album_viewer = 0;
    SDL_Texture *viewer_tex = NULL;
    int viewer_w = 0, viewer_h = 0;
    int viewer_idx = -1;
    ThumbSlot thumb_cache[ALBUM_CACHE_SLOTS];
    memset(thumb_cache, 0, sizeof(thumb_cache));

    int tab = (initial_tab >= 0 && initial_tab <= 2) ? initial_tab : 0;
    char status_msg[256] = "";
    const int wt_visible = 12;

    const SDL_Rect btn_tab_wt    = {   48, 20, 210, 48 };
    const SDL_Rect btn_tab_vndb  = {  270, 20, 210, 48 };
    const SDL_Rect btn_tab_album = {  492, 20, 160, 48 };
    const SDL_Rect btn_close     = { 1092, 20, 140, 48 };

    /* Walkthrough bottom buttons */
    const SDL_Rect btn_wt_tick  = {   48, 644, 148, 52 };
    const SDL_Rect btn_wt_fetch = {  208, 644, 176, 52 };
    const SDL_Rect btn_wt_src   = {  396, 644, 272, 52 };
    const SDL_Rect btn_wt_spoil = {  680, 644, 224, 52 };
    const SDL_Rect btn_wt_pgup  = {  916, 644, 152, 52 };
    const SDL_Rect btn_wt_pgdn  = { 1080, 644, 152, 52 };

    /* VNDB tab buttons (generous width for 16px/char scale-2 font) */
    const SDL_Rect btn_vndb_auto   = {  48, 304, 280, 52 };
    const SDL_Rect btn_vndb_kbd    = { 344, 304, 280, 52 };
    const SDL_Rect btn_vndb_status = { 640, 304, 280, 52 };
    const SDL_Rect btn_vndb_sync   = { 936, 304, 296, 52 };

    /* Album bottom buttons */
    const SDL_Rect btn_alb_view = {  48, 644, 168, 52 };
    const SDL_Rect btn_alb_src  = { 228, 644, 296, 52 };
    const SDL_Rect btn_alb_del  = { 536, 644, 196, 52 };
    const SDL_Rect btn_alb_prev = { 744, 644, 156, 52 };
    const SDL_Rect btn_alb_next = { 912, 644, 156, 52 };

    const int alb_x0 = 48;
    const int alb_y0 = 128;
    const int alb_cw = 376;
    const int alb_ch = 236;
    const int alb_gx = 28;
    const int alb_gy = 18;

    bool done = false;
    bool zr_was_down = false;
    uint64_t last_stick = 0;

    while (appletMainLoop() && !done) {
        if (tab == 2 && !album_loaded && album) {
            album_count = album_scan(album_src, game_key, album, ALBUM_MAX_ITEMS);
            album_loaded = 1;
            album_sel = 0;
            album_page = 0;
        }

        if (album_viewer && album && album_count > 0) {
            if (album_sel >= album_count) album_sel = album_count - 1;
            if (album_sel < 0) album_sel = 0;
            if (viewer_idx != album_sel) {
                if (viewer_tex) { SDL_DestroyTexture(viewer_tex); viewer_tex = NULL; }
                viewer_w = 0; viewer_h = 0;
                viewer_tex = album_load_image_tex(ren, album[album_sel].path, 0, &viewer_w, &viewer_h);
                viewer_idx = album_sel;
            }
        }

        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                done = true;
            } else if (ev.type == SDL_CONTROLLERDEVICEADDED) {
                try_open_pad(pad_io, pad_id_io);
            } else if (ev.type == SDL_CONTROLLERDEVICEREMOVED) {
                if (pad_io && *pad_io && pad_id_io && ev.cdevice.which == *pad_id_io) {
                    SDL_GameControllerClose(*pad_io);
                    *pad_io = NULL;
                    *pad_id_io = -1;
                }
            } else if (ev.type == SDL_CONTROLLERBUTTONDOWN) {
                Uint8 b = ev.cbutton.button;
                if (album_viewer) {
                    if (b == SDL_CONTROLLER_BUTTON_A || b == SDL_CONTROLLER_BUTTON_START) {
                        /* Switch B / Plus closes viewer */
                        album_viewer = 0;
                    } else if (b == SDL_CONTROLLER_BUTTON_DPAD_LEFT || b == SDL_CONTROLLER_BUTTON_LEFTSHOULDER) {
                        if (album_sel > 0) {
                            album_sel--;
                            album_page = album_sel / ALBUM_PER_PAGE;
                        }
                    } else if (b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT || b == SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) {
                        if (album_sel + 1 < album_count) {
                            album_sel++;
                            album_page = album_sel / ALBUM_PER_PAGE;
                        }
                    } else if (b == SDL_CONTROLLER_BUTTON_Y && album && album_count > 0) {
                        /* Switch X deletes in-app screenshot */
                        if (album[album_sel].deletable) {
                            if (remove(album[album_sel].path) == 0) {
                                snprintf(status_msg, sizeof(status_msg), "DELETED %s", album[album_sel].name);
                                thumb_cache_clear(thumb_cache);
                                album_count = album_scan(album_src, game_key, album, ALBUM_MAX_ITEMS);
                                if (album_sel >= album_count) album_sel = album_count - 1;
                                if (album_sel < 0) { album_sel = 0; album_viewer = 0; }
                                album_page = album_sel / ALBUM_PER_PAGE;
                                viewer_idx = -1;
                            }
                        } else {
                            snprintf(status_msg, sizeof(status_msg), "SWITCH ALBUM IS READ-ONLY");
                        }
                    }
                    continue;
                }

                if (b == SDL_CONTROLLER_BUTTON_A || b == SDL_CONTROLLER_BUTTON_START) {
                    /* Switch B / Plus closes overlay */
                    done = true;
                } else if (b == SDL_CONTROLLER_BUTTON_BACK) {
                    tab = (tab + 1) % 3;
                } else if (b == SDL_CONTROLLER_BUTTON_LEFTSHOULDER) {
                    if (tab == 0 && wt_count > 0) {
                        wt_sel -= wt_visible;
                        if (wt_sel < 0) wt_sel = 0;
                        if (wt_sel < wt_scroll) wt_scroll = wt_sel;
                    } else if (tab == 2 && album_page > 0) {
                        album_page--;
                        album_sel = album_page * ALBUM_PER_PAGE;
                    } else {
                        tab = (tab + 2) % 3;
                    }
                } else if (b == SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) {
                    if (tab == 0 && wt_count > 0) {
                        wt_sel += wt_visible;
                        if (wt_sel >= wt_count) wt_sel = wt_count - 1;
                        if (wt_sel >= wt_scroll + wt_visible) wt_scroll = wt_sel - wt_visible + 1;
                    } else if (tab == 2 && (album_page + 1) * ALBUM_PER_PAGE < album_count) {
                        album_page++;
                        album_sel = album_page * ALBUM_PER_PAGE;
                    } else {
                        tab = (tab + 1) % 3;
                    }
                } else if (tab == 0) {
                    if (wt_pick_count > 0 && b == SDL_CONTROLLER_BUTTON_DPAD_UP) {
                        if (wt_pick_sel > 0) wt_pick_sel--;
                    } else if (wt_pick_count > 0 && b == SDL_CONTROLLER_BUTTON_DPAD_DOWN) {
                        if (wt_pick_sel + 1 < wt_pick_count) wt_pick_sel++;
                    } else if (wt_pick_count > 0 && b == SDL_CONTROLLER_BUTTON_B) {
#ifdef HAVE_LIBCURL
                        const WtPickItem *pk = &wt_picks[wt_pick_sel];
                        int n = library_fetch_url_guide(ren, pk->url, cache_txt,
                                                        entry->walkthrough_url, sizeof(entry->walkthrough_url),
                                                        status_msg, sizeof(status_msg));
                        if (n > 0 && wt) {
                            wt_count = wt_load_file(cache_txt, wt, WT_MAX_LINES);
                            wt_load_checks(chk_path, wt, wt_count);
                            wt_sel = 0; wt_scroll = 0;
                            copy_str(wt_source, sizeof(wt_source), pk->is_nook ? "NOOKGAMING" : "SEIYA (EN)");
                            library_save_db();
                            wt_pick_count = 0;
                        }
#endif
                    } else if (b == SDL_CONTROLLER_BUTTON_DPAD_UP && wt_count > 0) {
                        if (wt_sel > 0) wt_sel--;
                        if (wt_sel < wt_scroll) wt_scroll = wt_sel;
                    } else if (b == SDL_CONTROLLER_BUTTON_DPAD_DOWN && wt_count > 0) {
                        if (wt_sel + 1 < wt_count) wt_sel++;
                        if (wt_sel >= wt_scroll + wt_visible) wt_scroll = wt_sel - wt_visible + 1;
                    } else if (b == SDL_CONTROLLER_BUTTON_B && wt && wt_count > 0) {
                        /* Switch A ticks step or toggles spoiler */
                        if (wt[wt_sel].is_checkable) {
                            wt[wt_sel].checked = !wt[wt_sel].checked;
                            wt_save_checks(chk_path, wt, wt_count);
                        } else if (wt[wt_sel].is_header) {
                            show_spoilers = !show_spoilers;
                        }
                    } else if (b == SDL_CONTROLLER_BUTTON_X) {
                        /* Switch Y toggles spoilers */
                        show_spoilers = !show_spoilers;
                    } else if (b == SDL_CONTROLLER_BUTTON_Y) {
                        /* Switch X fetches online */
                        if (wt_src == WT_SRC_LOCAL) {
                            if (wt) {
                                wt_count = wt_load_file(user_txt, wt, WT_MAX_LINES);
                                if (wt_count > 0) {
                                    wt_load_checks(chk_path, wt, wt_count);
                                    wt_sel = 0; wt_scroll = 0;
                                    copy_str(wt_source, sizeof(wt_source), "LOCAL (.txt)");
                                    snprintf(status_msg, sizeof(status_msg), "LOADED %d LINES FROM LOCAL .TXT", wt_count);
                                } else {
                                    snprintf(status_msg, sizeof(status_msg), "NO FILE AT walkthroughs/%s.txt", game_key);
                                }
                            }
                        } else {
#ifdef HAVE_LIBCURL
                            const char *q = entry->vndb_title[0] ? entry->vndb_title : game_key;
                            char auto_lbl[48] = "";
                            int n = 0;
                            wt_pick_count = 0;
                            if (wt_src == WT_SRC_AUTO) {
                                n = library_fetch_shiori_auto(ren, entry, game_key, cache_txt,
                                                              entry->walkthrough_url, sizeof(entry->walkthrough_url),
                                                              auto_lbl, sizeof(auto_lbl),
                                                              status_msg, sizeof(status_msg));
                            } else if (wt_src == WT_SRC_NOOKGAMING) {
                                n = library_fetch_nookgaming(ren, entry, game_key, cache_txt,
                                                             entry->walkthrough_url, sizeof(entry->walkthrough_url),
                                                             status_msg, sizeof(status_msg));
                            } else if (wt_src == WT_SRC_SEIYA) {
                                n = library_fetch_seiya_saiga(ren, entry, game_key, cache_txt,
                                                              entry->walkthrough_url, sizeof(entry->walkthrough_url),
                                                              status_msg, sizeof(status_msg));
                            } else if (wt_src == WT_SRC_SEARCH) {
                                char qbuf[256] = "";
                                const char *init_q = entry->vndb_alttitle[0] ? entry->vndb_alttitle : q;
                                if (library_swkbd_prompt("Search guide title or paste URL", init_q, qbuf, sizeof(qbuf))) {
                                    if (strncmp(qbuf, "http://", 7) == 0 || strncmp(qbuf, "https://", 8) == 0) {
                                        n = library_fetch_url_guide(ren, qbuf, cache_txt,
                                                                    entry->walkthrough_url, sizeof(entry->walkthrough_url),
                                                                    status_msg, sizeof(status_msg));
                                    } else {
                                        wt_pick_count = search_indexes_for_picker(ren, qbuf, wt_picks, WT_PICK_MAX,
                                                                                  status_msg, sizeof(status_msg));
                                        wt_pick_sel = 0;
                                        if (wt_pick_count > 0) {
                                            snprintf(status_msg, sizeof(status_msg),
                                                     "FOUND %d GUIDE(S) - PRESS A OR TAP TO IMPORT", wt_pick_count);
                                        }
                                    }
                                }
                            }
                            if (n > 0 && wt) {
                                wt_count = wt_load_file(cache_txt, wt, WT_MAX_LINES);
                                wt_load_checks(chk_path, wt, wt_count);
                                wt_sel = 0;
                                wt_scroll = 0;
                                copy_str(wt_source, sizeof(wt_source),
                                         auto_lbl[0] ? auto_lbl : (wt_source_btn_label(wt_src) + 5));
                                library_save_db();
                            }
#else
                            snprintf(status_msg, sizeof(status_msg), "BUILT WITHOUT LIBCURL");
#endif
                        }
                    }
                } else if (tab == 1) {
                    /* VNDB & Stats tab */
                    if (b == SDL_CONTROLLER_BUTTON_DPAD_UP && vres_count > 0) {
                        if (vres_sel > 0) vres_sel--;
                    } else if (b == SDL_CONTROLLER_BUTTON_DPAD_DOWN && vres_count > 0) {
                        if (vres_sel + 1 < vres_count) vres_sel++;
                    } else if (b == SDL_CONTROLLER_BUTTON_B && vres_count > 0) {
                        /* Switch A links selected VNDB result */
                        const LibraryVndbResult *pick = &vres[vres_sel];
                        copy_str(entry->vndb_id, sizeof(entry->vndb_id), pick->id);
                        copy_str(entry->vndb_title, sizeof(entry->vndb_title), pick->title);
                        copy_str(entry->vndb_alttitle, sizeof(entry->vndb_alttitle), pick->alttitle);
                        entry->vndb_length_min = pick->length_min;
                        entry->vndb_rating_x100 = pick->rating_x100;
                        library_save_db();
                        snprintf(status_msg, sizeof(status_msg), "LINKED %s: %s", pick->id, pick->title);
                        vres_count = 0;
                    } else if (b == SDL_CONTROLLER_BUTTON_Y) {
                        /* Switch X auto-searches VNDB */
                        int n = library_vndb_search(game_key, vres, VNDB_MAX_RESULTS, status_msg, sizeof(status_msg));
                        if (n > 0) {
                            vres_count = n;
                            vres_sel = 0;
                            snprintf(status_msg, sizeof(status_msg), "FOUND %d VNDB MATCH(ES) - PRESS A TO LINK", n);
                        }
                    } else if (b == SDL_CONTROLLER_BUTTON_X) {
                        /* Switch Y cycles status */
                        entry->user_status = (entry->user_status + 1) % 5;
                        library_save_db();
                        snprintf(status_msg, sizeof(status_msg), "STATUS SET TO %s", status_name(entry->user_status));
                    }
                } else if (tab == 2) {
                    /* Album tab */
                    if (b == SDL_CONTROLLER_BUTTON_DPAD_LEFT && album_count > 0 && album_sel > 0) {
                        album_sel--;
                        album_page = album_sel / ALBUM_PER_PAGE;
                    } else if (b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT && album_sel + 1 < album_count) {
                        album_sel++;
                        album_page = album_sel / ALBUM_PER_PAGE;
                    } else if (b == SDL_CONTROLLER_BUTTON_DPAD_UP && album_sel >= ALBUM_COLS) {
                        album_sel -= ALBUM_COLS;
                        album_page = album_sel / ALBUM_PER_PAGE;
                    } else if (b == SDL_CONTROLLER_BUTTON_DPAD_DOWN && album_sel + ALBUM_COLS < album_count) {
                        album_sel += ALBUM_COLS;
                        album_page = album_sel / ALBUM_PER_PAGE;
                    } else if (b == SDL_CONTROLLER_BUTTON_B && album_count > 0) {
                        /* Switch A opens fullscreen viewer */
                        album_viewer = 1;
                        viewer_idx = -1;
                    } else if (b == SDL_CONTROLLER_BUTTON_X) {
                        /* Switch Y cycles album source */
                        album_src = (AlbumSource)((album_src + 1) % 3);
                        album_loaded = 0;
                        thumb_cache_clear(thumb_cache);
                        snprintf(status_msg, sizeof(status_msg), "ALBUM SOURCE: %s", album_source_name(album_src));
                    } else if (b == SDL_CONTROLLER_BUTTON_Y && album && album_count > 0) {
                        /* Switch X deletes selected in-app screenshot */
                        if (album[album_sel].deletable) {
                            if (remove(album[album_sel].path) == 0) {
                                snprintf(status_msg, sizeof(status_msg), "DELETED %s", album[album_sel].name);
                                thumb_cache_clear(thumb_cache);
                                album_count = album_scan(album_src, game_key, album, ALBUM_MAX_ITEMS);
                                if (album_sel >= album_count) album_sel = album_count - 1;
                                if (album_sel < 0) album_sel = 0;
                                album_page = album_sel / ALBUM_PER_PAGE;
                            }
                        } else {
                            snprintf(status_msg, sizeof(status_msg), "SWITCH ALBUM IS READ-ONLY");
                        }
                    }
                }
            } else if (ev.type == SDL_FINGERUP) {
                int tx = (int)(ev.tfinger.x * (float)LIBRARY_W);
                int ty = (int)(ev.tfinger.y * (float)LIBRARY_H);
                if (album_viewer) {
                    if (tx < 220 && album_sel > 0) {
                        album_sel--;
                        album_page = album_sel / ALBUM_PER_PAGE;
                    } else if (tx > LIBRARY_W - 220 && album_sel + 1 < album_count) {
                        album_sel++;
                        album_page = album_sel / ALBUM_PER_PAGE;
                    } else {
                        album_viewer = 0;
                    }
                    continue;
                }

                if (host_ui_point_in_rect(tx, ty, btn_close)) {
                    done = true;
                } else if (host_ui_point_in_rect(tx, ty, btn_tab_wt)) {
                    tab = 0;
                } else if (host_ui_point_in_rect(tx, ty, btn_tab_vndb)) {
                    tab = 1;
                } else if (host_ui_point_in_rect(tx, ty, btn_tab_album)) {
                    tab = 2;
                } else if (tab == 0) {
                    if (host_ui_point_in_rect(tx, ty, btn_wt_tick) && wt && wt_count > 0 && wt[wt_sel].is_checkable) {
                        wt[wt_sel].checked = !wt[wt_sel].checked;
                        wt_save_checks(chk_path, wt, wt_count);
                    } else if (host_ui_point_in_rect(tx, ty, btn_wt_src)) {
                        wt_src = (WtSource)((wt_src + 1) % 5);
                        snprintf(status_msg, sizeof(status_msg), "WALKTHROUGH %s (PRESS X TO FETCH)", wt_source_btn_label(wt_src));
                    } else if (host_ui_point_in_rect(tx, ty, btn_wt_spoil)) {
                        show_spoilers = !show_spoilers;
                    } else if (host_ui_point_in_rect(tx, ty, btn_wt_pgup) && wt_count > 0) {
                        wt_sel -= wt_visible;
                        if (wt_sel < 0) wt_sel = 0;
                        if (wt_sel < wt_scroll) wt_scroll = wt_sel;
                    } else if (host_ui_point_in_rect(tx, ty, btn_wt_pgdn) && wt_count > 0) {
                        wt_sel += wt_visible;
                        if (wt_sel >= wt_count) wt_sel = wt_count - 1;
                        if (wt_sel >= wt_scroll + wt_visible) wt_scroll = wt_sel - wt_visible + 1;
                    } else if (host_ui_point_in_rect(tx, ty, btn_wt_fetch)) {
                        if (wt_src == WT_SRC_LOCAL) {
                            if (wt) {
                                wt_count = wt_load_file(user_txt, wt, WT_MAX_LINES);
                                if (wt_count > 0) {
                                    wt_load_checks(chk_path, wt, wt_count);
                                    wt_sel = 0; wt_scroll = 0;
                                    copy_str(wt_source, sizeof(wt_source), "LOCAL (.txt)");
                                    snprintf(status_msg, sizeof(status_msg), "LOADED %d LINES FROM LOCAL .TXT", wt_count);
                                } else {
                                    snprintf(status_msg, sizeof(status_msg), "NO FILE AT walkthroughs/%s.txt", game_key);
                                }
                            }
                        } else {
#ifdef HAVE_LIBCURL
                            const char *q = entry->vndb_title[0] ? entry->vndb_title : game_key;
                            char auto_lbl[48] = "";
                            int n = 0;
                            wt_pick_count = 0;
                            if (wt_src == WT_SRC_AUTO) {
                                n = library_fetch_shiori_auto(ren, entry, game_key, cache_txt,
                                                              entry->walkthrough_url, sizeof(entry->walkthrough_url),
                                                              auto_lbl, sizeof(auto_lbl),
                                                              status_msg, sizeof(status_msg));
                            } else if (wt_src == WT_SRC_NOOKGAMING) {
                                n = library_fetch_nookgaming(ren, entry, game_key, cache_txt,
                                                             entry->walkthrough_url, sizeof(entry->walkthrough_url),
                                                             status_msg, sizeof(status_msg));
                            } else if (wt_src == WT_SRC_SEIYA) {
                                n = library_fetch_seiya_saiga(ren, entry, game_key, cache_txt,
                                                              entry->walkthrough_url, sizeof(entry->walkthrough_url),
                                                              status_msg, sizeof(status_msg));
                            } else if (wt_src == WT_SRC_SEARCH) {
                                char qbuf[256] = "";
                                const char *init_q = entry->vndb_alttitle[0] ? entry->vndb_alttitle : q;
                                if (library_swkbd_prompt("Search guide title or paste URL", init_q, qbuf, sizeof(qbuf))) {
                                    if (strncmp(qbuf, "http://", 7) == 0 || strncmp(qbuf, "https://", 8) == 0) {
                                        n = library_fetch_url_guide(ren, qbuf, cache_txt,
                                                                    entry->walkthrough_url, sizeof(entry->walkthrough_url),
                                                                    status_msg, sizeof(status_msg));
                                    } else {
                                        wt_pick_count = search_indexes_for_picker(ren, qbuf, wt_picks, WT_PICK_MAX,
                                                                                  status_msg, sizeof(status_msg));
                                        wt_pick_sel = 0;
                                        if (wt_pick_count > 0) {
                                            snprintf(status_msg, sizeof(status_msg),
                                                     "FOUND %d GUIDE(S) - PRESS A OR TAP TO IMPORT", wt_pick_count);
                                        }
                                    }
                                }
                            }
                            if (n > 0 && wt) {
                                wt_count = wt_load_file(cache_txt, wt, WT_MAX_LINES);
                                wt_load_checks(chk_path, wt, wt_count);
                                wt_sel = 0;
                                wt_scroll = 0;
                                copy_str(wt_source, sizeof(wt_source),
                                         auto_lbl[0] ? auto_lbl : (wt_source_btn_label(wt_src) + 5));
                                library_save_db();
                            }
#else
                            snprintf(status_msg, sizeof(status_msg), "BUILT WITHOUT LIBCURL");
#endif
                        }
                    } else if (wt_pick_count > 0 && ty >= 124 && ty < 124 + wt_pick_count * 40) {
                        int idx = (ty - 124) / 40;
                        if (idx >= 0 && idx < wt_pick_count) {
                            wt_pick_sel = idx;
#ifdef HAVE_LIBCURL
                            const WtPickItem *pk = &wt_picks[idx];
                            int n = library_fetch_url_guide(ren, pk->url, cache_txt,
                                                            entry->walkthrough_url, sizeof(entry->walkthrough_url),
                                                            status_msg, sizeof(status_msg));
                            if (n > 0 && wt) {
                                wt_count = wt_load_file(cache_txt, wt, WT_MAX_LINES);
                                wt_load_checks(chk_path, wt, wt_count);
                                wt_sel = 0; wt_scroll = 0;
                                copy_str(wt_source, sizeof(wt_source), pk->is_nook ? "NOOKGAMING" : "SEIYA (EN)");
                                library_save_db();
                                wt_pick_count = 0;
                            }
#endif
                        }
                    } else if (wt && wt_count > 0 && ty >= 124 && ty < 124 + wt_visible * 40) {
                        int r = (ty - 124) / 40;
                        int idx = wt_scroll + r;
                        if (idx >= 0 && idx < wt_count) {
                            if (wt_sel == idx && wt[idx].is_checkable) {
                                wt[idx].checked = !wt[idx].checked;
                                wt_save_checks(chk_path, wt, wt_count);
                            } else {
                                wt_sel = idx;
                            }
                        }
                    }
                } else if (tab == 1) {
                    if (host_ui_point_in_rect(tx, ty, btn_vndb_auto)) {
                        int n = library_vndb_search(game_key, vres, VNDB_MAX_RESULTS, status_msg, sizeof(status_msg));
                        if (n > 0) {
                            vres_count = n;
                            vres_sel = 0;
                            snprintf(status_msg, sizeof(status_msg), "FOUND %d MATCH(ES) - TAP OR PRESS A TO LINK", n);
                        }
                    } else if (host_ui_point_in_rect(tx, ty, btn_vndb_kbd)) {
                        char qbuf[128] = "";
                        if (library_swkbd_prompt("Search VNDB (title or vID)", game_key, qbuf, sizeof(qbuf))) {
                            int n = library_vndb_search(qbuf, vres, VNDB_MAX_RESULTS, status_msg, sizeof(status_msg));
                            if (n > 0) {
                                vres_count = n;
                                vres_sel = 0;
                                snprintf(status_msg, sizeof(status_msg), "FOUND %d MATCH(ES) - TAP OR PRESS A TO LINK", n);
                            }
                        }
                    } else if (host_ui_point_in_rect(tx, ty, btn_vndb_status)) {
                        entry->user_status = (entry->user_status + 1) % 5;
                        library_save_db();
                        snprintf(status_msg, sizeof(status_msg), "STATUS SET TO %s", status_name(entry->user_status));
                    } else if (host_ui_point_in_rect(tx, ty, btn_vndb_sync)) {
                        (void)library_vndb_sync_status(entry, status_msg, sizeof(status_msg));
                    } else if (vres_count > 0 && ty >= 384 && ty < 384 + vres_count * 44) {
                        int r = (ty - 384) / 44;
                        if (r >= 0 && r < vres_count) {
                            const LibraryVndbResult *pick = &vres[r];
                            copy_str(entry->vndb_id, sizeof(entry->vndb_id), pick->id);
                            copy_str(entry->vndb_title, sizeof(entry->vndb_title), pick->title);
                            copy_str(entry->vndb_alttitle, sizeof(entry->vndb_alttitle), pick->alttitle);
                            entry->vndb_length_min = pick->length_min;
                            entry->vndb_rating_x100 = pick->rating_x100;
                            library_save_db();
                            snprintf(status_msg, sizeof(status_msg), "LINKED %s: %s", pick->id, pick->title);
                            vres_count = 0;
                        }
                    }
                } else if (tab == 2) {
                    if (host_ui_point_in_rect(tx, ty, btn_alb_view) && album_count > 0) {
                        album_viewer = 1;
                        viewer_idx = -1;
                    } else if (host_ui_point_in_rect(tx, ty, btn_alb_src)) {
                        album_src = (AlbumSource)((album_src + 1) % 3);
                        album_loaded = 0;
                        thumb_cache_clear(thumb_cache);
                        snprintf(status_msg, sizeof(status_msg), "ALBUM SOURCE: %s", album_source_name(album_src));
                    } else if (host_ui_point_in_rect(tx, ty, btn_alb_del) && album && album_count > 0) {
                        if (album[album_sel].deletable) {
                            if (remove(album[album_sel].path) == 0) {
                                snprintf(status_msg, sizeof(status_msg), "DELETED %s", album[album_sel].name);
                                thumb_cache_clear(thumb_cache);
                                album_count = album_scan(album_src, game_key, album, ALBUM_MAX_ITEMS);
                                if (album_sel >= album_count) album_sel = album_count - 1;
                                if (album_sel < 0) album_sel = 0;
                                album_page = album_sel / ALBUM_PER_PAGE;
                            }
                        } else {
                            snprintf(status_msg, sizeof(status_msg), "SWITCH ALBUM IS READ-ONLY");
                        }
                    } else if (host_ui_point_in_rect(tx, ty, btn_alb_prev) && album_page > 0) {
                        album_page--;
                        album_sel = album_page * ALBUM_PER_PAGE;
                    } else if (host_ui_point_in_rect(tx, ty, btn_alb_next) &&
                               (album_page + 1) * ALBUM_PER_PAGE < album_count) {
                        album_page++;
                        album_sel = album_page * ALBUM_PER_PAGE;
                    } else if (album_count > 0) {
                        int base_idx = album_page * ALBUM_PER_PAGE;
                        for (int i = 0; i < ALBUM_PER_PAGE; ++i) {
                            int idx = base_idx + i;
                            if (idx >= album_count) break;
                            int col = i % ALBUM_COLS;
                            int row = i / ALBUM_COLS;
                            SDL_Rect card = {
                                alb_x0 + col * (alb_cw + alb_gx),
                                alb_y0 + row * (alb_ch + alb_gy),
                                alb_cw, alb_ch
                            };
                            if (host_ui_point_in_rect(tx, ty, card)) {
                                album_sel = idx;
                                album_viewer = 1;
                                viewer_idx = -1;
                                break;
                            }
                        }
                    }
                }
            }
        }

        /* Stick navigation + ZR walkthrough source cycle */
        if (pad_io && *pad_io && !album_viewer) {
            bool zr_now = SDL_GameControllerGetAxis(*pad_io, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16384;
            if (zr_now && !zr_was_down && tab == 0) {
                wt_src = (WtSource)((wt_src + 1) % 5);
                snprintf(status_msg, sizeof(status_msg), "WALKTHROUGH %s (PRESS X TO FETCH)", wt_source_btn_label(wt_src));
            }
            zr_was_down = zr_now;
            uint64_t now = SDL_GetTicks64();
            int16_t lx = SDL_GameControllerGetAxis(*pad_io, SDL_CONTROLLER_AXIS_LEFTX);
            int16_t ly = SDL_GameControllerGetAxis(*pad_io, SDL_CONTROLLER_AXIS_LEFTY);
            if ((abs(lx) > 16000 || abs(ly) > 16000) && now - last_stick > 140) {
                if (tab == 0 && wt_count > 0) {
                    if (ly < -16000 && wt_sel > 0) wt_sel--;
                    if (ly > 16000 && wt_sel + 1 < wt_count) wt_sel++;
                    if (wt_sel < wt_scroll) wt_scroll = wt_sel;
                    if (wt_sel >= wt_scroll + wt_visible) wt_scroll = wt_sel - wt_visible + 1;
                } else if (tab == 1 && vres_count > 0) {
                    if (ly < -16000 && vres_sel > 0) vres_sel--;
                    if (ly > 16000 && vres_sel + 1 < vres_count) vres_sel++;
                } else if (tab == 2 && album_count > 0) {
                    if (lx < -16000 && album_sel > 0) album_sel--;
                    else if (lx > 16000 && album_sel + 1 < album_count) album_sel++;
                    else if (ly < -16000 && album_sel >= ALBUM_COLS) album_sel -= ALBUM_COLS;
                    else if (ly > 16000 && album_sel + ALBUM_COLS < album_count) album_sel += ALBUM_COLS;
                    album_page = album_sel / ALBUM_PER_PAGE;
                }
                last_stick = now;
            }
        }

        /* --- Render --- */
        if (album_viewer && album && album_count > 0) {
            SDL_SetRenderDrawColor(ren, 6, 8, 12, 255);
            SDL_RenderClear(ren);
            if (viewer_tex) {
                SDL_Rect full_box = { 0, 0, LIBRARY_W, LIBRARY_H };
                SDL_Rect dst = fit_aspect(viewer_w, viewer_h, full_box);
                SDL_RenderCopy(ren, viewer_tex, NULL, &dst);
            } else {
                host_ui_draw_text(ren, 420, 340, 3, 248, 113, 113, "FAILED TO DECODE IMAGE", 0);
            }
            SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
            SDL_Rect bar = { 0, 0, LIBRARY_W, 44 };
            host_ui_fill_rect(ren, bar, 10, 14, 22, 196);
            char vinfo[256];
            snprintf(vinfo, sizeof(vinfo), "%d/%d  %s  |  L/R: PREV/NEXT  %sB: BACK",
                     album_sel + 1, album_count, album[album_sel].name,
                     album[album_sel].deletable ? "X: DEL  " : "");
            host_ui_draw_text(ren, 24, 14, 2, 240, 246, 255, vinfo, 76);
            SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
            SDL_RenderPresent(ren);
            continue;
        }

        SDL_SetRenderDrawColor(ren, 12, 17, 28, 255);
        SDL_RenderClear(ren);

        SDL_Rect hdr = { 0, 0, LIBRARY_W, 84 };
        host_ui_fill_rect(ren, hdr, 20, 28, 44, 255);
        SDL_Rect hline = { 0, 84, LIBRARY_W, 2 };
        host_ui_fill_rect(ren, hline, 56, 72, 102, 255);

        host_ui_draw_button(ren, btn_tab_wt,    "WALKTHROUGH",  1, tab == 0);
        host_ui_draw_button(ren, btn_tab_vndb,  "VNDB & STATS", 1, tab == 1);
        host_ui_draw_button(ren, btn_tab_album, "ALBUM",        1, tab == 2);
        host_ui_draw_text(ren, 668, 34, 2, 148, 163, 184, game_key, 25);
        host_ui_draw_button(ren, btn_close,     "CLOSE (B)",    1, 0);

        if (tab == 0) {
            char sub[160];
            snprintf(sub, sizeof(sub), "SOURCE: %s  |  LINES: %d  |  MINUS: SWITCH TAB",
                     wt_source, wt_count);
            host_ui_draw_text(ren, 48, 96, 2, 148, 163, 184, sub, 74);

            if (wt_pick_count > 0) {
                for (int i = 0; i < wt_pick_count && i < wt_visible; ++i) {
                    SDL_Rect row = { 48, 124 + i * 40, LIBRARY_W - 96, 36 };
                    bool is_sel = (i == wt_pick_sel);
                    host_ui_fill_rect(ren, row, is_sel ? 33 : 20, is_sel ? 52 : 28, is_sel ? 88 : 44, 255);
                    host_ui_outline_rect(ren, row, 2, is_sel ? 96 : 51, is_sel ? 165 : 65, is_sel ? 250 : 85, 255);
                    char disp[220];
                    char clean_t[180];
                    copy_str(clean_t, sizeof(clean_t), wt_picks[i].title);
#ifdef HAVE_LIBCURL
                    normalize_utf8_ascii(clean_t);
#endif
                    snprintf(disp, sizeof(disp), "[%s] %s",
                             wt_picks[i].is_nook ? "NOOK" : "SEIYA",
                             clean_t[0] ? clean_t : wt_picks[i].url);
                    host_ui_draw_text(ren, row.x + 14, row.y + 10, 2, 240, 246, 255, disp, 72);
                }
            } else if (wt_count == 0) {
                SDL_Rect box = { 48, 132, LIBRARY_W - 96, 468 };
                host_ui_fill_rect(ren, box, 20, 28, 44, 255);
                host_ui_outline_rect(ren, box, 2, 59, 130, 246, 255);
                host_ui_draw_text(ren, 84, 178, 3, 240, 246, 255, "NO WALKTHROUGH LOADED YET", 0);
                host_ui_draw_text(ren, 84, 238, 2, 203, 213, 225,
                                  "1. TAP SRC (OR PRESS ZR) TO PICK SOURCE, THEN PRESS X TO FETCH.", 0);
                host_ui_draw_text(ren, 84, 276, 2, 203, 213, 225,
                                  "   IT CACHES TO SD SO YOU ONLY NEED WI-FI ONCE.", 0);
                host_ui_draw_text(ren, 84, 328, 2, 203, 213, 225,
                                  "2. OR PLACE YOUR OWN .TXT WALKTHROUGH AT:", 0);
                host_ui_draw_text(ren, 84, 362, 2, 125, 211, 252, user_txt, 66);
                host_ui_draw_text(ren, 84, 414, 2, 148, 163, 184,
                                  "   USE '## ROUTE NAME' FOR SPOILER-PROTECTED HEADINGS.", 0);
            } else {
                for (int r = 0; r < wt_visible; ++r) {
                    int idx = wt_scroll + r;
                    if (idx >= wt_count) break;
                    const WtLine *ln = &wt[idx];
                    SDL_Rect row = { 48, 124 + r * 40, LIBRARY_W - 96, 36 };
                    bool is_sel = (idx == wt_sel);
                    if (is_sel) {
                        host_ui_fill_rect(ren, row, 33, 52, 88, 255);
                        host_ui_outline_rect(ren, row, 2, 96, 165, 250, 255);
                    } else if (ln->is_header) {
                        host_ui_fill_rect(ren, row, 26, 34, 54, 255);
                    } else {
                        host_ui_fill_rect(ren, row, 18, 24, 38, 255);
                    }

                    char disp[160];
                    if (ln->is_header) {
                        if (show_spoilers) {
                            snprintf(disp, sizeof(disp), "== %s ==", ln->text);
                            host_ui_draw_text(ren, row.x + 14, row.y + 10, 2, 250, 204, 21, disp, 72);
                        } else {
                            host_ui_draw_text(ren, row.x + 14, row.y + 10, 2, 148, 163, 184,
                                              "[SPOILER HEADER - PRESS Y TO REVEAL]", 0);
                        }
                    } else {
                        snprintf(disp, sizeof(disp), "[%c] %s", ln->checked ? 'X' : ' ', ln->text);
                        if (ln->checked) {
                            host_ui_draw_text(ren, row.x + 14, row.y + 10, 2, 74, 222, 128, disp, 72);
                        } else {
                            host_ui_draw_text(ren, row.x + 14, row.y + 10, 2, 226, 232, 240, disp, 72);
                        }
                    }
                }
            }

            if (status_msg[0]) {
                host_ui_draw_text(ren, 48, 614, 2, 251, 191, 36, status_msg, 74);
            }
            host_ui_draw_button(ren, btn_wt_tick,  "A: TICK",  wt_count > 0, 1);
            host_ui_draw_button(ren, btn_wt_fetch, "X: FETCH", 1, 0);
            host_ui_draw_button(ren, btn_wt_src,   wt_source_btn_label(wt_src), 1, 0);
            host_ui_draw_button(ren, btn_wt_spoil, show_spoilers ? "Y: HIDE SPOIL" : "Y: SHOW SPOIL", 1, show_spoilers);
            host_ui_draw_button(ren, btn_wt_pgup,  "L: UP",    wt_scroll > 0, 0);
            host_ui_draw_button(ren, btn_wt_pgdn,  "R: DN",    wt_scroll + wt_visible < wt_count, 0);
        } else if (tab == 1) {
            /* VNDB & Reading Stats tab */
            SDL_Rect card = { 48, 108, LIBRARY_W - 96, 180 };
            host_ui_fill_rect(ren, card, 20, 28, 44, 255);
            host_ui_outline_rect(ren, card, 2, 56, 72, 102, 255);

            char dur[32];
            format_duration(entry->total_seconds, dur, sizeof(dur));
            char line1[160], line2[160], line3[160], line4[160];
            snprintf(line1, sizeof(line1), "TITLE: %s",
                     entry->vndb_title[0] ? entry->vndb_title : entry->game_key);
            if (entry->vndb_length_min > 0) {
                int pct = (int)((entry->total_seconds * 100ULL) / ((uint64_t)entry->vndb_length_min * 60ULL));
                if (pct > 100) pct = 100;
                snprintf(line2, sizeof(line2), "TIME READ: %s (%d%% OF ~%dh AVG)  |  SESSIONS: %u",
                         dur, pct, entry->vndb_length_min / 60, (unsigned)entry->sessions);
            } else {
                snprintf(line2, sizeof(line2), "TIME READ: %s  |  SESSIONS: %u  |  LAST: %s",
                         dur, (unsigned)entry->sessions,
                         entry->last_played[0] ? entry->last_played : "NEVER");
            }
            if (entry->vndb_id[0]) {
                snprintf(line3, sizeof(line3), "VNDB: https://vndb.org/%s  |  RATING: %d.%02d/10",
                         entry->vndb_id, entry->vndb_rating_x100 / 100, entry->vndb_rating_x100 % 100);
            } else {
                snprintf(line3, sizeof(line3), "VNDB: NOT LINKED (PRESS X TO AUTO-SEARCH)");
            }
            snprintf(line4, sizeof(line4), "STATUS: %s  |  LAST PLAYED: %s",
                     status_name(entry->user_status),
                     entry->last_played[0] ? entry->last_played : "NEVER");

            host_ui_draw_text(ren, card.x + 24, card.y + 20, 3, 248, 250, 252, line1, 46);
            host_ui_draw_text(ren, card.x + 24, card.y + 68, 2, 125, 211, 252, line2, 70);
            host_ui_draw_text(ren, card.x + 24, card.y + 104, 2, 167, 243, 208, line3, 70);
            host_ui_draw_text(ren, card.x + 24, card.y + 140, 2, 203, 213, 225, line4, 70);

            char st_btn[48];
            snprintf(st_btn, sizeof(st_btn), "Y: %s", status_name(entry->user_status));
            host_ui_draw_button(ren, btn_vndb_auto,   "X: AUTO-LINK",    1, 1);
            host_ui_draw_button(ren, btn_vndb_kbd,    "KEYBOARD SEARCH", 1, 0);
            host_ui_draw_button(ren, btn_vndb_status, st_btn,              1, 0);
            host_ui_draw_button(ren, btn_vndb_sync,   "SYNC TO VNDB",      entry->vndb_id[0] != '\0', 0);

            if (vres_count > 0) {
                for (int i = 0; i < vres_count; ++i) {
                    SDL_Rect rr = { 48, 384 + i * 44, LIBRARY_W - 96, 38 };
                    bool is_sel = (i == vres_sel);
                    host_ui_fill_rect(ren, rr, is_sel ? 33 : 20, is_sel ? 52 : 28, is_sel ? 88 : 44, 255);
                    host_ui_outline_rect(ren, rr, 2, is_sel ? 96 : 51, is_sel ? 165 : 65, is_sel ? 250 : 85, 255);
                    char rline[180];
                    snprintf(rline, sizeof(rline), "[%s] %s (%d.%02d/10, ~%dh)",
                             vres[i].id, vres[i].title,
                             vres[i].rating_x100 / 100, vres[i].rating_x100 % 100,
                             vres[i].length_min / 60);
                    host_ui_draw_text(ren, rr.x + 14, rr.y + 11, 2, 240, 246, 255, rline, 70);
                }
            } else {
                host_ui_draw_text(ren, 48, 396, 2, 148, 163, 184,
                                  "TIP: FOR VNDB ACCOUNT LIST SYNC, CREATE A PERSONAL TOKEN AT vndb.org", 0);
                host_ui_draw_text(ren, 48, 428, 2, 125, 211, 252, g_token_path, 70);
            }

            if (status_msg[0]) {
                host_ui_draw_text(ren, 48, 666, 2, 251, 191, 36, status_msg, 74);
            }
        } else {
            /* Album tab */
            int total_pages = (album_count + ALBUM_PER_PAGE - 1) / ALBUM_PER_PAGE;
            if (total_pages < 1) total_pages = 1;
            char sub[180];
            snprintf(sub, sizeof(sub), "ALBUM: %s  |  %d SCREENSHOT(S)  |  PAGE %d/%d  |  USE SWITCH CAPTURE BTN",
                     album_source_name(album_src), album_count, album_page + 1, total_pages);
            host_ui_draw_text(ren, 48, 96, 2, 148, 163, 184, sub, 74);

            if (album_count == 0) {
                SDL_Rect box = { 48, 132, LIBRARY_W - 96, 468 };
                host_ui_fill_rect(ren, box, 20, 28, 44, 255);
                host_ui_outline_rect(ren, box, 2, 59, 130, 246, 255);
                host_ui_draw_text(ren, 84, 188, 3, 240, 246, 255, "NO SCREENSHOTS FOUND HERE YET", 0);
                host_ui_draw_text(ren, 84, 252, 2, 203, 213, 225,
                                  "1. PRESS THE SWITCH CAPTURE BUTTON WHILE PLAYING — IT AUTO-LINKS HERE.", 0);
                host_ui_draw_text(ren, 84, 294, 2, 203, 213, 225,
                                  "2. PRESS Y TO SWITCH BETWEEN THIS GAME, ALL VN SHOTS, AND SWITCH ALBUM.", 0);
                char sdir_hint[768];
                snprintf(sdir_hint, sizeof(sdir_hint), "ALBUM PATH: %s", g_switch_album_root);
                host_ui_draw_text(ren, 84, 356, 2, 125, 211, 252, sdir_hint, 68);
            } else {
                uint64_t now_tick = SDL_GetTicks64();
                int base_idx = album_page * ALBUM_PER_PAGE;
                for (int i = 0; i < ALBUM_PER_PAGE; ++i) {
                    int idx = base_idx + i;
                    if (idx >= album_count) break;
                    int col = i % ALBUM_COLS;
                    int row = i / ALBUM_COLS;
                    SDL_Rect card = {
                        alb_x0 + col * (alb_cw + alb_gx),
                        alb_y0 + row * (alb_ch + alb_gy),
                        alb_cw, alb_ch
                    };
                    bool is_sel = (idx == album_sel);
                    host_ui_fill_rect(ren, card, is_sel ? 33 : 20, is_sel ? 52 : 28, is_sel ? 88 : 44, 255);
                    host_ui_outline_rect(ren, card, is_sel ? 3 : 2,
                                         is_sel ? 96 : 51, is_sel ? 165 : 65, is_sel ? 250 : 85, 255);

                    SDL_Rect img_box = { card.x + 8, card.y + 8, card.w - 16, card.h - 36 };
                    host_ui_fill_rect(ren, img_box, 8, 12, 20, 255);
                    int tw = 0, th = 0;
                    SDL_Texture *tex = thumb_cache_get(ren, thumb_cache, album[idx].path, now_tick, &tw, &th);
                    if (tex) {
                        SDL_Rect dst = fit_aspect(tw, th, img_box);
                        SDL_RenderCopy(ren, tex, NULL, &dst);
                    } else {
                        host_ui_draw_text(ren, img_box.x + 110, img_box.y + 90, 2, 148, 163, 184, "NO PREVIEW", 0);
                    }
                    host_ui_draw_text(ren, card.x + 10, card.y + card.h - 22, 1,
                                      is_sel ? 255 : 203, is_sel ? 255 : 213, is_sel ? 255 : 225,
                                      album[idx].name, 44);
                }
            }

            if (status_msg[0]) {
                host_ui_draw_text(ren, 48, 616, 2, 251, 191, 36, status_msg, 74);
            }
            char src_btn[48];
            snprintf(src_btn, sizeof(src_btn), "Y: %s", album_source_name(album_src));
            host_ui_draw_button(ren, btn_alb_view, "A: VIEW", album_count > 0, 1);
            host_ui_draw_button(ren, btn_alb_src,  src_btn,   1, 0);
            host_ui_draw_button(ren, btn_alb_del,  "X: DELETE",
                                album_count > 0 && album && album[album_sel].deletable, 0);
            host_ui_draw_button(ren, btn_alb_prev, "L: PREV", album_page > 0, 0);
            host_ui_draw_button(ren, btn_alb_next, "R: NEXT",
                                (album_page + 1) * ALBUM_PER_PAGE < album_count, 0);
        }

        SDL_RenderPresent(ren);
    }

    if (viewer_tex) SDL_DestroyTexture(viewer_tex);
    thumb_cache_clear(thumb_cache);
    free(album);
    free(wt);
    library_save_db();
}
