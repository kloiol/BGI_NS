#ifndef HOST_SETTINGS_H
#define HOST_SETTINGS_H

#include <stddef.h>
#include <stdint.h>
#include <SDL2/SDL.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum HostSidebarMode {
    SIDEBAR_MODE_COLOR = 0,
    SIDEBAR_MODE_BLUR  = 1
} HostSidebarMode;

typedef struct HostSettings {
    int show_perf_overlay;      /* 0 = off, 1 = FPS + frametime + graphs */
    int cursor_hide_ms;         /* 200 .. 5000 ms (default 800 ms) */
    int sidebar_mode;           /* SIDEBAR_MODE_COLOR or SIDEBAR_MODE_BLUR */
    float wheel_hue;            /* 0.0 .. 360.0 degrees */
    float wheel_sat;            /* 0.0 .. 1.0 */
    float wheel_val;            /* 0.0 .. 1.0 */
    uint8_t sidebar_r;          /* derived RGB */
    uint8_t sidebar_g;
    uint8_t sidebar_b;
    int blur_strength;          /* 1 .. 15 (Gaussian StDev strength, default 6) */
} HostSettings;

void host_settings_defaults(HostSettings *s);
void host_settings_sync_rgb(HostSettings *s);
void host_settings_load(HostSettings *s, const char *nro_dir);
void host_settings_save(const HostSettings *s, const char *nro_dir);

/* True separable 2-pass Gaussian blur on an ARGB8888 pixel buffer. */
void host_gaussian_blur_argb(const uint32_t *src, uint32_t *dst, uint32_t *tmp,
                             int w, int h, float sigma);

/* Opens the interactive touchscreen + controller Settings menu. */
void host_settings_run_ui(SDL_Renderer *ren,
                          SDL_GameController **pad_io,
                          SDL_JoystickID *pad_id_io,
                          HostSettings *settings,
                          const char *nro_dir);

#ifdef __cplusplus
}
#endif

#endif /* HOST_SETTINGS_H */
