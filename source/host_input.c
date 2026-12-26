#include "host_input.h"

#include <math.h>
#include <string.h>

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

static float normalize_axis(Sint16 raw) {
    if (raw == -32768) return -1.0f;
    return (float)raw / 32767.0f;
}

static void emit_mouse_move(const HostInputState *st, int x, int y) {
    if (st->cb.on_mouse_move) {
        st->cb.on_mouse_move(st->userdata, x, y);
    }
}

static void emit_mouse_button(const HostInputState *st,
                              HostMouseButton btn,
                              bool pressed,
                              int x,
                              int y) {
    if (st->cb.on_mouse_button) {
        st->cb.on_mouse_button(st->userdata, btn, pressed, x, y);
    }
}

static void emit_mouse_wheel(const HostInputState *st, int delta_y) {
    if (delta_y != 0 && st->cb.on_mouse_wheel) {
        st->cb.on_mouse_wheel(st->userdata, delta_y);
    }
}

static void emit_key(const HostInputState *st, HostKey key, bool pressed) {
    if (st->cb.on_key) {
        st->cb.on_key(st->userdata, key, pressed);
    }
}

static void open_first_controller(HostInputState *st) {
    if (st->pad != NULL) return;
    int num = SDL_NumJoysticks();
    for (int i = 0; i < num; ++i) {
        if (SDL_IsGameController(i)) {
            SDL_GameController *gc = SDL_GameControllerOpen(i);
            if (gc != NULL) {
                st->pad = gc;
                st->pad_id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(gc));
                return;
            }
        }
    }
}

static void touch_to_game_xy(const HostInputState *st, float nx, float ny, int *gx, int *gy) {
    int x = (int)(clampf(nx, 0.0f, 1.0f) * (float)(st->cfg.game_w - 1) + 0.5f);
    int y = (int)(clampf(ny, 0.0f, 1.0f) * (float)(st->cfg.game_h - 1) + 0.5f);
    *gx = clampi(x, 0, st->cfg.game_w - 1);
    *gy = clampi(y, 0, st->cfg.game_h - 1);
}

static int find_finger_slot(const HostInputState *st, SDL_FingerID id) {
    for (int i = 0; i < 2; ++i) {
        if (st->fingers[i].active && st->fingers[i].id == id) {
            return i;
        }
    }
    return -1;
}

HostInputConfig host_input_default_config(int game_w, int game_h) {
    HostInputConfig cfg;
    cfg.game_w = (game_w > 0) ? game_w : 1280;
    cfg.game_h = (game_h > 0) ? game_h : 720;
    cfg.stick_deadzone = 0.18f;
    cfg.cursor_speed_px_s = 680.0f;
    cfg.cursor_hide_delay_s = 3.0f;
    cfg.tap_max_ms = 300U;
    cfg.drag_threshold_norm = 0.03f;
    return cfg;
}

void host_input_init(HostInputState *st,
                     const HostInputConfig *cfg,
                     const HostInputCallbacks *cb,
                     void *userdata) {
    if (!st) return;
    memset(st, 0, sizeof(*st));

    st->cfg = cfg ? *cfg : host_input_default_config(1280, 720);
    if (cb) {
        st->cb = *cb;
    }
    st->userdata = userdata;
    st->pad_id = -1;

    st->cursor_x = (float)st->cfg.game_w * 0.5f;
    st->cursor_y = (float)st->cfg.game_h * 0.5f;
    st->cursor_visible = false;

    /* Preserve Nintendo physical A/B/X/Y labels on Switch SDL2 where supported. */
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "1");
    open_first_controller(st);
}

void host_input_shutdown(HostInputState *st) {
    if (!st) return;
    if (st->pad != NULL) {
        SDL_GameControllerClose(st->pad);
        st->pad = NULL;
        st->pad_id = -1;
    }
}

void host_input_set_game_size(HostInputState *st, int game_w, int game_h) {
    if (!st || game_w <= 0 || game_h <= 0) return;
    st->cfg.game_w = game_w;
    st->cfg.game_h = game_h;
    st->cursor_x = clampf(st->cursor_x, 0.0f, (float)(game_w - 1));
    st->cursor_y = clampf(st->cursor_y, 0.0f, (float)(game_h - 1));
}

static void handle_controller_button(HostInputState *st, Uint8 button, bool pressed) {
    int cx = (int)(st->cursor_x + 0.5f);
    int cy = (int)(st->cursor_y + 0.5f);

    switch (button) {
        case SDL_CONTROLLER_BUTTON_A:
            /* Advance text / confirm choice at virtual cursor */
            emit_mouse_button(st, HOST_MOUSE_LEFT, pressed, cx, cy);
            break;

        case SDL_CONTROLLER_BUTTON_B:
            /* Cancel / open in-game BGI menu */
            emit_mouse_button(st, HOST_MOUSE_RIGHT, pressed, cx, cy);
            break;

        case SDL_CONTROLLER_BUTTON_X:
            /* Toggle text box visibility */
            emit_key(st, HOST_KEY_HIDE_UI, pressed);
            break;

        case SDL_CONTROLLER_BUTTON_Y:
            /* Toggle auto-read mode */
            emit_key(st, HOST_KEY_AUTO_TOGGLE, pressed);
            break;

        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
            /* Hold R to fast-skip (mapped to Ctrl) */
            emit_key(st, HOST_KEY_SKIP_CTRL, pressed);
            break;

        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
            /* Open/scroll backlog upward */
            if (pressed) {
                emit_mouse_wheel(st, +1);
            }
            emit_key(st, HOST_KEY_BACKLOG_UP, pressed);
            break;

        case SDL_CONTROLLER_BUTTON_DPAD_UP:
            if (pressed) {
                emit_mouse_wheel(st, +1);
            }
            break;

        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
            if (pressed) {
                emit_mouse_wheel(st, -1);
            }
            break;

        case SDL_CONTROLLER_BUTTON_START:
            /* '+' button opens host settings / launcher overlay */
            if (pressed && st->cb.on_toggle_menu) {
                st->cb.on_toggle_menu(st->userdata);
            }
            break;

        default:
            break;
    }
}

static void handle_finger_down(HostInputState *st, const SDL_TouchFingerEvent *tf) {
    /* Hide the stick cursor whenever touch is actively used. */
    st->cursor_visible = false;
    st->cursor_idle_s = 0.0f;

    int slot = -1;
    for (int i = 0; i < 2; ++i) {
        if (!st->fingers[i].active) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return;

    HostTouchFinger *f = &st->fingers[slot];
    f->active = true;
    f->id = tf->fingerId;
    f->start_x = tf->x;
    f->start_y = tf->y;
    f->cur_x = tf->x;
    f->cur_y = tf->y;
    f->down_ms = tf->timestamp;

    st->active_finger_count++;
    if (st->active_finger_count > st->max_fingers_in_gesture) {
        st->max_fingers_in_gesture = st->active_finger_count;
    }

    if (st->active_finger_count == 1) {
        st->gesture_is_drag = false;
        st->two_finger_scroll_accum = 0.0f;
        int gx = 0, gy = 0;
        touch_to_game_xy(st, tf->x, tf->y, &gx, &gy);
        st->cursor_x = (float)gx;
        st->cursor_y = (float)gy;
        emit_mouse_move(st, gx, gy);
    } else if (st->active_finger_count == 2 && st->left_mouse_held_by_touch) {
        /* Cancel any in-progress single-finger hold when a second finger lands. */
        int gx = (int)(st->cursor_x + 0.5f);
        int gy = (int)(st->cursor_y + 0.5f);
        emit_mouse_button(st, HOST_MOUSE_LEFT, false, gx, gy);
        st->left_mouse_held_by_touch = false;
    }
}

static void handle_finger_motion(HostInputState *st, const SDL_TouchFingerEvent *tf) {
    int slot = find_finger_slot(st, tf->fingerId);
    if (slot < 0) return;

    HostTouchFinger *f = &st->fingers[slot];
    float dy = tf->y - f->cur_y;
    f->cur_x = tf->x;
    f->cur_y = tf->y;

    float dist_x = fabsf(f->cur_x - f->start_x);
    float dist_y = fabsf(f->cur_y - f->start_y);
    if (dist_x > st->cfg.drag_threshold_norm || dist_y > st->cfg.drag_threshold_norm) {
        st->gesture_is_drag = true;
    }

    if (st->active_finger_count == 1 && st->max_fingers_in_gesture == 1) {
        int gx = 0, gy = 0;
        touch_to_game_xy(st, tf->x, tf->y, &gx, &gy);
        st->cursor_x = (float)gx;
        st->cursor_y = (float)gy;
        emit_mouse_move(st, gx, gy);
    } else if (st->active_finger_count == 2) {
        /* Two-finger vertical drag scrolls the VN backlog via mouse wheel. */
        st->two_finger_scroll_accum += dy;
        const float step = 0.045f;
        while (st->two_finger_scroll_accum >= step) {
            emit_mouse_wheel(st, +1);
            st->two_finger_scroll_accum -= step;
        }
        while (st->two_finger_scroll_accum <= -step) {
            emit_mouse_wheel(st, -1);
            st->two_finger_scroll_accum += step;
        }
    }
}

static void handle_finger_up(HostInputState *st, const SDL_TouchFingerEvent *tf) {
    int slot = find_finger_slot(st, tf->fingerId);
    if (slot < 0) return;

    HostTouchFinger f = st->fingers[slot];
    st->fingers[slot].active = false;
    st->active_finger_count--;
    if (st->active_finger_count < 0) st->active_finger_count = 0;

    if (st->active_finger_count == 0) {
        uint32_t elapsed = tf->timestamp - f.down_ms;
        int gx = 0, gy = 0;
        touch_to_game_xy(st, tf->x, tf->y, &gx, &gy);

        if (!st->gesture_is_drag && elapsed <= st->cfg.tap_max_ms) {
            if (st->max_fingers_in_gesture == 1) {
                /* Single-finger tap -> Left click */
                emit_mouse_move(st, gx, gy);
                emit_mouse_button(st, HOST_MOUSE_LEFT, true, gx, gy);
                emit_mouse_button(st, HOST_MOUSE_LEFT, false, gx, gy);
            } else if (st->max_fingers_in_gesture >= 2) {
                /* Two-finger tap -> Right click (menu / hide UI) */
                emit_mouse_button(st, HOST_MOUSE_RIGHT, true, gx, gy);
                emit_mouse_button(st, HOST_MOUSE_RIGHT, false, gx, gy);
            }
        }

        if (st->left_mouse_held_by_touch) {
            emit_mouse_button(st, HOST_MOUSE_LEFT, false, gx, gy);
            st->left_mouse_held_by_touch = false;
        }

        st->max_fingers_in_gesture = 0;
        st->gesture_is_drag = false;
        st->two_finger_scroll_accum = 0.0f;
    }
}

void host_input_handle_event(HostInputState *st, const SDL_Event *ev) {
    if (!st || !ev) return;

    switch (ev->type) {
        case SDL_CONTROLLERDEVICEADDED:
            open_first_controller(st);
            break;

        case SDL_CONTROLLERDEVICEREMOVED:
            if (st->pad != NULL && ev->cdevice.which == st->pad_id) {
                SDL_GameControllerClose(st->pad);
                st->pad = NULL;
                st->pad_id = -1;
                st->lx = st->ly = st->ry = 0.0f;
                open_first_controller(st);
            }
            break;

        case SDL_CONTROLLERAXISMOTION:
            if (ev->caxis.which != st->pad_id) break;
            if (ev->caxis.axis == SDL_CONTROLLER_AXIS_LEFTX) {
                st->lx = normalize_axis(ev->caxis.value);
            } else if (ev->caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
                st->ly = normalize_axis(ev->caxis.value);
            } else if (ev->caxis.axis == SDL_CONTROLLER_AXIS_RIGHTY) {
                st->ry = normalize_axis(ev->caxis.value);
            }
            break;

        case SDL_CONTROLLERBUTTONDOWN:
            if (ev->cbutton.which == st->pad_id) {
                handle_controller_button(st, ev->cbutton.button, true);
            }
            break;

        case SDL_CONTROLLERBUTTONUP:
            if (ev->cbutton.which == st->pad_id) {
                handle_controller_button(st, ev->cbutton.button, false);
            }
            break;

        case SDL_FINGERDOWN:
            handle_finger_down(st, &ev->tfinger);
            break;

        case SDL_FINGERMOTION:
            handle_finger_motion(st, &ev->tfinger);
            break;

        case SDL_FINGERUP:
            handle_finger_up(st, &ev->tfinger);
            break;

        default:
            break;
    }
}

void host_input_update(HostInputState *st, float dt_sec) {
    if (!st || dt_sec <= 0.0f) return;

    /* Clamp dt to avoid huge cursor jumps after Switch sleep/wake. */
    if (dt_sec > 0.1f) dt_sec = 0.1f;

    /* 1. Left stick -> radial deadzone + curved virtual cursor movement */
    float mag = sqrtf(st->lx * st->lx + st->ly * st->ly);
    if (mag > st->cfg.stick_deadzone) {
        float norm = (mag - st->cfg.stick_deadzone) / (1.0f - st->cfg.stick_deadzone);
        if (norm > 1.0f) norm = 1.0f;
        float speed = st->cfg.cursor_speed_px_s * powf(norm, 1.5f);

        float vx = (st->lx / mag) * speed;
        float vy = (st->ly / mag) * speed;

        float prev_x = st->cursor_x;
        float prev_y = st->cursor_y;

        st->cursor_x = clampf(st->cursor_x + vx * dt_sec, 0.0f, (float)(st->cfg.game_w - 1));
        st->cursor_y = clampf(st->cursor_y + vy * dt_sec, 0.0f, (float)(st->cfg.game_h - 1));

        st->cursor_visible = true;
        st->cursor_idle_s = 0.0f;

        int ix = (int)(st->cursor_x + 0.5f);
        int iy = (int)(st->cursor_y + 0.5f);
        if (ix != (int)(prev_x + 0.5f) || iy != (int)(prev_y + 0.5f)) {
            emit_mouse_move(st, ix, iy);
        }
    } else if (st->cursor_visible) {
        st->cursor_idle_s += dt_sec;
        if (st->cursor_idle_s >= st->cfg.cursor_hide_delay_s) {
            st->cursor_visible = false;
        }
    }

    /* 2. Right stick Y -> smooth backlog / wheel scrolling */
    if (fabsf(st->ry) > st->cfg.stick_deadzone) {
        const float ticks_per_sec = 8.0f;
        st->wheel_accum += (-st->ry) * ticks_per_sec * dt_sec;
        while (st->wheel_accum >= 1.0f) {
            emit_mouse_wheel(st, +1);
            st->wheel_accum -= 1.0f;
        }
        while (st->wheel_accum <= -1.0f) {
            emit_mouse_wheel(st, -1);
            st->wheel_accum += 1.0f;
        }
    } else {
        st->wheel_accum = 0.0f;
    }
}

void host_input_render_cursor(const HostInputState *st, SDL_Renderer *ren) {
    if (!st || !ren || !st->cursor_visible) return;

    int x = (int)(st->cursor_x + 0.5f);
    int y = (int)(st->cursor_y + 0.5f);

    /* Crisp 2-tone crosshair cursor visible on both dark and bright VN CGs */
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);

    SDL_SetRenderDrawColor(ren, 0, 0, 0, 220);
    SDL_Rect outer_h = { x - 9, y - 2, 19, 5 };
    SDL_Rect outer_v = { x - 2, y - 9, 5, 19 };
    SDL_RenderFillRect(ren, &outer_h);
    SDL_RenderFillRect(ren, &outer_v);

    SDL_SetRenderDrawColor(ren, 255, 255, 255, 245);
    SDL_Rect inner_h = { x - 7, y - 1, 15, 3 };
    SDL_Rect inner_v = { x - 1, y - 7, 3, 15 };
    SDL_RenderFillRect(ren, &inner_h);
    SDL_RenderFillRect(ren, &inner_v);
}
