#define _POSIX_C_SOURCE 200809L

#include "host_files.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void ensure_trailing_slash(char *buf, size_t cap) {
    size_t len = strlen(buf);
    if (len > 0 && buf[len - 1] != '/' && len + 1 < cap) {
        buf[len] = '/';
        buf[len + 1] = '\0';
    }
}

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

static int ci_eq(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static int wildcard_match_ci(const char *pat, const char *str) {
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') ++pat;
            if (!*pat) return 1;
            while (*str) {
                if (wildcard_match_ci(pat, str)) return 1;
                ++str;
            }
            return 0;
        }
        if (!*str) return 0;
        if (*pat != '?' && tolower((unsigned char)*pat) != tolower((unsigned char)*str)) {
            return 0;
        }
        ++pat;
        ++str;
    }
    return *str == '\0';
}


/* Lightweight directory listing cache to prevent FAT32 opendir() storms
 * when OpenBGI probes save slots or opens menus. */
#define DIR_CACHE_MAX_DIRS 16
#define DIR_CACHE_MAX_ENTS 512

typedef struct DirCacheSlot {
    char dir_path[512];
    char names[DIR_CACHE_MAX_ENTS][128];
    int count;
    uint32_t stamp;
} DirCacheSlot;

static DirCacheSlot g_dir_cache[DIR_CACHE_MAX_DIRS];
static uint32_t g_dir_cache_clock = 1;

static void dir_cache_clear(void) {
    for (int i = 0; i < DIR_CACHE_MAX_DIRS; ++i) {
        g_dir_cache[i].dir_path[0] = '\0';
        g_dir_cache[i].count = 0;
        g_dir_cache[i].stamp = 0;
    }
}

static int dir_cache_lookup_ci(const char *dir_path, const char *seg, char *out_name, size_t out_cap) {
    int slot_idx = -1;
    for (int i = 0; i < DIR_CACHE_MAX_DIRS; ++i) {
        if (g_dir_cache[i].dir_path[0] != '\0' && strcmp(g_dir_cache[i].dir_path, dir_path) == 0) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx < 0) {
        /* Evict oldest or empty slot */
        uint32_t best = 0xFFFFFFFFu;
        slot_idx = 0;
        for (int i = 0; i < DIR_CACHE_MAX_DIRS; ++i) {
            if (g_dir_cache[i].dir_path[0] == '\0') {
                slot_idx = i;
                break;
            }
            if (g_dir_cache[i].stamp < best) {
                best = g_dir_cache[i].stamp;
                slot_idx = i;
            }
        }
        DirCacheSlot *sl = &g_dir_cache[slot_idx];
        copy_str(sl->dir_path, sizeof(sl->dir_path), dir_path);
        sl->count = 0;
        DIR *d = opendir(dir_path);
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL && sl->count < DIR_CACHE_MAX_ENTS) {
                if (ent->d_name[0] == '.' &&
                    (ent->d_name[1] == '\0' || (ent->d_name[1] == '.' && ent->d_name[2] == '\0'))) {
                    continue;
                }
                copy_str(sl->names[sl->count], sizeof(sl->names[0]), ent->d_name);
                sl->count++;
            }
            closedir(d);
        }
    }
    DirCacheSlot *sl = &g_dir_cache[slot_idx];
    sl->stamp = g_dir_cache_clock++;
    for (int i = 0; i < sl->count; ++i) {
        if (ci_eq(sl->names[i], seg)) {
            copy_str(out_name, out_cap, sl->names[i]);
            return 1;
        }
    }
    return 0;
}

static void mkdir_p(const char *path) {
    char tmp[1024];
    copy_str(tmp, sizeof(tmp), path);
    size_t len = strlen(tmp);
    if (len == 0) return;
    if (tmp[len - 1] == '/') tmp[len - 1] = '\0';
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0755);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0755);
}

/*
 * Resolves a BGI game path (e.g. "C:\data\sys.arc" or "data\sys.arc")
 * to a native path under ctx->game_dir, performing case-insensitive segment lookup.
 */
static int resolve_game_path(const HostFilesCtx *ctx, const char *gpath, char *out, size_t cap) {
    if (!ctx || !gpath || !out || cap == 0) return 0;

    char norm[1024];
    const char *p = gpath;
    int is_abs = 0;

    if (isalpha((unsigned char)p[0]) && p[1] == ':') {
        p += 2;
        if (*p == '\\' || *p == '/') ++p;
        is_abs = 1;
    } else if (*p == '\\' || *p == '/') {
        ++p;
        is_abs = 1;
    }

    if (!is_abs && ctx->current_rel[0] != '\0') {
        snprintf(norm, sizeof(norm), "%s/%s", ctx->current_rel, p);
    } else {
        copy_str(norm, sizeof(norm), p);
    }

    for (char *c = norm; *c; ++c) {
        if (*c == '\\') *c = '/';
    }

    copy_str(out, cap, ctx->game_dir);
    size_t base_len = strlen(out);
    if (base_len > 0 && out[base_len - 1] == '/') {
        out[base_len - 1] = '\0';
    }

    char *seg = norm;
    while (*seg) {
        while (*seg == '/') ++seg;
        if (!*seg) break;

        char *slash = strchr(seg, '/');
        if (slash) *slash = '\0';

        if (strcmp(seg, ".") == 0) {
            /* skip */
        } else if (strcmp(seg, "..") == 0) {
            char *last = strrchr(out, '/');
            if (last && (size_t)(last - out) >= strlen(ctx->game_dir) - 1) {
                *last = '\0';
            }
        } else {
            char candidate[1024];
            snprintf(candidate, sizeof(candidate), "%s/%s", out, seg);
            struct stat st;
            if (stat(candidate, &st) == 0) {
                copy_str(out, cap, candidate);
            } else {
                /* Cached case-insensitive lookup inside current directory */
                char matched[128];
                if (dir_cache_lookup_ci(out, seg, matched, sizeof(matched))) {
                    snprintf(candidate, sizeof(candidate), "%s/%s", out, matched);
                    copy_str(out, cap, candidate);
                } else {
                    copy_str(out, cap, candidate);
                }
            }
        }

        if (!slash) break;
        seg = slash + 1;
    }
    return 1;
}

static void *open_native_mode(const char *path, int mode) {
    if (!path) return NULL;
    struct stat st;
    int existed = (stat(path, &st) == 0);
    if (existed && S_ISDIR(st.st_mode)) return NULL;

    FILE *f = NULL;
    if (mode == OPENBGI_OPEN_READ) {
        f = fopen(path, "rb");
    } else if (mode == OPENBGI_OPEN_CREATE) {
        f = fopen(path, "w+b");
        if (f && !existed) dir_cache_clear();
    } else if (mode == OPENBGI_OPEN_WRITE) {
        f = fopen(path, "r+b");
        if (!f) {
            f = fopen(path, "w+b");
            if (f) dir_cache_clear();
        }
    }
    if (f) {
        (void)setvbuf(f, NULL, _IOFBF, 65536);
    }
    return f;
}

static void *fs_open(void *user, const char *path, int mode) {
    char native[1024];
    if (!resolve_game_path((const HostFilesCtx *)user, path, native, sizeof(native))) return NULL;
    return open_native_mode(native, mode);
}

static void fs_close(void *user, void *f) {
    (void)user;
    if (f) fclose((FILE *)f);
}

static uint32_t fs_read(void *user, void *f, void *buf, uint32_t n) {
    (void)user;
    if (!f || !buf || n == 0) return 0;
    return (uint32_t)fread(buf, 1, n, (FILE *)f);
}

static uint32_t fs_write(void *user, void *f, const void *buf, uint32_t n) {
    (void)user;
    if (!f || !buf || n == 0) return 0;
    return (uint32_t)fwrite(buf, 1, n, (FILE *)f);
}

static int fs_seek(void *user, void *f, uint64_t pos) {
    (void)user;
    if (!f) return 0;
    return fseeko((FILE *)f, (off_t)pos, SEEK_SET) == 0 ? 1 : 0;
}

static uint64_t fs_length(void *user, void *f) {
    (void)user;
    if (!f) return 0;
    FILE *fp = (FILE *)f;
    off_t cur = ftello(fp);
    if (fseeko(fp, 0, SEEK_END) != 0) return 0;
    off_t end = ftello(fp);
    (void)fseeko(fp, cur, SEEK_SET);
    return end > 0 ? (uint64_t)end : 0;
}

static int fs_get_time(void *user, void *f, uint32_t *lo, uint32_t *hi) {
    (void)user;
    if (!f || !lo || !hi) return 0;
    struct stat st;
    if (fstat(fileno((FILE *)f), &st) != 0) return 0;
    uint64_t ft = ((uint64_t)st.st_mtime + 11644473600ULL) * 10000000ULL;
    *lo = (uint32_t)(ft & 0xFFFFFFFFULL);
    *hi = (uint32_t)(ft >> 32);
    return 1;
}

static int fs_set_time(void *user, void *f, uint32_t lo, uint32_t hi) {
    (void)user;
    (void)f;
    (void)lo;
    (void)hi;
    return 1;
}

static uint32_t fs_attrs(void *user, const char *path) {
    char native[1024];
    if (!resolve_game_path((const HostFilesCtx *)user, path, native, sizeof(native))) {
        return OPENBGI_INVALID_ATTRS;
    }
    struct stat st;
    if (stat(native, &st) != 0) return OPENBGI_INVALID_ATTRS;
    if (S_ISDIR(st.st_mode)) return OPENBGI_ATTR_DIRECTORY;
    return OPENBGI_ATTR_NORMAL;
}

static int fs_set_attrs(void *user, const char *path, uint32_t attrs) {
    (void)user;
    (void)path;
    (void)attrs;
    return 1;
}

static int fs_remove(void *user, const char *path) {
    char native[1024];
    if (!resolve_game_path((const HostFilesCtx *)user, path, native, sizeof(native))) return 0;
    if (unlink(native) == 0) { dir_cache_clear(); return 1; } return 0;
}

static int fs_move(void *user, const char *from, const char *to) {
    char nf[1024], nt[1024];
    if (!resolve_game_path((const HostFilesCtx *)user, from, nf, sizeof(nf))) return 0;
    if (!resolve_game_path((const HostFilesCtx *)user, to, nt, sizeof(nt))) return 0;
    if (rename(nf, nt) == 0) { dir_cache_clear(); return 1; } return 0;
}

static int fs_copy(void *user, const char *from, const char *to, int fail_if_exists) {
    char nf[1024], nt[1024];
    if (!resolve_game_path((const HostFilesCtx *)user, from, nf, sizeof(nf))) return 0;
    if (!resolve_game_path((const HostFilesCtx *)user, to, nt, sizeof(nt))) return 0;
    if (fail_if_exists) {
        struct stat st;
        if (stat(nt, &st) == 0) return 0;
    }
    FILE *in = fopen(nf, "rb");
    if (!in) return 0;
    FILE *out = fopen(nt, "wb");
    if (!out) {
        fclose(in);
        return 0;
    }
    uint8_t buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            fclose(in);
            fclose(out);
            return 0;
        }
    }
    fclose(in);
    fclose(out);
    return 1;
}

static int fs_make_dir(void *user, const char *path) {
    char native[1024];
    if (!resolve_game_path((const HostFilesCtx *)user, path, native, sizeof(native))) return 0;
    if (mkdir(native, 0755) == 0) { dir_cache_clear(); return 1; } return 0;
}

static int fs_remove_dir(void *user, const char *path) {
    char native[1024];
    if (!resolve_game_path((const HostFilesCtx *)user, path, native, sizeof(native))) return 0;
    if (rmdir(native) == 0) { dir_cache_clear(); return 1; } return 0;
}

typedef struct FindHandle {
    DIR *dir;
    char dir_path[1024];
    char pattern[260];
} FindHandle;

static int fs_find_next(void *user, void *handle, OpenBGI_FindData_t *out) {
    (void)user;
    FindHandle *fh = (FindHandle *)handle;
    if (!fh || !fh->dir || !out) return 0;
    struct dirent *ent;
    while ((ent = readdir(fh->dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (!wildcard_match_ci(fh->pattern, ent->d_name)) continue;
        char full[1280];
        snprintf(full, sizeof(full), "%s/%s", fh->dir_path, ent->d_name);
        struct stat st;
        out->attrs = (stat(full, &st) == 0 && S_ISDIR(st.st_mode))
                         ? OPENBGI_ATTR_DIRECTORY
                         : OPENBGI_ATTR_NORMAL;
        copy_str(out->name, sizeof(out->name), ent->d_name);
        return 1;
    }
    return 0;
}

static void *fs_find_first(void *user, const char *pattern, OpenBGI_FindData_t *out) {
    if (!pattern || !out) return NULL;
    char native[1024];
    if (!resolve_game_path((const HostFilesCtx *)user, pattern, native, sizeof(native))) return NULL;

    char *slash = strrchr(native, '/');
    if (!slash) return NULL;

    FindHandle *fh = (FindHandle *)calloc(1, sizeof(*fh));
    if (!fh) return NULL;

    *slash = '\0';
    copy_str(fh->dir_path, sizeof(fh->dir_path), native);
    copy_str(fh->pattern, sizeof(fh->pattern), slash + 1);
    fh->dir = opendir(fh->dir_path);
    if (!fh->dir) {
        free(fh);
        return NULL;
    }
    if (!fs_find_next(user, fh, out)) {
        closedir(fh->dir);
        free(fh);
        return NULL;
    }
    return fh;
}

static void fs_find_close(void *user, void *handle) {
    (void)user;
    FindHandle *fh = (FindHandle *)handle;
    if (!fh) return;
    if (fh->dir) closedir(fh->dir);
    free(fh);
}

static int fs_set_current_dir(void *user, const char *dir) {
    HostFilesCtx *ctx = (HostFilesCtx *)user;
    if (!ctx || !dir) return 0;
    const char *p = dir;
    if (isalpha((unsigned char)p[0]) && p[1] == ':') {
        p += 2;
        if (*p == '\\' || *p == '/') ++p;
    }
    copy_str(ctx->current_rel, sizeof(ctx->current_rel), p);
    for (char *c = ctx->current_rel; *c; ++c) {
        if (*c == '\\') *c = '/';
    }
    return 1;
}

static void fs_exe_dir(void *user, char *buf, size_t n) {
    (void)user;
    copy_str(buf, n, "C:\\");
}

static uint32_t fs_drive_type(void *user, const char *root) {
    (void)user;
    if (root && tolower((unsigned char)root[0]) == 'c') return OPENBGI_DRIVE_FIXED;
    return OPENBGI_DRIVE_NO_ROOT;
}

static uint32_t fs_logical_drives(void *user, char *buf, uint32_t n) {
    (void)user;
    const char drives[] = "C:\\\0";
    if (buf && n >= 5) {
        memcpy(buf, drives, 5);
    }
    return 4;
}

static int fs_volume_ready(void *user, const char *root) {
    (void)user;
    return (root && tolower((unsigned char)root[0]) == 'c') ? 1 : 0;
}

static int fs_media_present(void *user, char drive) {
    (void)user;
    (void)drive;
    return 0;
}

static int fs_special_folder(void *user, int csidl, char *buf, size_t n) {
    (void)user;
    (void)csidl;
    copy_str(buf, n, "C:\\");
    return 1;
}

static int fs_windows_dir(void *user, char *buf, size_t n) {
    (void)user;
    copy_str(buf, n, "C:\\Windows");
    return 1;
}

static void *fs_native_open(void *user, const char *path, int mode) {
    (void)user;
    return open_native_mode(path, mode);
}

static int fs_native_stat(void *user, const char *path, OpenBGI_NativeStat_t *out) {
    (void)user;
    if (!path) return OPENBGI_NATIVE_NONE;
    struct stat st;
    if (stat(path, &st) != 0) return OPENBGI_NATIVE_NONE;
    if (out) {
        out->size = (uint64_t)st.st_size;
        out->mtime = (int64_t)st.st_mtime * 1000LL;
    }
    return S_ISDIR(st.st_mode) ? OPENBGI_NATIVE_DIR : OPENBGI_NATIVE_FILE;
}

static int fs_native_mkdir(void *user, const char *path) {
    (void)user;
    if (!path) return 0;
    if (mkdir(path, 0755) == 0 || errno == EEXIST) return 1;
    return 0;
}

static int fs_native_remove(void *user, const char *path) {
    (void)user;
    if (!path) return 0;
    return unlink(path) == 0 ? 1 : 0;
}

static int fs_native_list(void *user,
                          const char *dir,
                          void (*fn)(void *ctx, const char *name, int isDir),
                          void *ctx) {
    (void)user;
    if (!dir) return -1;
    DIR *d = opendir(dir);
    if (!d) return -1;
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char full[1024];
        snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name);
        struct stat st;
        int is_dir = (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
        if (fn) fn(ctx, ent->d_name, is_dir);
        count++;
    }
    closedir(d);
    return count;
}

static void fs_native_absolute(void *user, const char *path, char *out, size_t n) {
    (void)user;
    copy_str(out, n, path);
}

static void fs_game_dir(void *user, char *buf, size_t n) {
    const HostFilesCtx *ctx = (const HostFilesCtx *)user;
    copy_str(buf, n, ctx ? ctx->game_dir : "");
}

static int fs_set_game_dir(void *user, const char *dir) {
    HostFilesCtx *ctx = (HostFilesCtx *)user;
    if (!ctx || !dir) return 0;
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
    copy_str(ctx->game_dir, sizeof(ctx->game_dir), dir);
    ensure_trailing_slash(ctx->game_dir, sizeof(ctx->game_dir));
    ctx->current_rel[0] = '\0';
    return 1;
}

static void fs_user_data_dir(void *user, char *buf, size_t n) {
    const HostFilesCtx *ctx = (const HostFilesCtx *)user;
    if (!ctx) {
        copy_str(buf, n, "");
        return;
    }
    mkdir_p(ctx->user_data_dir);
    dir_cache_clear();
    copy_str(buf, n, ctx->user_data_dir);
}

static void fs_binary_dir(void *user, char *buf, size_t n) {
    const HostFilesCtx *ctx = (const HostFilesCtx *)user;
    copy_str(buf, n, ctx ? ctx->binary_dir : "");
}

static int fs_native_writable(void *user, const char *path) {
    (void)user;
    return (path && access(path, W_OK) == 0) ? 1 : 0;
}

void host_files_init(HostFilesCtx *ctx,
                     const char *binary_dir,
                     const char *user_data_dir,
                     const char *initial_game_dir) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    copy_str(ctx->binary_dir, sizeof(ctx->binary_dir), binary_dir);
    copy_str(ctx->user_data_dir, sizeof(ctx->user_data_dir), user_data_dir);
    copy_str(ctx->game_dir, sizeof(ctx->game_dir), initial_game_dir);
    ensure_trailing_slash(ctx->binary_dir, sizeof(ctx->binary_dir));
    ensure_trailing_slash(ctx->user_data_dir, sizeof(ctx->user_data_dir));
    ensure_trailing_slash(ctx->game_dir, sizeof(ctx->game_dir));
    mkdir_p(ctx->user_data_dir);
}

void host_files_fill_table(OpenBGI_Files_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->size = (uint32_t)sizeof(*out);
    out->open = fs_open;
    out->close = fs_close;
    out->read = fs_read;
    out->write = fs_write;
    out->seek = fs_seek;
    out->length = fs_length;
    out->getTime = fs_get_time;
    out->setTime = fs_set_time;
    out->attrs = fs_attrs;
    out->setAttrs = fs_set_attrs;
    out->remove = fs_remove;
    out->move = fs_move;
    out->copy = fs_copy;
    out->makeDir = fs_make_dir;
    out->removeDir = fs_remove_dir;
    out->findFirst = fs_find_first;
    out->findNext = fs_find_next;
    out->findClose = fs_find_close;
    out->setCurrentDir = fs_set_current_dir;
    out->exeDir = fs_exe_dir;
    out->driveType = fs_drive_type;
    out->logicalDrives = fs_logical_drives;
    out->volumeReady = fs_volume_ready;
    out->mediaPresent = fs_media_present;
    out->specialFolder = fs_special_folder;
    out->windowsDir = fs_windows_dir;

    out->nativeSep = '/';
    out->nativeSjis = 0;
    out->nativeOpen = fs_native_open;
    out->nativeStat = fs_native_stat;
    out->nativeMkdir = fs_native_mkdir;
    out->nativeRemove = fs_native_remove;
    out->nativeList = fs_native_list;
    out->nativeAbsolute = fs_native_absolute;
    out->gameDir = fs_game_dir;
    out->setGameDir = fs_set_game_dir;
    out->userDataDir = fs_user_data_dir;
    out->binaryDir = fs_binary_dir;
    out->nativeWritable = fs_native_writable;
}

static int has_ext_ci(const char *name, const char *ext) {
    size_t nl = strlen(name), el = strlen(ext);
    if (nl < el) return 0;
    return ci_eq(name + (nl - el), ext);
}


int host_files_ensure_dir(const char *path) {
    if (!path || path[0] == '\0') return 0;
    mkdir_p(path);
    struct stat st;
    return (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
}

static int ci_cmp(const char *a, const char *b) {
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        ++a;
        ++b;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static int cmp_game_entries(const void *pa, const void *pb) {
    const HostGameEntry *a = (const HostGameEntry *)pa;
    const HostGameEntry *b = (const HostGameEntry *)pb;
    return ci_cmp(a->name, b->name);
}

int host_files_list_games(const char *games_root, HostGameEntry *out, int max_entries) {
    if (!games_root || !out || max_entries <= 0) return 0;
    DIR *d = opendir(games_root);
    if (!d) return 0;

    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < max_entries) {
        if (ent->d_name[0] == '.') continue;
        char full[1024];
        snprintf(full, sizeof(full), "%s/%s", games_root, ent->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        int is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
        if (is_dir || has_ext_ci(ent->d_name, ".zip") || has_ext_ci(ent->d_name, ".iso")) {
            copy_str(out[count].name, sizeof(out[count].name), ent->d_name);
            copy_str(out[count].path, sizeof(out[count].path), full);
            out[count].is_dir = is_dir;
            count++;
        }
    }
    closedir(d);

    if (count > 1) {
        qsort(out, (size_t)count, sizeof(HostGameEntry), cmp_game_entries);
    }
    return count;
}

int host_files_find_first_game(const char *games_root, char *out_path, size_t out_size) {
    if (!games_root || !out_path || out_size == 0) return 0;
    out_path[0] = '\0';
    DIR *d = opendir(games_root);
    if (!d) return 0;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char full[1024];
        snprintf(full, sizeof(full), "%s/%s", games_root, ent->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode) || has_ext_ci(ent->d_name, ".zip") || has_ext_ci(ent->d_name, ".iso")) {
            copy_str(out_path, out_size, full);
            closedir(d);
            return 1;
        }
    }
    closedir(d);
    return 0;
}
