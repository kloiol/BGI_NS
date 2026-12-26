#ifndef HOST_FONT_H
#define HOST_FONT_H

#include <stdint.h>
#include <SDL2/SDL.h>

#ifdef __cplusplus
extern "C" {
#endif

void host_ui_shutdown_font(void);

void host_ui_fill_rect(SDL_Renderer *ren, SDL_Rect r,
                       uint8_t cr, uint8_t cg, uint8_t cb, uint8_t ca);

void host_ui_outline_rect(SDL_Renderer *ren, SDL_Rect r, int thickness,
                          uint8_t cr, uint8_t cg, uint8_t cb, uint8_t ca);

int host_ui_point_in_rect(int x, int y, SDL_Rect r);

void host_ui_draw_text(SDL_Renderer *ren, int x, int y, int scale,
                       uint8_t r, uint8_t g, uint8_t b,
                       const char *text, int max_chars);

int host_ui_measure_text_px(const char *text, int scale, int max_chars);

void host_ui_draw_button(SDL_Renderer *ren, SDL_Rect r, const char *label,
                         int enabled, int primary);

#ifdef __cplusplus
}
#endif

#endif /* HOST_FONT_H */
