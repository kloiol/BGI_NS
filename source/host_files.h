#ifndef HOST_FILES_H
#define HOST_FILES_H

#include <stddef.h>
#include "openbgi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct HostFilesCtx {
    char binary_dir[512];
    char user_data_dir[512];
    char game_dir[512];
    char current_rel[512];
} HostFilesCtx;

typedef struct HostGameEntry {
    char name[256];
    char path[1024];
    int is_dir;
} HostGameEntry;

void host_files_init(HostFilesCtx *ctx,
                     const char *binary_dir,
                     const char *user_data_dir,
                     const char *initial_game_dir);

/* Recursively creates directory path (including sdmc:/... paths). Returns 1 if exists/created. */
int host_files_ensure_dir(const char *path);

/* Populates OpenBGI_Files_t table pointing at POSIX / sdmc:/ implementations. */
void host_files_fill_table(OpenBGI_Files_t *out);

/* Lists all game folders, .zip, and .iso files in games_root, sorted alphabetically. */
int host_files_list_games(const char *games_root, HostGameEntry *out, int max_entries);

/* Scans games_root for the first directory, .zip, or .iso. */
int host_files_find_first_game(const char *games_root, char *out_path, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* HOST_FILES_H */
