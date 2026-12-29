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

/* Matches `drivers/audio/audio-universal` `AudioStreamConfig` / `UniversalAudioHw` register ABI. */
typedef struct df_audio_universal_config {
    uint32_t sample_rate_hz;
    uint32_t channels;
    uint32_t pcm_format_tag;  /* 0 = S16Le, 3 = F32Le */
    uint32_t encoded_pb_cfg;  /* ((channels & 0xF) << 24) | (fmt << 20) | (rate / 1000) */
    uint32_t encoded_volume;  /* (muted << 31) | (pct << 16) | gain_q15 */
    uint32_t latency_frames;
} df_audio_universal_config_t;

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
    const df_cubeb_context_t*       ctx,
    const df_cubeb_stream_params_t* params,
    uint32_t*                       out_latency_frames
);

int df_cubeb_stream_init(
    df_cubeb_context_t*             ctx,
    df_cubeb_stream_t**             out_stream,
    const char*                     stream_name,
    const df_cubeb_stream_params_t* output_params,
    uint32_t                        latency_frames,
    df_cubeb_data_callback_t        data_callback,
    df_cubeb_state_callback_t       state_callback,
    void*                           user_ptr
);
void df_cubeb_stream_destroy(df_cubeb_stream_t* stream);

int df_cubeb_stream_start(df_cubeb_stream_t* stream);
int df_cubeb_stream_stop(df_cubeb_stream_t* stream);
int df_cubeb_stream_set_volume(df_cubeb_stream_t* stream, float volume);
int df_cubeb_stream_set_muted(df_cubeb_stream_t* stream, int muted);
int df_cubeb_stream_get_position(const df_cubeb_stream_t* stream, uint64_t* out_frames);
int df_cubeb_stream_get_latency(const df_cubeb_stream_t* stream, uint32_t* out_latency_frames);
df_cubeb_state_t df_cubeb_stream_get_state(const df_cubeb_stream_t* stream);

typedef enum df_cubeb_sink_mode {
    DF_AUDIO_SINK_RING_ONLY   = 0, /* Manual ring drain via df_cubeb_stream_drain_ring */
    DF_AUDIO_SINK_DEV_AUDIO0  = 1, /* /dev/audio0 device node receiving PCM */
    DF_AUDIO_SINK_IPC_SERVICE = 2, /* /run/audio-universal.sock IPC audio service */
    DF_AUDIO_SINK_HW_PACED    = 3  /* Audio hardware discovered via DevList, paced drain */
} df_cubeb_sink_mode_t;

typedef struct df_cubeb_sink_status {
    df_cubeb_sink_mode_t mode;
    uint32_t             has_hw_audio;
    int32_t              sink_fd;
    int32_t              last_errno;
    uint64_t             frames_submitted_to_sink;
    uint64_t             bytes_submitted_to_sink;
    uint64_t             period_ticks;
} df_cubeb_sink_status_t;

/*
 * Enables or disables the condvar/pthread interrupt-driven audio render worker thread
 * (zero busy-spin). When enabled, `df_cubeb_stream_start` and `df_cubeb_stream_notify_drain`
 * wake the worker cleanly to fill the `audio-universal` PCM ring buffer.
 */
int df_cubeb_stream_enable_worker(df_cubeb_stream_t* stream, int enable);
int df_cubeb_stream_enable_auto_drain(df_cubeb_stream_t* stream, int enable);
int df_cubeb_stream_get_sink_status(
    const df_cubeb_stream_t* stream,
    df_cubeb_sink_status_t*  out_status
);
int df_cubeb_stream_notify_drain(df_cubeb_stream_t* stream);
uint64_t df_cubeb_stream_worker_wakeups(const df_cubeb_stream_t* stream);
int df_cubeb_stream_get_audio_universal_config(
    const df_cubeb_stream_t*     stream,
    df_audio_universal_config_t* out_cfg
);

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
