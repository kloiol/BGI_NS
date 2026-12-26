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

void host_files_init(HostFilesCtx *ctx,
                     const char *binary_dir,
                     const char *user_data_dir,
                     const char *initial_game_dir);

/* Populates OpenBGI_Files_t table pointing at POSIX / sdmc:/ implementations. */
void host_files_fill_table(OpenBGI_Files_t *out);

/* Scans games_root (e.g. sdmc:/switch/openbgi/games) for the first directory, .zip, or .iso. */
int host_files_find_first_game(const char *games_root, char *out_path, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* HOST_FILES_H */
