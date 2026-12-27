#define _POSIX_C_SOURCE 200809L

#include "host_menu.h"
#include "host_files.h"
#include "host_font.h"
#include "host_log.h"
#include "host_library.h"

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

static const char *const ENGINE_PROFILES[] = {
    "AUTO", "1.644", "1.640", "1.653", "1.680", "1.616", "1.599", "1.58"
};
#define ENGINE_PROFILE_COUNT ((int)(sizeof(ENGINE_PROFILES) / sizeof(ENGINE_PROFILES[0])))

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

    const int list_x = 48;
    const int list_y = 148;
    const int list_w = MENU_W - 96;
    const int row_h = 68;
    const int row_gap = 10;

    const SDL_Rect btn_launch   = {   48, 636, 146, 56 };
    const SDL_Rect btn_library   = {  206, 636, 168, 56 };
    const SDL_Rect btn_engine   = {  386, 636, 196, 56 };
    const SDL_Rect btn_settings = {  594, 636, 178, 56 };
    const SDL_Rect btn_refresh  = {  784, 636, 152, 56 };
    const SDL_Rect btn_prev     = {  948, 636,  64, 56 };
    const SDL_Rect btn_next     = { 1020, 636,  64, 56 };
    const SDL_Rect btn_exit     = { 1096, 636, 136, 56 };

    bool touch_active = false;
    SDL_FingerID active_finger = 0;
    int touch_start_x = 0;
    int touch_start_y = 0;
    uint64_t last_stick_move = 0;
    bool zl_was_down = false;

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
                    /* Positional Switch mapping: B=Switch A, A=Switch B, Y=Switch X, X=Switch Y */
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
                    case SDL_CONTROLLER_BUTTON_BACK:
                        if (game_count > 0) {
                            host_log_printf("Menu LIBRARY opened via Minus for '%s'", games[selected].name);
                            host_library_run_overlay(ren, pad_io, pad_id_io, games[selected].name, 1);
                            SDL_RenderSetLogicalSize(ren, MENU_W, MENU_H);
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
                    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
                        host_log_printf("Menu SETTINGS opened via controller");
                        result = HOST_MENU_SETTINGS;
                        done = true;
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
                        if (host_ui_point_in_rect(tx, ty, btn_exit)) {
                            host_log_printf("Menu EXIT tapped");
                            result = HOST_MENU_EXIT;
                            done = true;
                        } else if (host_ui_point_in_rect(tx, ty, btn_settings)) {
                            host_log_printf("Menu SETTINGS tapped");
                            result = HOST_MENU_SETTINGS;
                            done = true;
                        } else if (game_count > 0 && host_ui_point_in_rect(tx, ty, btn_library)) {
                            host_log_printf("Menu LIBRARY tapped for '%s'", games[selected].name);
                            host_library_run_overlay(ren, pad_io, pad_id_io, games[selected].name, 1);
                            SDL_RenderSetLogicalSize(ren, MENU_W, MENU_H);
                        } else if (host_ui_point_in_rect(tx, ty, btn_engine)) {
                            eng_idx = (eng_idx + 1) % ENGINE_PROFILE_COUNT;
                            snprintf(info_msg, sizeof(info_msg), "Engine profile set to: %s", ENGINE_PROFILES[eng_idx]);
                            host_log_printf("Menu ENGINE tapped: %s", ENGINE_PROFILES[eng_idx]);
                        } else if (host_ui_point_in_rect(tx, ty, btn_refresh)) {
                            game_count = host_files_list_games(games_dir, games, MAX_GAMES);
                            selected = 0;
                            scroll = 0;
                            snprintf(info_msg, sizeof(info_msg), "Refreshed: found %d game(s).", game_count);
                            host_log_printf("Menu REFRESH tapped: %d game(s)", game_count);
                        } else if (game_count > 0 && host_ui_point_in_rect(tx, ty, btn_launch)) {
                            snprintf(out_game_path, out_game_path_size, "%s", games[selected].path);
                            host_log_printf("Menu LAUNCH tapped: '%s'", out_game_path);
                            result = HOST_MENU_LAUNCH;
                            done = true;
                        } else if (game_count > VISIBLE_ROWS && host_ui_point_in_rect(tx, ty, btn_prev)) {
                            scroll -= VISIBLE_ROWS;
                            if (scroll < 0) scroll = 0;
                            selected = scroll;
                        } else if (game_count > VISIBLE_ROWS && host_ui_point_in_rect(tx, ty, btn_next)) {
                            scroll += VISIBLE_ROWS;
                            if (scroll > game_count - VISIBLE_ROWS) {
                                scroll = game_count - VISIBLE_ROWS;
                            }
                            if (scroll < 0) scroll = 0;
                            selected = scroll;
                        } else if (game_count > 0) {
                            for (int r = 0; r < VISIBLE_ROWS; ++r) {
                                int idx = scroll + r;
                                if (idx >= game_count) break;
                                SDL_Rect card = { list_x, list_y + r * (row_h + row_gap), list_w, row_h };
                                if (host_ui_point_in_rect(tx, ty, card)) {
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
            bool zl_now = SDL_GameControllerGetAxis(*pad_io, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16384;
            if (zl_now && !zl_was_down) {
                host_log_printf("Menu LIBRARY opened via ZL for '%s'", games[selected].name);
                host_library_run_overlay(ren, pad_io, pad_id_io, games[selected].name, 1);
                SDL_RenderSetLogicalSize(ren, MENU_W, MENU_H);
            }
            zl_was_down = zl_now;
        }

        /* --- Render --- */
        SDL_SetRenderDrawColor(ren, 15, 20, 30, 255);
        SDL_RenderClear(ren);

        SDL_Rect header = { 0, 0, MENU_W, 88 };
        host_ui_fill_rect(ren, header, 24, 31, 46, 255);
        SDL_Rect header_line = { 0, 88, MENU_W, 2 };
        host_ui_fill_rect(ren, header_line, 56, 72, 102, 255);
        host_ui_draw_text(ren, 48, 28, 4, 240, 246, 255, "OPENBGI SWITCH", 0);

        SDL_Rect ram_badge = { MENU_W - 360, 22, 312, 44 };
        if (is_full_ram) {
            host_ui_fill_rect(ren, ram_badge, 20, 83, 45, 255);
            host_ui_outline_rect(ren, ram_badge, 2, 74, 222, 128, 255);
            host_ui_draw_text(ren, ram_badge.x + 28, ram_badge.y + 14, 2, 220, 252, 231, "FULL RAM MODE (OK)", 0);
        } else {
            host_ui_fill_rect(ren, ram_badge, 120, 53, 15, 255);
            host_ui_outline_rect(ren, ram_badge, 2, 251, 191, 36, 255);
            host_ui_draw_text(ren, ram_badge.x + 16, ram_badge.y + 14, 2, 254, 243, 199, "APPLET: USE TITLE OVERRIDE", 0);
        }

        char path_line[768];
        snprintf(path_line, sizeof(path_line), "GAMES FOLDER: %s", games_dir);
        host_ui_draw_text(ren, 48, 108, 2, 148, 163, 184, path_line, 74);

        if (game_count == 0) {
            SDL_Rect panel = { 48, 164, MENU_W - 96, 410 };
            host_ui_fill_rect(ren, panel, 24, 31, 46, 255);
            host_ui_outline_rect(ren, panel, 3, 59, 130, 246, 255);
            host_ui_draw_text(ren, 96, 206, 3, 248, 250, 252, "NO VISUAL NOVELS FOUND YET", 0);
            host_ui_draw_text(ren, 96, 266, 2, 203, 213, 225,
                              "THE GAMES FOLDER HAS BEEN CREATED AUTOMATICALLY AT:", 0);
            SDL_Rect path_box = { 96, 304, MENU_W - 192, 52 };
            host_ui_fill_rect(ren, path_box, 15, 23, 42, 255);
            host_ui_outline_rect(ren, path_box, 2, 56, 189, 248, 255);
            host_ui_draw_text(ren, path_box.x + 20, path_box.y + 18, 2, 125, 211, 252, games_dir, 64);
            host_ui_draw_text(ren, 96, 384, 2, 203, 213, 225,
                              "1. COPY YOUR BGI GAME FOLDER (OR A .ZIP / .ISO UNDER 4 GB)", 0);
            host_ui_draw_text(ren, 96, 416, 2, 203, 213, 225,
                              "   INTO THAT FOLDER ON YOUR SD CARD.", 0);
            host_ui_draw_text(ren, 96, 460, 2, 203, 213, 225,
                              "2. RE-OPEN OPENBGI SWITCH (OR TAP REFRESH) AND TAP YOUR GAME.", 0);
            if (info_msg[0] != '\0') {
                host_ui_draw_text(ren, 96, 520, 2, 251, 191, 36, info_msg, 68);
            }
        } else {
            for (int r = 0; r < VISIBLE_ROWS; ++r) {
                int idx = scroll + r;
                if (idx >= game_count) break;
                SDL_Rect card = { list_x, list_y + r * (row_h + row_gap), list_w, row_h };
                bool is_sel = (idx == selected);
                if (is_sel) {
                    host_ui_fill_rect(ren, card, 33, 52, 88, 255);
                    host_ui_outline_rect(ren, card, 3, 96, 165, 250, 255);
                } else {
                    host_ui_fill_rect(ren, card, 24, 31, 46, 255);
                    host_ui_outline_rect(ren, card, 2, 51, 65, 85, 255);
                }
                SDL_Rect badge = { card.x + 18, card.y + 18, 76, 32 };
                host_ui_fill_rect(ren, badge, is_sel ? 37 : 45, is_sel ? 99 : 55, is_sel ? 235 : 72, 255);
                host_ui_draw_text(ren, badge.x + 14, badge.y + 8, 2, 241, 245, 249,
                                  games[idx].is_dir ? "DIR" : "ARC", 0);

                char library_badge[128];
                host_library_format_card_badge(games[idx].name, library_badge, sizeof(library_badge));
                if (library_badge[0] != '\0') {
                    host_ui_draw_text(ren, card.x + 114, card.y + 10, 3,
                                      is_sel ? 255 : 226, is_sel ? 255 : 232, is_sel ? 255 : 240,
                                      games[idx].name, 42);
                    host_ui_draw_text(ren, card.x + 114, card.y + 42, 2,
                                      125, 211, 252, library_badge, 64);
                } else {
                    host_ui_draw_text(ren, card.x + 114, card.y + 22, 3,
                                      is_sel ? 255 : 226, is_sel ? 255 : 232, is_sel ? 255 : 240,
                                      games[idx].name, 42);
                }
            }

            if (info_msg[0] != '\0') {
                host_ui_draw_text(ren, 48, 608, 2, 248, 113, 113, info_msg, 74);
            } else {
                char hint[160];
                snprintf(hint, sizeof(hint),
                         "A=PLAY  -/ZL=LIBRARY  Y=ENGINE  L/R=SET  X=REFR  B=EXIT (%d/%d)",
                         selected + 1, game_count);
                host_ui_draw_text(ren, 48, 608, 2, 148, 163, 184, hint, 74);
            }
        }

        char eng_label[48];
        snprintf(eng_label, sizeof(eng_label), "ENG:%s", ENGINE_PROFILES[eng_idx]);
        host_ui_draw_button(ren, btn_launch,   "PLAY",     game_count > 0, 1);
        host_ui_draw_button(ren, btn_library,   "LIBRARY",   game_count > 0, 0);
        host_ui_draw_button(ren, btn_engine,   eng_label,  1, eng_idx != 0);
        host_ui_draw_button(ren, btn_settings, "SETTINGS", 1, 0);
        host_ui_draw_button(ren, btn_refresh,  "REFRESH",  1, 0);
        if (game_count > VISIBLE_ROWS) {
            host_ui_draw_button(ren, btn_prev, "<", scroll > 0, 0);
            host_ui_draw_button(ren, btn_next, ">", scroll + VISIBLE_ROWS < game_count, 0);
        }
        host_ui_draw_button(ren, btn_exit, "EXIT", 1, 0);

        SDL_RenderPresent(ren);
    }

    if (engine_profile_io && engine_profile_size > 0) {
        snprintf(engine_profile_io, engine_profile_size, "%s", ENGINE_PROFILES[eng_idx]);
    }
    free(games);
    return result;
}
