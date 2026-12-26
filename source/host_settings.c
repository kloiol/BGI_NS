#define _POSIX_C_SOURCE 200809L

#include "host_settings.h"
#include "host_font.h"
#include "host_log.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <switch.h>

#define UI_W 1280
#define UI_H 720
#define WHEEL_SZ 216
#define PREV_W 160
#define PREV_H 90

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int clampi(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void hsv_to_rgb(float h, float s, float v, uint8_t *r, uint8_t *g, uint8_t *b) {
    while (h < 0.0f) h += 360.0f;
    while (h >= 360.0f) h -= 360.0f;
    s = clampf(s, 0.0f, 1.0f);
    v = clampf(v, 0.0f, 1.0f);

    float c = v * s;
    float hp = h / 60.0f;
    float x = c * (1.0f - fabsf(fmodf(hp, 2.0f) - 1.0f));
    float m = v - c;
    float rf = 0.0f, gf = 0.0f, bf = 0.0f;

    if (hp < 1.0f)      { rf = c; gf = x; bf = 0.0f; }
    else if (hp < 2.0f) { rf = x; gf = c; bf = 0.0f; }
    else if (hp < 3.0f) { rf = 0.0f; gf = c; bf = x; }
    else if (hp < 4.0f) { rf = 0.0f; gf = x; bf = c; }
    else if (hp < 5.0f) { rf = x; gf = 0.0f; bf = c; }
    else                { rf = c; gf = 0.0f; bf = x; }

    *r = (uint8_t)clampi((int)((rf + m) * 255.0f + 0.5f), 0, 255);
    *g = (uint8_t)clampi((int)((gf + m) * 255.0f + 0.5f), 0, 255);
    *b = (uint8_t)clampi((int)((bf + m) * 255.0f + 0.5f), 0, 255);
}

void host_settings_sync_rgb(HostSettings *s) {
    if (!s) return;
    hsv_to_rgb(s->wheel_hue, s->wheel_sat, s->wheel_val,
               &s->sidebar_r, &s->sidebar_g, &s->sidebar_b);
}

void host_settings_defaults(HostSettings *s) {
    if (!s) return;
    s->show_perf_overlay = 0;
    s->cursor_hide_ms = 800;
    s->sidebar_mode = SIDEBAR_MODE_COLOR;
    s->wheel_hue = 220.0f;
    s->wheel_sat = 0.35f;
    s->wheel_val = 0.08f;
    s->blur_strength = 6;
    host_settings_sync_rgb(s);
}

void host_settings_load(HostSettings *s, const char *nro_dir) {
    host_settings_defaults(s);
    if (!s || !nro_dir) return;
    char path[640];
    snprintf(path, sizeof(path), "%s/openbgi_settings.ini", nro_dir);
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    char line[256];
    while (fgets(line, sizeof(line), fp) != NULL) {
        int iv = 0;
        float fv = 0.0f;
        if (sscanf(line, "show_perf_overlay=%d", &iv) == 1) {
            s->show_perf_overlay = iv ? 1 : 0;
        } else if (sscanf(line, "cursor_hide_ms=%d", &iv) == 1) {
            s->cursor_hide_ms = clampi(iv, 200, 5000);
        } else if (sscanf(line, "sidebar_mode=%d", &iv) == 1) {
            s->sidebar_mode = (iv == SIDEBAR_MODE_BLUR) ? SIDEBAR_MODE_BLUR : SIDEBAR_MODE_COLOR;
        } else if (sscanf(line, "wheel_hue=%f", &fv) == 1) {
            s->wheel_hue = clampf(fv, 0.0f, 360.0f);
        } else if (sscanf(line, "wheel_sat=%f", &fv) == 1) {
            s->wheel_sat = clampf(fv, 0.0f, 1.0f);
        } else if (sscanf(line, "wheel_val=%f", &fv) == 1) {
            s->wheel_val = clampf(fv, 0.0f, 1.0f);
        } else if (sscanf(line, "blur_strength=%d", &iv) == 1) {
            s->blur_strength = clampi(iv, 1, 15);
        }
    }
    fclose(fp);
    host_settings_sync_rgb(s);
}

void host_settings_save(const HostSettings *s, const char *nro_dir) {
    if (!s || !nro_dir) return;
    char path[640];
    snprintf(path, sizeof(path), "%s/openbgi_settings.ini", nro_dir);
    FILE *fp = fopen(path, "wb");
    if (!fp) return;
    fprintf(fp, "show_perf_overlay=%d\n", s->show_perf_overlay);
    fprintf(fp, "cursor_hide_ms=%d\n", s->cursor_hide_ms);
    fprintf(fp, "sidebar_mode=%d\n", s->sidebar_mode);
    fprintf(fp, "wheel_hue=%.2f\n", s->wheel_hue);
    fprintf(fp, "wheel_sat=%.4f\n", s->wheel_sat);
    fprintf(fp, "wheel_val=%.4f\n", s->wheel_val);
    fprintf(fp, "blur_strength=%d\n", s->blur_strength);
    fclose(fp);
}

void host_gaussian_blur_argb(const uint32_t *src, uint32_t *dst, uint32_t *tmp,
                             int w, int h, float sigma) {
    if (!src || !dst || !tmp || w <= 0 || h <= 0) return;
    if (sigma < 0.35f) {
        memcpy(dst, src, (size_t)w * (size_t)h * sizeof(uint32_t));
        return;
    }
    int radius = (int)ceilf(sigma * 2.5f);
    if (radius < 1) radius = 1;
    if (radius > 24) radius = 24;

    float fweights[49];
    float sum = 0.0f;
    float inv2s2 = 1.0f / (2.0f * sigma * sigma);
    for (int i = -radius; i <= radius; ++i) {
        float wv = expf(-(float)(i * i) * inv2s2);
        fweights[i + radius] = wv;
        sum += wv;
    }
    uint32_t weights[49];
    for (int i = 0; i <= 2 * radius; ++i) {
        weights[i] = (uint32_t)((fweights[i] / sum) * 65536.0f + 0.5f);
    }

    /* Horizontal pass (Q16 integer weights) with transposed write into tmp (x * h + y)
     * so the vertical pass reads sequentially along cache lines. */
    for (int y = 0; y < h; ++y) {
        const uint32_t *srow = src + (size_t)y * (size_t)w;
        for (int x = 0; x < w; ++x) {
            uint32_t r = 32768u, g = 32768u, b = 32768u;
            for (int k = -radius; k <= radius; ++k) {
                int sx = clampi(x + k, 0, w - 1);
                uint32_t px = srow[sx];
                uint32_t wt = weights[k + radius];
                r += ((px >> 16) & 0xFFu) * wt;
                g += ((px >> 8) & 0xFFu) * wt;
                b += (px & 0xFFu) * wt;
            }
            tmp[(size_t)x * (size_t)h + (size_t)y] =
                0xFF000000u |
                ((uint32_t)clampi((int)(r >> 16), 0, 255) << 16) |
                ((uint32_t)clampi((int)(g >> 16), 0, 255) << 8) |
                (uint32_t)clampi((int)(b >> 16), 0, 255);
        }
    }

    /* Vertical pass reading sequential rows of transposed tmp -> dst */
    for (int x = 0; x < w; ++x) {
        const uint32_t *tcol = tmp + (size_t)x * (size_t)h;
        for (int y = 0; y < h; ++y) {
            uint32_t r = 32768u, g = 32768u, b = 32768u;
            for (int k = -radius; k <= radius; ++k) {
                int sy = clampi(y + k, 0, h - 1);
                uint32_t px = tcol[sy];
                uint32_t wt = weights[k + radius];
                r += ((px >> 16) & 0xFFu) * wt;
                g += ((px >> 8) & 0xFFu) * wt;
                b += (px & 0xFFu) * wt;
            }
            dst[(size_t)y * (size_t)w + (size_t)x] =
                0xFF000000u |
                ((uint32_t)clampi((int)(r >> 16), 0, 255) << 16) |
                ((uint32_t)clampi((int)(g >> 16), 0, 255) << 8) |
                (uint32_t)clampi((int)(b >> 16), 0, 255);
        }
    }
}

static void build_color_wheel_pixels(uint32_t *px, int sz, float val) {
    float cx = (float)(sz - 1) * 0.5f;
    float cy = (float)(sz - 1) * 0.5f;
    float rad = (float)sz * 0.5f - 2.0f;
    float show_v = (val < 0.25f) ? 0.25f : val;

    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float dx = (float)x - cx;
            float dy = (float)y - cy;
            float dist = sqrtf(dx * dx + dy * dy);
            if (dist <= rad) {
                float sat = dist / rad;
                float ang = atan2f(dy, dx) * (180.0f / (float)M_PI);
                if (ang < 0.0f) ang += 360.0f;
                uint8_t r, g, b;
                hsv_to_rgb(ang, sat, show_v, &r, &g, &b);
                px[(size_t)y * (size_t)sz + (size_t)x] =
                    0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
            } else if (dist <= rad + 2.0f) {
                px[(size_t)y * (size_t)sz + (size_t)x] = 0xFF566682u;
            } else {
                px[(size_t)y * (size_t)sz + (size_t)x] = 0xFF181F2Eu;
            }
        }
    }
}

/* Generates a vibrant radial rainbow-sky preview scene so Gaussian blur StDev is crystal clear. */
static void build_preview_scene(uint32_t *px, int w, int h) {
    float cx = (float)w * 0.5f;
    float cy = (float)h * 0.52f;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float dx = (float)x - cx;
            float dy = (float)y - cy;
            float ang = atan2f(dy, dx) * (180.0f / (float)M_PI);
            if (ang < 0.0f) ang += 360.0f;
            float dist = sqrtf(dx * dx + dy * dy);
            /* Segmented rainbow bands like a hot-air balloon / anime sky */
            float hue = fmodf(floorf(ang / 24.0f) * 24.0f + floorf(dist / 14.0f) * 18.0f, 360.0f);
            float sat = (dist < 16.0f) ? 0.35f : 0.88f;
            float val = (dist < 16.0f) ? 0.96f : (0.78f + 0.16f * sinf(dist * 0.25f));
            uint8_t r, g, b;
            hsv_to_rgb(hue, sat, clampf(val, 0.2f, 1.0f), &r, &g, &b);
            px[(size_t)y * (size_t)w + (size_t)x] =
                0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }
}

static void draw_slider(SDL_Renderer *ren, SDL_Rect track, float norm,
                        const char *label, const char *val_str, int active) {
    host_ui_draw_text(ren, track.x, track.y - 26, 2, 226, 232, 240, label, 0);
    int vw = host_ui_measure_text_px(val_str, 2, 0);
    host_ui_draw_text(ren, track.x + track.w - vw, track.y - 26, 2, 125, 211, 252, val_str, 0);

    SDL_Rect bg = { track.x, track.y + 8, track.w, 16 };
    host_ui_fill_rect(ren, bg, 30, 41, 59, 255);
    host_ui_outline_rect(ren, bg, 2, active ? 96 : 64, active ? 165 : 78, active ? 250 : 102, 255);

    int fill_w = (int)((float)bg.w * clampf(norm, 0.0f, 1.0f));
    if (fill_w > 0) {
        SDL_Rect fg = { bg.x + 2, bg.y + 2, fill_w > 4 ? fill_w - 4 : fill_w, bg.h - 4 };
        host_ui_fill_rect(ren, fg, 56, 189, 248, 255);
    }

    int knob_x = bg.x + (int)((float)bg.w * clampf(norm, 0.0f, 1.0f)) - 10;
    SDL_Rect knob = { clampi(knob_x, bg.x - 4, bg.x + bg.w - 16), track.y, 20, 32 };
    host_ui_fill_rect(ren, knob, 241, 245, 249, 255);
    host_ui_outline_rect(ren, knob, 2, 37, 99, 235, 255);
}

void host_settings_run_ui(SDL_Renderer *ren,
                          SDL_GameController **pad_io,
                          SDL_JoystickID *pad_id_io,
                          HostSettings *settings,
                          const char *nro_dir) {
    if (!ren || !settings) return;
    SDL_RenderSetLogicalSize(ren, UI_W, UI_H);
    {
        SDL_Event drain;
        while (SDL_PollEvent(&drain)) {}
    }

    /* Allocate color wheel and blur preview textures */
    uint32_t *wheel_px = (uint32_t *)calloc((size_t)WHEEL_SZ * (size_t)WHEEL_SZ, sizeof(uint32_t));
    uint32_t *prev_src = (uint32_t *)calloc((size_t)PREV_W * (size_t)PREV_H, sizeof(uint32_t));
    uint32_t *prev_tmp = (uint32_t *)calloc((size_t)PREV_W * (size_t)PREV_H, sizeof(uint32_t));
    uint32_t *prev_dst = (uint32_t *)calloc((size_t)PREV_W * (size_t)PREV_H, sizeof(uint32_t));
    SDL_Texture *wheel_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                               SDL_TEXTUREACCESS_STREAMING, WHEEL_SZ, WHEEL_SZ);
    SDL_Texture *prev_sharp_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                                    SDL_TEXTUREACCESS_STREAMING, PREV_W, PREV_H);
    SDL_Texture *prev_blur_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                                   SDL_TEXTUREACCESS_STREAMING, PREV_W, PREV_H);
    if (prev_sharp_tex) SDL_SetTextureScaleMode(prev_sharp_tex, SDL_ScaleModeLinear);
    if (prev_blur_tex)  SDL_SetTextureScaleMode(prev_blur_tex, SDL_ScaleModeLinear);

    if (prev_src && prev_sharp_tex) {
        build_preview_scene(prev_src, PREV_W, PREV_H);
        SDL_UpdateTexture(prev_sharp_tex, NULL, prev_src, PREV_W * (int)sizeof(uint32_t));
    }

    bool wheel_dirty = true;
    bool blur_dirty = true;

    /* Layout rects */
    const SDL_Rect btn_perf    = {  64, 134, 520, 48 };
    const SDL_Rect sld_cursor  = {  64, 232, 520, 36 };
    const SDL_Rect btn_colmode = {  64, 314, 252, 48 };
    const SDL_Rect btn_blrmode = { 332, 314, 252, 48 };
    const SDL_Rect sld_blur    = {  64, 412, 520, 36 };
    const SDL_Rect sld_bright  = {  64, 502, 520, 36 };

    const SDL_Rect wheel_rect  = { 656, 134, WHEEL_SZ, WHEEL_SZ };
    const SDL_Rect preset_r[4] = {
        { 900, 144, 68, 42 },
        { 982, 144, 68, 42 },
        { 1064, 144, 68, 42 },
        { 1146, 144, 68, 42 }
    };
    const float preset_hsv[4][3] = {
        { 0.0f, 0.0f, 0.0f },     /* Pure Black */
        { 220.0f, 0.45f, 0.14f }, /* Midnight Blue */
        { 35.0f, 0.20f, 0.22f },  /* Warm Slate */
        { 0.0f, 0.0f, 0.92f }     /* Soft White */
    };
    const SDL_Rect prev_outer  = { 656, 386, 560, 214 };

    const SDL_Rect btn_save    = {  64, 636, 280, 56 };
    const SDL_Rect btn_reset   = { 368, 636, 260, 56 };

    int drag_target = 0; /* 0=none, 1=cursor, 2=blur, 3=bright, 4=wheel */
    SDL_FingerID drag_finger = 0;

    bool done = false;
    while (appletMainLoop() && !done) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                done = true;
            } else if (ev.type == SDL_CONTROLLERDEVICEREMOVED) {
                if (pad_io && *pad_io && pad_id_io && ev.cdevice.which == *pad_id_io) {
                    SDL_GameControllerClose(*pad_io);
                    *pad_io = NULL;
                    *pad_id_io = -1;
                }
            } else if (ev.type == SDL_CONTROLLERBUTTONDOWN) {
                /* Positional Switch mapping: BUTTON_A = Switch B (Back/Save) */
                if (ev.cbutton.button == SDL_CONTROLLER_BUTTON_A ||
                    ev.cbutton.button == SDL_CONTROLLER_BUTTON_START) {
                    done = true;
                }
            } else if (ev.type == SDL_FINGERDOWN || ev.type == SDL_FINGERMOTION) {
                int tx = (int)(ev.tfinger.x * (float)UI_W);
                int ty = (int)(ev.tfinger.y * (float)UI_H);

                if (ev.type == SDL_FINGERDOWN) {
                    drag_target = 0;
                    drag_finger = ev.tfinger.fingerId;
                    if (host_ui_point_in_rect(tx, ty, btn_save)) {
                        done = true;
                    } else if (host_ui_point_in_rect(tx, ty, btn_reset)) {
                        host_settings_defaults(settings);
                        wheel_dirty = true;
                        blur_dirty = true;
                    } else if (host_ui_point_in_rect(tx, ty, btn_perf)) {
                        settings->show_perf_overlay = !settings->show_perf_overlay;
                    } else if (host_ui_point_in_rect(tx, ty, btn_colmode)) {
                        settings->sidebar_mode = SIDEBAR_MODE_COLOR;
                    } else if (host_ui_point_in_rect(tx, ty, btn_blrmode)) {
                        settings->sidebar_mode = SIDEBAR_MODE_BLUR;
                        blur_dirty = true;
                    } else if (host_ui_point_in_rect(tx, ty, sld_cursor)) {
                        drag_target = 1;
                    } else if (host_ui_point_in_rect(tx, ty, sld_blur)) {
                        drag_target = 2;
                    } else if (host_ui_point_in_rect(tx, ty, sld_bright)) {
                        drag_target = 3;
                    } else if (host_ui_point_in_rect(tx, ty, wheel_rect)) {
                        drag_target = 4;
                    } else {
                        for (int p = 0; p < 4; ++p) {
                            if (host_ui_point_in_rect(tx, ty, preset_r[p])) {
                                settings->wheel_hue = preset_hsv[p][0];
                                settings->wheel_sat = preset_hsv[p][1];
                                settings->wheel_val = preset_hsv[p][2];
                                host_settings_sync_rgb(settings);
                                settings->sidebar_mode = SIDEBAR_MODE_COLOR;
                                wheel_dirty = true;
                                break;
                            }
                        }
                    }
                }

                if (drag_target != 0 && ev.tfinger.fingerId == drag_finger) {
                    if (drag_target == 1) {
                        float t = clampf((float)(tx - sld_cursor.x) / (float)sld_cursor.w, 0.0f, 1.0f);
                        int ms = 200 + (int)(t * 4800.0f + 0.5f);
                        settings->cursor_hide_ms = clampi((ms / 100) * 100, 200, 5000);
                    } else if (drag_target == 2) {
                        float t = clampf((float)(tx - sld_blur.x) / (float)sld_blur.w, 0.0f, 1.0f);
                        int bs = 1 + (int)(t * 14.0f + 0.5f);
                        if (bs != settings->blur_strength) {
                            settings->blur_strength = clampi(bs, 1, 15);
                            settings->sidebar_mode = SIDEBAR_MODE_BLUR;
                            blur_dirty = true;
                        }
                    } else if (drag_target == 3) {
                        float t = clampf((float)(tx - sld_bright.x) / (float)sld_bright.w, 0.0f, 1.0f);
                        settings->wheel_val = t;
                        host_settings_sync_rgb(settings);
                        settings->sidebar_mode = SIDEBAR_MODE_COLOR;
                        wheel_dirty = true;
                    } else if (drag_target == 4) {
                        float cx = (float)wheel_rect.x + (float)wheel_rect.w * 0.5f;
                        float cy = (float)wheel_rect.y + (float)wheel_rect.h * 0.5f;
                        float rad = (float)wheel_rect.w * 0.5f - 2.0f;
                        float dx = (float)tx - cx;
                        float dy = (float)ty - cy;
                        float dist = sqrtf(dx * dx + dy * dy);
                        float ang = atan2f(dy, dx) * (180.0f / (float)M_PI);
                        if (ang < 0.0f) ang += 360.0f;
                        settings->wheel_hue = ang;
                        settings->wheel_sat = clampf(dist / rad, 0.0f, 1.0f);
                        if (settings->wheel_val < 0.12f) settings->wheel_val = 0.65f;
                        host_settings_sync_rgb(settings);
                        settings->sidebar_mode = SIDEBAR_MODE_COLOR;
                        wheel_dirty = true;
                    }
                }
            } else if (ev.type == SDL_FINGERUP) {
                if (ev.tfinger.fingerId == drag_finger) {
                    drag_target = 0;
                }
            }
        }

        if (wheel_dirty && wheel_px && wheel_tex) {
            build_color_wheel_pixels(wheel_px, WHEEL_SZ, settings->wheel_val);
            SDL_UpdateTexture(wheel_tex, NULL, wheel_px, WHEEL_SZ * (int)sizeof(uint32_t));
            wheel_dirty = false;
        }
        if (blur_dirty && prev_src && prev_tmp && prev_dst && prev_blur_tex) {
            float sigma = (float)settings->blur_strength * 0.65f;
            host_gaussian_blur_argb(prev_src, prev_dst, prev_tmp, PREV_W, PREV_H, sigma);
            SDL_UpdateTexture(prev_blur_tex, NULL, prev_dst, PREV_W * (int)sizeof(uint32_t));
            blur_dirty = false;
        }

        /* --- Render --- */
        SDL_SetRenderDrawColor(ren, 15, 20, 30, 255);
        SDL_RenderClear(ren);

        /* Header */
        SDL_Rect header = { 0, 0, UI_W, 84 };
        host_ui_fill_rect(ren, header, 24, 31, 46, 255);
        SDL_Rect hline = { 0, 84, UI_W, 2 };
        host_ui_fill_rect(ren, hline, 56, 72, 102, 255);
        host_ui_draw_text(ren, 48, 26, 4, 240, 246, 255, "SETTINGS", 0);
        host_ui_draw_text(ren, 340, 36, 2, 148, 163, 184,
                          "TAP / DRAG CONTROLS  |  IN-GAME SHORTCUT: L+R+MINUS", 0);

        /* Left column: Performance, Cursor Hide, Sidebar Mode, Blur, Brightness */
        host_ui_draw_text(ren, 64, 106, 2, 148, 163, 184, "PERFORMANCE HUD", 0);
        host_ui_draw_button(ren, btn_perf,
                            settings->show_perf_overlay
                                ? "FPS + FRAMETIME GRAPHS: ON"
                                : "FPS + FRAMETIME GRAPHS: OFF",
                            1, settings->show_perf_overlay);

        char buf[64];
        snprintf(buf, sizeof(buf), "%.1f s", (float)settings->cursor_hide_ms / 1000.0f);
        draw_slider(ren, sld_cursor,
                    (float)(settings->cursor_hide_ms - 200) / 4800.0f,
                    "CURSOR AUTO-HIDE DELAY", buf, drag_target == 1);

        host_ui_draw_text(ren, 64, 286, 2, 148, 163, 184, "4:3 SIDEBAR STYLE (EMPTY SPACE FILL)", 0);
        host_ui_draw_button(ren, btn_colmode, "SOLID COLOR", 1,
                            settings->sidebar_mode == SIDEBAR_MODE_COLOR);
        host_ui_draw_button(ren, btn_blrmode, "GAUSSIAN BLUR", 1,
                            settings->sidebar_mode == SIDEBAR_MODE_BLUR);

        snprintf(buf, sizeof(buf), "StDev %d", settings->blur_strength);
        draw_slider(ren, sld_blur,
                    (float)(settings->blur_strength - 1) / 14.0f,
                    "GAUSSIAN BLUR STRENGTH", buf, drag_target == 2);

        snprintf(buf, sizeof(buf), "%d%%", (int)(settings->wheel_val * 100.0f + 0.5f));
        draw_slider(ren, sld_bright,
                    settings->wheel_val,
                    "SIDEBAR COLOR BRIGHTNESS", buf, drag_target == 3);

        /* Right column: RGB/CMY Color Wheel + Swatches + Live 4:3 Preview */
        host_ui_draw_text(ren, 656, 106, 2, 148, 163, 184, "RGB / CMY GRADIENT COLOR WHEEL", 0);
        if (wheel_tex) {
            SDL_RenderCopy(ren, wheel_tex, NULL, &wheel_rect);
            /* Crosshair marker on wheel */
            float rad = (float)WHEEL_SZ * 0.5f - 2.0f;
            float rad_ang = settings->wheel_hue * ((float)M_PI / 180.0f);
            int mx = wheel_rect.x + WHEEL_SZ / 2 + (int)(cosf(rad_ang) * settings->wheel_sat * rad);
            int my = wheel_rect.y + WHEEL_SZ / 2 + (int)(sinf(rad_ang) * settings->wheel_sat * rad);
            SDL_Rect mk_out = { mx - 7, my - 7, 14, 14 };
            SDL_Rect mk_in  = { mx - 5, my - 5, 10, 10 };
            host_ui_outline_rect(ren, mk_out, 2, 0, 0, 0, 255);
            host_ui_outline_rect(ren, mk_in,  2, 255, 255, 255, 255);
        }

        /* Quick color presets + live swatch */
        host_ui_draw_text(ren, 900, 118, 2, 148, 163, 184, "PRESETS", 0);
        for (int p = 0; p < 4; ++p) {
            uint8_t pr, pg, pb;
            hsv_to_rgb(preset_hsv[p][0], preset_hsv[p][1], preset_hsv[p][2], &pr, &pg, &pb);
            host_ui_fill_rect(ren, preset_r[p], pr, pg, pb, 255);
            host_ui_outline_rect(ren, preset_r[p], 2, 148, 163, 184, 255);
        }
        SDL_Rect swatch = { 900, 212, 314, 68 };
        host_ui_fill_rect(ren, swatch, settings->sidebar_r, settings->sidebar_g, settings->sidebar_b, 255);
        host_ui_outline_rect(ren, swatch, 2, 203, 213, 225, 255);
        snprintf(buf, sizeof(buf), "COLOR #%02X%02X%02X  (%d,%d,%d)",
                 settings->sidebar_r, settings->sidebar_g, settings->sidebar_b,
                 settings->sidebar_r, settings->sidebar_g, settings->sidebar_b);
        host_ui_draw_text(ren, 900, 294, 2, 203, 213, 225, buf, 0);

        /* Live 16:9 screen preview with 4:3 game frame */
        host_ui_draw_text(ren, 656, 360, 2, 148, 163, 184,
                          "LIVE 4:3 SIDEBAR PREVIEW (16:9 SWITCH SCREEN)", 0);
        if (settings->sidebar_mode == SIDEBAR_MODE_BLUR && prev_blur_tex) {
            SDL_RenderCopy(ren, prev_blur_tex, NULL, &prev_outer);
        } else {
            host_ui_fill_rect(ren, prev_outer,
                              settings->sidebar_r, settings->sidebar_g, settings->sidebar_b, 255);
        }
        /* Centered 4:3 inner game preview inside 16:9 box */
        int inner_w = (prev_outer.h * 4) / 3;
        SDL_Rect prev_inner = {
            prev_outer.x + (prev_outer.w - inner_w) / 2,
            prev_outer.y,
            inner_w,
            prev_outer.h
        };
        if (prev_sharp_tex) {
            SDL_RenderCopy(ren, prev_sharp_tex, NULL, &prev_inner);
        }
        host_ui_outline_rect(ren, prev_inner, 1, 255, 255, 255, 160);
        host_ui_outline_rect(ren, prev_outer, 2, 96, 165, 250, 255);

        /* Bottom buttons */
        host_ui_draw_button(ren, btn_save, "SAVE & BACK", 1, 1);
        host_ui_draw_button(ren, btn_reset, "RESET DEFAULTS", 1, 0);

        SDL_RenderPresent(ren);
    }

    host_settings_save(settings, nro_dir);
    host_log_printf("Settings saved: perf=%d cursor_hide=%dms sidebar_mode=%d rgb=(%u,%u,%u) blur=%d",
                    settings->show_perf_overlay, settings->cursor_hide_ms, settings->sidebar_mode,
                    (unsigned)settings->sidebar_r, (unsigned)settings->sidebar_g,
                    (unsigned)settings->sidebar_b, settings->blur_strength);

    if (wheel_tex) SDL_DestroyTexture(wheel_tex);
    if (prev_sharp_tex) SDL_DestroyTexture(prev_sharp_tex);
    if (prev_blur_tex) SDL_DestroyTexture(prev_blur_tex);
    free(wheel_px);
    free(prev_src);
    free(prev_tmp);
    free(prev_dst);
}
