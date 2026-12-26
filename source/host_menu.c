#define _POSIX_C_SOURCE 200809L

#include "host_menu.h"
#include "host_files.h"
#include "host_log.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <switch.h>

#define MENU_W 1280
#define MENU_H 720
#define MAX_GAMES 128
#define VISIBLE_ROWS 6

/* Compact 8x8 monochrome bitmap font for ASCII 32..126 (8 bytes/glyph, MSB = left pixel). */
static const uint8_t FONT8X8[95][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* ' ' */
    {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, /* '!' */
    {0x66,0x66,0x24,0x00,0x00,0x00,0x00,0x00}, /* '"' */
    {0x6C,0x6C,0xFE,0x6C,0xFE,0x6C,0x6C,0x00}, /* '#' */
    {0x18,0x3E,0x60,0x3C,0x06,0x7C,0x18,0x00}, /* '$' */
    {0x00,0xC6,0xCC,0x18,0x30,0x66,0xC6,0x00}, /* '%' */
    {0x38,0x6C,0x38,0x76,0xDC,0xCC,0x76,0x00}, /* '&' */
    {0x18,0x18,0x30,0x00,0x00,0x00,0x00,0x00}, /* single-quote */
    {0x0C,0x18,0x30,0x30,0x30,0x18,0x0C,0x00}, /* '(' */
    {0x30,0x18,0x0C,0x0C,0x0C,0x18,0x30,0x00}, /* ')' */
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, /* '*' */
    {0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00}, /* '+' */
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x30}, /* ',' */
    {0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00}, /* '-' */
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00}, /* '.' */
    {0x06,0x0C,0x18,0x30,0x60,0xC0,0x80,0x00}, /* '/' */
    {0x7C,0xC6,0xCE,0xDE,0xF6,0xE6,0x7C,0x00}, /* '0' */
    {0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0x00}, /* '1' */
    {0x7C,0xC6,0x06,0x1C,0x30,0x66,0xFE,0x00}, /* '2' */
    {0x7C,0xC6,0x06,0x3C,0x06,0xC6,0x7C,0x00}, /* '3' */
    {0x1C,0x3C,0x6C,0xCC,0xFE,0x0C,0x1E,0x00}, /* '4' */
    {0xFE,0xC0,0xFC,0x06,0x06,0xC6,0x7C,0x00}, /* '5' */
    {0x38,0x60,0xC0,0xFC,0xC6,0xC6,0x7C,0x00}, /* '6' */
    {0xFE,0xC6,0x0C,0x18,0x30,0x30,0x30,0x00}, /* '7' */
    {0x7C,0xC6,0xC6,0x7C,0xC6,0xC6,0x7C,0x00}, /* '8' */
    {0x7C,0xC6,0xC6,0x7E,0x06,0x0C,0x78,0x00}, /* '9' */
    {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x00}, /* ':' */
    {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x30}, /* ';' */
    {0x0C,0x18,0x30,0x60,0x30,0x18,0x0C,0x00}, /* '<' */
    {0x00,0x00,0x7E,0x00,0x00,0x7E,0x00,0x00}, /* '=' */
    {0x60,0x30,0x18,0x0C,0x18,0x30,0x60,0x00}, /* '>' */
    {0x7C,0xC6,0x0C,0x18,0x18,0x00,0x18,0x00}, /* '?' */
    {0x7C,0xC6,0xDE,0xDE,0xDE,0xC0,0x78,0x00}, /* '@' */
    {0x38,0x6C,0xC6,0xFE,0xC6,0xC6,0xC6,0x00}, /* 'A' */
    {0xFC,0x66,0x66,0x7C,0x66,0x66,0xFC,0x00}, /* 'B' */
    {0x3C,0x66,0xC0,0xC0,0xC0,0x66,0x3C,0x00}, /* 'C' */
    {0xF8,0x6C,0x66,0x66,0x66,0x6C,0xF8,0x00}, /* 'D' */
    {0xFE,0x62,0x68,0x78,0x68,0x62,0xFE,0x00}, /* 'E' */
    {0xFE,0x62,0x68,0x78,0x68,0x60,0xF0,0x00}, /* 'F' */
    {0x3C,0x66,0xC0,0xC0,0xCE,0x66,0x3E,0x00}, /* 'G' */
    {0xC6,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0x00}, /* 'H' */
    {0x3C,0x18,0x18,0x18,0x18,0x18,0x3C,0x00}, /* 'I' */
    {0x1E,0x0C,0x0C,0x0C,0xCC,0xCC,0x78,0x00}, /* 'J' */
    {0xE6,0x66,0x6C,0x78,0x6C,0x66,0xE6,0x00}, /* 'K' */
    {0xF0,0x60,0x60,0x60,0x62,0x66,0xFE,0x00}, /* 'L' */
    {0xC6,0xEE,0xFE,0xFE,0xD6,0xC6,0xC6,0x00}, /* 'M' */
    {0xC6,0xE6,0xF6,0xDE,0xCE,0xC6,0xC6,0x00}, /* 'N' */
    {0x38,0x6C,0xC6,0xC6,0xC6,0x6C,0x38,0x00}, /* 'O' */
    {0xFC,0x66,0x66,0x7C,0x60,0x60,0xF0,0x00}, /* 'P' */
    {0x78,0xCC,0xCC,0xCC,0xDC,0x78,0x1C,0x00}, /* 'Q' */
    {0xFC,0x66,0x66,0x7C,0x6C,0x66,0xE6,0x00}, /* 'R' */
    {0x7C,0xC6,0x60,0x38,0x0C,0xC6,0x7C,0x00}, /* 'S' */
    {0x7E,0x5A,0x18,0x18,0x18,0x18,0x3C,0x00}, /* 'T' */
    {0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00}, /* 'U' */
    {0xC6,0xC6,0xC6,0xC6,0x6C,0x38,0x10,0x00}, /* 'V' */
    {0xC6,0xC6,0xC6,0xD6,0xFE,0xEE,0xC6,0x00}, /* 'W' */
    {0xC6,0x6C,0x38,0x38,0x6C,0xC6,0xC6,0x00}, /* 'X' */
    {0x66,0x66,0x66,0x3C,0x18,0x18,0x3C,0x00}, /* 'Y' */
    {0xFE,0xC6,0x8C,0x18,0x32,0x66,0xFE,0x00}, /* 'Z' */
    {0x3C,0x30,0x30,0x30,0x30,0x30,0x3C,0x00}, /* '[' */
    {0xC0,0x60,0x30,0x18,0x0C,0x06,0x02,0x00}, /* backslash */
    {0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00}, /* ']' */
    {0x10,0x38,0x6C,0xC6,0x00,0x00,0x00,0x00}, /* '^' */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF}, /* '_' */
    {0x30,0x18,0x0C,0x00,0x00,0x00,0x00,0x00}, /* '`' */
    {0x00,0x00,0x78,0x0C,0x7C,0xCC,0x76,0x00}, /* 'a' */
    {0xE0,0x60,0x7C,0x66,0x66,0x66,0xDC,0x00}, /* 'b' */
    {0x00,0x00,0x7C,0xC6,0xC0,0xC6,0x7C,0x00}, /* 'c' */
    {0x1C,0x0C,0x7C,0xCC,0xCC,0xCC,0x76,0x00}, /* 'd' */
    {0x00,0x00,0x7C,0xC6,0xFE,0xC0,0x7C,0x00}, /* 'e' */
    {0x38,0x6C,0x60,0xF8,0x60,0x60,0xF0,0x00}, /* 'f' */
    {0x00,0x00,0x76,0xCC,0xCC,0x7C,0x0C,0x78}, /* 'g' */
    {0xE0,0x60,0x6C,0x76,0x66,0x66,0xE6,0x00}, /* 'h' */
    {0x18,0x00,0x38,0x18,0x18,0x18,0x3C,0x00}, /* 'i' */
    {0x06,0x00,0x0E,0x06,0x06,0x66,0x66,0x3C}, /* 'j' */
    {0xE0,0x60,0x66,0x6C,0x78,0x6C,0xE6,0x00}, /* 'k' */
    {0x38,0x18,0x18,0x18,0x18,0x18,0x3C,0x00}, /* 'l' */
    {0x00,0x00,0xCC,0xFE,0xFE,0xD6,0xC6,0x00}, /* 'm' */
    {0x00,0x00,0xDC,0x66,0x66,0x66,0x66,0x00}, /* 'n' */
    {0x00,0x00,0x7C,0xC6,0xC6,0xC6,0x7C,0x00}, /* 'o' */
    {0x00,0x00,0xDC,0x66,0x66,0x7C,0x60,0xF0}, /* 'p' */
    {0x00,0x00,0x76,0xCC,0xCC,0x7C,0x0C,0x1E}, /* 'q' */
    {0x00,0x00,0xDC,0x76,0x66,0x60,0xF0,0x00}, /* 'r' */
    {0x00,0x00,0x7C,0xC0,0x7C,0x06,0xFC,0x00}, /* 's' */
    {0x30,0x30,0xFC,0x30,0x30,0x36,0x1C,0x00}, /* 't' */
    {0x00,0x00,0xCC,0xCC,0xCC,0xCC,0x76,0x00}, /* 'u' */
    {0x00,0x00,0xC6,0xC6,0xC6,0x6C,0x38,0x00}, /* 'v' */
    {0x00,0x00,0xC6,0xD6,0xFE,0xFE,0x6C,0x00}, /* 'w' */
    {0x00,0x00,0xC6,0x6C,0x38,0x6C,0xC6,0x00}, /* 'x' */
    {0x00,0x00,0xC6,0xC6,0xC6,0x7E,0x06,0x7C}, /* 'y' */
    {0x00,0x00,0xFE,0x8C,0x18,0x32,0xFE,0x00}, /* 'z' */
    {0x0E,0x18,0x18,0x70,0x18,0x18,0x0E,0x00}, /* '{' */
    {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00}, /* '|' */
    {0x70,0x18,0x18,0x0E,0x18,0x18,0x70,0x00}, /* '}' */
    {0x76,0xDC,0x00,0x00,0x00,0x00,0x00,0x00}  /* '~' */
};

static void set_color(SDL_Renderer *ren, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    SDL_SetRenderDrawColor(ren, r, g, b, a);
}

static void draw_rect_fill(SDL_Renderer *ren, SDL_Rect r,
                           uint8_t cr, uint8_t cg, uint8_t cb, uint8_t ca) {
    set_color(ren, cr, cg, cb, ca);
    SDL_RenderFillRect(ren, &r);
}

static void draw_rect_outline(SDL_Renderer *ren, SDL_Rect r, int thickness,
                              uint8_t cr, uint8_t cg, uint8_t cb, uint8_t ca) {
    set_color(ren, cr, cg, cb, ca);
    for (int i = 0; i < thickness; ++i) {
        SDL_Rect t = { r.x + i, r.y + i, r.w - 2 * i, r.h - 2 * i };
        SDL_RenderDrawRect(ren, &t);
    }
}

static int point_in_rect(int x, int y, SDL_Rect r) {
    return x >= r.x && x < (r.x + r.w) && y >= r.y && y < (r.y + r.h);
}

static void draw_glyph(SDL_Renderer *ren, int x, int y, int scale, char ch) {
    unsigned char uc = (unsigned char)ch;
    if (uc < 32 || uc > 126) uc = '?';
    const uint8_t *rows = FONT8X8[uc - 32];
    for (int row = 0; row < 8; ++row) {
        uint8_t bits = rows[row];
        if (!bits) continue;
        for (int col = 0; col < 8; ++col) {
            if (bits & (0x80u >> col)) {
                SDL_Rect px = { x + col * scale, y + row * scale, scale, scale };
                SDL_RenderFillRect(ren, &px);
            }
        }
    }
}

/* Draws UTF-8 text (ASCII glyphs rendered crisply, non-ASCII codepoints shown as '?'). */
static void draw_text(SDL_Renderer *ren, int x, int y, int scale,
                      uint8_t r, uint8_t g, uint8_t b,
                      const char *text, int max_chars) {
    if (!text) return;
    set_color(ren, r, g, b, 255);
    int cx = x;
    int drawn = 0;
    const unsigned char *p = (const unsigned char *)text;
    while (*p) {
        if (max_chars > 0 && drawn >= max_chars) break;
        unsigned char c = *p;
        if (c < 0x80) {
            draw_glyph(ren, cx, y, scale, (char)c);
            ++p;
        } else {
            /* Skip multi-byte UTF-8 sequence and render placeholder */
            draw_glyph(ren, cx, y, scale, '?');
            ++p;
            while ((*p & 0xC0) == 0x80) ++p;
        }
        cx += 8 * scale;
        drawn++;
    }
}

static int measure_text_px(const char *text, int scale, int max_chars) {
    if (!text) return 0;
    int count = 0;
    const unsigned char *p = (const unsigned char *)text;
    while (*p) {
        if (max_chars > 0 && count >= max_chars) break;
        if (*p < 0x80) {
            ++p;
        } else {
            ++p;
            while ((*p & 0xC0) == 0x80) ++p;
        }
        count++;
    }
    return count * 8 * scale;
}

static void draw_button(SDL_Renderer *ren, SDL_Rect r, const char *label,
                        int enabled, int primary) {
    if (!enabled) {
        draw_rect_fill(ren, r, 34, 41, 56, 255);
        draw_rect_outline(ren, r, 2, 56, 66, 86, 255);
    } else if (primary) {
        draw_rect_fill(ren, r, 37, 99, 235, 255);
        draw_rect_outline(ren, r, 2, 96, 165, 250, 255);
    } else {
        draw_rect_fill(ren, r, 45, 55, 76, 255);
        draw_rect_outline(ren, r, 2, 86, 102, 134, 255);
    }
    int scale = 2;
    int tw = measure_text_px(label, scale, 0);
    int tx = r.x + (r.w - tw) / 2;
    int ty = r.y + (r.h - 8 * scale) / 2;
    if (enabled) {
        draw_text(ren, tx, ty, scale, 245, 248, 255, label, 0);
    } else {
        draw_text(ren, tx, ty, scale, 118, 130, 152, label, 0);
    }
}

static void try_open_pad(SDL_GameController **pad_io, SDL_JoystickID *pad_id_io) {
    if (!pad_io || *pad_io != NULL) return;
    int n = SDL_NumJoysticks();
    for (int i = 0; i < n; ++i) {
        if (SDL_IsGameController(i)) {
            SDL_GameController *gc = SDL_GameControllerOpen(i);
            if (gc) {
                *pad_io = gc;
                if (pad_id_io) {
                    *pad_id_io = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(gc));
                }
                host_log_printf("Menu opened game controller index=%d", i);
                return;
            }
        }
    }
}

static const char *const ENGINE_PROFILES[] = {
    "AUTO", "1.644", "1.640", "1.653", "1.680", "1.616", "1.599", "1.58"
};
#define ENGINE_PROFILE_COUNT ((int)(sizeof(ENGINE_PROFILES) / sizeof(ENGINE_PROFILES[0])))

HostMenuAction host_menu_run(SDL_Renderer *ren,
                             SDL_GameController **pad_io,
                             SDL_JoystickID *pad_id_io,
                             const char *games_dir,
                             int is_full_ram,
                             const char *status_banner,
                             char *engine_profile_io,
                             size_t engine_profile_size,
                             char *out_game_path,
                             size_t out_game_path_size) {
    if (out_game_path && out_game_path_size > 0) {
        out_game_path[0] = '\0';
    }

    SDL_RenderSetLogicalSize(ren, MENU_W, MENU_H);
    {
        SDL_Event drain;
        while (SDL_PollEvent(&drain)) {}
    }

    HostGameEntry *games = (HostGameEntry *)calloc(MAX_GAMES, sizeof(HostGameEntry));
    if (!games) {
        host_log_printf("ERROR: OOM allocating menu game list");
        return HOST_MENU_EXIT;
    }

    int game_count = host_files_list_games(games_dir, games, MAX_GAMES);
    host_log_printf("Menu loaded %d game(s) from '%s'", game_count, games_dir);

    int eng_idx = 0;
    if (engine_profile_io && engine_profile_io[0] != '\0') {
        for (int i = 0; i < ENGINE_PROFILE_COUNT; ++i) {
            if (strcmp(engine_profile_io, ENGINE_PROFILES[i]) == 0) {
                eng_idx = i;
                break;
            }
        }
    }

    int selected = 0;
    int scroll = 0;
    char info_msg[256];
    info_msg[0] = '\0';
    if (status_banner && status_banner[0] != '\0') {
        snprintf(info_msg, sizeof(info_msg), "%s", status_banner);
    }

    /* Layout constants */
    const int list_x = 48;
    const int list_y = 148;
    const int list_w = MENU_W - 96;
    const int row_h = 68;
    const int row_gap = 10;

    const SDL_Rect btn_launch  = {   48, 636, 190, 56 };
    const SDL_Rect btn_engine  = {  254, 636, 230, 56 };
    const SDL_Rect btn_refresh = {  500, 636, 180, 56 };
    const SDL_Rect btn_prev    = {  696, 636, 130, 56 };
    const SDL_Rect btn_next    = {  842, 636, 130, 56 };
    const SDL_Rect btn_exit    = { 1052, 636, 180, 56 };

    /* Touch tracking */
    bool touch_active = false;
    SDL_FingerID active_finger = 0;
    int touch_start_x = 0;
    int touch_start_y = 0;

    /* Stick repeat throttling */
    uint64_t last_stick_move = 0;

    HostMenuAction result = HOST_MENU_EXIT;
    bool done = false;

    while (appletMainLoop() && !done) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                result = HOST_MENU_EXIT;
                done = true;
            } else if (ev.type == SDL_CONTROLLERDEVICEADDED) {
                try_open_pad(pad_io, pad_id_io);
            } else if (ev.type == SDL_CONTROLLERDEVICEREMOVED) {
                if (pad_io && *pad_io && pad_id_io && ev.cdevice.which == *pad_id_io) {
                    SDL_GameControllerClose(*pad_io);
                    *pad_io = NULL;
                    *pad_id_io = -1;
                    try_open_pad(pad_io, pad_id_io);
                }
            } else if (ev.type == SDL_CONTROLLERBUTTONDOWN) {
                switch (ev.cbutton.button) {
                    case SDL_CONTROLLER_BUTTON_DPAD_UP:
                        if (game_count > 0 && selected > 0) {
                            selected--;
                            if (selected < scroll) scroll = selected;
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
                        if (game_count > 0 && selected + 1 < game_count) {
                            selected++;
                            if (selected >= scroll + VISIBLE_ROWS) {
                                scroll = selected - VISIBLE_ROWS + 1;
                            }
                        }
                        break;
                    /* Positional SDL2 mapping on Switch:
                     * BUTTON_B = physical Switch A (East / Confirm)
                     * BUTTON_A = physical Switch B (South / Cancel)
                     * BUTTON_Y = physical Switch X (North / Refresh) */
                    case SDL_CONTROLLER_BUTTON_B:
                        if (game_count > 0) {
                            snprintf(out_game_path, out_game_path_size, "%s", games[selected].path);
                            host_log_printf("Menu selected (Switch A): '%s'", out_game_path);
                            result = HOST_MENU_LAUNCH;
                            done = true;
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_Y:
                        game_count = host_files_list_games(games_dir, games, MAX_GAMES);
                        selected = 0;
                        scroll = 0;
                        snprintf(info_msg, sizeof(info_msg), "Refreshed: found %d game(s).", game_count);
                        host_log_printf("Menu refreshed (Switch X): %d game(s)", game_count);
                        break;
                    case SDL_CONTROLLER_BUTTON_X:
                        eng_idx = (eng_idx + 1) % ENGINE_PROFILE_COUNT;
                        snprintf(info_msg, sizeof(info_msg), "Engine profile set to: %s", ENGINE_PROFILES[eng_idx]);
                        host_log_printf("Menu engine cycled (Switch Y): %s", ENGINE_PROFILES[eng_idx]);
                        break;
                    case SDL_CONTROLLER_BUTTON_A:
                    case SDL_CONTROLLER_BUTTON_START:
                        host_log_printf("Menu exit pressed (sdl_btn=%d)", (int)ev.cbutton.button);
                        result = HOST_MENU_EXIT;
                        done = true;
                        break;
                    default:
                        break;
                }
            } else if (ev.type == SDL_FINGERDOWN) {
                if (!touch_active) {
                    touch_active = true;
                    active_finger = ev.tfinger.fingerId;
                    touch_start_x = (int)(ev.tfinger.x * (float)MENU_W);
                    touch_start_y = (int)(ev.tfinger.y * (float)MENU_H);
                }
            } else if (ev.type == SDL_FINGERUP) {
                if (touch_active && ev.tfinger.fingerId == active_finger) {
                    touch_active = false;
                    int tx = (int)(ev.tfinger.x * (float)MENU_W);
                    int ty = (int)(ev.tfinger.y * (float)MENU_H);
                    int dx = tx - touch_start_x;
                    int dy = ty - touch_start_y;

                    /* Vertical swipe for scrolling when > VISIBLE_ROWS games */
                    if (game_count > VISIBLE_ROWS && abs(dy) > 48 && abs(dy) > abs(dx)) {
                        if (dy < 0 && scroll + VISIBLE_ROWS < game_count) {
                            scroll++;
                            if (selected < scroll) selected = scroll;
                        } else if (dy > 0 && scroll > 0) {
                            scroll--;
                            if (selected >= scroll + VISIBLE_ROWS) {
                                selected = scroll + VISIBLE_ROWS - 1;
                            }
                        }
                    } else if (abs(dx) < 36 && abs(dy) < 36) {
                        /* Tap gesture */
                        if (point_in_rect(tx, ty, btn_exit)) {
                            host_log_printf("Menu EXIT tapped");
                            result = HOST_MENU_EXIT;
                            done = true;
                        } else if (point_in_rect(tx, ty, btn_engine)) {
                            eng_idx = (eng_idx + 1) % ENGINE_PROFILE_COUNT;
                            snprintf(info_msg, sizeof(info_msg), "Engine profile set to: %s", ENGINE_PROFILES[eng_idx]);
                            host_log_printf("Menu ENGINE tapped: %s", ENGINE_PROFILES[eng_idx]);
                        } else if (point_in_rect(tx, ty, btn_refresh)) {
                            game_count = host_files_list_games(games_dir, games, MAX_GAMES);
                            selected = 0;
                            scroll = 0;
                            snprintf(info_msg, sizeof(info_msg), "Refreshed: found %d game(s).", game_count);
                            host_log_printf("Menu REFRESH tapped: %d game(s)", game_count);
                        } else if (game_count > 0 && point_in_rect(tx, ty, btn_launch)) {
                            snprintf(out_game_path, out_game_path_size, "%s", games[selected].path);
                            host_log_printf("Menu LAUNCH tapped: '%s'", out_game_path);
                            result = HOST_MENU_LAUNCH;
                            done = true;
                        } else if (game_count > VISIBLE_ROWS && point_in_rect(tx, ty, btn_prev)) {
                            scroll -= VISIBLE_ROWS;
                            if (scroll < 0) scroll = 0;
                            selected = scroll;
                        } else if (game_count > VISIBLE_ROWS && point_in_rect(tx, ty, btn_next)) {
                            scroll += VISIBLE_ROWS;
                            if (scroll > game_count - VISIBLE_ROWS) {
                                scroll = game_count - VISIBLE_ROWS;
                            }
                            if (scroll < 0) scroll = 0;
                            selected = scroll;
                        } else if (game_count > 0) {
                            /* Check game row cards */
                            for (int r = 0; r < VISIBLE_ROWS; ++r) {
                                int idx = scroll + r;
                                if (idx >= game_count) break;
                                SDL_Rect card = {
                                    list_x,
                                    list_y + r * (row_h + row_gap),
                                    list_w,
                                    row_h
                                };
                                if (point_in_rect(tx, ty, card)) {
                                    selected = idx;
                                    snprintf(out_game_path, out_game_path_size, "%s", games[idx].path);
                                    host_log_printf("Menu game card tapped [%d]: '%s'", idx, out_game_path);
                                    result = HOST_MENU_LAUNCH;
                                    done = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }

        /* Analog stick navigation */
        if (pad_io && *pad_io && game_count > 0) {
            int16_t ly = SDL_GameControllerGetAxis(*pad_io, SDL_CONTROLLER_AXIS_LEFTY);
            uint64_t now = SDL_GetTicks64();
            if (now - last_stick_move > 180) {
                if (ly < -18000 && selected > 0) {
                    selected--;
                    if (selected < scroll) scroll = selected;
                    last_stick_move = now;
                } else if (ly > 18000 && selected + 1 < game_count) {
                    selected++;
                    if (selected >= scroll + VISIBLE_ROWS) {
                        scroll = selected - VISIBLE_ROWS + 1;
                    }
                    last_stick_move = now;
                }
            }
        }

        /* --- Render --- */
        set_color(ren, 15, 20, 30, 255);
        SDL_RenderClear(ren);

        /* Top header bar */
        SDL_Rect header = { 0, 0, MENU_W, 88 };
        draw_rect_fill(ren, header, 24, 31, 46, 255);
        SDL_Rect header_line = { 0, 88, MENU_W, 2 };
        draw_rect_fill(ren, header_line, 56, 72, 102, 255);

        draw_text(ren, 48, 28, 4, 240, 246, 255, "OPENBGI SWITCH", 0);

        /* RAM mode badge */
        SDL_Rect ram_badge = { MENU_W - 360, 22, 312, 44 };
        if (is_full_ram) {
            draw_rect_fill(ren, ram_badge, 20, 83, 45, 255);
            draw_rect_outline(ren, ram_badge, 2, 74, 222, 128, 255);
            draw_text(ren, ram_badge.x + 28, ram_badge.y + 14, 2, 220, 252, 231, "FULL RAM MODE (OK)", 0);
        } else {
            draw_rect_fill(ren, ram_badge, 120, 53, 15, 255);
            draw_rect_outline(ren, ram_badge, 2, 251, 191, 36, 255);
            draw_text(ren, ram_badge.x + 16, ram_badge.y + 14, 2, 254, 243, 199, "APPLET: USE TITLE OVERRIDE", 0);
        }

        /* Games folder path subtitle */
        char path_line[768];
        snprintf(path_line, sizeof(path_line), "GAMES FOLDER: %s", games_dir);
        draw_text(ren, 64, 108, 2, 148, 163, 184, path_line, 70);

        if (game_count == 0) {
            /* Empty state panel instructing user to add games */
            SDL_Rect panel = { 64, 164, MENU_W - 128, 410 };
            draw_rect_fill(ren, panel, 24, 31, 46, 255);
            draw_rect_outline(ren, panel, 3, 59, 130, 246, 255);

            draw_text(ren, 112, 206, 3, 248, 250, 252, "NO VISUAL NOVELS FOUND YET", 0);
            draw_text(ren, 112, 266, 2, 203, 213, 225,
                      "THE GAMES FOLDER HAS BEEN CREATED AUTOMATICALLY AT:", 0);

            SDL_Rect path_box = { 112, 304, MENU_W - 224, 52 };
            draw_rect_fill(ren, path_box, 15, 23, 42, 255);
            draw_rect_outline(ren, path_box, 2, 56, 189, 248, 255);
            draw_text(ren, path_box.x + 20, path_box.y + 18, 2, 125, 211, 252, games_dir, 60);

            draw_text(ren, 112, 384, 2, 203, 213, 225,
                      "1. COPY YOUR BGI GAME FOLDER (OR A .ZIP / .ISO UNDER 4 GB)", 0);
            draw_text(ren, 112, 416, 2, 203, 213, 225,
                      "   INTO THAT FOLDER ON YOUR SD CARD.", 0);
            draw_text(ren, 112, 460, 2, 203, 213, 225,
                      "2. RE-OPEN OPENBGI SWITCH (OR TAP REFRESH) AND TAP YOUR GAME.", 0);

            if (info_msg[0] != '\0') {
                draw_text(ren, 112, 520, 2, 251, 191, 36, info_msg, 64);
            }
        } else {
            /* Game list cards */
            for (int r = 0; r < VISIBLE_ROWS; ++r) {
                int idx = scroll + r;
                if (idx >= game_count) break;
                SDL_Rect card = {
                    list_x,
                    list_y + r * (row_h + row_gap),
                    list_w,
                    row_h
                };
                bool is_sel = (idx == selected);
                if (is_sel) {
                    draw_rect_fill(ren, card, 33, 52, 88, 255);
                    draw_rect_outline(ren, card, 3, 96, 165, 250, 255);
                } else {
                    draw_rect_fill(ren, card, 24, 31, 46, 255);
                    draw_rect_outline(ren, card, 2, 51, 65, 85, 255);
                }

                /* Type badge */
                SDL_Rect badge = { card.x + 18, card.y + 18, 76, 32 };
                draw_rect_fill(ren, badge, is_sel ? 37 : 45, is_sel ? 99 : 55, is_sel ? 235 : 72, 255);
                draw_text(ren, badge.x + 14, badge.y + 8, 2, 241, 245, 249,
                          games[idx].is_dir ? "DIR" : "ARC", 0);

                /* Game title */
                draw_text(ren, card.x + 114, card.y + 22, 3,
                          is_sel ? 255 : 226,
                          is_sel ? 255 : 232,
                          is_sel ? 255 : 240,
                          games[idx].name, 40);
            }

            /* Status / hint line */
            if (info_msg[0] != '\0') {
                draw_text(ren, 64, 608, 2, 248, 113, 113, info_msg, 72);
            } else {
                char hint[128];
                snprintf(hint, sizeof(hint),
                         "TAP GAME TO PLAY | %d/%d | PAD: A=PLAY  Y=ENGINE  X=REFRESH  B=EXIT",
                         selected + 1, game_count);
                draw_text(ren, 64, 608, 2, 148, 163, 184, hint, 74);
            }
        }

        /* Bottom touch buttons */
        char eng_label[48];
        snprintf(eng_label, sizeof(eng_label), "ENG:%s", ENGINE_PROFILES[eng_idx]);
        draw_button(ren, btn_launch,  "PLAY",    game_count > 0, 1);
        draw_button(ren, btn_engine,  eng_label, 1, eng_idx != 0);
        draw_button(ren, btn_refresh, "REFRESH", 1, 0);
        if (game_count > VISIBLE_ROWS) {
            draw_button(ren, btn_prev, "PREV", scroll > 0, 0);
            draw_button(ren, btn_next, "NEXT", scroll + VISIBLE_ROWS < game_count, 0);
        }
        draw_button(ren, btn_exit, "EXIT", 1, 0);

        SDL_RenderPresent(ren);
    }

    if (engine_profile_io && engine_profile_size > 0) {
        snprintf(engine_profile_io, engine_profile_size, "%s", ENGINE_PROFILES[eng_idx]);
    }
    free(games);
    return result;
}
