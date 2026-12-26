#ifndef HOST_INPUT_H
#define HOST_INPUT_H

#include <stdbool.h>
#include <stdint.h>
#include <SDL2/SDL.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HOST_MOUSE_LEFT = 0,
    HOST_MOUSE_RIGHT = 1
} HostMouseButton;

typedef enum {
    HOST_KEY_SKIP_CTRL = 0,
    HOST_KEY_ADVANCE_ENTER,
    HOST_KEY_CANCEL_ESC,
    HOST_KEY_AUTO_TOGGLE,
    HOST_KEY_HIDE_UI,
    HOST_KEY_BACKLOG_UP,
    HOST_KEY_BACKLOG_DOWN
} HostKey;

/*
 * Adapter callbacks wired by main.c to OpenBGI's include/openbgi.h input API.
 * Any callback may be NULL if unused.
 */
typedef struct {
    void (*on_mouse_move)(void *userdata, int x, int y);
    void (*on_mouse_button)(void *userdata, HostMouseButton btn, bool pressed, int x, int y);
    void (*on_mouse_wheel)(void *userdata, int delta_y);
    void (*on_key)(void *userdata, HostKey key, bool pressed);
    void (*on_toggle_menu)(void *userdata);
} HostInputCallbacks;

typedef struct {
    int game_w;
    int game_h;
    float stick_deadzone;        /* Normalized [0.0..1.0], e.g. 0.18f */
    float cursor_speed_px_s;     /* Virtual cursor max speed in game px/s, e.g. 680.0f */
    float cursor_hide_delay_s;   /* Seconds of inactivity before hiding cursor, e.g. 3.0f */
    uint32_t tap_max_ms;         /* Max duration for tap gesture, e.g. 300 ms */
    float drag_threshold_norm;   /* Normalized screen movement to classify drag, e.g. 0.03f */
} HostInputConfig;

typedef struct {
    bool active;
    SDL_FingerID id;
    float start_x;
    float start_y;
    float cur_x;
    float cur_y;
    uint32_t down_ms;
} HostTouchFinger;

typedef struct {
    HostInputConfig cfg;
    HostInputCallbacks cb;
    void *userdata;

    SDL_GameController *pad;
    SDL_JoystickID pad_id;

    /* Normalized stick axes in [-1.0, 1.0] */
    float lx;
    float ly;
    float ry;
    float wheel_accum;

    /* Virtual cursor in logical game coordinates */
    float cursor_x;
    float cursor_y;
    bool cursor_visible;
    float cursor_idle_s;

    /* Multi-touch state (up to 2 tracked fingers for VN gestures) */
    HostTouchFinger fingers[2];
    int active_finger_count;
    int max_fingers_in_gesture;
    bool gesture_is_drag;
    float two_finger_scroll_accum;
    bool left_mouse_held_by_touch;
} HostInputState;

/* Returns sensible Switch visual-novel defaults for the given game resolution. */
HostInputConfig host_input_default_config(int game_w, int game_h);

void host_input_init(HostInputState *st,
                     const HostInputConfig *cfg,
                     const HostInputCallbacks *cb,
                     void *userdata);

void host_input_shutdown(HostInputState *st);

void host_input_set_game_size(HostInputState *st, int game_w, int game_h);

/* Call for each polled SDL_Event in the main loop. */
void host_input_handle_event(HostInputState *st, const SDL_Event *ev);

/* Call once per frame with elapsed seconds (dt_sec) to update stick cursor & timers. */
void host_input_update(HostInputState *st, float dt_sec);

/* Draws a lightweight virtual pointer when cursor_visible is true (in logical coords). */
void host_input_render_cursor(const HostInputState *st, SDL_Renderer *ren);

#ifdef __cplusplus
}
#endif

#endif /* HOST_INPUT_H */
