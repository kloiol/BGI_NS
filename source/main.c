#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <switch.h>
#include <SDL2/SDL.h>

#include "openbgi.h"
#include "host_files.h"
#include "host_font.h"
#include "host_log.h"
#include "host_menu.h"
#include "host_settings.h"
#include "host_library.h"
#if defined(__has_include)
#  if __has_include("host_ffmovie_glue.h")
#    include "host_ffmovie_glue.h"
#    define HAVE_HOST_FFMOVIE_GLUE 1
#  endif
#endif

#define FALLBACK_BASE_DIR "sdmc:/switch/openbgi"
#define SCREEN_W 1280
#define SCREEN_H 720
#define BLUR_W 320
#define BLUR_H 180
#define CURSOR_SENTINEL_HIDE   (-30001)
#define CURSOR_SENTINEL_UNHIDE (-30002)
#define PERF_HISTORY 120
#define MAX_ACCUM_DIRTY 32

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

/* =========================================================================
 * Persistent 3-Core libnx Hardware Thread Pool (Switch Cores 0, 1, and 2)
 * ========================================================================= */
#define SWITCH_WORKER_THREADS 2
#define SWITCH_WORKER_STACK_SZ (128 * 1024)

typedef struct SwitchThreadPool {
    Thread threads[SWITCH_WORKER_THREADS];
    int thread_created[SWITCH_WORKER_THREADS];
    Mutex queue_mtx;
    Mutex run_mtx;
    Mutex disp_mtx;
    CondVar wake_cv;
    CondVar done_cv;
    OpenBGI_ParallelWorkerFn worker_fn;
    void *task_ctx;
    uint32_t generation;
    int active_workers;
    int stop;
    int ready;
} SwitchThreadPool;

typedef struct SwitchWorkerArg {
    SwitchThreadPool *pool;
    int idx;
} SwitchWorkerArg;

static void switch_worker_main(void *arg) {
    SwitchWorkerArg *wa = (SwitchWorkerArg *)arg;
    SwitchThreadPool *p = wa->pool;
    uint32_t seen_gen = 0;

    mutexLock(&p->disp_mtx);
    while (!p->stop) {
        while (!p->stop && p->generation == seen_gen) {
            condvarWait(&p->wake_cv, &p->disp_mtx);
        }
        if (p->stop) break;

        seen_gen = p->generation;
        OpenBGI_ParallelWorkerFn fn = p->worker_fn;
        void *ctx = p->task_ctx;
        mutexUnlock(&p->disp_mtx);

        if (fn) {
            fn(ctx);
        }

        mutexLock(&p->disp_mtx);
        p->active_workers--;
        if (p->active_workers == 0) {
            condvarWakeAll(&p->done_cv);
        }
    }
    mutexUnlock(&p->disp_mtx);
}

static void switch_pool_run(void *user, OpenBGI_ParallelWorkerFn worker, void *task_ctx, int max_threads) {
    SwitchThreadPool *p = (SwitchThreadPool *)user;
    if (!worker) return;
    if (!p || !p->ready || max_threads <= 1) {
        worker(task_ctx);
        return;
    }

    int spawned = 0;
    for (int i = 0; i < SWITCH_WORKER_THREADS; ++i) {
        if (p->thread_created[i]) spawned++;
    }
    if (spawned == 0) {
        worker(task_ctx);
        return;
    }

    /* Serialize concurrent callers (e.g., main thread Compositor + background Loader CBG2) */
    mutexLock(&p->run_mtx);
    mutexLock(&p->disp_mtx);
    p->worker_fn = worker;
    p->task_ctx = task_ctx;
    p->active_workers = spawned;
    p->generation++;
    condvarWakeAll(&p->wake_cv);
    mutexUnlock(&p->disp_mtx);

    /* Caller thread participates alongside Cores 1 & 2 */
    worker(task_ctx);

    mutexLock(&p->disp_mtx);
    while (p->active_workers > 0) {
        condvarWait(&p->done_cv, &p->disp_mtx);
    }
    p->worker_fn = NULL;
    p->task_ctx = NULL;
    mutexUnlock(&p->disp_mtx);
    mutexUnlock(&p->run_mtx);
}

static void switch_pool_lock(void *user) {
    SwitchThreadPool *p = (SwitchThreadPool *)user;
    if (p) mutexLock(&p->queue_mtx);
}

static void switch_pool_unlock(void *user) {
    SwitchThreadPool *p = (SwitchThreadPool *)user;
    if (p) mutexUnlock(&p->queue_mtx);
}

static void switch_pool_init(SwitchThreadPool *p, SwitchWorkerArg args[SWITCH_WORKER_THREADS]) {
    memset(p, 0, sizeof(*p));
    mutexInit(&p->queue_mtx);
    mutexInit(&p->run_mtx);
    mutexInit(&p->disp_mtx);
    condvarInit(&p->wake_cv);
    condvarInit(&p->done_cv);

    int32_t prio = 0x2C;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);

    const int target_cores[SWITCH_WORKER_THREADS] = { 1, 2 };
    int created = 0;
    for (int i = 0; i < SWITCH_WORKER_THREADS; ++i) {
        args[i].pool = p;
        args[i].idx = i;
        Result rc = threadCreate(&p->threads[i], switch_worker_main, &args[i],
                                 NULL, SWITCH_WORKER_STACK_SZ, prio, target_cores[i]);
        if (R_FAILED(rc)) {
            /* Fallback to default core mask (-2) if explicit core pinning is disallowed */
            rc = threadCreate(&p->threads[i], switch_worker_main, &args[i],
                              NULL, SWITCH_WORKER_STACK_SZ, prio, -2);
        }
        if (R_SUCCEEDED(rc)) {
            if (R_SUCCEEDED(threadStart(&p->threads[i]))) {
                p->thread_created[i] = 1;
                created++;
            } else {
                threadClose(&p->threads[i]);
            }
        }
    }
    p->ready = (created > 0) ? 1 : 0;
    host_log_printf("SwitchThreadPool initialized: %d hardware worker threads active (+ Core 0)", created);
}

static void switch_pool_destroy(SwitchThreadPool *p) {
    if (!p) return;
    mutexLock(&p->disp_mtx);
    p->stop = 1;
    condvarWakeAll(&p->wake_cv);
    mutexUnlock(&p->disp_mtx);

    for (int i = 0; i < SWITCH_WORKER_THREADS; ++i) {
        if (p->thread_created[i]) {
            threadWaitForExit(&p->threads[i]);
            threadClose(&p->threads[i]);
            p->thread_created[i] = 0;
        }
    }
    p->ready = 0;
}

/* =========================================================================
 * Dynamic Switch FastLoad CPU Boost Controller (1020 MHz -> 1785 MHz)
 * ========================================================================= */
typedef struct CpuBoostCtrl {
    int active;
    uint64_t hold_until_ms;
} CpuBoostCtrl;

static void cpu_boost_request(CpuBoostCtrl *cb, uint64_t now_ms, uint64_t duration_ms) {
    uint64_t target = now_ms + duration_ms;
    if (target > cb->hold_until_ms) {
        cb->hold_until_ms = target;
    }
    if (!cb->active) {
        if (R_SUCCEEDED(appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad))) {
            cb->active = 1;
        }
    }
}

static void cpu_boost_tick(CpuBoostCtrl *cb, uint64_t now_ms) {
    if (cb->active && now_ms >= cb->hold_until_ms) {
        (void)appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
        cb->active = 0;
    }
}

static void cpu_boost_reset(CpuBoostCtrl *cb) {
    if (cb && cb->active) {
        (void)appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
        cb->active = 0;
    }
}

typedef struct SwitchHost {
    HostFilesCtx files;
    OpenBGI_t *engine;
    SDL_GameController *pad;
    SDL_JoystickID pad_id;
    OpenBGI_PadState_t pad_state;
    int pad_sent_once;
    int pic_w;
    int pic_h;
    int pic_bpp;
    uint64_t last_cursor_activity_ms;
    int cursor_hidden;
    int open_settings_req;
    int open_library_req;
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

/* =========================================================================
 * Direct libnx Hardware Audio Output (audout, native 48000 Hz Stereo S16)
 * Bypasses switch-sdl2 2.28.5 audio driver stalls and runs 100% on the
 * main thread (zero data races with OpenBGI's single-threaded core).
 * ========================================================================= */
#define AUDOUT_NUM_BUFS     6
#define AUDOUT_BUF_FRAMES   1024  /* 21.33 ms per buffer at 48000 Hz */
#define AUDOUT_BUF_BYTES    (AUDOUT_BUF_FRAMES * 2 * (int)sizeof(int16_t)) /* 4096 bytes (page-aligned) */
#define AUDOUT_SRC_CAP      1536

typedef struct SwitchAudout {
    int active;
    int paused;
    u32 out_rate;
    uint32_t step;
    AudioOutBuffer bufs[AUDOUT_NUM_BUFS];
    void *raw_mem[AUDOUT_NUM_BUFS];
    int16_t src_buf[AUDOUT_SRC_CAP * 2];
    int src_count;
    uint32_t frac_pos;
    uint32_t err_logs;
} SwitchAudout;

static int switch_audout_init(SwitchAudout *ao) {
    memset(ao, 0, sizeof(*ao));
    Result rc = audoutInitialize();
    if (R_FAILED(rc)) {
        host_log_printf("audoutInitialize FAILED: 0x%x", (unsigned)rc);
        return 0;
    }
    rc = audoutStartAudioOut();
    if (R_FAILED(rc)) {
        host_log_printf("audoutStartAudioOut FAILED: 0x%x", (unsigned)rc);
        audoutExit();
        return 0;
    }
    ao->out_rate = audoutGetSampleRate();
    if (ao->out_rate == 0) ao->out_rate = 48000u;
    ao->step = (uint32_t)(((uint64_t)OPENBGI_AUDIO_RATE << 16) / (uint64_t)ao->out_rate);

    for (int i = 0; i < AUDOUT_NUM_BUFS; ++i) {
        ao->raw_mem[i] = memalign(0x1000, AUDOUT_BUF_BYTES);
        if (!ao->raw_mem[i]) {
            host_log_printf("audout memalign failed on buf %d", i);
            for (int j = 0; j < i; ++j) {
                free(ao->raw_mem[j]);
                ao->raw_mem[j] = NULL;
            }
            audoutStopAudioOut();
            audoutExit();
            return 0;
        }
        memset(ao->raw_mem[i], 0, AUDOUT_BUF_BYTES);
        ao->bufs[i].next = NULL;
        ao->bufs[i].buffer = ao->raw_mem[i];
        ao->bufs[i].buffer_size = AUDOUT_BUF_BYTES;
        ao->bufs[i].data_size = AUDOUT_BUF_BYTES;
        ao->bufs[i].data_offset = 0;
        rc = audoutAppendAudioOutBuffer(&ao->bufs[i]);
        if (R_FAILED(rc)) {
            host_log_printf("audoutAppendAudioOutBuffer(%d) FAILED: 0x%x", i, (unsigned)rc);
        }
    }
    ao->active = 1;
    host_log_printf("libnx audout started: rate=%u ch=%u fmt=%d bufs=%dx%d",
                    (unsigned)ao->out_rate, (unsigned)audoutGetChannelCount(),
                    (int)audoutGetPcmFormat(), AUDOUT_NUM_BUFS, AUDOUT_BUF_FRAMES);
    return 1;
}

static void switch_audout_fill_buffer(SwitchAudout *ao, OpenBGI_t *engine, int16_t *dst) {
    if (!engine || ao->paused) {
        memset(dst, 0, AUDOUT_BUF_BYTES);
        return;
    }
    if (ao->out_rate == (u32)OPENBGI_AUDIO_RATE) {
        OpenBGI_AudioRead(engine, dst, AUDOUT_BUF_FRAMES);
        return;
    }
    for (int i = 0; i < AUDOUT_BUF_FRAMES; ++i) {
        int idx = (int)(ao->frac_pos >> 16);
        if (idx + 2 > ao->src_count) {
            if (idx > 0 && idx < ao->src_count) {
                int rem = ao->src_count - idx;
                memmove(ao->src_buf, ao->src_buf + idx * 2, (size_t)rem * 2 * sizeof(int16_t));
                ao->src_count = rem;
                ao->frac_pos -= ((uint32_t)idx << 16);
            } else if (idx >= ao->src_count) {
                ao->src_count = 0;
                ao->frac_pos &= 0xFFFFu;
            }
            int want = AUDOUT_SRC_CAP - ao->src_count;
            if (want > 1024) want = 1024;
            if (want > 0) {
                OpenBGI_AudioRead(engine, ao->src_buf + ao->src_count * 2, want);
                ao->src_count += want;
            }
            idx = (int)(ao->frac_pos >> 16);
        }
        int32_t frac = (int32_t)(ao->frac_pos & 0xFFFFu);
        int32_t l0 = ao->src_buf[idx * 2];
        int32_t r0 = ao->src_buf[idx * 2 + 1];
        int32_t l1 = ao->src_buf[(idx + 1) * 2];
        int32_t r1 = ao->src_buf[(idx + 1) * 2 + 1];
        dst[i * 2]     = (int16_t)(l0 + (((l1 - l0) * frac) >> 16));
        dst[i * 2 + 1] = (int16_t)(r0 + (((r1 - r0) * frac) >> 16));
        ao->frac_pos += ao->step;
    }
}

static void switch_audout_pump(SwitchAudout *ao, OpenBGI_t *engine) {
    if (!ao || !ao->active) return;

    for (int iter = 0; iter < AUDOUT_NUM_BUFS; ++iter) {
        AudioOutBuffer *released = NULL;
        u32 count = 0;
        Result rc = audoutGetReleasedAudioOutBuffer(&released, &count);
        if (R_FAILED(rc)) {
            if (ao->err_logs < 20u) {
                ao->err_logs++;
                host_log_printf("audoutGetReleasedAudioOutBuffer FAILED: 0x%x", (unsigned)rc);
            }
            break;
        }
        if (count == 0 || !released) break;

        int16_t *pcm = (int16_t *)released->buffer;
        switch_audout_fill_buffer(ao, engine, pcm);
        released->data_size = AUDOUT_BUF_BYTES;
        released->data_offset = 0;

        rc = audoutAppendAudioOutBuffer(released);
        if (R_FAILED(rc)) {
            if (ao->err_logs < 20u) {
                ao->err_logs++;
                host_log_printf("audoutAppendAudioOutBuffer FAILED: 0x%x", (unsigned)rc);
            }
            break;
        }
    }
}

static void switch_audout_shutdown(SwitchAudout *ao) {
    if (!ao || !ao->active) return;
    audoutStopAudioOut();
    audoutExit();
    for (int i = 0; i < AUDOUT_NUM_BUFS; ++i) {
        free(ao->raw_mem[i]);
        ao->raw_mem[i] = NULL;
    }
    ao->active = 0;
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

    /* Apply small stick deadzone so micro-drift doesn't spam OpenBGI_Pad every frame */
    if (abs(st.leftX) < 2500) st.leftX = 0;
    if (abs(st.leftY) < 2500) st.leftY = 0;
    if (abs(st.rightX) < 2500) st.rightX = 0;
    if (abs(st.rightY) < 2500) st.rightY = 0;

    if (st.dpad != 0 || abs(st.leftX) > 6000 || abs(st.leftY) > 6000) {
        host->last_cursor_activity_ms = now_ms;
        if (host->cursor_hidden) {
            host->cursor_hidden = 0;
            OpenBGI_PointerPlace(host->engine, CURSOR_SENTINEL_UNHIDE, CURSOR_SENTINEL_UNHIDE);
        }
    }

    if (!host->pad_sent_once || memcmp(&st, &host->pad_state, sizeof(st)) != 0) {
        host->pad_state = st;
        host->pad_sent_once = 1;
        OpenBGI_Pad(host->engine, 0, &host->pad_state);
    }

    if ((st.buttons & (OPENBGI_PAD_L1 | OPENBGI_PAD_R1 | OPENBGI_PAD_SELECT)) ==
        (OPENBGI_PAD_L1 | OPENBGI_PAD_R1 | OPENBGI_PAD_SELECT)) {
        host->open_settings_req = 1;
    }

    /* Physical Switch X (North) with L+R opens the Library overlay */
    if ((st.buttons & (OPENBGI_PAD_L1 | OPENBGI_PAD_R1 | OPENBGI_PAD_NORTH)) ==
        (OPENBGI_PAD_L1 | OPENBGI_PAD_R1 | OPENBGI_PAD_NORTH)) {
        host->open_library_req = 1;
    }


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

static void game_key_from_path(const char *path, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!path || !path[0]) return;
    size_t len = strlen(path);
    while (len > 0 && (path[len - 1] == '/' || path[len - 1] == '\\')) len--;
    size_t start = len;
    while (start > 0 && path[start - 1] != '/' && path[start - 1] != '\\') start--;
    size_t n = len - start;
    if (n >= cap) n = cap - 1;
    memcpy(out, path + start, n);
    out[n] = '\0';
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

    SDL_Rect g1 = { box.x + 12, box.y + 34, 332, 66 };
    host_ui_fill_rect(ren, g1, 20, 26, 38, 220);
    host_ui_outline_rect(ren, g1, 1, 51, 65, 85, 255);
    int y16 = g1.y + g1.h - (int)((16.67f / 50.0f) * (float)g1.h);
    SDL_SetRenderDrawColor(ren, 74, 222, 128, 120);
    SDL_RenderDrawLine(ren, g1.x + 1, y16, g1.x + g1.w - 2, y16);
    host_ui_draw_text(ren, g1.x + 4, g1.y + 3, 1, 148, 163, 184, "FRAMETIME (0-50ms)", 0);

    SDL_Rect g2 = { box.x + 12, box.y + 114, 332, 66 };
    host_ui_fill_rect(ren, g2, 20, 26, 38, 220);
    host_ui_outline_rect(ren, g2, 1, 51, 65, 85, 255);
    int y60 = g2.y + g2.h - (int)((60.0f / 65.0f) * (float)g2.h);
    SDL_SetRenderDrawColor(ren, 56, 189, 248, 120);
    SDL_RenderDrawLine(ren, g2.x + 1, y60, g2.x + g2.w - 2, y60);
    host_ui_draw_text(ren, g2.x + 4, g2.y + 3, 1, 148, 163, 184, "FRAMERATE (0-65 FPS)", 0);

    /* Batch all history bars into 4 SDL_RenderFillRects calls by color bucket */
    SDL_Rect bars_green[PERF_HISTORY];
    SDL_Rect bars_yellow[PERF_HISTORY];
    SDL_Rect bars_red[PERF_HISTORY];
    SDL_Rect bars_fps[PERF_HISTORY];
    int ng = 0, ny = 0, nr = 0, nf = 0;

    int n = pt->count;
    for (int i = 0; i < n; ++i) {
        int idx = (pt->head - n + i + PERF_HISTORY) % PERF_HISTORY;
        int bx = g1.x + 2 + (i * (g1.w - 4)) / PERF_HISTORY;

        float ft = pt->ft_ms[idx];
        int h1 = clampi((int)((ft / 50.0f) * (float)(g1.h - 4)), 1, g1.h - 4);
        SDL_Rect bar1 = { bx, g1.y + g1.h - 2 - h1, 2, h1 };
        if (ft > 34.0f)      bars_red[nr++] = bar1;
        else if (ft > 19.0f) bars_yellow[ny++] = bar1;
        else                 bars_green[ng++] = bar1;

        float fps = pt->fps_hist[idx];
        int h2 = clampi((int)((fps / 65.0f) * (float)(g2.h - 4)), 1, g2.h - 4);
        SDL_Rect bar2 = { bx, g2.y + g2.h - 2 - h2, 2, h2 };
        bars_fps[nf++] = bar2;
    }

    if (ng > 0) {
        SDL_SetRenderDrawColor(ren, 74, 222, 128, 235);
        SDL_RenderFillRects(ren, bars_green, ng);
    }
    if (ny > 0) {
        SDL_SetRenderDrawColor(ren, 251, 191, 36, 235);
        SDL_RenderFillRects(ren, bars_yellow, ny);
    }
    if (nr > 0) {
        SDL_SetRenderDrawColor(ren, 248, 113, 113, 235);
        SDL_RenderFillRects(ren, bars_red, nr);
    }
    if (nf > 0) {
        SDL_SetRenderDrawColor(ren, 56, 189, 248, 235);
        SDL_RenderFillRects(ren, bars_fps, nf);
    }

    host_ui_draw_text(ren, box.x + 10, box.y + 185, 1, 148, 163, 184,
                      "L+R+-:SET  L+R+X:LIBRARY  L+R++:MENU", 0);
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

/* Zero-CPU GPU multi-pass 5-tap Kawase/Gaussian blur at full BLUR_W x BLUR_H (320x180).
 * Avoids tiny-pyramid downsampling (which causes blocky pixelation) and converges to a
 * smooth, creamy Gaussian blur across the sidebars. */
static void gpu_blur_update(SDL_Renderer *ren,
                            SDL_Texture *fb_tex,
                            SDL_Texture *rt_a,
                            SDL_Texture *rt_b,
                            int blur_strength) {
    int passes = clampi(2 + (blur_strength / 3), 2, 6);
    float base_step = 0.65f + (float)blur_strength * 0.22f;
    SDL_FRect full = { 0.0f, 0.0f, (float)BLUR_W, (float)BLUR_H };

    SDL_SetRenderTarget(ren, rt_a);
    SDL_RenderSetLogicalSize(ren, 0, 0);
    SDL_SetTextureBlendMode(fb_tex, SDL_BLENDMODE_NONE);
    SDL_SetTextureAlphaMod(fb_tex, 255);
    SDL_RenderCopyF(ren, fb_tex, NULL, &full);

    static const Uint8 tap_alpha[4] = { 128, 85, 64, 51 };
    static const float dir_x[4] = { -1.0f,  1.0f, -1.0f,  1.0f };
    static const float dir_y[4] = { -1.0f, -1.0f,  1.0f,  1.0f };

    for (int i = 0; i < passes; ++i) {
        float d = base_step * (1.0f + (float)i * 0.85f);
        SDL_Texture *src = (i & 1) ? rt_b : rt_a;
        SDL_Texture *dst = (i & 1) ? rt_a : rt_b;

        SDL_SetRenderTarget(ren, dst);
        SDL_SetTextureBlendMode(src, SDL_BLENDMODE_NONE);
        SDL_SetTextureAlphaMod(src, 255);
        SDL_RenderCopyF(ren, src, NULL, &full);

        SDL_SetTextureBlendMode(src, SDL_BLENDMODE_BLEND);
        for (int t = 0; t < 4; ++t) {
            SDL_FRect shifted = { dir_x[t] * d, dir_y[t] * d, (float)BLUR_W, (float)BLUR_H };
            SDL_SetTextureAlphaMod(src, tap_alpha[t]);
            SDL_RenderCopyF(ren, src, NULL, &shifted);
        }
    }

    if (passes & 1) {
        SDL_SetRenderTarget(ren, rt_a);
        SDL_SetTextureBlendMode(rt_b, SDL_BLENDMODE_NONE);
        SDL_SetTextureAlphaMod(rt_b, 255);
        SDL_RenderCopyF(ren, rt_b, NULL, &full);
    }

    SDL_SetTextureBlendMode(rt_a, SDL_BLENDMODE_NONE);
    SDL_SetTextureAlphaMod(rt_a, 255);
    SDL_SetTextureBlendMode(rt_b, SDL_BLENDMODE_NONE);
    SDL_SetTextureAlphaMod(rt_b, 255);
    SDL_SetRenderTarget(ren, NULL);
    SDL_RenderSetLogicalSize(ren, SCREEN_W, SCREEN_H);
}

static void poll_host_events(SwitchHost *host, const SDL_Rect *game_dst, uint64_t now_ms, bool *running_io) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) {
            host_log_printf("SDL_QUIT received during game");
            OpenBGI_Close(host->engine);
            *running_io = false;
        } else if (ev.type == SDL_CONTROLLERDEVICEADDED) {
            open_first_pad(&host->pad, &host->pad_id);
        } else if (ev.type == SDL_CONTROLLERDEVICEREMOVED) {
            if (host->pad && ev.cdevice.which == host->pad_id) {
                SDL_GameControllerClose(host->pad);
                host->pad = NULL;
                host->pad_id = -1;
                host->pad_sent_once = 0;
                OpenBGI_Pad(host->engine, 0, NULL);
                open_first_pad(&host->pad, &host->pad_id);
            }
        } else if ((ev.type == SDL_FINGERDOWN ||
                    ev.type == SDL_FINGERMOTION ||
                    ev.type == SDL_FINGERUP) &&
                   host->pic_w > 0 && host->pic_h > 0 &&
                   game_dst->w > 0 && game_dst->h > 0) {
            host->last_cursor_activity_ms = now_ms;
            if (host->cursor_hidden) {
                host->cursor_hidden = 0;
                OpenBGI_PointerPlace(host->engine, CURSOR_SENTINEL_UNHIDE, CURSOR_SENTINEL_UNHIDE);
            }
            int phase = (ev.type == SDL_FINGERDOWN)
                            ? OPENBGI_TOUCH_DOWN
                            : (ev.type == SDL_FINGERMOTION ? OPENBGI_TOUCH_MOVE
                                                           : OPENBGI_TOUCH_UP);
            float sx = ev.tfinger.x * (float)SCREEN_W;
            float sy = ev.tfinger.y * (float)SCREEN_H;
            int gx = clampi((int)(((sx - (float)game_dst->x) / (float)game_dst->w) *
                                  (float)(host->pic_w - 1) + 0.5f),
                            0, host->pic_w - 1);
            int gy = clampi((int)(((sy - (float)game_dst->y) / (float)game_dst->h) *
                                  (float)(host->pic_h - 1) + 0.5f),
                            0, host->pic_h - 1);
            OpenBGI_Touch(host->engine, (int)ev.tfinger.fingerId, phase, gx, gy);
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
                            SwitchThreadPool *thread_pool,
                            char *err_out,
                            size_t err_out_size) {
    if (err_out && err_out_size > 0) err_out[0] = '\0';

    SDL_RenderSetLogicalSize(ren, SCREEN_W, SCREEN_H);

    SwitchHost *host = (SwitchHost *)calloc(1, sizeof(*host));
    OpenBGI_Frame_t *frame = (OpenBGI_Frame_t *)calloc(1, sizeof(*frame));
    OpenBGI_Request_t *req = (OpenBGI_Request_t *)calloc(1, sizeof(*req));
    uint32_t *blur_src = NULL;
    uint32_t *blur_tmp = NULL;
    uint32_t *blur_dst = NULL;
    PerfTracker *perf = (PerfTracker *)calloc(1, sizeof(*perf));
    CpuBoostCtrl boost_ctrl = { 0, 0 };

    if (!host || !frame || !req || !perf) {
        snprintf(err_out, err_out_size, "OUT OF MEMORY STARTING ENGINE.");
        host_log_printf("ERROR: Out of memory allocating session structs");
        free(host); free(frame); free(req); free(perf);
        return 0;
    }

    /* Engage Switch FastLoad 1785 MHz boost for initial archive boot & first scene load */
    cpu_boost_request(&boost_ctrl, SDL_GetTicks64(), 3500);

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
#ifdef HAVE_HOST_FFMOVIE_GLUE
    host_attach_ffmovie(&bgi_host);
#endif

    host_log_printf("Game session: OpenBGI_New (header API=0x%08x, lib API=0x%08x)...",
                    (unsigned)OPENBGI_API_VERSION, (unsigned)OpenBGI_ApiVersion());
    host->engine = OpenBGI_New(&bgi_host);
    if (!host->engine) {
        cpu_boost_reset(&boost_ctrl);
        snprintf(err_out, err_out_size, "OPENBGI_NEW FAILED (SEE OPENBGI_CRASHLOG.TXT).");
        host_log_printf("ERROR: OpenBGI_New returned NULL");
        free(host); free(frame); free(req);
        free(blur_src); free(blur_tmp); free(blur_dst); free(perf);
        return 0;
    }

    if (thread_pool && thread_pool->ready) {
        OpenBGI_ThreadPool_t tp_tbl;
        memset(&tp_tbl, 0, sizeof(tp_tbl));
        tp_tbl.size = (uint32_t)sizeof(tp_tbl);
        tp_tbl.user = thread_pool;
        tp_tbl.run = switch_pool_run;
        tp_tbl.lock = switch_pool_lock;
        tp_tbl.unlock = switch_pool_unlock;
        OpenBGI_SetThreadPool(host->engine, &tp_tbl);
    }

    int set_ok = OpenBGI_InputSettings(
        host->engine,
        "{\"defaults\":{\"pad\":{\"east\":\"confirm\",\"south\":\"cancel\"}}}");
    host_log_printf("OpenBGI_InputSettings returned %d", set_ok);

    SwitchAudout audout;
    switch_audout_init(&audout);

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
    /* Prefer GPU render-target textures for zero-CPU sidebar blur; fall back to streaming */
    SDL_Texture *blur_rt_a = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                               SDL_TEXTUREACCESS_TARGET, BLUR_W, BLUR_H);
    SDL_Texture *blur_rt_b = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                               SDL_TEXTUREACCESS_TARGET, BLUR_W, BLUR_H);
    SDL_Texture *blur_cpu_tex = NULL;
    int gpu_blur_ok = (blur_rt_a != NULL && blur_rt_b != NULL);
    if (gpu_blur_ok) {
        SDL_SetTextureScaleMode(blur_rt_a, SDL_ScaleModeLinear);
        SDL_SetTextureScaleMode(blur_rt_b, SDL_ScaleModeLinear);
    } else {
        if (blur_rt_a) { SDL_DestroyTexture(blur_rt_a); blur_rt_a = NULL; }
        if (blur_rt_b) { SDL_DestroyTexture(blur_rt_b); blur_rt_b = NULL; }
        blur_src = (uint32_t *)calloc((size_t)BLUR_W * (size_t)BLUR_H, sizeof(uint32_t));
        blur_tmp = (uint32_t *)calloc((size_t)BLUR_W * (size_t)BLUR_H, sizeof(uint32_t));
        blur_dst = (uint32_t *)calloc((size_t)BLUR_W * (size_t)BLUR_H, sizeof(uint32_t));
        if (blur_src && blur_tmp && blur_dst) {
            blur_cpu_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                             SDL_TEXTUREACCESS_STREAMING, BLUR_W, BLUR_H);
            if (blur_cpu_tex) SDL_SetTextureScaleMode(blur_cpu_tex, SDL_ScaleModeLinear);
        }
    }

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
        if (audout.active) {
            OpenBGI_SetAudioLead(host->engine, 120);
        }

        char game_key[256];
        game_key_from_path(game_path, game_key, sizeof(game_key));
        host_library_session_begin(game_key);

        bool running = true;
        uint64_t frame_num = 0;
        int last_expose = -999;
        while (appletMainLoop() && running) {
            int64_t pass_start_ns = 0;
            host_perf_ns(NULL, &pass_start_ns);
            uint64_t now_ms = SDL_GetTicks64();

            /* Poll input BEFORE running the VM pass so button presses take effect immediately */
            poll_host_events(host, &game_dst, now_ms, &running);
            if (!running) break;
            update_pad_state(host, now_ms);

            if (host->open_settings_req) {
                host->open_settings_req = 0;
                audout.paused = 1;
                host_library_session_tick(now_ms, 1);
                host_settings_run_ui(ren, &host->pad, &host->pad_id, settings, nro_dir);
                host_library_session_tick(SDL_GetTicks64(), 1);
                SDL_RenderSetLogicalSize(ren, SCREEN_W, SCREEN_H);
                blur_force_refresh = 1;
                perf->last_ns = 0;
                audout.paused = 0;
                continue;
            }

            if (host->open_library_req) {
                host->open_library_req = 0;
                audout.paused = 1;
                host_library_session_tick(now_ms, 1);
                host_library_run_overlay(ren, &host->pad, &host->pad_id, game_key, 0);
                host_library_session_tick(SDL_GetTicks64(), 1);
                SDL_RenderSetLogicalSize(ren, SCREEN_W, SCREEN_H);
                blur_force_refresh = 1;
                perf->last_ns = 0;
                audout.paused = 0;
                continue;
            }

            host_library_session_tick(now_ms, 0);

            if (!host->cursor_hidden &&
                (now_ms - host->last_cursor_activity_ms) >= (uint64_t)settings->cursor_hide_ms) {
                OpenBGI_PointerPlace(host->engine, CURSOR_SENTINEL_HIDE, CURSOR_SENTINEL_HIDE);
                host->cursor_hidden = 1;
            }

            OpenBGI_PumpEvents(host->engine);

            /*
             * Decouple non-presenting VM scheduler passes from 60 Hz VSync:
             * Many BGI VM ticks yield with presented == 0, changes == 0, idleMs == 0
             * expecting the next VM tick within ~0.5 ms. Run inner VM passes until
             * a frame is presented/dirtied, idleMs > 0, or our 11.5 ms frame budget
             * is reached, accumulating dirty rectangles across passes.
             */
            SDL_Rect dirty_rects[MAX_ACCUM_DIRTY];
            int dirty_count = 0; /* -1 = full frame dirty */
            int edge_dirty = 0;
            int rf = OPENBGI_RUNNING;

            for (int sub = 0; sub < 24; ++sub) {
                while (OpenBGI_NextRequest(host->engine, req)) {
                    OpenBGI_Answer(host->engine, req->id, answer_request(req));
                }

                rf = OpenBGI_RunFrame(host->engine, frame);
                if (frame_num < 5 || rf != OPENBGI_RUNNING || frame->expose != last_expose) {
                    if (frame->expose != last_expose) {
                        dirty_count = -1;
                        edge_dirty = 1;
                    }
                    last_expose = frame->expose;
                    host_log_printf(
                        "Frame %llu: rc=%d pixels=%p %dx%d bpp=%d pitch=%d changes=%d expose=%d presented=%d idleMs=%d",
                        (unsigned long long)frame_num, rf, (const void *)frame->pixels,
                        frame->width, frame->height, frame->bpp, frame->pitch,
                        frame->changes, frame->expose, frame->presented, frame->idleMs);
                }
                frame_num++;
                if (rf != OPENBGI_RUNNING) break;

                /* Accumulate dirty rectangles */
                if (frame->changes < 0) {
                    dirty_count = -1;
                    edge_dirty = 1;
                } else if (frame->changes > 0 && dirty_count >= 0) {
                    int edge_l = frame->width / 5;
                    int edge_r = frame->width - edge_l;
                    for (int i = 0; i < frame->changes; ++i) {
                        OpenBGI_Rect_t cr = frame->change[i];
                        if (cr.w <= 0 || cr.h <= 0) continue;
                        if (cr.x < edge_l || (cr.x + cr.w) > edge_r) edge_dirty = 1;
                        if (dirty_count < MAX_ACCUM_DIRTY) {
                            dirty_rects[dirty_count].x = cr.x;
                            dirty_rects[dirty_count].y = cr.y;
                            dirty_rects[dirty_count].w = cr.w;
                            dirty_rects[dirty_count].h = cr.h;
                            dirty_count++;
                        } else {
                            dirty_count = -1;
                            edge_dirty = 1;
                            break;
                        }
                    }
                }

                OpenBGI_RunAudio(host->engine);
                switch_audout_pump(&audout, host->engine);

                if (frame->presented || frame->changes != 0 || frame->idleMs > 0) {
                    break;
                }

                int64_t cur_ns = 0;
                if (host_perf_ns(NULL, &cur_ns) && (cur_ns - pass_start_ns) >= 11500000LL) {
                    break;
                }
                /* Let the first 6 non-presenting VM burst passes run immediately without
                 * adding artificial 0.25 ms sleep latency; yield gently afterwards. */
                if (sub >= 6) {
                    svcSleepThread(150000LL);
                } else if (sub == 3) {
                    svcSleepThread(0LL);
                }
            }

            if (rf != OPENBGI_RUNNING) {
                break;
            }

            /* Engage 1785 MHz FastLoad boost automatically on full-frame loads or heavy CPU passes */
            int64_t after_vm_ns = 0;
            host_perf_ns(NULL, &after_vm_ns);
            uint64_t post_ms = SDL_GetTicks64();
            if (dirty_count < 0 || (after_vm_ns - pass_start_ns) > 9500000LL) {
                cpu_boost_request(&boost_ctrl, post_ms, 1500);
            } else {
                cpu_boost_tick(&boost_ctrl, post_ms);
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
                    dirty_count = -1;
                    blur_force_refresh = 1;
                }

                /* Partial dirty-rectangle upload when <65% of pixels changed */
                if (fb_tex && dirty_count != 0) {
                    int bpp_bytes = (frame->bpp == 16) ? 2 : 4;
                    int full_upload = (dirty_count < 0);
                    if (!full_upload) {
                        int64_t dirty_area = 0;
                        int64_t total_area = (int64_t)frame->width * (int64_t)frame->height;
                        for (int i = 0; i < dirty_count; ++i) {
                            int x0 = clampi(dirty_rects[i].x, 0, frame->width);
                            int y0 = clampi(dirty_rects[i].y, 0, frame->height);
                            int x1 = clampi(dirty_rects[i].x + dirty_rects[i].w, 0, frame->width);
                            int y1 = clampi(dirty_rects[i].y + dirty_rects[i].h, 0, frame->height);
                            dirty_rects[i].x = x0;
                            dirty_rects[i].y = y0;
                            dirty_rects[i].w = x1 - x0;
                            dirty_rects[i].h = y1 - y0;
                            dirty_area += (int64_t)dirty_rects[i].w * (int64_t)dirty_rects[i].h;
                        }
                        if (dirty_area * 100 >= total_area * 65) {
                            full_upload = 1;
                        }
                    }

                    if (full_upload) {
                        SDL_UpdateTexture(fb_tex, NULL, frame->pixels, frame->pitch);
                    } else {
                        for (int i = 0; i < dirty_count; ++i) {
                            const SDL_Rect *r = &dirty_rects[i];
                            if (r->w <= 0 || r->h <= 0) continue;
                            const uint8_t *sub_px = frame->pixels +
                                                    (size_t)r->y * (size_t)frame->pitch +
                                                    (size_t)r->x * (size_t)bpp_bytes;
                            SDL_UpdateTexture(fb_tex, r, sub_px, frame->pitch);
                        }
                    }
                }

                if (has_sidebars && settings->sidebar_mode == SIDEBAR_MODE_BLUR &&
                    fb_tex && (edge_dirty || blur_force_refresh)) {
                    if (gpu_blur_ok) {
                        gpu_blur_update(ren, fb_tex, blur_rt_a, blur_rt_b, settings->blur_strength);
                        blur_has_data = 1;
                        blur_force_refresh = 0;
                    } else if (blur_cpu_tex) {
                        downsample_frame_to_blur_src(frame, blur_src);
                        float sigma = (float)settings->blur_strength * 0.65f;
                        host_gaussian_blur_argb(blur_src, blur_dst, blur_tmp, BLUR_W, BLUR_H, sigma);
                        SDL_UpdateTexture(blur_cpu_tex, NULL, blur_dst, BLUR_W * (int)sizeof(uint32_t));
                        blur_has_data = 1;
                        blur_force_refresh = 0;
                    }
                }
            }

            if (has_sidebars && settings->sidebar_mode == SIDEBAR_MODE_COLOR) {
                SDL_SetRenderDrawColor(ren, settings->sidebar_r, settings->sidebar_g, settings->sidebar_b, 255);
            } else {
                SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
            }
            SDL_RenderClear(ren);

            int show_picture = (frame->expose == OPENBGI_EXPOSE_PICTURE || frame->expose == 2);
            if (has_sidebars && settings->sidebar_mode == SIDEBAR_MODE_BLUR &&
                blur_has_data && show_picture) {
                SDL_Texture *btex = gpu_blur_ok ? blur_rt_a : blur_cpu_tex;
                if (btex) {
                    /* Draw only the left and right pillarbox strips to avoid full-screen overdraw */
                    SDL_Rect dst_l = { 0, 0, game_dst.x, SCREEN_H };
                    SDL_Rect dst_r = { game_dst.x + game_dst.w, 0, SCREEN_W - (game_dst.x + game_dst.w), SCREEN_H };
                    int src_lw = (BLUR_W * dst_l.w) / SCREEN_W;
                    if (src_lw < 1) src_lw = 1;
                    SDL_Rect src_l = { 0, 0, src_lw, BLUR_H };
                    SDL_Rect src_r = { BLUR_W - src_lw, 0, src_lw, BLUR_H };
                    if (dst_l.w > 0) SDL_RenderCopy(ren, btex, &src_l, &dst_l);
                    if (dst_r.w > 0) SDL_RenderCopy(ren, btex, &src_r, &dst_r);
                }
            }

            if (fb_tex && show_picture) {
                SDL_RenderCopy(ren, fb_tex, NULL, &game_dst);
            }

            perf_record(perf);
            if (settings->show_perf_overlay) {
                perf_draw_overlay(ren, perf);
            }

            SDL_RenderPresent(ren);
        }
        host_library_session_end();
    }

    host_log_printf("Game session teardown...");
    cpu_boost_reset(&boost_ctrl);
    switch_audout_shutdown(&audout);

    int exit_code = OpenBGI_Stop(host->engine);
    host_log_printf("OpenBGI_Stop returned %d", exit_code);
    while (OpenBGI_NextRequest(host->engine, req)) {
        OpenBGI_Answer(host->engine, req->id, answer_request(req));
    }

    if (pad_io) *pad_io = host->pad;
    if (pad_id_io) *pad_id_io = host->pad_id;

    OpenBGI_Delete(host->engine);
    if (fb_tex) SDL_DestroyTexture(fb_tex);
    if (blur_rt_a) SDL_DestroyTexture(blur_rt_a);
    if (blur_rt_b) SDL_DestroyTexture(blur_rt_b);
    if (blur_cpu_tex) SDL_DestroyTexture(blur_cpu_tex);
    free(frame); free(req); free(host);
    free(blur_src); free(blur_tmp); free(blur_dst); free(perf);
    return ok;
}

int main(int argc, char **argv) {
    char nro_dir[512];
    host_log_resolve_nro_dir((argc > 0 && argv) ? argv[0] : NULL,
                             FALLBACK_BASE_DIR, nro_dir, sizeof(nro_dir));
    (void)chdir(nro_dir);
    host_log_init(nro_dir);
    char cwd_buf[512];
    cwd_buf[0] = '\0';
    (void)getcwd(cwd_buf, sizeof(cwd_buf));
    host_log_printf("argc=%d argv[0]='%s' cwd='%s'", argc, (argc > 0 && argv && argv[0]) ? argv[0] : "(null)", cwd_buf);
    host_log_printf("Resolved NRO dir = '%s'", nro_dir);

    AppletType at = appletGetAppletType();
    int is_full_ram = (at == AppletType_Application || at == AppletType_SystemApplication) ? 1 : 0;
    host_log_printf("AppletType = %d (%s)", (int)at, applet_type_name(at));

    char games_dir[640];
    char data_dir[640];
    snprintf(games_dir, sizeof(games_dir), "%s/BGI_games", nro_dir);
    snprintf(data_dir, sizeof(data_dir), "%s/data", nro_dir);

    int games_ok = host_files_ensure_dir(games_dir);
    int data_ok = host_files_ensure_dir(data_dir);
    host_log_printf("Ensured games_dir='%s' (ok=%d), data_dir='%s' (ok=%d)",
                    games_dir, games_ok, data_dir, data_ok);

    HostSettings settings;
    host_settings_load(&settings, nro_dir);
    host_library_init(nro_dir);

    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");

    host_log_flush();
    host_log_printf("Step 1: SDL_Init...");
    host_log_flush();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) {
        host_log_printf("ERROR: SDL_Init failed: %s", SDL_GetError());
        host_log_shutdown("sdl_init_failed");
        return 1;
    }

    host_log_printf("Step 2: SDL_CreateWindow...");
    host_log_flush();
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

    host_log_printf("Step 3: SDL_CreateRenderer...");
    host_log_flush();
    SDL_Renderer *ren = SDL_CreateRenderer(
        win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC | SDL_RENDERER_TARGETTEXTURE);
    if (!ren) {
        host_log_printf("WARN: Accelerated+TargetTexture renderer failed (%s), retrying accelerated...", SDL_GetError());
        ren = SDL_CreateRenderer(
            win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    }
    if (!ren) {
        host_log_printf("WARN: Accelerated renderer failed (%s), falling back to software renderer...", SDL_GetError());
        ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    }
    if (!ren) {
        host_log_printf("ERROR: SDL_CreateRenderer failed: %s", SDL_GetError());
        SDL_DestroyWindow(win);
        SDL_Quit();
        host_log_shutdown("sdl_renderer_failed");
        return 1;
    }

    host_log_printf("Step 4: switch_pool_init...");
    host_log_flush();
    SwitchThreadPool thread_pool;
    SwitchWorkerArg worker_args[SWITCH_WORKER_THREADS];
    switch_pool_init(&thread_pool, worker_args);

    host_log_printf("Step 5: open_first_pad...");
    host_log_flush();
    SDL_GameController *pad = NULL;
    SDL_JoystickID pad_id = -1;
    open_first_pad(&pad, &pad_id);
    host_log_printf("Step 6: Entering main menu...");
    host_log_flush();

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
            engine_profile, &settings, &thread_pool, status_banner, sizeof(status_banner));
    }

    host_log_printf("Final teardown...");
    host_library_shutdown();
    switch_pool_destroy(&thread_pool);
    host_ui_shutdown_font();
    if (pad) {
        SDL_GameControllerClose(pad);
    }
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    host_log_shutdown("clean_exit");
    return 0;
}
