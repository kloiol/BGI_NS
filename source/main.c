#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <switch.h>
#include <SDL2/SDL.h>

#include "openbgi.h"
#include "host_files.h"
#include "host_font.h"
#include "host_log.h"
#include "host_menu.h"
#include "host_settings.h"

#define FALLBACK_BASE_DIR "sdmc:/switch/openbgi"
#define SCREEN_W 1280
#define SCREEN_H 720
#define BLUR_W 160
#define BLUR_H 90
#define PERF_HISTORY 120

typedef struct PerfTracker {
    float ft_ms[PERF_HISTORY];
    float fps_hist[PERF_HISTORY];
    int head;
    int count;
    int64_t last_ns;
    float cur_fps;
    float cur_ft_ms;
    float max_ft_ms;
} PerfTracker;

typedef struct SwitchHost {
    HostFilesCtx files;
    OpenBGI_t *engine;
    SDL_GameController *pad;
    SDL_JoystickID pad_id;
    OpenBGI_PadState_t pad_state;
    int pic_w;
    int pic_h;
    int pic_bpp;
    uint64_t last_cursor_activity_ms;
    int cursor_hidden;
    int open_settings_req;
} SwitchHost;

static const char *applet_type_name(AppletType at) {
    switch (at) {
        case AppletType_Application:       return "Application (Full RAM)";
        case AppletType_SystemApplication: return "SystemApplication (Full RAM)";
        default:                           return "Applet/Other (Limited RAM - use Title Override!)";
    }
}

static uint32_t host_ticks_ms(void *user) {
    (void)user;
    return (uint32_t)SDL_GetTicks64();
}

static int host_perf_ns(void *user, int64_t *out) {
    (void)user;
    if (!out) return 0;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    *out = (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
    return 1;
}

static void host_local_time(void *user, OpenBGI_DateTime_t *out) {
    (void)user;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    time_t now = time(NULL);
    struct tm tm_now;
    if (localtime_r(&now, &tm_now) != NULL) {
        out->year = (uint16_t)(tm_now.tm_year + 1900);
        out->month = (uint16_t)(tm_now.tm_mon + 1);
        out->dayOfWeek = (uint16_t)tm_now.tm_wday;
        out->day = (uint16_t)tm_now.tm_mday;
        out->hour = (uint16_t)tm_now.tm_hour;
        out->minute = (uint16_t)tm_now.tm_min;
        out->second = (uint16_t)tm_now.tm_sec;
        out->millis = 0;
    }
}

static int host_cpu_count(void *user) {
    (void)user;
    return 3;
}

static void sdl_audio_callback(void *userdata, Uint8 *stream, int len) {
    SwitchHost *host = (SwitchHost *)userdata;
    int frames = len / (int)(2 * sizeof(int16_t));
    if (host && host->engine && frames > 0) {
        OpenBGI_AudioRead(host->engine, (int16_t *)stream, frames);
    } else {
        memset(stream, 0, (size_t)len);
    }
}

static void open_first_pad(SDL_GameController **pad_io, SDL_JoystickID *pad_id_io) {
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
                host_log_printf("Opened game controller index=%d id=%d",
                                i, pad_id_io ? (int)*pad_id_io : -1);
                return;
            }
        }
    }
}

static void update_pad_state(SwitchHost *host, uint64_t now_ms) {
    if (!host->pad || !host->engine) return;
    OpenBGI_PadState_t st;
    memset(&st, 0, sizeof(st));
    st.size = (uint32_t)sizeof(st);

    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_A)) st.buttons |= OPENBGI_PAD_SOUTH;
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_B)) st.buttons |= OPENBGI_PAD_EAST;
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_X)) st.buttons |= OPENBGI_PAD_WEST;
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_Y)) st.buttons |= OPENBGI_PAD_NORTH;
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_LEFTSHOULDER)) st.buttons |= OPENBGI_PAD_L1;
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) st.buttons |= OPENBGI_PAD_R1;
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_BACK)) st.buttons |= OPENBGI_PAD_SELECT;
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_START)) st.buttons |= OPENBGI_PAD_START;
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_LEFTSTICK)) st.buttons |= OPENBGI_PAD_L3;
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_RIGHTSTICK)) st.buttons |= OPENBGI_PAD_R3;

    if (SDL_GameControllerGetAxis(host->pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16384) st.buttons |= OPENBGI_PAD_L2;
    if (SDL_GameControllerGetAxis(host->pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16384) st.buttons |= OPENBGI_PAD_R2;

    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_DPAD_UP)) st.dpad |= OPENBGI_DPAD_UP;
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN)) st.dpad |= OPENBGI_DPAD_DOWN;
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_DPAD_LEFT)) st.dpad |= OPENBGI_DPAD_LEFT;
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) st.dpad |= OPENBGI_DPAD_RIGHT;

    st.leftX = SDL_GameControllerGetAxis(host->pad, SDL_CONTROLLER_AXIS_LEFTX);
    st.leftY = SDL_GameControllerGetAxis(host->pad, SDL_CONTROLLER_AXIS_LEFTY);
    st.rightX = SDL_GameControllerGetAxis(host->pad, SDL_CONTROLLER_AXIS_RIGHTX);
    st.rightY = SDL_GameControllerGetAxis(host->pad, SDL_CONTROLLER_AXIS_RIGHTY);

    /* Track stick or D-pad cursor activity for configurable auto-hide */
    if (st.dpad != 0 || abs(st.leftX) > 6000 || abs(st.leftY) > 6000) {
        host->last_cursor_activity_ms = now_ms;
        host->cursor_hidden = 0;
    }

    host->pad_state = st;
    OpenBGI_Pad(host->engine, 0, &host->pad_state);

    /* L + R + Minus opens in-game Settings overlay */
    if ((st.buttons & (OPENBGI_PAD_L1 | OPENBGI_PAD_R1 | OPENBGI_PAD_SELECT)) ==
        (OPENBGI_PAD_L1 | OPENBGI_PAD_R1 | OPENBGI_PAD_SELECT)) {
        host->open_settings_req = 1;
    }

    /* L + R + Plus returns cleanly to launcher menu */
    if ((st.buttons & (OPENBGI_PAD_L1 | OPENBGI_PAD_R1 | OPENBGI_PAD_START)) ==
        (OPENBGI_PAD_L1 | OPENBGI_PAD_R1 | OPENBGI_PAD_START)) {
        host_log_printf("Exit combo (L+R+Plus) pressed; returning to menu");
        OpenBGI_Close(host->engine);
    }
}

static int answer_request(const OpenBGI_Request_t *q) {
    if (!q) return 0;
    if (q->kind == OPENBGI_ASK_MESSAGE) {
        host_log_printf("OpenBGI Request MESSAGE id=%u flags=0x%x caption='%s' text='%s'",
                        (unsigned)q->id,
                        (unsigned)q->u.message.flags,
                        q->u.message.caption ? q->u.message.caption : "",
                        q->u.message.text ? q->u.message.text : "");
        return OPENBGI_IDOK;
    }
    host_log_printf("OpenBGI Request id=%u kind=%d -> answering 0", (unsigned)q->id, q->kind);
    return 0;
}

static int clampi(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void read_extra_flags(const char *game_path, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!game_path || game_path[0] == '\0') return;
    char flag_path[1200];
    snprintf(flag_path, sizeof(flag_path), "%s/openbgi_flags.txt", game_path);
    FILE *fp = fopen(flag_path, "rb");
    if (!fp) return;
    if (fgets(out, (int)cap, fp) != NULL) {
        size_t len = strlen(out);
        while (len > 0 && (out[len - 1] == '\r' || out[len - 1] == '\n' ||
                           out[len - 1] == ' '  || out[len - 1] == '\t')) {
            out[--len] = '\0';
        }
    }
    fclose(fp);
}

static void perf_record(PerfTracker *pt) {
    int64_t now_ns = 0;
    if (!host_perf_ns(NULL, &now_ns)) return;
    if (pt->last_ns == 0) {
        pt->last_ns = now_ns;
        return;
    }
    float dt_ms = (float)(now_ns - pt->last_ns) / 1000000.0f;
    pt->last_ns = now_ns;
    if (dt_ms < 0.1f) dt_ms = 0.1f;
    if (dt_ms > 250.0f) dt_ms = 250.0f;
    float fps = 1000.0f / dt_ms;
    if (fps > 120.0f) fps = 120.0f;

    pt->ft_ms[pt->head] = dt_ms;
    pt->fps_hist[pt->head] = fps;
    pt->head = (pt->head + 1) % PERF_HISTORY;
    if (pt->count < PERF_HISTORY) pt->count++;

    /* Smooth readout over recent 15 frames */
    int n = pt->count < 15 ? pt->count : 15;
    float sum_ft = 0.0f;
    float max_ft = 0.0f;
    for (int i = 0; i < n; ++i) {
        int idx = (pt->head - 1 - i + PERF_HISTORY) % PERF_HISTORY;
        float v = pt->ft_ms[idx];
        sum_ft += v;
        if (v > max_ft) max_ft = v;
    }
    pt->cur_ft_ms = sum_ft / (float)n;
    pt->cur_fps = (pt->cur_ft_ms > 0.01f) ? (1000.0f / pt->cur_ft_ms) : 0.0f;
    pt->max_ft_ms = max_ft;
}

static void perf_draw_overlay(SDL_Renderer *ren, const PerfTracker *pt) {
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_Rect box = { 16, 16, 356, 198 };
    host_ui_fill_rect(ren, box, 12, 16, 24, 210);
    host_ui_outline_rect(ren, box, 2, 56, 189, 248, 220);

    char hdr[80];
    snprintf(hdr, sizeof(hdr), "FPS:%4.1f  FT:%4.1fms (MAX %4.1f)",
             pt->cur_fps, pt->cur_ft_ms, pt->max_ft_ms);
    host_ui_draw_text(ren, box.x + 12, box.y + 10, 1, 241, 245, 249, hdr, 0);

    /* Graph 1: Frametime (0 .. 50 ms) */
    SDL_Rect g1 = { box.x + 12, box.y + 34, 332, 66 };
    host_ui_fill_rect(ren, g1, 20, 26, 38, 220);
    host_ui_outline_rect(ren, g1, 1, 51, 65, 85, 255);
    /* 16.6ms target line */
    int y16 = g1.y + g1.h - (int)((16.67f / 50.0f) * (float)g1.h);
    SDL_SetRenderDrawColor(ren, 74, 222, 128, 120);
    SDL_RenderDrawLine(ren, g1.x + 1, y16, g1.x + g1.w - 2, y16);
    host_ui_draw_text(ren, g1.x + 4, g1.y + 3, 1, 148, 163, 184, "FRAMETIME (0-50ms)", 0);

    /* Graph 2: Frame Rate (0 .. 65 FPS) */
    SDL_Rect g2 = { box.x + 12, box.y + 114, 332, 66 };
    host_ui_fill_rect(ren, g2, 20, 26, 38, 220);
    host_ui_outline_rect(ren, g2, 1, 51, 65, 85, 255);
    int y60 = g2.y + g2.h - (int)((60.0f / 65.0f) * (float)g2.h);
    SDL_SetRenderDrawColor(ren, 56, 189, 248, 120);
    SDL_RenderDrawLine(ren, g2.x + 1, y60, g2.x + g2.w - 2, y60);
    host_ui_draw_text(ren, g2.x + 4, g2.y + 3, 1, 148, 163, 184, "FRAMERATE (0-65 FPS)", 0);

    int n = pt->count;
    for (int i = 0; i < n; ++i) {
        int idx = (pt->head - n + i + PERF_HISTORY) % PERF_HISTORY;
        int bx = g1.x + 2 + (i * (g1.w - 4)) / PERF_HISTORY;
        int bw = 2;

        float ft = pt->ft_ms[idx];
        int h1 = clampi((int)((ft / 50.0f) * (float)(g1.h - 4)), 1, g1.h - 4);
        uint8_t r = 74, g = 222, b = 128;
        if (ft > 34.0f)      { r = 248; g = 113; b = 113; }
        else if (ft > 19.0f) { r = 251; g = 191; b = 36;  }
        SDL_Rect bar1 = { bx, g1.y + g1.h - 2 - h1, bw, h1 };
        host_ui_fill_rect(ren, bar1, r, g, b, 235);

        float fps = pt->fps_hist[idx];
        int h2 = clampi((int)((fps / 65.0f) * (float)(g2.h - 4)), 1, g2.h - 4);
        SDL_Rect bar2 = { bx, g2.y + g2.h - 2 - h2, bw, h2 };
        host_ui_fill_rect(ren, bar2, 56, 189, 248, 235);
    }

    host_ui_draw_text(ren, box.x + 12, box.y + 185, 1, 148, 163, 184,
                      "L+R+MINUS: SETTINGS   L+R+PLUS: MENU", 0);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
}

static void downsample_frame_to_blur_src(const OpenBGI_Frame_t *frame, uint32_t *out_argb) {
    if (!frame || !frame->pixels || frame->width <= 0 || frame->height <= 0 || !out_argb) return;
    const uint8_t *base = (const uint8_t *)frame->pixels;
    for (int y = 0; y < BLUR_H; ++y) {
        int sy = (y * frame->height) / BLUR_H;
        const uint8_t *srow = base + (size_t)sy * (size_t)frame->pitch;
        uint32_t *drow = out_argb + (size_t)y * (size_t)BLUR_W;
        if (frame->bpp == 16) {
            const uint16_t *s16 = (const uint16_t *)srow;
            for (int x = 0; x < BLUR_W; ++x) {
                int sx = (x * frame->width) / BLUR_W;
                uint16_t p = s16[sx];
                uint32_t r = ((p >> 10) & 31u) * 255u / 31u;
                uint32_t g = ((p >> 5) & 31u) * 255u / 31u;
                uint32_t b = (p & 31u) * 255u / 31u;
                drow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        } else {
            const uint32_t *s32 = (const uint32_t *)srow;
            for (int x = 0; x < BLUR_W; ++x) {
                int sx = (x * frame->width) / BLUR_W;
                drow[x] = 0xFF000000u | (s32[sx] & 0x00FFFFFFu);
            }
        }
    }
}

static int run_game_session(SDL_Renderer *ren,
                            SDL_GameController **pad_io,
                            SDL_JoystickID *pad_id_io,
                            const char *nro_dir,
                            const char *data_dir,
                            const char *game_path,
                            const char *engine_profile,
                            HostSettings *settings,
                            char *err_out,
                            size_t err_out_size) {
    if (err_out && err_out_size > 0) err_out[0] = '\0';

    SDL_RenderSetLogicalSize(ren, SCREEN_W, SCREEN_H);

    SwitchHost *host = (SwitchHost *)calloc(1, sizeof(*host));
    OpenBGI_Frame_t *frame = (OpenBGI_Frame_t *)calloc(1, sizeof(*frame));
    OpenBGI_Request_t *req = (OpenBGI_Request_t *)calloc(1, sizeof(*req));
    uint32_t *blur_src = (uint32_t *)calloc((size_t)BLUR_W * (size_t)BLUR_H, sizeof(uint32_t));
    uint32_t *blur_tmp = (uint32_t *)calloc((size_t)BLUR_W * (size_t)BLUR_H, sizeof(uint32_t));
    uint32_t *blur_dst = (uint32_t *)calloc((size_t)BLUR_W * (size_t)BLUR_H, sizeof(uint32_t));
    PerfTracker *perf = (PerfTracker *)calloc(1, sizeof(*perf));

    if (!host || !frame || !req || !blur_src || !blur_tmp || !blur_dst || !perf) {
        snprintf(err_out, err_out_size, "OUT OF MEMORY STARTING ENGINE.");
        host_log_printf("ERROR: Out of memory allocating session structs");
        free(host); free(frame); free(req);
        free(blur_src); free(blur_tmp); free(blur_dst); free(perf);
        return 0;
    }

    host->pad = pad_io ? *pad_io : NULL;
    host->pad_id = pad_id_io ? *pad_id_io : -1;
    host->last_cursor_activity_ms = SDL_GetTicks64();
    host_files_init(&host->files, nro_dir, data_dir, game_path);

    OpenBGI_Files_t files_tbl;
    host_files_fill_table(&files_tbl);

    OpenBGI_Machine_t machine_tbl;
    memset(&machine_tbl, 0, sizeof(machine_tbl));
    machine_tbl.size = (uint32_t)sizeof(machine_tbl);
    machine_tbl.cpuCount = host_cpu_count;

    OpenBGI_Host_t bgi_host;
    memset(&bgi_host, 0, sizeof(bgi_host));
    bgi_host.size = (uint32_t)sizeof(bgi_host);
    bgi_host.api = OPENBGI_API_VERSION;
    bgi_host.user = &host->files;
    bgi_host.ticksMs = host_ticks_ms;
    bgi_host.perfNs = host_perf_ns;
    bgi_host.localTime = host_local_time;
    bgi_host.caps = 0;
    bgi_host.files = &files_tbl;
    bgi_host.machine = &machine_tbl;

    host_log_printf("Game session: OpenBGI_New (header API=0x%08x, lib API=0x%08x)...",
                    (unsigned)OPENBGI_API_VERSION, (unsigned)OpenBGI_ApiVersion());
    host->engine = OpenBGI_New(&bgi_host);
    if (!host->engine) {
        snprintf(err_out, err_out_size, "OPENBGI_NEW FAILED (SEE OPENBGI_CRASHLOG.TXT).");
        host_log_printf("ERROR: OpenBGI_New returned NULL");
        free(host); free(frame); free(req);
        free(blur_src); free(blur_tmp); free(blur_dst); free(perf);
        return 0;
    }

    int set_ok = OpenBGI_InputSettings(
        host->engine,
        "{\"defaults\":{\"pad\":{\"east\":\"confirm\",\"south\":\"cancel\"}}}");
    host_log_printf("OpenBGI_InputSettings returned %d", set_ok);

    SDL_AudioSpec want;
    SDL_zero(want);
    want.freq = OPENBGI_AUDIO_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = sdl_audio_callback;
    want.userdata = host;
    SDL_AudioDeviceID audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, NULL, 0);
    host_log_printf("SDL_OpenAudioDevice -> id=%u (err='%s')",
                    (unsigned)audio_dev, audio_dev == 0 ? SDL_GetError() : "ok");

    frame->size = (uint32_t)sizeof(*frame);
    req->size = (uint32_t)sizeof(*req);

    char extra_flags[256];
    read_extra_flags(game_path, extra_flags, sizeof(extra_flags));

    char cmd_line[1536];
    int use_eng = (engine_profile && engine_profile[0] != '\0' &&
                   strcmp(engine_profile, "AUTO") != 0);
    if (use_eng && extra_flags[0] != '\0') {
        snprintf(cmd_line, sizeof(cmd_line), "--engine=%s %s \"%s\"",
                 engine_profile, extra_flags, game_path);
    } else if (use_eng) {
        snprintf(cmd_line, sizeof(cmd_line), "--engine=%s \"%s\"",
                 engine_profile, game_path);
    } else if (extra_flags[0] != '\0') {
        snprintf(cmd_line, sizeof(cmd_line), "%s \"%s\"",
                 extra_flags, game_path);
    } else {
        snprintf(cmd_line, sizeof(cmd_line), "\"%s\"", game_path);
    }
    host_log_printf("Game session: OpenBGI_Start(%s)...", cmd_line);
    int start_rc = OpenBGI_Start(host->engine, cmd_line);
    host_log_printf("OpenBGI_Start returned %d (OPENBGI_RUNNING=%d)", start_rc, OPENBGI_RUNNING);

    SDL_Texture *fb_tex = NULL;
    SDL_Texture *blur_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                              SDL_TEXTUREACCESS_STREAMING, BLUR_W, BLUR_H);
    if (blur_tex) SDL_SetTextureScaleMode(blur_tex, SDL_ScaleModeLinear);

    SDL_Rect game_dst = { 0, 0, SCREEN_W, SCREEN_H };
    int has_sidebars = 0;
    int blur_has_data = 0;
    int blur_force_refresh = 1;
    int ok = 1;

    if (start_rc != OPENBGI_RUNNING) {
        snprintf(err_out, err_out_size,
                 "FAILED TO START GAME (CODE %d) - CHECK OPENBGI_CRASHLOG.TXT.", start_rc);
        ok = 0;
    } else {
        if (audio_dev != 0) {
            SDL_PauseAudioDevice(audio_dev, 0);
            OpenBGI_SetAudioLead(host->engine, 80);
        }

        bool running = true;
        uint64_t frame_num = 0;
        while (appletMainLoop() && running) {
            while (OpenBGI_NextRequest(host->engine, req)) {
                OpenBGI_Answer(host->engine, req->id, answer_request(req));
            }

            int rf = OpenBGI_RunFrame(host->engine, frame);
            if (frame_num < 5 || rf != OPENBGI_RUNNING) {
                host_log_printf(
                    "Frame %llu: rc=%d pixels=%p %dx%d bpp=%d pitch=%d changes=%d expose=%d presented=%d idleMs=%d",
                    (unsigned long long)frame_num, rf, (const void *)frame->pixels,
                    frame->width, frame->height, frame->bpp, frame->pitch,
                    frame->changes, frame->expose, frame->presented, frame->idleMs);
            }
            frame_num++;
            if (rf != OPENBGI_RUNNING) {
                break;
            }

            if (frame->pixels && frame->width > 0 && frame->height > 0) {
                if (!fb_tex || frame->width != host->pic_w ||
                    frame->height != host->pic_h || frame->bpp != host->pic_bpp) {
                    if (fb_tex) SDL_DestroyTexture(fb_tex);
                    Uint32 fmt = (frame->bpp == 16) ? SDL_PIXELFORMAT_RGB555
                                                    : SDL_PIXELFORMAT_ARGB8888;
                    fb_tex = SDL_CreateTexture(
                        ren, fmt, SDL_TEXTUREACCESS_STREAMING, frame->width, frame->height);
                    if (fb_tex) {
                        SDL_SetTextureScaleMode(fb_tex, SDL_ScaleModeLinear);
                        host_log_printf("Created framebuffer texture %dx%d bpp=%d",
                                        frame->width, frame->height, frame->bpp);
                    }
                    float sx = (float)SCREEN_W / (float)frame->width;
                    float sy = (float)SCREEN_H / (float)frame->height;
                    float sc = (sx < sy) ? sx : sy;
                    int dw = (int)((float)frame->width * sc + 0.5f);
                    int dh = (int)((float)frame->height * sc + 0.5f);
                    game_dst.w = dw;
                    game_dst.h = dh;
                    game_dst.x = (SCREEN_W - dw) / 2;
                    game_dst.y = (SCREEN_H - dh) / 2;
                    has_sidebars = (game_dst.x > 4) ? 1 : 0;
                    host_log_printf("Viewport game_dst=(%d,%d %dx%d) has_sidebars=%d",
                                    game_dst.x, game_dst.y, game_dst.w, game_dst.h, has_sidebars);
                    host->pic_w = frame->width;
                    host->pic_h = frame->height;
                    host->pic_bpp = frame->bpp;
                    blur_force_refresh = 1;
                }
                if (fb_tex && frame->changes != 0) {
                    SDL_UpdateTexture(fb_tex, NULL, frame->pixels, frame->pitch);
                }
                if (has_sidebars && settings->sidebar_mode == SIDEBAR_MODE_BLUR &&
                    blur_tex && (frame->changes != 0 || blur_force_refresh)) {
                    downsample_frame_to_blur_src(frame, blur_src);
                    float sigma = (float)settings->blur_strength * 0.65f;
                    host_gaussian_blur_argb(blur_src, blur_dst, blur_tmp, BLUR_W, BLUR_H, sigma);
                    SDL_UpdateTexture(blur_tex, NULL, blur_dst, BLUR_W * (int)sizeof(uint32_t));
                    blur_has_data = 1;
                    blur_force_refresh = 0;
                }
            }

            uint64_t now_ms = SDL_GetTicks64();
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_QUIT) {
                    host_log_printf("SDL_QUIT received during game");
                    OpenBGI_Close(host->engine);
                    running = false;
                } else if (ev.type == SDL_CONTROLLERDEVICEADDED) {
                    open_first_pad(&host->pad, &host->pad_id);
                } else if (ev.type == SDL_CONTROLLERDEVICEREMOVED) {
                    if (host->pad && ev.cdevice.which == host->pad_id) {
                        SDL_GameControllerClose(host->pad);
                        host->pad = NULL;
                        host->pad_id = -1;
                        OpenBGI_Pad(host->engine, 0, NULL);
                        open_first_pad(&host->pad, &host->pad_id);
                    }
                } else if ((ev.type == SDL_FINGERDOWN ||
                            ev.type == SDL_FINGERMOTION ||
                            ev.type == SDL_FINGERUP) &&
                           host->pic_w > 0 && host->pic_h > 0 &&
                           game_dst.w > 0 && game_dst.h > 0) {
                    host->last_cursor_activity_ms = now_ms;
                    host->cursor_hidden = 0;
                    int phase = (ev.type == SDL_FINGERDOWN)
                                    ? OPENBGI_TOUCH_DOWN
                                    : (ev.type == SDL_FINGERMOTION ? OPENBGI_TOUCH_MOVE
                                                                   : OPENBGI_TOUCH_UP);
                    float sx = ev.tfinger.x * (float)SCREEN_W;
                    float sy = ev.tfinger.y * (float)SCREEN_H;
                    int gx = clampi((int)(((sx - (float)game_dst.x) / (float)game_dst.w) *
                                          (float)(host->pic_w - 1) + 0.5f),
                                    0, host->pic_w - 1);
                    int gy = clampi((int)(((sy - (float)game_dst.y) / (float)game_dst.h) *
                                          (float)(host->pic_h - 1) + 0.5f),
                                    0, host->pic_h - 1);
                    OpenBGI_Touch(host->engine, (int)ev.tfinger.fingerId, phase, gx, gy);
                }
            }

            update_pad_state(host, now_ms);

            /* Open live in-game settings overlay if L+R+Minus was pressed */
            if (host->open_settings_req) {
                host->open_settings_req = 0;
                if (audio_dev != 0) SDL_PauseAudioDevice(audio_dev, 1);
                host_settings_run_ui(ren, &host->pad, &host->pad_id, settings, nro_dir);
                SDL_RenderSetLogicalSize(ren, SCREEN_W, SCREEN_H);
                blur_force_refresh = 1;
                perf->last_ns = 0;
                if (audio_dev != 0) SDL_PauseAudioDevice(audio_dev, 0);
            }

            /* Configurable fast cursor auto-hide */
            if (!host->cursor_hidden &&
                (now_ms - host->last_cursor_activity_ms) >= (uint64_t)settings->cursor_hide_ms) {
                OpenBGI_PointerPlace(host->engine, -100, -100);
                host->cursor_hidden = 1;
            }

            OpenBGI_PumpEvents(host->engine);
            OpenBGI_RunAudio(host->engine);

            /* Render 4:3 sidebars (custom color or Gaussian blur) + crisp game frame */
            if (has_sidebars && settings->sidebar_mode == SIDEBAR_MODE_COLOR) {
                SDL_SetRenderDrawColor(ren, settings->sidebar_r, settings->sidebar_g, settings->sidebar_b, 255);
            } else {
                SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
            }
            SDL_RenderClear(ren);

            if (has_sidebars && settings->sidebar_mode == SIDEBAR_MODE_BLUR &&
                blur_tex && blur_has_data && frame->expose == OPENBGI_EXPOSE_PICTURE) {
                SDL_Rect full = { 0, 0, SCREEN_W, SCREEN_H };
                SDL_RenderCopy(ren, blur_tex, NULL, &full);
            }

            if (fb_tex && frame->expose == OPENBGI_EXPOSE_PICTURE) {
                SDL_RenderCopy(ren, fb_tex, NULL, &game_dst);
            }

            perf_record(perf);
            if (settings->show_perf_overlay) {
                perf_draw_overlay(ren, perf);
            }

            SDL_RenderPresent(ren);
        }
    }

    host_log_printf("Game session teardown...");
    if (audio_dev != 0) {
        SDL_PauseAudioDevice(audio_dev, 1);
        SDL_CloseAudioDevice(audio_dev);
        audio_dev = 0;
    }

    int exit_code = OpenBGI_Stop(host->engine);
    host_log_printf("OpenBGI_Stop returned %d", exit_code);
    while (OpenBGI_NextRequest(host->engine, req)) {
        OpenBGI_Answer(host->engine, req->id, answer_request(req));
    }

    if (pad_io) *pad_io = host->pad;
    if (pad_id_io) *pad_id_io = host->pad_id;

    OpenBGI_Delete(host->engine);
    if (fb_tex) SDL_DestroyTexture(fb_tex);
    if (blur_tex) SDL_DestroyTexture(blur_tex);
    free(frame); free(req); free(host);
    free(blur_src); free(blur_tmp); free(blur_dst); free(perf);
    return ok;
}

int main(int argc, char **argv) {
    char nro_dir[512];
    host_log_resolve_nro_dir((argc > 0 && argv) ? argv[0] : NULL,
                             FALLBACK_BASE_DIR, nro_dir, sizeof(nro_dir));
    host_log_init(nro_dir);
    host_log_printf("argv[0] = '%s'", (argc > 0 && argv && argv[0]) ? argv[0] : "(null)");
    host_log_printf("Resolved NRO dir = '%s'", nro_dir);

    AppletType at = appletGetAppletType();
    int is_full_ram = (at == AppletType_Application || at == AppletType_SystemApplication) ? 1 : 0;
    host_log_printf("AppletType = %d (%s)", (int)at, applet_type_name(at));

    char games_dir[640];
    char data_dir[640];
    snprintf(games_dir, sizeof(games_dir), "%s/games", nro_dir);
    snprintf(data_dir, sizeof(data_dir), "%s/data", nro_dir);

    int games_ok = host_files_ensure_dir(games_dir);
    int data_ok = host_files_ensure_dir(data_dir);
    host_log_printf("Ensured games_dir='%s' (ok=%d), data_dir='%s' (ok=%d)",
                    games_dir, games_ok, data_dir, data_ok);

    HostSettings settings;
    host_settings_load(&settings, nro_dir);

    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");

    host_log_printf("Step 1: SDL_Init...");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
        host_log_printf("ERROR: SDL_Init failed: %s", SDL_GetError());
        host_log_shutdown("sdl_init_failed");
        return 1;
    }

    host_log_printf("Step 2: SDL_CreateWindow & SDL_CreateRenderer...");
    SDL_Window *win = SDL_CreateWindow(
        "OpenBGI Switch",
        SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED,
        SCREEN_W,
        SCREEN_H,
        SDL_WINDOW_FULLSCREEN_DESKTOP);
    if (!win) {
        host_log_printf("ERROR: SDL_CreateWindow failed: %s", SDL_GetError());
        SDL_Quit();
        host_log_shutdown("sdl_window_failed");
        return 1;
    }

    SDL_Renderer *ren = SDL_CreateRenderer(
        win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) {
        host_log_printf("ERROR: SDL_CreateRenderer failed: %s", SDL_GetError());
        SDL_DestroyWindow(win);
        SDL_Quit();
        host_log_shutdown("sdl_renderer_failed");
        return 1;
    }

    SDL_GameController *pad = NULL;
    SDL_JoystickID pad_id = -1;
    open_first_pad(&pad, &pad_id);

    char status_banner[256];
    status_banner[0] = '\0';
    char engine_profile[32];
    snprintf(engine_profile, sizeof(engine_profile), "AUTO");

    while (appletMainLoop()) {
        char selected_game[1024];
        HostMenuAction act = host_menu_run(
            ren, &pad, &pad_id, games_dir, is_full_ram,
            status_banner, engine_profile, sizeof(engine_profile),
            selected_game, sizeof(selected_game));

        if (act == HOST_MENU_SETTINGS) {
            host_settings_run_ui(ren, &pad, &pad_id, &settings, nro_dir);
            continue;
        }
        if (act != HOST_MENU_LAUNCH || selected_game[0] == '\0') {
            break;
        }

        status_banner[0] = '\0';
        (void)run_game_session(
            ren, &pad, &pad_id, nro_dir, data_dir, selected_game,
            engine_profile, &settings, status_banner, sizeof(status_banner));
    }

    host_log_printf("Final teardown...");
    if (pad) {
        SDL_GameControllerClose(pad);
    }
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    host_log_shutdown("clean_exit");
    return 0;
}
