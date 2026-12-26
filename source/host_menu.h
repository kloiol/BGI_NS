#ifndef HOST_MENU_H
#define HOST_MENU_H

#include <stddef.h>
#include <SDL2/SDL.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum HostMenuAction {
    HOST_MENU_EXIT = 0,
    HOST_MENU_LAUNCH = 1
} HostMenuAction;

/*
 * Displays the touch-friendly + controller-friendly game picker menu.
 * Scans games_dir, allows tapping a game to launch, refreshing the list,
 * or exiting to hbmenu.
 *
 * If HOST_MENU_LAUNCH is returned, out_game_path receives the selected game path.
 */
HostMenuAction host_menu_run(SDL_Renderer *ren,
                             SDL_GameController **pad_io,
                             SDL_JoystickID *pad_id_io,
                             const char *games_dir,
                             int is_full_ram,
                             const char *status_banner,
                             char *out_game_path,
                             size_t out_game_path_size);

#ifdef __cplusplus
}
#endif

#endif /* HOST_MENU_H */
