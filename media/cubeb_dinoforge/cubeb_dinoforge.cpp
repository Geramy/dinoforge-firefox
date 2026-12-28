/*
 * ports/firefox/media/cubeb_dinoforge/cubeb_dinoforge.cpp
 *
 * Implements Mozilla Firefox's cubeb PCM audio backend over DinoForgeOS `audio-universal`
 * ring buffers (`f32` and `s16le`, mono/stereo, callback pump, volume/mute, latency query).
 */
#include "cubeb_dinoforge.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>
#include <vector>

namespace {

constexpr uint32_t kDefaultSampleRate = 48000u;
constexpr uint32_t kMinLatencyFrames  = 256u;
constexpr uint32_t kMaxRingFrames     = 8192u;
constexpr uint32_t kMaxPumpChunk      = 1024u;

size_t bytes_per_sample(df_cubeb_sample_format_t fmt) noexcept {
    return (fmt == DF_CUBEB_SAMPLE_FLOAT32) ? sizeof(float) : sizeof(int16_t);
}

bool valid_params(const df_cubeb_stream_params_t* p) noexcept {
    if (!p) return false;
    if (p->format != DF_CUBEB_SAMPLE_S16LE && p->format != DF_CUBEB_SAMPLE_FLOAT32) return false;
    if (p->channels < 1u || p->channels > 2u) return false;
    if (p->rate < 8000u || p->rate > 192000u) return false;
    return true;
}

} // namespace

struct df_cubeb_context {
    char     name[64];
    uint32_t preferred_rate;
};

struct df_cubeb_stream {
    df_cubeb_context_t*       ctx;
    char                      name[64];
    df_cubeb_stream_params_t  params;
    uint32_t                  latency_frames;
    df_cubeb_data_callback_t  data_cb;
    df_cubeb_state_callback_t state_cb;
    void*                     user_ptr;

    df_cubeb_state_t          state;
    float                     volume;
    bool                      muted;
    uint64_t                  frames_written;

    /* Lock-free style byte ring buffer mirroring `audio-universal` DMA ring semantics */
    std::vector<uint8_t>      ring;
    size_t                    ring_head;
    size_t                    ring_tail;
    size_t                    ring_used;
    std::vector<uint8_t>      scratch;
};

extern "C" {

int df_cubeb_init(df_cubeb_context_t** out_ctx, const char* context_name) {
    if (!out_ctx) return -1;
    auto* ctx = new (std::nothrow) df_cubeb_context{};
    if (!ctx) return -2;
    ctx->preferred_rate = kDefaultSampleRate;
    if (context_name) {
        std::strncpy(ctx->name, context_name, sizeof(ctx->name) - 1u);
        ctx->name[sizeof(ctx->name) - 1u] = '\0';
    } else {
        std::strcpy(ctx->name, "dinoforge-firefox");
    }
    *out_ctx = ctx;
    return 0;
}

void df_cubeb_destroy(df_cubeb_context_t* ctx) {
    delete ctx;
}

const char* df_cubeb_get_backend_id(const df_cubeb_context_t* ctx) {
    return ctx ? "dinoforge-audio-universal" : nullptr;
}

int df_cubeb_get_preferred_sample_rate(const df_cubeb_context_t* ctx, uint32_t* out_rate) {
    if (!ctx || !out_rate) return -1;
    *out_rate = ctx->preferred_rate;
    return 0;
}

int df_cubeb_get_min_latency(
    const df_cubeb_context_t*       ctx,
    const df_cubeb_stream_params_t* params,
    uint32_t*                       out_latency_frames
) {
    if (!ctx || !out_latency_frames || !valid_params(params)) return -1;
    /* ~5.3 ms at 48 kHz (256 frames), scaled proportionally for other sample rates */
    uint32_t scaled = (params->rate * kMinLatencyFrames) / kDefaultSampleRate;
    *out_latency_frames = (scaled < 128u) ? 128u : scaled;
    return 0;
}

int df_cubeb_stream_init(
    df_cubeb_context_t*             ctx,
    df_cubeb_stream_t**             out_stream,
    const char*                     stream_name,
    const df_cubeb_stream_params_t* output_params,
    uint32_t                        latency_frames,
    df_cubeb_data_callback_t        data_callback,
    df_cubeb_state_callback_t       state_callback,
    void*                           user_ptr
) {
    if (!ctx || !out_stream || !data_callback || !valid_params(output_params)) return -1;

    auto* st = new (std::nothrow) df_cubeb_stream{};
    if (!st) return -2;

    st->ctx = ctx;
    st->params = *output_params;
    st->latency_frames = (latency_frames < kMinLatencyFrames) ? kMinLatencyFrames : latency_frames;
    st->data_cb = data_callback;
    st->state_cb = state_callback;
    st->user_ptr = user_ptr;
    st->state = DF_CUBEB_STATE_STOPPED;
    st->volume = 1.0f;
    st->muted = false;
    st->frames_written = 0u;

    if (stream_name) {
        std::strncpy(st->name, stream_name, sizeof(st->name) - 1u);
        st->name[sizeof(st->name) - 1u] = '\0';
    } else {
        std::strcpy(st->name, "gecko-audio");
    }

    const size_t frame_bytes = bytes_per_sample(st->params.format) * st->params.channels;
    const uint32_t ring_frames = std::max(kMaxRingFrames, st->latency_frames * 4u);
    st->ring.assign(static_cast<size_t>(ring_frames) * frame_bytes, 0u);
    st->scratch.assign(static_cast<size_t>(kMaxPumpChunk) * frame_bytes, 0u);
    st->ring_head = 0u;
    st->ring_tail = 0u;
    st->ring_used = 0u;

    *out_stream = st;
    return 0;
}

void df_cubeb_stream_destroy(df_cubeb_stream_t* stream) {
    if (!stream) return;
    if (stream->state == DF_CUBEB_STATE_STARTED) {
        df_cubeb_stream_stop(stream);
    }
    delete stream;
}

int df_cubeb_stream_start(df_cubeb_stream_t* stream) {
    if (!stream) return -1;
    stream->state = DF_CUBEB_STATE_STARTED;
    if (stream->state_cb) {
        stream->state_cb(stream, stream->user_ptr, DF_CUBEB_STATE_STARTED);
    }
    return 0;
}

int df_cubeb_stream_stop(df_cubeb_stream_t* stream) {
    if (!stream) return -1;
    stream->state = DF_CUBEB_STATE_STOPPED;
    if (stream->state_cb) {
        stream->state_cb(stream, stream->user_ptr, DF_CUBEB_STATE_STOPPED);
    }
    return 0;
}

int df_cubeb_stream_set_volume(df_cubeb_stream_t* stream, float volume) {
    if (!stream) return -1;
    if (volume < 0.0f) volume = 0.0f;
    if (volume > 1.0f) volume = 1.0f;
    stream->volume = volume;
    return 0;
}

int df_cubeb_stream_set_muted(df_cubeb_stream_t* stream, int muted) {
    if (!stream) return -1;
    stream->muted = (muted != 0);
    return 0;
}

int df_cubeb_stream_get_position(const df_cubeb_stream_t* stream, uint64_t* out_frames) {
    if (!stream || !out_frames) return -1;
    *out_frames = stream->frames_written;
    return 0;
}

int df_cubeb_stream_get_latency(const df_cubeb_stream_t* stream, uint32_t* out_latency_frames) {
    if (!stream || !out_latency_frames) return -1;
    const size_t frame_bytes = bytes_per_sample(stream->params.format) * stream->params.channels;
    const uint32_t queued_frames = static_cast<uint32_t>(stream->ring_used / frame_bytes);
    *out_latency_frames = stream->latency_frames + queued_frames;
    return 0;
}

df_cubeb_state_t df_cubeb_stream_get_state(const df_cubeb_stream_t* stream) {
    return stream ? stream->state : DF_CUBEB_STATE_ERROR;
}

long df_cubeb_stream_pump(df_cubeb_stream_t* stream, long max_frames) {
    if (!stream || max_frames <= 0) return -1;
    if (stream->state != DF_CUBEB_STATE_STARTED) return 0;

    const size_t frame_bytes = bytes_per_sample(stream->params.format) * stream->params.channels;
    const size_t free_bytes  = stream->ring.size() - stream->ring_used;
    const long   free_frames = static_cast<long>(free_bytes / frame_bytes);
    if (free_frames <= 0) return 0;

    long to_request = std::min<long>(max_frames, std::min<long>(free_frames, kMaxPumpChunk));
    std::memset(stream->scratch.data(), 0, static_cast<size_t>(to_request) * frame_bytes);

    long got = stream->data_cb(stream, stream->user_ptr, nullptr, stream->scratch.data(), to_request);
    if (got < 0) {
        stream->state = DF_CUBEB_STATE_ERROR;
        if (stream->state_cb) {
            stream->state_cb(stream, stream->user_ptr, DF_CUBEB_STATE_ERROR);
        }
        return -2;
    }
    if (got > to_request) got = to_request;

    const size_t total_samples = static_cast<size_t>(got) * stream->params.channels;
    const float  gain = stream->muted ? 0.0f : stream->volume;

    if (stream->params.format == DF_CUBEB_SAMPLE_FLOAT32) {
        auto* samples = reinterpret_cast<float*>(stream->scratch.data());
        for (size_t i = 0; i < total_samples; ++i) {
            float v = samples[i] * gain;
            if (v > 1.0f) v = 1.0f;
            if (v < -1.0f) v = -1.0f;
            samples[i] = v;
        }
    } else {
        auto* samples = reinterpret_cast<int16_t*>(stream->scratch.data());
        for (size_t i = 0; i < total_samples; ++i) {
            float scaled = static_cast<float>(samples[i]) * gain;
            if (scaled > 32767.0f) scaled = 32767.0f;
            if (scaled < -32768.0f) scaled = -32768.0f;
            samples[i] = static_cast<int16_t>(std::lrintf(scaled));
        }
    }

    const size_t nbytes = static_cast<size_t>(got) * frame_bytes;
    const size_t cap    = stream->ring.size();
    const size_t first  = std::min(nbytes, cap - stream->ring_tail);
    std::memcpy(stream->ring.data() + stream->ring_tail, stream->scratch.data(), first);
    if (nbytes > first) {
        std::memcpy(stream->ring.data(), stream->scratch.data() + first, nbytes - first);
    }
    stream->ring_tail = (stream->ring_tail + nbytes) % cap;
    stream->ring_used += nbytes;
    stream->frames_written += static_cast<uint64_t>(got);

    if (got < to_request) {
        stream->state = DF_CUBEB_STATE_DRAINED;
        if (stream->state_cb) {
            stream->state_cb(stream, stream->user_ptr, DF_CUBEB_STATE_DRAINED);
        }
    }
    return got;
}

size_t df_cubeb_stream_drain_ring(df_cubeb_stream_t* stream, void* dst_bytes, size_t max_bytes) {
    if (!stream || !dst_bytes || max_bytes == 0u || stream->ring_used == 0u) return 0u;
    const size_t nbytes = std::min(max_bytes, stream->ring_used);
    const size_t cap    = stream->ring.size();
    const size_t first  = std::min(nbytes, cap - stream->ring_head);
    auto* out = static_cast<uint8_t*>(dst_bytes);
    std::memcpy(out, stream->ring.data() + stream->ring_head, first);
    if (nbytes > first) {
        std::memcpy(out + first, stream->ring.data(), nbytes - first);
    }
    stream->ring_head = (stream->ring_head + nbytes) % cap;
    stream->ring_used -= nbytes;
    return nbytes;
}

size_t df_cubeb_stream_ring_available_bytes(const df_cubeb_stream_t* stream) {
    return stream ? stream->ring_used : 0u;
}

} // extern "C"
