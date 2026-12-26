#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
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
#include "host_log.h"
#include "host_menu.h"

#define FALLBACK_BASE_DIR "sdmc:/switch/openbgi"

typedef struct SwitchHost {
    HostFilesCtx files;
    OpenBGI_t *engine;
    SDL_GameController *pad;
    SDL_JoystickID pad_id;
    OpenBGI_PadState_t pad_state;
    int pic_w;
    int pic_h;
    int pic_bpp;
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

static void update_pad_state(SwitchHost *host) {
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

    host->pad_state = st;
    OpenBGI_Pad(host->engine, 0, &host->pad_state);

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

/*
 * Runs a single selected visual novel session in OpenBGI.
 * Returns 1 if the game ran and exited normally, or 0 if it failed to start
 * (with an explanatory message written to err_out).
 */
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

static int run_game_session(SDL_Renderer *ren,
                            SDL_GameController **pad_io,
                            SDL_JoystickID *pad_id_io,
                            const char *nro_dir,
                            const char *data_dir,
                            const char *game_path,
                            const char *engine_profile,
                            char *err_out,
                            size_t err_out_size) {
    if (err_out && err_out_size > 0) err_out[0] = '\0';

    SwitchHost *host = (SwitchHost *)calloc(1, sizeof(*host));
    OpenBGI_Frame_t *frame = (OpenBGI_Frame_t *)calloc(1, sizeof(*frame));
    OpenBGI_Request_t *req = (OpenBGI_Request_t *)calloc(1, sizeof(*req));
    if (!host || !frame || !req) {
        snprintf(err_out, err_out_size, "OUT OF MEMORY STARTING ENGINE.");
        host_log_printf("ERROR: Out of memory allocating session structs");
        free(host);
        free(frame);
        free(req);
        return 0;
    }

    host->pad = pad_io ? *pad_io : NULL;
    host->pad_id = pad_id_io ? *pad_id_io : -1;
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
        free(frame);
        free(req);
        free(host);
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
                    if (!fb_tex) {
                        host_log_printf("ERROR: SDL_CreateTexture(%dx%d) failed: %s",
                                        frame->width, frame->height, SDL_GetError());
                    } else {
                        host_log_printf("Created framebuffer texture %dx%d bpp=%d",
                                        frame->width, frame->height, frame->bpp);
                    }
                    SDL_RenderSetLogicalSize(ren, frame->width, frame->height);
                    host->pic_w = frame->width;
                    host->pic_h = frame->height;
                    host->pic_bpp = frame->bpp;
                }
                if (fb_tex && frame->changes != 0) {
                    SDL_UpdateTexture(fb_tex, NULL, frame->pixels, frame->pitch);
                }
            }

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
                           host->pic_w > 0 && host->pic_h > 0) {
                    int phase = (ev.type == SDL_FINGERDOWN)
                                    ? OPENBGI_TOUCH_DOWN
                                    : (ev.type == SDL_FINGERMOTION ? OPENBGI_TOUCH_MOVE
                                                                   : OPENBGI_TOUCH_UP);
                    int gx = clampi((int)(ev.tfinger.x * (float)(host->pic_w - 1) + 0.5f),
                                    0, host->pic_w - 1);
                    int gy = clampi((int)(ev.tfinger.y * (float)(host->pic_h - 1) + 0.5f),
                                    0, host->pic_h - 1);
                    OpenBGI_Touch(host->engine, (int)ev.tfinger.fingerId, phase, gx, gy);
                }
            }

            update_pad_state(host);
            OpenBGI_PumpEvents(host->engine);
            OpenBGI_RunAudio(host->engine);

            SDL_RenderClear(ren);
            if (fb_tex && frame->expose == OPENBGI_EXPOSE_PICTURE) {
                SDL_RenderCopy(ren, fb_tex, NULL, NULL);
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
    free(frame);
    free(req);
    free(host);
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

    /* Auto-create <nro_dir>/games and <nro_dir>/data on first boot */
    char games_dir[640];
    char data_dir[640];
    snprintf(games_dir, sizeof(games_dir), "%s/games", nro_dir);
    snprintf(data_dir, sizeof(data_dir), "%s/data", nro_dir);

    int games_ok = host_files_ensure_dir(games_dir);
    int data_ok = host_files_ensure_dir(data_dir);
    host_log_printf("Ensured games_dir='%s' (ok=%d), data_dir='%s' (ok=%d)",
                    games_dir, games_ok, data_dir, data_ok);

    /* Use deterministic positional mapping on Switch:
     * SDL_CONTROLLER_BUTTON_B = East (Switch A), BUTTON_A = South (Switch B),
     * SDL_CONTROLLER_BUTTON_Y = North (Switch X), BUTTON_X = West (Switch Y). */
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
        1280,
        720,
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

        if (act != HOST_MENU_LAUNCH || selected_game[0] == '\0') {
            break;
        }

        status_banner[0] = '\0';
        (void)run_game_session(
            ren, &pad, &pad_id, nro_dir, data_dir, selected_game,
            engine_profile, status_banner, sizeof(status_banner));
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
