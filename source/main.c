#define _POSIX_C_SOURCE 200809L

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <switch.h>
#include <SDL2/SDL.h>

#include "openbgi.h"
#include "host_files.h"

#define BASE_DIR       "sdmc:/switch/openbgi"
#define GAMES_DIR      "sdmc:/switch/openbgi/games"
#define USER_DATA_DIR  "sdmc:/switch/openbgi/data"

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
    return 3; /* Switch grants 3 Cortex-A57 cores to homebrew */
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

static void open_first_pad(SwitchHost *host) {
    if (host->pad != NULL) return;
    int n = SDL_NumJoysticks();
    for (int i = 0; i < n; ++i) {
        if (SDL_IsGameController(i)) {
            SDL_GameController *gc = SDL_GameControllerOpen(i);
            if (gc) {
                host->pad = gc;
                host->pad_id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(gc));
                return;
            }
        }
    }
}

static void update_pad_state(SwitchHost *host) {
    if (!host->pad) return;
    OpenBGI_PadState_t st;
    memset(&st, 0, sizeof(st));
    st.size = (uint32_t)sizeof(st);

    /* With SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS="1", A=East, B=South, X=North, Y=West */
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_B)) st.buttons |= OPENBGI_PAD_SOUTH;
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_A)) st.buttons |= OPENBGI_PAD_EAST;
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_Y)) st.buttons |= OPENBGI_PAD_WEST;
    if (SDL_GameControllerGetButton(host->pad, SDL_CONTROLLER_BUTTON_X)) st.buttons |= OPENBGI_PAD_NORTH;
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

    /* Emergency clean exit combo: L + R + Plus */
    if ((st.buttons & (OPENBGI_PAD_L1 | OPENBGI_PAD_R1 | OPENBGI_PAD_START)) ==
        (OPENBGI_PAD_L1 | OPENBGI_PAD_R1 | OPENBGI_PAD_START)) {
        OpenBGI_Close(host->engine);
    }
}

static int answer_request(const OpenBGI_Request_t *q) {
    if (!q) return 0;
    if (q->kind == OPENBGI_ASK_MESSAGE) {
        return OPENBGI_IDOK;
    }
    return 0;
}

static int clampi(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
        return 1;
    }
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "1");

    SDL_Window *win = SDL_CreateWindow(
        "OpenBGI Switch",
        SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED,
        1280,
        720,
        SDL_WINDOW_FULLSCREEN_DESKTOP);
    if (!win) {
        SDL_Quit();
        return 1;
    }

    SDL_Renderer *ren = SDL_CreateRenderer(
        win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) {
        SDL_DestroyWindow(win);
        SDL_Quit();
        return 1;
    }

    char game_path[1024];
    int found_game = host_files_find_first_game(GAMES_DIR, game_path, sizeof(game_path));

    SwitchHost host;
    memset(&host, 0, sizeof(host));
    host.pad_id = -1;
    host_files_init(&host.files, BASE_DIR, USER_DATA_DIR, found_game ? game_path : GAMES_DIR);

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
    bgi_host.user = &host.files;
    bgi_host.ticksMs = host_ticks_ms;
    bgi_host.perfNs = host_perf_ns;
    bgi_host.localTime = host_local_time;
    bgi_host.caps = 0; /* Let OpenBGI draw in-frame pointer, dialogs, and OSK */
    bgi_host.files = &files_tbl;
    bgi_host.machine = &machine_tbl;

    host.engine = OpenBGI_New(&bgi_host);
    if (!host.engine) {
        SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        SDL_Quit();
        return 1;
    }

    /* Nintendo convention: East (A) = confirm, South (B) = cancel */
    OpenBGI_InputSettings(
        host.engine,
        "{\"defaults\":{\"pad\":{\"east\":\"confirm\",\"south\":\"cancel\"}}}");

    open_first_pad(&host);

    char cmd_line[1200];
    if (found_game) {
        snprintf(cmd_line, sizeof(cmd_line), "\"%s\"", game_path);
    } else {
        cmd_line[0] = '\0';
    }

    SDL_AudioSpec want;
    SDL_zero(want);
    want.freq = OPENBGI_AUDIO_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = sdl_audio_callback;
    want.userdata = &host;
    SDL_AudioDeviceID audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, NULL, 0);

    SDL_Texture *fb_tex = NULL;
    OpenBGI_Frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.size = (uint32_t)sizeof(frame);

    OpenBGI_Request_t req;
    memset(&req, 0, sizeof(req));
    req.size = (uint32_t)sizeof(req);

    if (found_game && OpenBGI_Start(host.engine, cmd_line) == OPENBGI_RUNNING) {
        if (audio_dev != 0) {
            SDL_PauseAudioDevice(audio_dev, 0);
            OpenBGI_SetAudioLead(host.engine, 80);
        }

        bool running = true;
        while (appletMainLoop() && running) {
            while (OpenBGI_NextRequest(host.engine, &req)) {
                OpenBGI_Answer(host.engine, req.id, answer_request(&req));
            }

            if (OpenBGI_RunFrame(host.engine, &frame) != OPENBGI_RUNNING) {
                break;
            }

            if (frame.pixels && frame.width > 0 && frame.height > 0) {
                if (!fb_tex || frame.width != host.pic_w ||
                    frame.height != host.pic_h || frame.bpp != host.pic_bpp) {
                    if (fb_tex) SDL_DestroyTexture(fb_tex);
                    Uint32 fmt = (frame.bpp == 16) ? SDL_PIXELFORMAT_RGB555
                                                   : SDL_PIXELFORMAT_ARGB8888;
                    fb_tex = SDL_CreateTexture(
                        ren, fmt, SDL_TEXTUREACCESS_STREAMING, frame.width, frame.height);
                    SDL_RenderSetLogicalSize(ren, frame.width, frame.height);
                    host.pic_w = frame.width;
                    host.pic_h = frame.height;
                    host.pic_bpp = frame.bpp;
                }
                if (fb_tex && frame.changes != 0) {
                    SDL_UpdateTexture(fb_tex, NULL, frame.pixels, frame.pitch);
                }
            }

            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_QUIT) {
                    OpenBGI_Close(host.engine);
                    running = false;
                } else if (ev.type == SDL_CONTROLLERDEVICEADDED) {
                    open_first_pad(&host);
                } else if (ev.type == SDL_CONTROLLERDEVICEREMOVED) {
                    if (host.pad && ev.cdevice.which == host.pad_id) {
                        SDL_GameControllerClose(host.pad);
                        host.pad = NULL;
                        host.pad_id = -1;
                        OpenBGI_Pad(host.engine, 0, NULL);
                        open_first_pad(&host);
                    }
                } else if ((ev.type == SDL_FINGERDOWN ||
                            ev.type == SDL_FINGERMOTION ||
                            ev.type == SDL_FINGERUP) &&
                           host.pic_w > 0 && host.pic_h > 0) {
                    int phase = (ev.type == SDL_FINGERDOWN)
                                    ? OPENBGI_TOUCH_DOWN
                                    : (ev.type == SDL_FINGERMOTION ? OPENBGI_TOUCH_MOVE
                                                                   : OPENBGI_TOUCH_UP);
                    int gx = clampi((int)(ev.tfinger.x * (float)(host.pic_w - 1) + 0.5f),
                                    0, host.pic_w - 1);
                    int gy = clampi((int)(ev.tfinger.y * (float)(host.pic_h - 1) + 0.5f),
                                    0, host.pic_h - 1);
                    OpenBGI_Touch(host.engine, (int)ev.tfinger.fingerId, phase, gx, gy);
                }
            }

            update_pad_state(&host);
            OpenBGI_PumpEvents(host.engine);
            OpenBGI_RunAudio(host.engine);

            SDL_RenderClear(ren);
            if (fb_tex && frame.expose == OPENBGI_EXPOSE_PICTURE) {
                SDL_RenderCopy(ren, fb_tex, NULL, NULL);
            }
            SDL_RenderPresent(ren);
        }
    }

    OpenBGI_Stop(host.engine);
    while (OpenBGI_NextRequest(host.engine, &req)) {
        OpenBGI_Answer(host.engine, req.id, answer_request(&req));
    }

    if (audio_dev != 0) {
        SDL_CloseAudioDevice(audio_dev);
    }
    if (host.pad) {
        SDL_GameControllerClose(host.pad);
    }
    OpenBGI_Delete(host.engine);
    if (fb_tex) {
        SDL_DestroyTexture(fb_tex);
    }
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
