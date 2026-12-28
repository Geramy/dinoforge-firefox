#pragma once
/*
 * ports/firefox/media/cubeb_dinoforge/cubeb_dinoforge.h
 *
 * Native Mozilla cubeb Audio Backend targeting DinoForgeOS `audio-universal`
 * PCM ring buffers (Intel HDA, AMD ACP v6.3, Apple MCA, Qualcomm LPASS, Tegra ALC5639).
 * Replaces PulseAudio / ALSA / CoreAudio / WASAPI for WebAudio and HTML5 <audio>/<video>.
 */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum df_cubeb_sample_format {
    DF_CUBEB_SAMPLE_S16LE   = 0,
    DF_CUBEB_SAMPLE_FLOAT32 = 1
} df_cubeb_sample_format_t;

typedef enum df_cubeb_state {
    DF_CUBEB_STATE_STOPPED = 0,
    DF_CUBEB_STATE_STARTED = 1,
    DF_CUBEB_STATE_DRAINED = 2,
    DF_CUBEB_STATE_ERROR   = 3
} df_cubeb_state_t;

typedef struct df_cubeb_stream_params {
    df_cubeb_sample_format_t format;
    uint32_t                 rate;       /* e.g. 48000 Hz */
    uint32_t                 channels;   /* 1 = mono, 2 = stereo */
} df_cubeb_stream_params_t;

typedef struct df_cubeb_context df_cubeb_context_t;
typedef struct df_cubeb_stream  df_cubeb_stream_t;

/* Returns number of frames written into output_buffer (0..nframes). */
typedef long (*df_cubeb_data_callback_t)(
    df_cubeb_stream_t* stream,
    void*              user_ptr,
    const void*        input_buffer,
    void*              output_buffer,
    long               nframes
);

typedef void (*df_cubeb_state_callback_t)(
    df_cubeb_stream_t* stream,
    void*              user_ptr,
    df_cubeb_state_t   state
);

int df_cubeb_init(df_cubeb_context_t** out_ctx, const char* context_name);
void df_cubeb_destroy(df_cubeb_context_t* ctx);
const char* df_cubeb_get_backend_id(const df_cubeb_context_t* ctx);
int df_cubeb_get_preferred_sample_rate(const df_cubeb_context_t* ctx, uint32_t* out_rate);
int df_cubeb_get_min_latency(
    const df_cubeb_context_t*      ctx,
    const df_cubeb_stream_params_t* params,
    uint32_t*                      out_latency_frames
);

int df_cubeb_stream_init(
    df_cubeb_context_t*            ctx,
    df_cubeb_stream_t**            out_stream,
    const char*                    stream_name,
    const df_cubeb_stream_params_t* output_params,
    uint32_t                       latency_frames,
    df_cubeb_data_callback_t       data_callback,
    df_cubeb_state_callback_t      state_callback,
    void*                          user_ptr
);
void df_cubeb_stream_destroy(df_cubeb_stream_t* stream);

int df_cubeb_stream_start(df_cubeb_stream_t* stream);
int df_cubeb_stream_stop(df_cubeb_stream_t* stream);
int df_cubeb_stream_set_volume(df_cubeb_stream_t* stream, float volume);
int df_cubeb_stream_set_muted(df_cubeb_stream_t* stream, int muted);
int df_cubeb_stream_get_position(const df_cubeb_stream_t* stream, uint64_t* out_frames);
int df_cubeb_stream_get_latency(const df_cubeb_stream_t* stream, uint32_t* out_latency_frames);
df_cubeb_state_t df_cubeb_stream_get_state(const df_cubeb_stream_t* stream);

/*
 * Pumps up to `max_frames` from Gecko's `data_callback` into the `audio-universal` PCM ring buffer,
 * applying linear volume scaling / mute cleanly. Returns frames pushed, or <0 on error.
 */
long df_cubeb_stream_pump(df_cubeb_stream_t* stream, long max_frames);

/*
 * Drains mixed PCM bytes from the `audio-universal` DMA ring buffer (used by the audio server
 * and deterministic host tests). Returns bytes copied into `dst_bytes`.
 */
size_t df_cubeb_stream_drain_ring(df_cubeb_stream_t* stream, void* dst_bytes, size_t max_bytes);

/* Returns current readable byte occupancy inside the `audio-universal` PCM ring buffer. */
size_t df_cubeb_stream_ring_available_bytes(const df_cubeb_stream_t* stream);

#ifdef __cplusplus
}
#endif
