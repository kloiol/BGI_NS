#ifndef OPENBGI_ADAPTER_H
#define OPENBGI_ADAPTER_H

#include <stdbool.h>
#include <stdint.h>
#include "host_input.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OpenBGIAdapter OpenBGIAdapter;

/*
 * Creates the adapter and opens a game folder/ZIP/ISO (plus optional patch ZIP).
 * When OPENBGI_WIRED is 0 (default starter build), renders a live Switch input
 * test surface so the .nro builds and runs immediately on Atmosphere.
 */
OpenBGIAdapter *openbgi_adapter_create(const char *game_path,
                                       const char *patch_path,
                                       int *out_width,
                                       int *out_height);

void openbgi_adapter_destroy(OpenBGIAdapter *ad);

/* Returns HostInputCallbacks wired to this adapter instance. */
HostInputCallbacks openbgi_adapter_input_callbacks(void);

/* Advances the core to monotonic timestamp now_ms and updates the ARGB8888 buffer. */
void openbgi_adapter_step(OpenBGIAdapter *ad, uint64_t now_ms);

/* Returns pointer to ARGB8888 framebuffer (pitch = width * 4 bytes). */
const uint32_t *openbgi_adapter_framebuffer(const OpenBGIAdapter *ad,
                                            int *out_width,
                                            int *out_height);

/*
 * Pulls interleaved stereo S16 PCM samples into out_pcm (up to max_frames).
 * Returns the number of stereo frames written.
 */
int openbgi_adapter_pull_audio(OpenBGIAdapter *ad, int16_t *out_pcm, int max_frames);

bool openbgi_adapter_quit_requested(const OpenBGIAdapter *ad);

#ifdef __cplusplus
}
#endif

#endif /* OPENBGI_ADAPTER_H */
