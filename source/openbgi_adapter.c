#include "openbgi_adapter.h"

#include <stdlib.h>
#include <string.h>

#if defined(OPENBGI_WIRED) && OPENBGI_WIRED
#include "openbgi.h"
#endif

struct OpenBGIAdapter {
    int width;
    int height;
    uint32_t *fb;
    bool quit_requested;
    int last_mouse_x;
    int last_mouse_y;
    bool left_down;
    bool right_down;
    int wheel_accum;
    uint64_t last_ms;
#if defined(OPENBGI_WIRED) && OPENBGI_WIRED
    /* TODO: Store your OpenBGI_t* handle here once wired to include/openbgi.h */
    void *core;
#endif
};

static void cb_mouse_move(void *userdata, int x, int y) {
    OpenBGIAdapter *ad = (OpenBGIAdapter *)userdata;
    ad->last_mouse_x = x;
    ad->last_mouse_y = y;
#if defined(OPENBGI_WIRED) && OPENBGI_WIRED
    /* TODO: Forward (x, y) to OpenBGI mouse-move API in include/openbgi.h */
#endif
}

static void cb_mouse_button(void *userdata, HostMouseButton btn, bool pressed, int x, int y) {
    OpenBGIAdapter *ad = (OpenBGIAdapter *)userdata;
    ad->last_mouse_x = x;
    ad->last_mouse_y = y;
    if (btn == HOST_MOUSE_LEFT) ad->left_down = pressed;
    if (btn == HOST_MOUSE_RIGHT) ad->right_down = pressed;
#if defined(OPENBGI_WIRED) && OPENBGI_WIRED
    /* TODO: Forward button press/release to OpenBGI input API in include/openbgi.h */
#endif
}

static void cb_mouse_wheel(void *userdata, int delta_y) {
    OpenBGIAdapter *ad = (OpenBGIAdapter *)userdata;
    ad->wheel_accum += delta_y;
#if defined(OPENBGI_WIRED) && OPENBGI_WIRED
    /* TODO: Forward wheel delta_y to OpenBGI input API in include/openbgi.h */
#endif
}

static void cb_key(void *userdata, HostKey key, bool pressed) {
    (void)userdata;
    (void)key;
    (void)pressed;
#if defined(OPENBGI_WIRED) && OPENBGI_WIRED
    /* TODO: Map HostKey values (Ctrl/Enter/Esc/Auto/Hide) to OpenBGI key API */
#endif
}

static void cb_toggle_menu(void *userdata) {
    OpenBGIAdapter *ad = (OpenBGIAdapter *)userdata;
    /* In starter mode, '+' exits cleanly back to hbmenu. Replace with launcher overlay. */
    ad->quit_requested = true;
}

HostInputCallbacks openbgi_adapter_input_callbacks(void) {
    HostInputCallbacks cb;
    cb.on_mouse_move = cb_mouse_move;
    cb.on_mouse_button = cb_mouse_button;
    cb.on_mouse_wheel = cb_mouse_wheel;
    cb.on_key = cb_key;
    cb.on_toggle_menu = cb_toggle_menu;
    return cb;
}

OpenBGIAdapter *openbgi_adapter_create(const char *game_path,
                                       const char *patch_path,
                                       int *out_width,
                                       int *out_height) {
    (void)game_path;
    (void)patch_path;

    OpenBGIAdapter *ad = (OpenBGIAdapter *)calloc(1, sizeof(*ad));
    if (!ad) return NULL;

    ad->width = 1280;
    ad->height = 720;

#if defined(OPENBGI_WIRED) && OPENBGI_WIRED
    /*
     * TODO: Initialize OpenBGI_t via external/openbgi/include/openbgi.h:
     *   - Open game_path (folder, .zip, or .iso) + optional patch_path
     *   - Query native game width/height into ad->width and ad->height
     */
#endif

    ad->fb = (uint32_t *)calloc((size_t)ad->width * (size_t)ad->height, sizeof(uint32_t));
    if (!ad->fb) {
        free(ad);
        return NULL;
    }

    if (out_width) *out_width = ad->width;
    if (out_height) *out_height = ad->height;
    return ad;
}

void openbgi_adapter_destroy(OpenBGIAdapter *ad) {
    if (!ad) return;
#if defined(OPENBGI_WIRED) && OPENBGI_WIRED
    /* TODO: Destroy OpenBGI_t instance via include/openbgi.h */
#endif
    free(ad->fb);
    free(ad);
}

void openbgi_adapter_step(OpenBGIAdapter *ad, uint64_t now_ms) {
    if (!ad) return;
    ad->last_ms = now_ms;

#if defined(OPENBGI_WIRED) && OPENBGI_WIRED
    /*
     * TODO: Step the non-blocking OpenBGI core with now_ms and copy/blit
     *       its ARGB8888 output into ad->fb.
     */
    return;
#else
    /* Starter test pattern: dark slate background + live pointer indicator box. */
    uint32_t bg = ad->right_down ? 0xFF2B1D3A : (ad->left_down ? 0xFF1D3557 : 0xFF141821);
    int total = ad->width * ad->height;
    for (int i = 0; i < total; ++i) {
        ad->fb[i] = bg;
    }

    int px = ad->last_mouse_x;
    int py = ad->last_mouse_y;
    for (int dy = -12; dy <= 12; ++dy) {
        int y = py + dy;
        if (y < 0 || y >= ad->height) continue;
        for (int dx = -12; dx <= 12; ++dx) {
            int x = px + dx;
            if (x < 0 || x >= ad->width) continue;
            ad->fb[y * ad->width + x] = 0xFF4CC9F0;
        }
    }
#endif
}

const uint32_t *openbgi_adapter_framebuffer(const OpenBGIAdapter *ad,
                                            int *out_width,
                                            int *out_height) {
    if (!ad) return NULL;
    if (out_width) *out_width = ad->width;
    if (out_height) *out_height = ad->height;
    return ad->fb;
}

int openbgi_adapter_pull_audio(OpenBGIAdapter *ad, int16_t *out_pcm, int max_frames) {
    (void)ad;
    (void)out_pcm;
    (void)max_frames;
#if defined(OPENBGI_WIRED) && OPENBGI_WIRED
    /* TODO: Pull mixed stereo S16 PCM frames from OpenBGI into out_pcm. */
#endif
    return 0;
}

bool openbgi_adapter_quit_requested(const OpenBGIAdapter *ad) {
    return ad ? ad->quit_requested : true;
}
