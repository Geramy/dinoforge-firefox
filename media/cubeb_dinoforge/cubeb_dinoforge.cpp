/*
 * ports/firefox/media/cubeb_dinoforge/cubeb_dinoforge.cpp
 *
 * Implements Mozilla Firefox's cubeb PCM audio backend over DinoForgeOS `audio-universal`
 * ring buffers (`f32` and `s16le`, mono/stereo, callback pump, volume/mute, latency query,
 * and pthread condvar-driven worker wakeup with zero busy-spin).
 */
#include "cubeb_dinoforge.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

#ifdef CUBEB_GECKO_BUILD
#  include "cubeb-internal.h"
#  include "cubeb/cubeb.h"
#endif

#if (defined(__dinoforge__) || defined(XP_DINOFORGE)) && !defined(DF_HOST_TEST) && !defined(DF_STANDALONE_SHIM)
#  if defined(__has_include) && __has_include(<dinoforge/abi.h>)
#    include <dinoforge/abi.h>
#    define DF_CUBEB_HAS_KERNEL_ABI 1
#  endif
#endif

namespace {

constexpr uint32_t kDefaultSampleRate = 48000u;
constexpr uint32_t kMinLatencyFrames  = 256u;
constexpr uint32_t kMaxRingFrames     = 8192u;
constexpr uint32_t kMaxPumpChunk      = 1024u;
constexpr uint32_t kMaxChannels       = 2u;

size_t bytes_per_sample(df_cubeb_sample_format_t fmt) noexcept {
    return (fmt == DF_CUBEB_SAMPLE_FLOAT32) ? sizeof(float) : sizeof(int16_t);
}

bool valid_params(const df_cubeb_stream_params_t* p) noexcept {
    if (!p) return false;
    if (p->format != DF_CUBEB_SAMPLE_S16LE && p->format != DF_CUBEB_SAMPLE_FLOAT32) return false;
    if (p->channels < 1u || p->channels > kMaxChannels) return false;
    if (p->rate < 8000u || p->rate > 192000u) return false;
    return true;
}

uint32_t encode_audio_universal_pb_cfg(const df_cubeb_stream_params_t& p) noexcept {
    const uint32_t fmt_bits = (p.format == DF_CUBEB_SAMPLE_FLOAT32) ? 3u : 0u;
    const uint32_t rate_khz = (p.rate / 1000u) & 0xFFFFu;
    return ((p.channels & 0xFu) << 24u) | (fmt_bits << 20u) | rate_khz;
}

uint32_t encode_audio_universal_volume(float volume, bool muted) noexcept {
    float clamped = volume;
    if (clamped < 0.0f) clamped = 0.0f;
    if (clamped > 1.0f) clamped = 1.0f;
    const uint32_t pct = static_cast<uint32_t>(std::lrintf(clamped * 100.0f));
    const uint32_t mute_bit = muted ? (1u << 31u) : 0u;
    const uint32_t gain_q15 = (pct * 0x7FFFu) / 100u;
    return mute_bit | (pct << 16u) | gain_q15;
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

    pthread_mutex_t           mtx;
    pthread_cond_t            cv;
    pthread_t                 worker_thread;
    bool                      worker_enabled;
    bool                      worker_started;
    bool                      worker_shutdown;
    uint64_t                  worker_wake_seq;
    uint64_t                  worker_wakeups;

    df_cubeb_state_t          state;
    float                     volume;
    bool                      muted;
    uint64_t                  frames_written;

    /* Ring buffer mirroring `audio-universal` DMA ring semantics */
    std::vector<uint8_t>      ring;
    size_t                    ring_head;
    size_t                    ring_tail;
    size_t                    ring_used;
    std::vector<uint8_t>      scratch;
    std::vector<uint8_t>      sink_scratch;

    /* Real audio-universal device/IPC sink state (used when auto_drain_enabled = true) */
    bool                      auto_drain_enabled;
    bool                      sink_probed;
    df_cubeb_sink_mode_t      sink_mode;
    uint32_t                  has_hw_audio;
    int                       sink_fd;
    int32_t                   sink_last_errno;
    uint64_t                  frames_submitted_to_sink;
    uint64_t                  bytes_submitted_to_sink;
    uint64_t                  period_ticks;
};

namespace {

constexpr uint32_t kAudioUniversalWireMagic = 0x44464155u; /* "DFAU" */

struct AudioUniversalWireHeader {
    uint32_t                    magic;
    df_audio_universal_config_t config;
};

void fill_audio_config_locked(const df_cubeb_stream_t* st, df_audio_universal_config_t* out_cfg) noexcept {
    out_cfg->sample_rate_hz = st->params.rate;
    out_cfg->channels = st->params.channels;
    out_cfg->pcm_format_tag = (st->params.format == DF_CUBEB_SAMPLE_FLOAT32) ? 3u : 0u;
    out_cfg->encoded_pb_cfg = encode_audio_universal_pb_cfg(st->params);
    out_cfg->encoded_volume = encode_audio_universal_volume(st->volume, st->muted);
    out_cfg->latency_frames = st->latency_frames;
}

void write_sink_config_header(int fd, const df_cubeb_stream_t* st) noexcept {
    if (fd < 0 || !st) return;
    AudioUniversalWireHeader hdr{};
    hdr.magic = kAudioUniversalWireMagic;
    fill_audio_config_locked(st, &hdr.config);
    (void)write(fd, &hdr, sizeof(hdr));
}

bool probe_kernel_audio_device(int32_t* out_errno) noexcept {
#ifdef DF_CUBEB_HAS_KERNEL_ABI
    df_device_record_t recs[32]{};
    const df_ssize_t count = df_syscall6(
        DF_SYS_DEV_LIST,
        reinterpret_cast<uint64_t>(recs),
        32ull,
        0, 0, 0, 0
    );
    if (count > 0) {
        const df_ssize_t n = (count > 32) ? 32 : count;
        for (df_ssize_t i = 0; i < n; ++i) {
            if (recs[i].dev_class == 9u /* DeviceClass::Audio */) {
                if (out_errno) *out_errno = 0;
                return true;
            }
        }
    }
    if (out_errno) *out_errno = (count < 0) ? static_cast<int32_t>(-count) : ENODEV;
    return false;
#else
    if (out_errno) *out_errno = ENOENT;
    return false;
#endif
}

void open_audio_sink_locked(df_cubeb_stream_t* st) noexcept {
    if (!st || st->sink_probed) return;
    st->sink_probed = true;
    st->sink_fd = -1;
    st->has_hw_audio = 0u;
    st->sink_mode = DF_AUDIO_SINK_RING_ONLY;
    st->sink_last_errno = 0;

    int fd = open("/dev/audio0", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd >= 0) {
        st->sink_fd = fd;
        st->has_hw_audio = 1u;
        st->sink_mode = DF_AUDIO_SINK_DEV_AUDIO0;
        write_sink_config_header(fd, st);
        return;
    }
    const int dev_err = errno;

    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock >= 0) {
        (void)fcntl(sock, F_SETFL, O_NONBLOCK);
        (void)fcntl(sock, F_SETFD, FD_CLOEXEC);
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        const char* sock_path = std::getenv("DINOFORGE_AUDIO_SOCK");
        if (!sock_path || !sock_path[0]) {
            sock_path = "/run/audio-universal.sock";
        }
        std::strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1u);
        if (connect(sock, reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr)) == 0) {
            st->sink_fd = sock;
            st->has_hw_audio = 1u;
            st->sink_mode = DF_AUDIO_SINK_IPC_SERVICE;
            write_sink_config_header(sock, st);
            return;
        }
        close(sock);
    }

    int32_t dev_list_err = 0;
    if (probe_kernel_audio_device(&dev_list_err)) {
        st->has_hw_audio = 1u;
        st->sink_mode = DF_AUDIO_SINK_HW_PACED;
        st->sink_last_errno = 0;
    } else {
        st->has_hw_audio = 0u;
        st->sink_mode = DF_AUDIO_SINK_RING_ONLY;
        st->sink_last_errno = (dev_err != 0) ? dev_err : dev_list_err;
    }
}

void drain_ring_to_sink_locked(df_cubeb_stream_t* st) noexcept {
    if (!st || st->ring_used == 0u) return;
    const size_t frame_bytes = bytes_per_sample(st->params.format) * st->params.channels;
    const size_t max_chunk = st->sink_scratch.size();
    const size_t nbytes = std::min(st->ring_used, max_chunk);
    if (nbytes == 0u || frame_bytes == 0u) return;

    const size_t cap = st->ring.size();
    const size_t first = std::min(nbytes, cap - st->ring_head);
    std::memcpy(st->sink_scratch.data(), st->ring.data() + st->ring_head, first);
    if (nbytes > first) {
        std::memcpy(st->sink_scratch.data() + first, st->ring.data(), nbytes - first);
    }
    st->ring_head = (st->ring_head + nbytes) % cap;
    st->ring_used -= nbytes;

    if (st->sink_fd >= 0) {
        const ssize_t wr = write(st->sink_fd, st->sink_scratch.data(), nbytes);
        if (wr < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            st->sink_last_errno = errno;
            close(st->sink_fd);
            st->sink_fd = -1;
            st->sink_mode = st->has_hw_audio ? DF_AUDIO_SINK_HW_PACED : DF_AUDIO_SINK_RING_ONLY;
        }
    }

    st->bytes_submitted_to_sink += static_cast<uint64_t>(nbytes);
    st->frames_submitted_to_sink += static_cast<uint64_t>(nbytes / frame_bytes);
}

long pump_locked(df_cubeb_stream_t* stream, long max_frames) {
    if (!stream || max_frames <= 0) return -1;
    if (stream->state != DF_CUBEB_STATE_STARTED) return 0;

    const size_t frame_bytes = bytes_per_sample(stream->params.format) * stream->params.channels;
    const size_t free_bytes  = stream->ring.size() - stream->ring_used;
    const long   free_frames = static_cast<long>(free_bytes / frame_bytes);
    if (free_frames <= 0) return 0;

    long to_request = std::min<long>(max_frames, std::min<long>(free_frames, kMaxPumpChunk));
    std::memset(stream->scratch.data(), 0, static_cast<size_t>(to_request) * frame_bytes);

    auto data_cb  = stream->data_cb;
    auto state_cb = stream->state_cb;
    void* user_ptr = stream->user_ptr;
    void* scratch_ptr = stream->scratch.data();

    pthread_mutex_unlock(&stream->mtx);
    long got = data_cb(stream, user_ptr, nullptr, scratch_ptr, to_request);
    pthread_mutex_lock(&stream->mtx);

    if (got < 0) {
        stream->state = DF_CUBEB_STATE_ERROR;
        if (state_cb) {
            pthread_mutex_unlock(&stream->mtx);
            state_cb(stream, user_ptr, DF_CUBEB_STATE_ERROR);
            pthread_mutex_lock(&stream->mtx);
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
        if (state_cb) {
            pthread_mutex_unlock(&stream->mtx);
            state_cb(stream, user_ptr, DF_CUBEB_STATE_DRAINED);
            pthread_mutex_lock(&stream->mtx);
        }
    }
    return got;
}

void* audio_worker_entry(void* arg) {
    auto* st = static_cast<df_cubeb_stream_t*>(arg);
    pthread_mutex_lock(&st->mtx);
    uint64_t seen_seq = 0u;
    for (;;) {
        if (st->auto_drain_enabled && st->state == DF_CUBEB_STATE_STARTED) {
            st->worker_wakeups++;
            st->period_ticks++;
            seen_seq = st->worker_wake_seq;
            const long chunk = static_cast<long>(st->latency_frames);
            (void)pump_locked(st, chunk);
            drain_ring_to_sink_locked(st);

            if (st->worker_shutdown) {
                break;
            }
            if (st->state == DF_CUBEB_STATE_STARTED) {
                const uint64_t rate = (st->params.rate > 0u) ? st->params.rate : kDefaultSampleRate;
                uint64_t period_ns =
                    (static_cast<uint64_t>(st->latency_frames) * 1000000000ull) / rate;
                if (period_ns < 2000000ull) period_ns = 2000000ull;
                if (period_ns > 40000000ull) period_ns = 40000000ull;

                struct timespec ts{};
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += static_cast<long>(period_ns);
                while (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec += 1;
                    ts.tv_nsec -= 1000000000L;
                }
                (void)pthread_cond_timedwait(&st->cv, &st->mtx, &ts);
                continue;
            }
        }

        while (!st->worker_shutdown &&
               (st->state != DF_CUBEB_STATE_STARTED ||
                (!st->auto_drain_enabled && st->worker_wake_seq == seen_seq))) {
            pthread_cond_wait(&st->cv, &st->mtx);
        }
        if (st->worker_shutdown) {
            break;
        }
        if (!st->auto_drain_enabled) {
            seen_seq = st->worker_wake_seq;
            st->worker_wakeups++;
            const long chunk = static_cast<long>(st->latency_frames);
            (void)pump_locked(st, chunk);
        }
    }
    pthread_mutex_unlock(&st->mtx);
    return nullptr;
}

} // namespace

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
    st->worker_enabled = false;
    st->worker_started = false;
    st->worker_shutdown = false;
    st->worker_wake_seq = 0u;
    st->worker_wakeups = 0u;

    pthread_mutex_init(&st->mtx, nullptr);
    pthread_cond_init(&st->cv, nullptr);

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
    st->sink_scratch.assign(static_cast<size_t>(kMaxPumpChunk) * frame_bytes, 0u);
    st->ring_head = 0u;
    st->ring_tail = 0u;
    st->ring_used = 0u;
    st->auto_drain_enabled = false;
    st->sink_probed = false;
    st->sink_mode = DF_AUDIO_SINK_RING_ONLY;
    st->has_hw_audio = 0u;
    st->sink_fd = -1;
    st->sink_last_errno = 0;
    st->frames_submitted_to_sink = 0u;
    st->bytes_submitted_to_sink = 0u;
    st->period_ticks = 0u;

    *out_stream = st;
    return 0;
}

void df_cubeb_stream_destroy(df_cubeb_stream_t* stream) {
    if (!stream) return;
    pthread_mutex_lock(&stream->mtx);
    bool need_join = stream->worker_started;
    stream->worker_shutdown = true;
    pthread_cond_broadcast(&stream->cv);
    pthread_mutex_unlock(&stream->mtx);

    if (need_join) {
        pthread_join(stream->worker_thread, nullptr);
    }

    if (stream->state == DF_CUBEB_STATE_STARTED) {
        df_cubeb_stream_stop(stream);
    }
    if (stream->sink_fd >= 0) {
        close(stream->sink_fd);
        stream->sink_fd = -1;
    }
    pthread_cond_destroy(&stream->cv);
    pthread_mutex_destroy(&stream->mtx);
    delete stream;
}

int df_cubeb_stream_enable_auto_drain(df_cubeb_stream_t* stream, int enable) {
    if (!stream) return -1;
    pthread_mutex_lock(&stream->mtx);
    stream->auto_drain_enabled = (enable != 0);
    if (stream->auto_drain_enabled) {
        open_audio_sink_locked(stream);
        pthread_cond_signal(&stream->cv);
    }
    pthread_mutex_unlock(&stream->mtx);
    return 0;
}

int df_cubeb_stream_get_sink_status(
    const df_cubeb_stream_t* stream,
    df_cubeb_sink_status_t*  out_status
) {
    if (!stream || !out_status) return -1;
    auto* mut = const_cast<df_cubeb_stream_t*>(stream);
    pthread_mutex_lock(&mut->mtx);
    out_status->mode = mut->sink_mode;
    out_status->has_hw_audio = mut->has_hw_audio;
    out_status->sink_fd = static_cast<int32_t>(mut->sink_fd);
    out_status->last_errno = mut->sink_last_errno;
    out_status->frames_submitted_to_sink = mut->frames_submitted_to_sink;
    out_status->bytes_submitted_to_sink = mut->bytes_submitted_to_sink;
    out_status->period_ticks = mut->period_ticks;
    pthread_mutex_unlock(&mut->mtx);
    return 0;
}

int df_cubeb_stream_enable_worker(df_cubeb_stream_t* stream, int enable) {
    if (!stream) return -1;
    pthread_mutex_lock(&stream->mtx);
    stream->worker_enabled = (enable != 0);
    if (stream->worker_enabled && !stream->worker_started && !stream->worker_shutdown) {
        if (pthread_create(&stream->worker_thread, nullptr, audio_worker_entry, stream) == 0) {
            stream->worker_started = true;
        } else {
            pthread_mutex_unlock(&stream->mtx);
            return -2;
        }
    }
    if (stream->worker_enabled && stream->state == DF_CUBEB_STATE_STARTED) {
        stream->worker_wake_seq++;
        pthread_cond_signal(&stream->cv);
    }
    pthread_mutex_unlock(&stream->mtx);
    return 0;
}

int df_cubeb_stream_notify_drain(df_cubeb_stream_t* stream) {
    if (!stream) return -1;
    pthread_mutex_lock(&stream->mtx);
    if (stream->worker_started && stream->state == DF_CUBEB_STATE_STARTED) {
        stream->worker_wake_seq++;
        pthread_cond_signal(&stream->cv);
    }
    pthread_mutex_unlock(&stream->mtx);
    return 0;
}

uint64_t df_cubeb_stream_worker_wakeups(const df_cubeb_stream_t* stream) {
    if (!stream) return 0u;
    auto* mut = const_cast<df_cubeb_stream_t*>(stream);
    pthread_mutex_lock(&mut->mtx);
    const uint64_t w = mut->worker_wakeups;
    pthread_mutex_unlock(&mut->mtx);
    return w;
}

int df_cubeb_stream_get_audio_universal_config(
    const df_cubeb_stream_t*     stream,
    df_audio_universal_config_t* out_cfg
) {
    if (!stream || !out_cfg) return -1;
    auto* mut = const_cast<df_cubeb_stream_t*>(stream);
    pthread_mutex_lock(&mut->mtx);
    fill_audio_config_locked(mut, out_cfg);
    pthread_mutex_unlock(&mut->mtx);
    return 0;
}

int df_cubeb_stream_start(df_cubeb_stream_t* stream) {
    if (!stream) return -1;
    pthread_mutex_lock(&stream->mtx);
    if (stream->auto_drain_enabled) {
        open_audio_sink_locked(stream);
    }
    if (stream->worker_enabled && !stream->worker_started && !stream->worker_shutdown) {
        if (pthread_create(&stream->worker_thread, nullptr, audio_worker_entry, stream) == 0) {
            stream->worker_started = true;
        }
    }
    stream->state = DF_CUBEB_STATE_STARTED;
    if (stream->worker_started) {
        stream->worker_wake_seq++;
        pthread_cond_signal(&stream->cv);
    }
    auto cb = stream->state_cb;
    void* up = stream->user_ptr;
    pthread_mutex_unlock(&stream->mtx);

    if (cb) {
        cb(stream, up, DF_CUBEB_STATE_STARTED);
    }
    return 0;
}

int df_cubeb_stream_stop(df_cubeb_stream_t* stream) {
    if (!stream) return -1;
    pthread_mutex_lock(&stream->mtx);
    stream->state = DF_CUBEB_STATE_STOPPED;
    pthread_cond_broadcast(&stream->cv);
    auto cb = stream->state_cb;
    void* up = stream->user_ptr;
    pthread_mutex_unlock(&stream->mtx);

    if (cb) {
        cb(stream, up, DF_CUBEB_STATE_STOPPED);
    }
    return 0;
}

int df_cubeb_stream_set_volume(df_cubeb_stream_t* stream, float volume) {
    if (!stream) return -1;
    if (volume < 0.0f) volume = 0.0f;
    if (volume > 1.0f) volume = 1.0f;
    pthread_mutex_lock(&stream->mtx);
    stream->volume = volume;
    if (stream->sink_fd >= 0) {
        write_sink_config_header(stream->sink_fd, stream);
    }
    pthread_mutex_unlock(&stream->mtx);
    return 0;
}

int df_cubeb_stream_set_muted(df_cubeb_stream_t* stream, int muted) {
    if (!stream) return -1;
    pthread_mutex_lock(&stream->mtx);
    stream->muted = (muted != 0);
    if (stream->sink_fd >= 0) {
        write_sink_config_header(stream->sink_fd, stream);
    }
    pthread_mutex_unlock(&stream->mtx);
    return 0;
}

int df_cubeb_stream_get_position(const df_cubeb_stream_t* stream, uint64_t* out_frames) {
    if (!stream || !out_frames) return -1;
    auto* mut = const_cast<df_cubeb_stream_t*>(stream);
    pthread_mutex_lock(&mut->mtx);
    *out_frames = mut->frames_written;
    pthread_mutex_unlock(&mut->mtx);
    return 0;
}

int df_cubeb_stream_get_latency(const df_cubeb_stream_t* stream, uint32_t* out_latency_frames) {
    if (!stream || !out_latency_frames) return -1;
    auto* mut = const_cast<df_cubeb_stream_t*>(stream);
    pthread_mutex_lock(&mut->mtx);
    const size_t frame_bytes = bytes_per_sample(mut->params.format) * mut->params.channels;
    const uint32_t queued_frames = static_cast<uint32_t>(mut->ring_used / frame_bytes);
    *out_latency_frames = mut->latency_frames + queued_frames;
    pthread_mutex_unlock(&mut->mtx);
    return 0;
}

df_cubeb_state_t df_cubeb_stream_get_state(const df_cubeb_stream_t* stream) {
    if (!stream) return DF_CUBEB_STATE_ERROR;
    auto* mut = const_cast<df_cubeb_stream_t*>(stream);
    pthread_mutex_lock(&mut->mtx);
    const auto st = mut->state;
    pthread_mutex_unlock(&mut->mtx);
    return st;
}

long df_cubeb_stream_pump(df_cubeb_stream_t* stream, long max_frames) {
    if (!stream || max_frames <= 0) return -1;
    pthread_mutex_lock(&stream->mtx);
    long r = pump_locked(stream, max_frames);
    pthread_mutex_unlock(&stream->mtx);
    return r;
}

size_t df_cubeb_stream_drain_ring(df_cubeb_stream_t* stream, void* dst_bytes, size_t max_bytes) {
    if (!stream || !dst_bytes || max_bytes == 0u) return 0u;
    pthread_mutex_lock(&stream->mtx);
    if (stream->ring_used == 0u) {
        pthread_mutex_unlock(&stream->mtx);
        return 0u;
    }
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
    if (stream->worker_started && stream->state == DF_CUBEB_STATE_STARTED) {
        stream->worker_wake_seq++;
        pthread_cond_signal(&stream->cv);
    }
    pthread_mutex_unlock(&stream->mtx);
    return nbytes;
}

size_t df_cubeb_stream_ring_available_bytes(const df_cubeb_stream_t* stream) {
    if (!stream) return 0u;
    auto* mut = const_cast<df_cubeb_stream_t*>(stream);
    pthread_mutex_lock(&mut->mtx);
    const size_t used = mut->ring_used;
    pthread_mutex_unlock(&mut->mtx);
    return used;
}

} // extern "C"

#ifdef CUBEB_GECKO_BUILD

struct cubeb {
    struct cubeb_ops const* ops;
    df_cubeb_context_t*     df_ctx;
};

struct cubeb_stream {
    struct cubeb*           context;
    void*                   user_ptr;
    df_cubeb_stream_t*      df_stream;
    cubeb_data_callback     gecko_data_cb;
    cubeb_state_callback    gecko_state_cb;
};

namespace {

long gecko_data_trampoline(
    df_cubeb_stream_t* /*df_st*/,
    void* user_ptr,
    const void* input_buffer,
    void* output_buffer,
    long nframes
) {
    auto* stm = static_cast<cubeb_stream*>(user_ptr);
    if (!stm || !stm->gecko_data_cb) return -1;
    return stm->gecko_data_cb(stm, stm->user_ptr, input_buffer, output_buffer, nframes);
}

void gecko_state_trampoline(
    df_cubeb_stream_t* /*df_st*/,
    void* user_ptr,
    df_cubeb_state_t st
) {
    auto* stm = static_cast<cubeb_stream*>(user_ptr);
    if (!stm || !stm->gecko_state_cb) return;
    cubeb_state mapped = CUBEB_STATE_ERROR;
    switch (st) {
    case DF_CUBEB_STATE_STARTED: mapped = CUBEB_STATE_STARTED; break;
    case DF_CUBEB_STATE_STOPPED: mapped = CUBEB_STATE_STOPPED; break;
    case DF_CUBEB_STATE_DRAINED: mapped = CUBEB_STATE_DRAINED; break;
    case DF_CUBEB_STATE_ERROR:   mapped = CUBEB_STATE_ERROR; break;
    }
    stm->gecko_state_cb(stm, stm->user_ptr, mapped);
}

char const* gecko_get_backend_id(cubeb* context) {
    return context ? df_cubeb_get_backend_id(context->df_ctx) : nullptr;
}

int gecko_get_max_channel_count(cubeb* context, uint32_t* max_channels) {
    if (!context || !max_channels) return CUBEB_ERROR_INVALID_PARAMETER;
    *max_channels = kMaxChannels;
    return CUBEB_OK;
}

int gecko_get_min_latency(
    cubeb* context,
    cubeb_stream_params params,
    uint32_t* latency_frames
) {
    if (!context || !latency_frames) return CUBEB_ERROR_INVALID_PARAMETER;
    df_cubeb_stream_params_t p{};
    p.format = (params.format == CUBEB_SAMPLE_FLOAT32LE || params.format == CUBEB_SAMPLE_FLOAT32BE)
                   ? DF_CUBEB_SAMPLE_FLOAT32
                   : DF_CUBEB_SAMPLE_S16LE;
    p.rate = params.rate;
    p.channels = params.channels;
    return df_cubeb_get_min_latency(context->df_ctx, &p, latency_frames) == 0
               ? CUBEB_OK
               : CUBEB_ERROR_INVALID_FORMAT;
}

int gecko_get_preferred_sample_rate(cubeb* context, uint32_t* rate) {
    if (!context || !rate) return CUBEB_ERROR_INVALID_PARAMETER;
    return df_cubeb_get_preferred_sample_rate(context->df_ctx, rate) == 0
               ? CUBEB_OK
               : CUBEB_ERROR;
}

int gecko_enumerate_devices(
    cubeb* context,
    cubeb_device_type type,
    cubeb_device_collection* collection
) {
    if (!context || !collection) return CUBEB_ERROR_INVALID_PARAMETER;
    if ((type & CUBEB_DEVICE_TYPE_OUTPUT) == 0) {
        collection->device = nullptr;
        collection->count = 0;
        return CUBEB_OK;
    }
    auto* info = static_cast<cubeb_device_info*>(std::calloc(1, sizeof(cubeb_device_info)));
    if (!info) return CUBEB_ERROR;
    info->devid = reinterpret_cast<cubeb_devid>(1);
    info->device_id = "dinoforge-audio-universal-0";
    info->friendly_name = "DinoForge Audio-Universal PCM";
    info->group_id = "dinoforge-audio";
    info->vendor_name = "DinoForgeOS";
    info->type = CUBEB_DEVICE_TYPE_OUTPUT;
    info->state = CUBEB_DEVICE_STATE_ENABLED;
    info->preferred = CUBEB_DEVICE_PREF_ALL;
    info->format = static_cast<cubeb_device_fmt>(CUBEB_DEVICE_FMT_F32LE | CUBEB_DEVICE_FMT_S16LE);
    info->default_format = CUBEB_DEVICE_FMT_F32NE;
    info->max_channels = kMaxChannels;
    info->default_rate = kDefaultSampleRate;
    info->max_rate = 192000u;
    info->min_rate = 8000u;
    info->latency_lo = kMinLatencyFrames;
    info->latency_hi = 4096u;
    collection->device = info;
    collection->count = 1;
    return CUBEB_OK;
}

int gecko_device_collection_destroy(cubeb* /*context*/, cubeb_device_collection* collection) {
    if (collection && collection->device) {
        std::free(collection->device);
        collection->device = nullptr;
        collection->count = 0;
    }
    return CUBEB_OK;
}

void gecko_destroy(cubeb* context) {
    if (!context) return;
    df_cubeb_destroy(context->df_ctx);
    delete context;
}

int gecko_stream_init(
    cubeb* context,
    cubeb_stream** stream,
    char const* stream_name,
    cubeb_devid /*input_device*/,
    cubeb_stream_params* input_stream_params,
    cubeb_devid /*output_device*/,
    cubeb_stream_params* output_stream_params,
    unsigned int latency_frames,
    cubeb_data_callback data_callback,
    cubeb_state_callback state_callback,
    void* user_ptr
) {
    if (!context || !stream || !output_stream_params || input_stream_params) {
        return CUBEB_ERROR_NOT_SUPPORTED;
    }
    auto* stm = new (std::nothrow) cubeb_stream{};
    if (!stm) return CUBEB_ERROR;
    stm->context = context;
    stm->user_ptr = user_ptr;
    stm->gecko_data_cb = data_callback;
    stm->gecko_state_cb = state_callback;

    df_cubeb_stream_params_t p{};
    p.format = (output_stream_params->format == CUBEB_SAMPLE_FLOAT32LE ||
                output_stream_params->format == CUBEB_SAMPLE_FLOAT32BE)
                   ? DF_CUBEB_SAMPLE_FLOAT32
                   : DF_CUBEB_SAMPLE_S16LE;
    p.rate = output_stream_params->rate;
    p.channels = output_stream_params->channels;

    if (df_cubeb_stream_init(
            context->df_ctx,
            &stm->df_stream,
            stream_name,
            &p,
            latency_frames,
            gecko_data_trampoline,
            gecko_state_trampoline,
            stm
        ) != 0) {
        delete stm;
        return CUBEB_ERROR_INVALID_FORMAT;
    }
    (void)df_cubeb_stream_enable_auto_drain(stm->df_stream, 1);
    (void)df_cubeb_stream_enable_worker(stm->df_stream, 1);
    *stream = stm;
    return CUBEB_OK;
}

void gecko_stream_destroy(cubeb_stream* stream) {
    if (!stream) return;
    df_cubeb_stream_destroy(stream->df_stream);
    delete stream;
}

int gecko_stream_start(cubeb_stream* stream) {
    return (stream && df_cubeb_stream_start(stream->df_stream) == 0) ? CUBEB_OK : CUBEB_ERROR;
}

int gecko_stream_stop(cubeb_stream* stream) {
    return (stream && df_cubeb_stream_stop(stream->df_stream) == 0) ? CUBEB_OK : CUBEB_ERROR;
}

int gecko_stream_get_position(cubeb_stream* stream, uint64_t* position) {
    return (stream && df_cubeb_stream_get_position(stream->df_stream, position) == 0)
               ? CUBEB_OK
               : CUBEB_ERROR;
}

int gecko_stream_get_latency(cubeb_stream* stream, uint32_t* latency) {
    return (stream && df_cubeb_stream_get_latency(stream->df_stream, latency) == 0)
               ? CUBEB_OK
               : CUBEB_ERROR;
}

int gecko_stream_set_volume(cubeb_stream* stream, float volume) {
    return (stream && df_cubeb_stream_set_volume(stream->df_stream, volume) == 0)
               ? CUBEB_OK
               : CUBEB_ERROR;
}

int gecko_stream_set_name(cubeb_stream* stream, char const* /*stream_name*/) {
    return stream ? CUBEB_OK : CUBEB_ERROR_INVALID_PARAMETER;
}

struct cubeb_ops const dinoforge_ops = {
    /*.init =*/ nullptr,
    /*.get_backend_id =*/ gecko_get_backend_id,
    /*.get_max_channel_count =*/ gecko_get_max_channel_count,
    /*.get_min_latency =*/ gecko_get_min_latency,
    /*.get_preferred_sample_rate =*/ gecko_get_preferred_sample_rate,
    /*.get_supported_input_processing_params =*/ nullptr,
    /*.enumerate_devices =*/ gecko_enumerate_devices,
    /*.device_collection_destroy =*/ gecko_device_collection_destroy,
    /*.destroy =*/ gecko_destroy,
    /*.stream_init =*/ gecko_stream_init,
    /*.stream_destroy =*/ gecko_stream_destroy,
    /*.stream_start =*/ gecko_stream_start,
    /*.stream_stop =*/ gecko_stream_stop,
    /*.stream_get_position =*/ gecko_stream_get_position,
    /*.stream_get_latency =*/ gecko_stream_get_latency,
    /*.stream_get_input_latency =*/ nullptr,
    /*.stream_set_volume =*/ gecko_stream_set_volume,
    /*.stream_set_name =*/ gecko_stream_set_name,
    /*.stream_get_current_device =*/ nullptr,
    /*.stream_set_input_mute =*/ nullptr,
    /*.stream_set_input_processing_params =*/ nullptr,
    /*.stream_device_destroy =*/ nullptr,
    /*.stream_register_device_changed_callback =*/ nullptr,
    /*.register_device_collection_changed =*/ nullptr,
};

} // namespace

extern "C" int dinoforge_init(cubeb** context, char const* context_name) {
    if (!context) return CUBEB_ERROR_INVALID_PARAMETER;
    auto* ctx = new (std::nothrow) cubeb{};
    if (!ctx) return CUBEB_ERROR;
    ctx->ops = &dinoforge_ops;
    if (df_cubeb_init(&ctx->df_ctx, context_name) != 0) {
        delete ctx;
        return CUBEB_ERROR;
    }
    *context = ctx;
    return CUBEB_OK;
}

#endif // CUBEB_GECKO_BUILD
