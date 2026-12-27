#define _POSIX_C_SOURCE 200809L

#include "host_library.h"
#include "host_files.h"
#include "host_font.h"
#include "host_log.h"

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

typedef struct LibraryVndbResult {
    char id[24];
    char title[256];
    int length_min;
    int rating_x10;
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
    fprintf(fp, "# OpenBGI Switch Library v1\n");
    for (int i = 0; i < g_entry_count; ++i) {
        const LibraryEntry *e = &g_entries[i];
        char k[256], t[256], u[384];
        sanitize_tsv_field(e->game_key, k, sizeof(k));
        sanitize_tsv_field(e->vndb_title, t, sizeof(t));
        sanitize_tsv_field(e->walkthrough_url, u, sizeof(u));
        fprintf(fp, "%s\t%llu\t%u\t%s\t%s\t%s\t%d\t%d\t%d\t%s\n",
                k,
                (unsigned long long)e->total_seconds,
                (unsigned)e->sessions,
                e->last_played[0] ? e->last_played : "-",
                e->vndb_id[0] ? e->vndb_id : "-",
                t[0] ? t : "-",
                e->vndb_length_min,
                e->vndb_rating_x10,
                e->user_status,
                u[0] ? u : "-");
    }
    fclose(fp);
    (void)remove(g_lib_path);
    (void)rename(tmp_path, g_lib_path);
}

static void library_load_db(void) {
    g_entry_count = 0;
    FILE *fp = fopen(g_lib_path, "rb");
    if (!fp) return;
    char line[1200];
    while (fgets(line, sizeof(line), fp) != NULL && g_entry_count < LIBRARY_MAX_ENTRIES) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        char *cols[10];
        int nc = 0;
        char *p = line;
        while (nc < 10) {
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
        if (nc > 7) e->vndb_rating_x10 = atoi(cols[7]);
        if (nc > 8) e->user_status = atoi(cols[8]);
        if (nc > 9 && strcmp(cols[9], "-") != 0) copy_str(e->walkthrough_url, sizeof(e->walkthrough_url), cols[9]);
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
        snprintf(day_dir, sizeof(day_dir), "sdmc:/Nintendo/Album/%04d/%02d/%02d",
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
        album_scan_dir_rec("sdmc:/Nintendo/Album", 0, 0, items, &count, max_items);
    }
    if (count > 1) {
        qsort(items, (size_t)count, sizeof(AlbumItem), cmp_album_desc);
    }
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
    if (body) {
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

    if (method && strcmp(method, "POST") == 0) {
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
            } else if (*p == 'u' && p + 4 < obj_end) {
                if (j + 1 < cap) out[j++] = '?';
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
                 "{\"filters\":[\"id\",\"=\",\"%s\"],\"fields\":\"id,title,length_minutes,rating\",\"results\":%d}",
                 esc, max_out);
    } else {
        snprintf(body, sizeof(body),
                 "{\"filters\":[\"search\",\"=\",\"%s\"],\"fields\":\"id,title,length_minutes,rating\",\"results\":%d}",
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
            int lmin = 0, rat = 0;
            if (json_extract_int(o1, o2, "length_minutes", &lmin)) r.length_min = lmin;
            if (json_extract_int(o1, o2, "rating", &rat)) r.rating_x10 = (rat + 5) / 10;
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

static int parse_nookgaming_html_to_file(const char *html, const char *out_path) {
    const char *start = strstr(html, "entry-content");
    if (!start) start = strstr(html, "<article");
    if (!start) start = html;
    const char *end = strstr(start, "sharedaddy");
    if (!end) end = strstr(start, "</article>");
    if (!end) end = start + strlen(start);

    FILE *fp = fopen(out_path, "wb");
    if (!fp) return 0;

    int written = 0;
    const char *p = start;
    while (p < end && written < WT_MAX_LINES) {
        if (*p == '<') {
            int is_hdr = 0, is_item = 0;
            if ((p[1] == 'h' || p[1] == 'H') && (p[2] >= '2' && p[2] <= '4')) is_hdr = 1;
            else if ((p[1] == 'l' || p[1] == 'L') && (p[2] == 'i' || p[2] == 'I') && (p[3] == '>' || p[3] == ' ')) is_item = 1;
            else if ((p[1] == 'p' || p[1] == 'P') && (p[2] == '>' || p[2] == ' ')) is_item = 1;

            const char *gt = strchr(p, '>');
            if (!gt || gt >= end) break;
            p = gt + 1;
            if (!is_hdr && !is_item) continue;

            char buf[512];
            size_t j = 0;
            bool in_tag = false;
            while (p < end && j + 1 < sizeof(buf)) {
                if (*p == '<') {
                    if (p[1] == '/' &&
                        ((is_hdr && (p[2] == 'h' || p[2] == 'H')) ||
                         (is_item && (p[2] == 'l' || p[2] == 'L' || p[2] == 'p' || p[2] == 'P')))) {
                        const char *cl = strchr(p, '>');
                        p = cl ? cl + 1 : end;
                        break;
                    }
                    if (strncmp(p, "<br", 3) == 0) {
                        buf[j++] = '\n';
                    }
                    in_tag = true;
                } else if (*p == '>') {
                    in_tag = false;
                } else if (!in_tag) {
                    unsigned char c = (unsigned char)*p;
                    if (c == '\r' || c == '\t') c = ' ';
                    if (c >= 32 || c == '\n') buf[j++] = (char)c;
                }
                p++;
            }
            buf[j] = '\0';
            decode_html_entities(buf);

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

static int library_fetch_nookgaming(const char *search_title,
                                    const char *cache_path,
                                    char *url_out,
                                    size_t url_cap,
                                    char *msg_out,
                                    size_t msg_cap) {
    char qenc[256];
    url_encode_query(search_title, qenc, sizeof(qenc));
    char search_url[512];
    snprintf(search_url, sizeof(search_url), "https://www.nookgaming.com/?s=%s+walkthrough", qenc);

    char *html = NULL;
    long code = 0;
    if (!library_http_request(search_url, "GET", NULL, NULL, &html, &code, msg_out, msg_cap)) {
        return 0;
    }
    if (code < 200 || code >= 300 || !html) {
        free(html);
        snprintf(msg_out, msg_cap, "NOOKGAMING SEARCH HTTP %ld", code);
        return 0;
    }

    char found_url[384] = "";
    const char *p = html;
    while ((p = strstr(p, "https://www.nookgaming.com/")) != NULL) {
        const char *q = p;
        while (*q && *q != '"' && *q != '\'' && *q != '<' && *q != ' ') q++;
        size_t ulen = (size_t)(q - p);
        if (ulen > 32 && ulen < sizeof(found_url)) {
            char cand[384];
            memcpy(cand, p, ulen);
            cand[ulen] = '\0';
            if ((strstr(cand, "walkthrough") || strstr(cand, "guide")) &&
                !strstr(cand, "/tag/") && !strstr(cand, "/category/") && !strstr(cand, "?s=")) {
                copy_str(found_url, sizeof(found_url), cand);
                break;
            }
        }
        p = q;
    }
    free(html);

    if (!found_url[0]) {
        snprintf(msg_out, msg_cap, "NO GUIDE ON NOOKGAMING FOR '%s'", search_title);
        return 0;
    }

    char *guide_html = NULL;
    if (!library_http_request(found_url, "GET", NULL, NULL, &guide_html, &code, msg_out, msg_cap)) {
        return 0;
    }
    if (code < 200 || code >= 300 || !guide_html) {
        free(guide_html);
        snprintf(msg_out, msg_cap, "GUIDE FETCH HTTP %ld", code);
        return 0;
    }

    int lines = parse_nookgaming_html_to_file(guide_html, cache_path);
    free(guide_html);
    if (lines <= 0) {
        snprintf(msg_out, msg_cap, "FAILED TO PARSE GUIDE HTML");
        return 0;
    }
    if (url_out && url_cap > 0) copy_str(url_out, url_cap, found_url);
    snprintf(msg_out, msg_cap, "FETCHED %d LINES FROM NOOKGAMING!", lines);
    return lines;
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
    const SDL_Rect btn_wt_tick  = {  48, 644, 180, 52 };
    const SDL_Rect btn_wt_fetch = { 242, 644, 240, 52 };
    const SDL_Rect btn_wt_spoil = { 496, 644, 220, 52 };
    const SDL_Rect btn_wt_pgup  = { 730, 644, 110, 52 };
    const SDL_Rect btn_wt_pgdn  = { 852, 644, 110, 52 };

    /* VNDB tab buttons */
    const SDL_Rect btn_vndb_auto   = {  48, 304, 250, 52 };
    const SDL_Rect btn_vndb_kbd    = { 314, 304, 270, 52 };
    const SDL_Rect btn_vndb_status = { 600, 304, 260, 52 };
    const SDL_Rect btn_vndb_sync   = { 876, 304, 260, 52 };

    /* Album bottom buttons */
    const SDL_Rect btn_alb_view = {  48, 644, 180, 52 };
    const SDL_Rect btn_alb_src  = { 242, 644, 270, 52 };
    const SDL_Rect btn_alb_del  = { 526, 644, 180, 52 };
    const SDL_Rect btn_alb_prev = { 720, 644, 116, 52 };
    const SDL_Rect btn_alb_next = { 848, 644, 116, 52 };

    const int alb_x0 = 48;
    const int alb_y0 = 128;
    const int alb_cw = 376;
    const int alb_ch = 236;
    const int alb_gx = 28;
    const int alb_gy = 18;

    bool done = false;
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
                    if (b == SDL_CONTROLLER_BUTTON_DPAD_UP && wt_count > 0) {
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
#ifdef HAVE_LIBCURL
                        const char *q = entry->vndb_title[0] ? entry->vndb_title : game_key;
                        int n = library_fetch_nookgaming(q, cache_txt,
                                                         entry->walkthrough_url, sizeof(entry->walkthrough_url),
                                                         status_msg, sizeof(status_msg));
                        if (n > 0 && wt) {
                            wt_count = wt_load_file(cache_txt, wt, WT_MAX_LINES);
                            wt_load_checks(chk_path, wt, wt_count);
                            wt_sel = 0;
                            wt_scroll = 0;
                            copy_str(wt_source, sizeof(wt_source), "NOOKGAMING");
                            library_save_db();
                        }
#else
                        snprintf(status_msg, sizeof(status_msg), "BUILT WITHOUT LIBCURL");
#endif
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
                        entry->vndb_length_min = pick->length_min;
                        entry->vndb_rating_x10 = pick->rating_x10;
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
#ifdef HAVE_LIBCURL
                        const char *q = entry->vndb_title[0] ? entry->vndb_title : game_key;
                        int n = library_fetch_nookgaming(q, cache_txt,
                                                         entry->walkthrough_url, sizeof(entry->walkthrough_url),
                                                         status_msg, sizeof(status_msg));
                        if (n > 0 && wt) {
                            wt_count = wt_load_file(cache_txt, wt, WT_MAX_LINES);
                            wt_load_checks(chk_path, wt, wt_count);
                            wt_sel = 0;
                            wt_scroll = 0;
                            copy_str(wt_source, sizeof(wt_source), "NOOKGAMING");
                            library_save_db();
                        }
#else
                        snprintf(status_msg, sizeof(status_msg), "BUILT WITHOUT LIBCURL");
#endif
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
                            entry->vndb_length_min = pick->length_min;
                            entry->vndb_rating_x10 = pick->rating_x10;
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

        /* Stick navigation */
        if (pad_io && *pad_io && !album_viewer) {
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

            if (wt_count == 0) {
                SDL_Rect box = { 48, 132, LIBRARY_W - 96, 468 };
                host_ui_fill_rect(ren, box, 20, 28, 44, 255);
                host_ui_outline_rect(ren, box, 2, 59, 130, 246, 255);
                host_ui_draw_text(ren, 84, 178, 3, 240, 246, 255, "NO WALKTHROUGH LOADED YET", 0);
                host_ui_draw_text(ren, 84, 238, 2, 203, 213, 225,
                                  "1. PRESS X (OR TAP FETCH ONLINE) TO DOWNLOAD FROM NOOKGAMING.", 0);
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
            host_ui_draw_button(ren, btn_wt_tick,  "A: TICK",         wt_count > 0, 1);
            host_ui_draw_button(ren, btn_wt_fetch, "X: FETCH ONLINE", 1, 0);
            host_ui_draw_button(ren, btn_wt_spoil, show_spoilers ? "Y: HIDE SPOIL" : "Y: SHOW SPOIL", 1, show_spoilers);
            host_ui_draw_button(ren, btn_wt_pgup,  "L: UP",           wt_scroll > 0, 0);
            host_ui_draw_button(ren, btn_wt_pgdn,  "R: DN",           wt_scroll + wt_visible < wt_count, 0);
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
                snprintf(line3, sizeof(line3), "VNDB: https://vndb.org/%s  |  RATING: %d.%d/10",
                         entry->vndb_id, entry->vndb_rating_x10 / 10, entry->vndb_rating_x10 % 10);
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
            host_ui_draw_button(ren, btn_vndb_auto,   "X: AUTO-LINK VNDB", 1, 1);
            host_ui_draw_button(ren, btn_vndb_kbd,    "SEARCH (KEYBOARD)", 1, 0);
            host_ui_draw_button(ren, btn_vndb_status, st_btn,              1, 0);
            host_ui_draw_button(ren, btn_vndb_sync,   "SYNC TO VNDB",      entry->vndb_id[0] != '\0', 0);

            if (vres_count > 0) {
                for (int i = 0; i < vres_count; ++i) {
                    SDL_Rect rr = { 48, 384 + i * 44, LIBRARY_W - 96, 38 };
                    bool is_sel = (i == vres_sel);
                    host_ui_fill_rect(ren, rr, is_sel ? 33 : 20, is_sel ? 52 : 28, is_sel ? 88 : 44, 255);
                    host_ui_outline_rect(ren, rr, 2, is_sel ? 96 : 51, is_sel ? 165 : 65, is_sel ? 250 : 85, 255);
                    char rline[180];
                    snprintf(rline, sizeof(rline), "[%s] %s (%d.%d/10, ~%dh)",
                             vres[i].id, vres[i].title,
                             vres[i].rating_x10 / 10, vres[i].rating_x10 % 10,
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
                snprintf(sdir_hint, sizeof(sdir_hint), "SWITCH ALBUM: sdmc:/Nintendo/Album/");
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
