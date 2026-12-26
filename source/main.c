#include <stdbool.h>
#include <stdint.h>
#include <switch.h>
#include <SDL2/SDL.h>

#include "host_input.h"
#include "openbgi_adapter.h"

#define AUDIO_SAMPLE_RATE 44100
#define AUDIO_MAX_FRAMES  2048

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    AppletType at = appletGetAppletType();
    bool full_ram = (at == AppletType_Application ||
                     at == AppletType_SystemApplication);
    (void)full_ram; /* Display a warning in your launcher UI if launched in Album mode. */

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
        return 1;
    }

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

    int game_w = 1280;
    int game_h = 720;
    OpenBGIAdapter *ad = openbgi_adapter_create(
        "sdmc:/switch/openbgi/games/default", NULL, &game_w, &game_h);
    if (!ad) {
        SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        SDL_Quit();
        return 1;
    }

    SDL_RenderSetLogicalSize(ren, game_w, game_h);
    SDL_Texture *fb_tex = SDL_CreateTexture(
        ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, game_w, game_h);

    SDL_AudioSpec want;
    SDL_zero(want);
    want.freq = AUDIO_SAMPLE_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    SDL_AudioDeviceID audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, NULL, 0);
    if (audio_dev != 0) {
        SDL_PauseAudioDevice(audio_dev, 0);
    }

    HostInputConfig in_cfg = host_input_default_config(game_w, game_h);
    HostInputCallbacks in_cb = openbgi_adapter_input_callbacks();
    HostInputState input;
    host_input_init(&input, &in_cfg, &in_cb, ad);

    int16_t pcm_buf[AUDIO_MAX_FRAMES * 2];
    uint64_t prev_ms = SDL_GetTicks64();
    bool running = true;

    while (appletMainLoop() && running && !openbgi_adapter_quit_requested(ad)) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                running = false;
            } else {
                host_input_handle_event(&input, &ev);
            }
        }

        uint64_t now_ms = SDL_GetTicks64();
        float dt_sec = (float)(now_ms - prev_ms) / 1000.0f;
        prev_ms = now_ms;

        host_input_update(&input, dt_sec);
        openbgi_adapter_step(ad, now_ms);

        int fb_w = 0, fb_h = 0;
        const uint32_t *fb = openbgi_adapter_framebuffer(ad, &fb_w, &fb_h);
        if (fb && fb_tex && fb_w == game_w && fb_h == game_h) {
            SDL_UpdateTexture(fb_tex, NULL, fb, fb_w * (int)sizeof(uint32_t));
        }

        if (audio_dev != 0) {
            int frames = openbgi_adapter_pull_audio(ad, pcm_buf, AUDIO_MAX_FRAMES);
            if (frames > 0) {
                SDL_QueueAudio(audio_dev, pcm_buf, (Uint32)(frames * 2 * (int)sizeof(int16_t)));
            }
        }

        SDL_RenderClear(ren);
        if (fb_tex) {
            SDL_RenderCopy(ren, fb_tex, NULL, NULL);
        }
        host_input_render_cursor(&input, ren);
        SDL_RenderPresent(ren);
    }

    host_input_shutdown(&input);
    if (audio_dev != 0) {
        SDL_CloseAudioDevice(audio_dev);
    }
    if (fb_tex) {
        SDL_DestroyTexture(fb_tex);
    }
    openbgi_adapter_destroy(ad);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
