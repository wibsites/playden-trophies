#include "capture_avcap.h"
#include "config.h"
#include "logger.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if PLAYDEN_PLATFORM_PS5
#include <dlfcn.h>
#include <ps5/kernel.h>
#endif

/* Isolate third-party minimp4.h from strict project -Werror flags */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-function"
#endif

#define MINIMP4_IMPLEMENTATION
#include "minimp4.h"

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

/* =========================================================================
 * Monotonic Time Helper (microseconds)
 * ========================================================================= */
static uint64_t monotonic_now_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static void write_u32_le(uint8_t *p, size_t off, uint32_t v) {
    memcpy(p + off, &v, sizeof(v));
}

static void write_u64_le(uint8_t *p, size_t off, uint64_t v) {
    memcpy(p + off, &v, sizeof(v));
}

/* =========================================================================
 * FW 14.23 Multi-Version sceAvcap2OpenVideo Configuration Builder
 * ========================================================================= */
size_t capture_build_avcap2_config(uint8_t *buf,
                                   size_t buf_cap,
                                   uint32_t fw_version,
                                   int shift_override,
                                   uint32_t video_out_mode,
                                   uint32_t resource_id,
                                   uint64_t avg_bps,
                                   uint64_t peak_bps,
                                   uint32_t fps) {
    if (!buf || buf_cap < AVCAP2_RECORD_MAX_CAPACITY) return 0;

    ptrdiff_t shift = 0;
    if (shift_override >= 0) {
        shift = (ptrdiff_t)shift_override;
    } else if (fw_version >= 0x13400000u) {
        /* FW >= 13.40 (including FW 14.23 = 0x14230000): +8 shift, 0x2e8 bytes */
        shift = 8;
    } else if (fw_version < 0x10000000u) {
        shift = -0x20;
    } else {
        shift = 0;
    }

    size_t total_size = (size_t)((ptrdiff_t)AVCAP2_RECORD_BASE_SIZE + shift);
    if (total_size > buf_cap) return 0;

    memset(buf, 0, total_size);

    /* Exact sub-block header table verified on PS5 Avcap2 (FW 13.00 -> 14.23) */
    static const struct {
        size_t at;
        uint64_t size;
    } k_headers[] = {
        { 0x000, 0x2e0 }, { 0x008, 0x028 }, { 0x030, 0x058 }, { 0x038, 0x018 },
        { 0x050, 0x010 }, { 0x088, 0x030 }, { 0x0b8, 0x0e0 }, { 0x0c0, 0x020 },
        { 0x0e0, 0x020 }, { 0x100, 0x020 }, { 0x120, 0x018 }, { 0x1e8, 0x0f8 },
        { 0x1f0, 0x028 }, { 0x218, 0x088 }, { 0x2a8, 0x010 }
    };

    for (size_t i = 0; i < sizeof(k_headers) / sizeof(k_headers[0]); i++) {
        size_t at = k_headers[i].at;
        if (shift < 0 && at > 0x0b8 && at < 0x198) continue;
        size_t dst_off = (at >= 0x198) ? (size_t)((ptrdiff_t)at + shift) : at;
        uint64_t sz = (at == 0x000 || at == 0x0b8)
                          ? (uint64_t)((ptrdiff_t)k_headers[i].size + shift)
                          : k_headers[i].size;
        write_u64_le(buf, dst_off, sz);
    }

    uint64_t safe_fps = (fps >= 60u) ? 60ULL : 30ULL;
    uint64_t safe_avg = (avg_bps > 0ULL) ? avg_bps : CAPTURE_DEFAULT_BITRATE;
    uint64_t safe_peak = (peak_bps >= safe_avg) ? peak_bps : safe_avg;

    /* 1080p SDR H.264 RemotePlay capture preset */
    write_u32_le(buf, 0x10, 0u);                             /* channel 0 */
    write_u32_le(buf, 0x14, 2u);                             /* purpose = RemotePlay */
    write_u32_le(buf, 0x18, 4u);                             /* resolution = 1920x1080 */
    write_u32_le(buf, 0x1c, (safe_fps >= 60ULL) ? 1u : 0u);  /* timing = 60fps / 30fps */
    write_u32_le(buf, 0x20, 0u);                             /* 8-bit SDR */
    write_u32_le(buf, 0x24, 0u);                             /* codec = H.264 */
    write_u32_le(buf, 0x28, resource_id);                    /* ResourceArbitrator profile 180 */

    /* Periodic IDR every 1 second so 10s/15s ring buffer cuts align tightly */
    write_u32_le(buf, 0x94, (uint32_t)safe_fps);

    if (shift >= 0) {
        /* 64-bit bitrate budget calculation: avoids uint32_t overflow in (peak * 1001)
         * which causes error 0x80c78000 in sceAvcap2Start above ~4.29 Mbps! */
        uint64_t bits_per_frame = (safe_peak * 1001ULL) / (safe_fps * 1000ULL);
        write_u32_le(buf, 0xc8, (uint32_t)safe_avg);
        write_u32_le(buf, 0xcc, (uint32_t)safe_peak);
        write_u32_le(buf, 0xd0, (uint32_t)bits_per_frame);
    }

    size_t out_off = (size_t)((ptrdiff_t)0x2a0 + shift);
    write_u32_le(buf, out_off, video_out_mode);
    write_u32_le(buf, out_off + 0x04, 2u); /* composited display including PS5 notifications */
    write_u32_le(buf, out_off + 0x10, 1u);
    buf[out_off + 0x14] = 1u;

    return total_size;
}

/* =========================================================================
 * H.264 Annex-B NAL Scanner & Persistent Ring Buffer
 * ========================================================================= */
typedef struct {
    uint8_t *data;
    size_t size;
    uint64_t pts_us;
    bool is_idr;
    bool has_sps;
    bool has_pps;
} ring_frame_t;

typedef struct {
    ring_frame_t *frames;
    size_t frame_count;
    uint8_t *sps;
    size_t sps_size;
    uint8_t *pps;
    size_t pps_size;
    int width;
    int height;
    int fps;
} capture_snapshot_t;

typedef struct {
    char app_id[64];
    char api_name[256];
    char out_path[PLAYDEN_PATH_MAX];
    char clip_filename[280];
    int duration_sec;
    bool screenshot_only;
    bool is_platinum;
    uint64_t ready_at_us;
} capture_job_t;

struct capture_ctx {
    playden_paths_t paths;
    playden_config_t cfg;
    capture_saved_cb_t on_saved;
    void *cb_user_data;

    /* Ring buffer state (protected by ring_lock) */
    pthread_mutex_t ring_lock;
    ring_frame_t slots[CAPTURE_RING_MAX_FRAMES];
    size_t head;        /* index of oldest valid frame */
    size_t count;       /* number of valid frames */
    size_t bytes_used;
    size_t max_bytes;
    uint64_t max_span_us;

    /* Persistent latest SPS (type 7) and PPS (type 8) stored OUTSIDE ring buffer
     * with 4-byte 00 00 00 01 Annex-B prefix so wraparound never drops codec headers */
    uint8_t *cached_sps;
    size_t cached_sps_size;
    uint8_t *cached_pps;
    size_t cached_pps_size;

    int width;
    int height;
    int fps;

    /* Job queue (protected by job_lock) */
    pthread_mutex_t job_lock;
    pthread_cond_t job_cond;
    pthread_cond_t job_idle_cond;
    capture_job_t jobs[CAPTURE_JOB_QUEUE_MAX];
    size_t job_head;
    size_t job_count;
    bool job_active;
    uint32_t post_delay_ms;

    /* Runtime status & control (protected by state_lock) */
    pthread_mutex_t state_lock;
    capture_status_code_t status_code;
    char status_reason[256];
    bool is_120hz;
    uint32_t video_out_mode;
    uint32_t fw_version;
    uint64_t total_frames;
    uint64_t total_clips;
    int backoff_sec;
    bool games_present;
    bool config_dirty;

    /* Thread handles */
    pthread_t capture_thread;
    pthread_t job_thread;
    volatile int running;
    bool threads_started;
};

/* Locate next Annex-B start code (00 00 01 or 00 00 00 01) starting at offset `pos`.
 * Returns byte offset of start code, or `len` if not found; sets `*sc_len` to 3 or 4. */
static size_t find_annexb_start_code(const uint8_t *buf, size_t len, size_t pos, size_t *sc_len) {
    while (pos + 3u <= len) {
        if (buf[pos] == 0x00 && buf[pos + 1] == 0x00) {
            if (buf[pos + 2] == 0x01) {
                if (sc_len) *sc_len = 3u;
                return pos;
            }
            if (pos + 4u <= len && buf[pos + 2] == 0x00 && buf[pos + 3] == 0x01) {
                if (sc_len) *sc_len = 4u;
                return pos;
            }
        }
        pos++;
    }
    if (sc_len) *sc_len = 0u;
    return len;
}

static void cache_nal_with_startcode(uint8_t **dst, size_t *dst_size,
                                     const uint8_t *nal_payload, size_t nal_len) {
    if (!nal_payload || nal_len == 0 || nal_len > 4096u) return;

    /* Skip reallocation if identical to currently cached NAL */
    if (*dst && *dst_size == nal_len + 4u &&
        memcmp(*dst + 4u, nal_payload, nal_len) == 0) {
        return;
    }

    uint8_t *buf = malloc(nal_len + 4u);
    if (!buf) return;
    buf[0] = 0x00;
    buf[1] = 0x00;
    buf[2] = 0x00;
    buf[3] = 0x01;
    memcpy(buf + 4u, nal_payload, nal_len);

    free(*dst);
    *dst = buf;
    *dst_size = nal_len + 4u;
}

/* Parse all NAL units inside an Annex-B buffer, update cached SPS/PPS outside ring,
 * and classify IDR / SPS / PPS / VCL presence. */
static void inspect_h264_annexb_locked(capture_ctx_t *ctx,
                                       const uint8_t *data, size_t size,
                                       bool *out_is_idr,
                                       bool *out_has_sps,
                                       bool *out_has_pps,
                                       bool *out_has_vcl) {
    bool is_idr = false;
    bool has_sps = false;
    bool has_pps = false;
    bool has_vcl = false;

    size_t sc_len = 0;
    size_t pos = find_annexb_start_code(data, size, 0, &sc_len);

    while (pos < size && sc_len > 0) {
        size_t nal_start = pos + sc_len;
        size_t next_sc_len = 0;
        size_t next_pos = find_annexb_start_code(data, size, nal_start, &next_sc_len);

        /* Trim trailing zero bytes before the next 4-byte start code */
        size_t nal_end = next_pos;
        while (nal_end > nal_start && data[nal_end - 1] == 0x00 && next_pos < size) {
            nal_end--;
        }

        if (nal_end > nal_start) {
            uint8_t nal_type = data[nal_start] & 0x1Fu;
            size_t nal_len = nal_end - nal_start;

            if (nal_type == 7u) {
                has_sps = true;
                cache_nal_with_startcode(&ctx->cached_sps, &ctx->cached_sps_size,
                                         data + nal_start, nal_len);
            } else if (nal_type == 8u) {
                has_pps = true;
                cache_nal_with_startcode(&ctx->cached_pps, &ctx->cached_pps_size,
                                         data + nal_start, nal_len);
            } else if (nal_type == 5u) {
                is_idr = true;
                has_vcl = true;
            } else if (nal_type >= 1u && nal_type <= 4u) {
                has_vcl = true;
            }
        }

        pos = next_pos;
        sc_len = next_sc_len;
    }

    if (out_is_idr) *out_is_idr = is_idr;
    if (out_has_sps) *out_has_sps = has_sps;
    if (out_has_pps) *out_has_pps = has_pps;
    if (out_has_vcl) *out_has_vcl = has_vcl;
}

static void ring_pop_oldest_locked(capture_ctx_t *ctx) {
    if (ctx->count == 0) return;
    ring_frame_t *oldest = &ctx->slots[ctx->head];
    if (oldest->data) {
        free(oldest->data);
        oldest->data = NULL;
    }
    if (ctx->bytes_used >= oldest->size) {
        ctx->bytes_used -= oldest->size;
    } else {
        ctx->bytes_used = 0;
    }
    oldest->size = 0;
    ctx->head = (ctx->head + 1u) % CAPTURE_RING_MAX_FRAMES;
    ctx->count--;
}

static void ring_clear_locked(capture_ctx_t *ctx) {
    while (ctx->count > 0) {
        ring_pop_oldest_locked(ctx);
    }
    ctx->head = 0;
    ctx->bytes_used = 0;
}

int capture_push_h264_frame(capture_ctx_t *ctx,
                            const uint8_t *data,
                            size_t size,
                            uint64_t pts_us,
                            bool force_idr_hint) {
    if (!ctx || !data || size == 0) return -1;

    uint64_t ts = (pts_us > 0ULL) ? pts_us : monotonic_now_us();

    pthread_mutex_lock(&ctx->ring_lock);

    bool is_idr = false;
    bool has_sps = false;
    bool has_pps = false;
    bool has_vcl = false;
    inspect_h264_annexb_locked(ctx, data, size, &is_idr, &has_sps, &has_pps, &has_vcl);
    if (force_idr_hint && has_vcl) {
        is_idr = true;
    }

    /* Pure non-VCL buffer (e.g., sceAvcap2GetNonVclNalUnitStream SPS/PPS only):
     * cached outside the ring buffer without occupying a video frame slot. */
    if (!has_vcl) {
        pthread_mutex_unlock(&ctx->ring_lock);
        return 0;
    }

    /* Reject absurdly oversized single frame larger than half the ring capacity */
    if (size > ctx->max_bytes / 2u) {
        pthread_mutex_unlock(&ctx->ring_lock);
        return -1;
    }

    /* Enforce frame slot capacity, RAM byte cap, and time-window cap */
    while (ctx->count >= CAPTURE_RING_MAX_FRAMES ||
           (ctx->count > 0 && ctx->bytes_used + size > ctx->max_bytes)) {
        ring_pop_oldest_locked(ctx);
    }
    while (ctx->count > 1 &&
           ts > ctx->slots[ctx->head].pts_us &&
           (ts - ctx->slots[ctx->head].pts_us) > ctx->max_span_us) {
        ring_pop_oldest_locked(ctx);
    }

    uint8_t *copy = malloc(size);
    if (!copy) {
        pthread_mutex_unlock(&ctx->ring_lock);
        return -1;
    }
    memcpy(copy, data, size);

    size_t tail = (ctx->head + ctx->count) % CAPTURE_RING_MAX_FRAMES;
    ctx->slots[tail].data = copy;
    ctx->slots[tail].size = size;
    ctx->slots[tail].pts_us = ts;
    ctx->slots[tail].is_idr = is_idr;
    ctx->slots[tail].has_sps = has_sps;
    ctx->slots[tail].has_pps = has_pps;
    ctx->count++;
    ctx->bytes_used += size;

    pthread_mutex_unlock(&ctx->ring_lock);

    pthread_mutex_lock(&ctx->state_lock);
    ctx->total_frames++;
    pthread_mutex_unlock(&ctx->state_lock);
    return 0;
}

static void snapshot_free(capture_snapshot_t *snap) {
    if (!snap) return;
    if (snap->frames) {
        for (size_t i = 0; i < snap->frame_count; i++) {
            free(snap->frames[i].data);
        }
        free(snap->frames);
    }
    free(snap->sps);
    free(snap->pps);
    memset(snap, 0, sizeof(*snap));
}

/* Quickly snapshot the required IDR-aligned slice (or single latest IDR for screenshot mode)
 * under ring_lock, then immediately release the lock before MP4 disk I/O. */
static int capture_take_snapshot(capture_ctx_t *ctx,
                                 int duration_sec,
                                 bool screenshot_only,
                                 capture_snapshot_t *out) {
    if (!ctx || !out) return -1;
    memset(out, 0, sizeof(*out));

    pthread_mutex_lock(&ctx->ring_lock);

    if (ctx->count == 0) {
        pthread_mutex_unlock(&ctx->ring_lock);
        return -1;
    }

    /* Require SPS & PPS (either cached externally or present in stream) */
    if (!ctx->cached_sps || !ctx->cached_pps) {
        pthread_mutex_unlock(&ctx->ring_lock);
        return -1;
    }

    size_t start_rel = 0;
    size_t end_rel = ctx->count - 1u; /* inclusive */
    bool found_idr = false;

    if (screenshot_only) {
        /* Find the latest IDR frame in the ring buffer */
        for (size_t i = ctx->count; i > 0; i--) {
            size_t rel = i - 1u;
            size_t idx = (ctx->head + rel) % CAPTURE_RING_MAX_FRAMES;
            if (ctx->slots[idx].is_idr) {
                start_rel = rel;
                end_rel = rel;
                found_idr = true;
                break;
            }
        }
    } else {
        uint64_t newest_pts = ctx->slots[(ctx->head + end_rel) % CAPTURE_RING_MAX_FRAMES].pts_us;
        uint64_t span_us = (uint64_t)((duration_sec > 0) ? duration_sec : 15) * 1000000ULL;
        uint64_t cutoff_pts = (newest_pts > span_us) ? (newest_pts - span_us) : 0ULL;

        /* Prefer the latest IDR frame at or before cutoff_pts (covers full requested duration).
         * If none precedes cutoff_pts, pick the earliest IDR available in the ring buffer. */
        size_t best_before_cutoff = 0;
        bool has_before_cutoff = false;
        size_t earliest_idr = 0;
        bool has_earliest_idr = false;

        for (size_t rel = 0; rel < ctx->count; rel++) {
            size_t idx = (ctx->head + rel) % CAPTURE_RING_MAX_FRAMES;
            if (!ctx->slots[idx].is_idr) continue;

            if (!has_earliest_idr) {
                earliest_idr = rel;
                has_earliest_idr = true;
            }
            if (ctx->slots[idx].pts_us <= cutoff_pts) {
                best_before_cutoff = rel;
                has_before_cutoff = true;
            }
        }

        if (has_before_cutoff) {
            start_rel = best_before_cutoff;
            found_idr = true;
        } else if (has_earliest_idr) {
            start_rel = earliest_idr;
            found_idr = true;
        }
    }

    if (!found_idr) {
        pthread_mutex_unlock(&ctx->ring_lock);
        return -1;
    }

    size_t slice_count = (end_rel - start_rel) + 1u;
    out->frames = calloc(slice_count, sizeof(*out->frames));
    out->sps = malloc(ctx->cached_sps_size);
    out->pps = malloc(ctx->cached_pps_size);
    if (!out->frames || !out->sps || !out->pps) {
        pthread_mutex_unlock(&ctx->ring_lock);
        snapshot_free(out);
        return -1;
    }

    memcpy(out->sps, ctx->cached_sps, ctx->cached_sps_size);
    out->sps_size = ctx->cached_sps_size;
    memcpy(out->pps, ctx->cached_pps, ctx->cached_pps_size);
    out->pps_size = ctx->cached_pps_size;
    out->width = ctx->width;
    out->height = ctx->height;
    out->fps = ctx->fps;

    for (size_t k = 0; k < slice_count; k++) {
        size_t idx = (ctx->head + start_rel + k) % CAPTURE_RING_MAX_FRAMES;
        const ring_frame_t *src = &ctx->slots[idx];
        out->frames[k].data = malloc(src->size);
        if (!out->frames[k].data) {
            out->frame_count = k;
            pthread_mutex_unlock(&ctx->ring_lock);
            snapshot_free(out);
            return -1;
        }
        memcpy(out->frames[k].data, src->data, src->size);
        out->frames[k].size = src->size;
        out->frames[k].pts_us = src->pts_us;
        out->frames[k].is_idr = src->is_idr;
        out->frames[k].has_sps = src->has_sps;
        out->frames[k].has_pps = src->has_pps;
    }
    out->frame_count = slice_count;

    pthread_mutex_unlock(&ctx->ring_lock);
    return 0;
}

/* =========================================================================
 * Atomic MP4 Muxing via minimp4.h (Exact 90 kHz Timing + SPS/PPS Injection)
 * ========================================================================= */
typedef struct {
    FILE *fp;
    int io_error;
} mp4_file_writer_t;

static int mp4_write_callback(int64_t offset, const void *buffer, size_t size, void *token) {
    mp4_file_writer_t *w = (mp4_file_writer_t *)token;
    if (!w || !w->fp) return 1;
    if (fseeko(w->fp, (off_t)offset, SEEK_SET) != 0) {
        w->io_error = 1;
        return 1;
    }
    if (size > 0 && fwrite(buffer, 1, size, w->fp) != size) {
        w->io_error = 1;
        return 1;
    }
    return 0;
}

static unsigned int us_to_90khz_duration(uint64_t delta_us, int fallback_fps) {
    /* Clamp delta to [8 ms .. 200 ms] (5 fps .. 125 fps) to prevent timestamp jumps
     * from stretching or freezing playback while maintaining accurate 1x speed. */
    uint64_t default_us = (fallback_fps >= 60) ? 16667ULL : 33333ULL;
    if (delta_us < 8000ULL || delta_us > 200000ULL) {
        delta_us = default_us;
    }
    uint64_t ticks = (delta_us * 90000ULL + 500000ULL) / 1000000ULL;
    if (ticks < 1ULL) ticks = 1ULL;
    return (unsigned int)ticks;
}

static int write_snapshot_to_mp4_atomic(const capture_snapshot_t *snap,
                                        const char *out_path) {
    if (!snap || snap->frame_count == 0 || !snap->sps || !snap->pps ||
        !out_path || out_path[0] == '\0') {
        return -1;
    }

    char tmp_path[PLAYDEN_PATH_MAX + 8];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", out_path) >= (int)sizeof(tmp_path)) {
        return -1;
    }

    FILE *fp = fopen(tmp_path, "w+b");
    if (!fp) {
        LOG_ERROR("CAPTURE", "Failed opening temp MP4 %s (errno=%d)", tmp_path, errno);
        return -1;
    }

    mp4_file_writer_t writer_ctx = { fp, 0 };
    MP4E_mux_t *mux = MP4E_open(0 /* non-sequential for standard moov/mdat */,
                                0 /* non-fragmented */,
                                &writer_ctx, mp4_write_callback);
    if (!mux) {
        fclose(fp);
        (void)remove(tmp_path);
        return -1;
    }

    mp4_h26x_writer_t h264;
    int rc = mp4_h26x_write_init(&h264, mux, snap->width, snap->height, 0 /* H.264 */);
    if (rc != MP4E_STATUS_OK) {
        (void)MP4E_close(mux);
        fclose(fp);
        (void)remove(tmp_path);
        return -1;
    }

    /* Always guarantee SPS then PPS precede the initial IDR frame so players never render black */
    if (!snap->frames[0].has_sps || !snap->frames[0].has_pps) {
        rc = mp4_h26x_write_nal(&h264, snap->sps, (int)snap->sps_size, 0);
        if (rc != MP4E_STATUS_OK) goto fail;
        rc = mp4_h26x_write_nal(&h264, snap->pps, (int)snap->pps_size, 0);
        if (rc != MP4E_STATUS_OK) goto fail;
    }

    uint64_t last_good_delta_us = (snap->fps >= 60) ? 16667ULL : 33333ULL;

    for (size_t i = 0; i < snap->frame_count; i++) {
        uint64_t delta_us = last_good_delta_us;
        if (i + 1u < snap->frame_count) {
            uint64_t t0 = snap->frames[i].pts_us;
            uint64_t t1 = snap->frames[i + 1u].pts_us;
            if (t1 > t0) {
                uint64_t raw_delta = t1 - t0;
                if (raw_delta >= 8000ULL && raw_delta <= 200000ULL) {
                    last_good_delta_us = raw_delta;
                    delta_us = raw_delta;
                }
            }
        }
        unsigned int dur_90k = us_to_90khz_duration(delta_us, snap->fps);
        rc = mp4_h26x_write_nal(&h264, snap->frames[i].data, (int)snap->frames[i].size, dur_90k);
        if (rc != MP4E_STATUS_OK || writer_ctx.io_error) {
            goto fail;
        }
    }

    mp4_h26x_write_close(&h264);
    if (MP4E_close(mux) != MP4E_STATUS_OK || writer_ctx.io_error) {
        fclose(fp);
        (void)remove(tmp_path);
        return -1;
    }

    /* Flush and fsync() to PS5 storage before atomic rename */
    if (fflush(fp) != 0 || fsync(fileno(fp)) != 0) {
        fclose(fp);
        (void)remove(tmp_path);
        return -1;
    }
    if (fclose(fp) != 0) {
        (void)remove(tmp_path);
        return -1;
    }

    if (rename(tmp_path, out_path) != 0) {
        (void)remove(tmp_path);
        return -1;
    }

    return 0;

fail:
    mp4_h26x_write_close(&h264);
    (void)MP4E_close(mux);
    fclose(fp);
    (void)remove(tmp_path);
    return -1;
}

/* =========================================================================
 * Status Helper & Job Worker Thread
 * ========================================================================= */
const char *capture_status_code_name(capture_status_code_t code) {
    switch (code) {
        case CAPTURE_STATUS_DISABLED:         return "DISABLED";
        case CAPTURE_STATUS_PAUSED_NO_GAMES:  return "PAUSED_NO_GAMES";
        case CAPTURE_STATUS_STARTING:         return "STARTING";
        case CAPTURE_STATUS_ACTIVE:           return "ACTIVE";
        case CAPTURE_STATUS_REOPENING:        return "REOPENING";
        case CAPTURE_STATUS_PAUSED_120HZ:     return "PAUSED_120HZ";
        case CAPTURE_STATUS_BUSY_PROFILE_180: return "BUSY_PROFILE_180";
        case CAPTURE_STATUS_ERROR:
        default:                              return "ERROR";
    }
}

static void set_status(capture_ctx_t *ctx, capture_status_code_t code,
                       int backoff_sec, const char *reason) {
    pthread_mutex_lock(&ctx->state_lock);
    ctx->status_code = code;
    ctx->backoff_sec = backoff_sec;
    snprintf(ctx->status_reason, sizeof(ctx->status_reason), "%s", reason ? reason : "");
    pthread_mutex_unlock(&ctx->state_lock);
}

static void sanitize_api_filename(const char *api_name, char *out, size_t out_size) {
    size_t j = 0;
    for (const char *p = api_name; p && *p && j + 1 < out_size; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '_' || c == '-' || c == '.') {
            out[j++] = (char)c;
        } else {
            out[j++] = '_';
        }
    }
    if (j == 0 && out_size > 1) {
        snprintf(out, out_size, "trophy");
    } else {
        out[j] = '\0';
    }
}

static void *job_worker_main(void *arg) {
    capture_ctx_t *ctx = (capture_ctx_t *)arg;
    LOG_INFO("CAPTURE", "Capture job worker thread started");

    for (;;) {
        capture_job_t job;
        pthread_mutex_lock(&ctx->job_lock);
        while (ctx->running && ctx->job_count == 0) {
            pthread_cond_wait(&ctx->job_cond, &ctx->job_lock);
        }
        if (!ctx->running && ctx->job_count == 0) {
            pthread_mutex_unlock(&ctx->job_lock);
            break;
        }

        job = ctx->jobs[ctx->job_head];
        ctx->job_head = (ctx->job_head + 1u) % CAPTURE_JOB_QUEUE_MAX;
        ctx->job_count--;
        ctx->job_active = true;
        pthread_mutex_unlock(&ctx->job_lock);

        /* Wait until post-unlock delay elapses (~1.5s so PS5 trophy popup appears in clip) */
        while (ctx->running) {
            uint64_t now = monotonic_now_us();
            if (now >= job.ready_at_us) break;
            uint64_t rem = job.ready_at_us - now;
            usleep((useconds_t)(rem > 50000ULL ? 50000ULL : rem));
        }

        /* Ensure captures directory exists */
        char cap_dir[PLAYDEN_PATH_MAX];
        if (snprintf(cap_dir, sizeof(cap_dir), "%s/%s/captures",
                     ctx->paths.games_dir, job.app_id) < (int)sizeof(cap_dir)) {
            (void)playden_mkdir_p(cap_dir, 0755);
        }

        capture_snapshot_t snap;
        if (capture_take_snapshot(ctx, job.duration_sec, job.screenshot_only, &snap) == 0) {
            if (write_snapshot_to_mp4_atomic(&snap, job.out_path) == 0) {
                pthread_mutex_lock(&ctx->state_lock);
                ctx->total_clips++;
                pthread_mutex_unlock(&ctx->state_lock);

                LOG_INFO("CAPTURE", "Saved %s for %s/%s (%zu frames) -> %s",
                         job.screenshot_only ? "snapshot MP4" : "video clip MP4",
                         job.app_id, job.api_name, snap.frame_count, job.out_path);

                if (ctx->on_saved) {
                    ctx->on_saved(job.app_id, job.api_name, job.clip_filename,
                                  job.screenshot_only, job.is_platinum,
                                  ctx->cb_user_data);
                }
            } else {
                LOG_WARN("CAPTURE", "Failed writing MP4 for %s/%s -> %s",
                         job.app_id, job.api_name, job.out_path);
            }
            snapshot_free(&snap);
        } else {
            LOG_WARN("CAPTURE", "No valid H.264 IDR/SPS/PPS buffered for %s/%s; skipping capture",
                     job.app_id, job.api_name);
        }

        pthread_mutex_lock(&ctx->job_lock);
        ctx->job_active = false;
        if (ctx->job_count == 0) {
            pthread_cond_broadcast(&ctx->job_idle_cond);
        }
        pthread_mutex_unlock(&ctx->job_lock);
    }

    LOG_INFO("CAPTURE", "Capture job worker thread stopped");
    return NULL;
}

/* =========================================================================
 * PS5 Hardware Capture Backend (libSceIpmi -> libSceAvcap2 -> ResourceArbitrator)
 * ========================================================================= */
#if PLAYDEN_PLATFORM_PS5

#define AVCAP2_RC_AGAIN               ((int)0x81950002)
#define AVCAP2_RC_RESOURCE_NOT_ACTIVE ((int)0x81950008)
#define AVCAP2_RC_STUCK               ((int)0xffffffff)

/* Verified libSceResourceArbitrator.sprx export NIDs */
static const char *const k_ra_nids[4] = {
    "kJvjeet+f9I", /* register(int id, int (*cb)(int,int,const uint8_t*), void *user) */
    "LqmYZGB-UEQ", /* unregister(int id) */
    "CYjfezkWcaE", /* request(int id, const char *state, void *data, int pid) */
    "fBX+DBOwNis"  /* list(int32_t active[32]) */
};

static atomic_int g_ra_granted = 0;
static atomic_int g_ra_revoked = 0;
static atomic_int g_ra_refused = 0;

static int ra_event_callback(int id, int event, const uint8_t *data) {
    if (id != AVCAP2_RESOURCE_PROFILE_180) return 0;
    if (event == 1 && data) {
        if (data[0] == 1) {
            atomic_store(&g_ra_granted, 1);
        } else {
            atomic_store(&g_ra_granted, 0);
            atomic_store(&g_ra_refused, 1);
        }
    } else if (event == 2) {
        atomic_store(&g_ra_revoked, 1);
        atomic_store(&g_ra_granted, 0);
    }
    return 0;
}

typedef int (*sce_load_start_fn)(const char *, size_t, const void *, uint32_t, void *, int *);

typedef struct {
    intptr_t handle;
    bool ra_registered;
    bool ra_requested;
    bool av_initialized;
    bool av_opened;
    bool av_started;
    int proven_shift; /* -1 unknown, 8 for FW>=13.40 (0x2e8), 0 for fallback (0x2e0) */

    int (*ra_register)(int, void *, void *);
    int (*ra_unregister)(int);
    int (*ra_request)(int, const char *, void *, int);
    int (*ra_list)(int32_t *);

    int (*av_init)(void);
    int (*av_term)(void);
    int (*av_get_mode)(int *);
    int (*av_open_video)(intptr_t *, const void *, uint8_t);
    int (*av_start)(intptr_t);
    int (*av_stop)(intptr_t);
    int (*av_close)(intptr_t);
    int (*av_get_headers)(intptr_t, void *);
    int (*av_read_video)(intptr_t, void *, size_t, void *, uint32_t);
} ps5_avcap_hw_t;

static uint32_t ps5_load_system_sprx(sce_load_start_fn load_fn, const char *name) {
    uint32_t handle = 0;
    if (kernel_dynlib_handle(-1, name, &handle) == 0 && handle != 0) {
        return handle;
    }

    char path[160];
    snprintf(path, sizeof(path), "/system/common/lib/%s", name);
    int res = -1;
    if (load_fn) {
        int rc = load_fn(path, 0, NULL, 0, NULL, &res);
        LOG_INFO("CAPTURE", "sceKernelLoadStartModule(%s) rc=0x%08x res=0x%08x",
                 name, (unsigned)rc, (unsigned)res);
    }
    if (kernel_dynlib_handle(-1, name, &handle) == 0 && handle != 0) {
        return handle;
    }

    /* Fallback via dlopen */
    void *dl = dlopen(name, RTLD_LAZY);
    if (dl && kernel_dynlib_handle(-1, name, &handle) == 0 && handle != 0) {
        return handle;
    }
    return 0;
}

static void ps5_hw_close(ps5_avcap_hw_t *hw) {
    if (!hw) return;

    if (hw->av_started && hw->av_stop) {
        int rc = hw->av_stop(hw->handle);
        LOG_INFO("CAPTURE", "sceAvcap2Stop rc=0x%08x", (unsigned)rc);
    }
    hw->av_started = false;

    if (hw->av_opened && hw->av_close) {
        int rc = hw->av_close(hw->handle);
        LOG_INFO("CAPTURE", "sceAvcap2Close rc=0x%08x", (unsigned)rc);
    }
    hw->av_opened = false;
    hw->handle = 0;

    if (hw->av_initialized && hw->av_term) {
        int rc = hw->av_term();
        LOG_INFO("CAPTURE", "sceAvcap2Terminate rc=0x%08x", (unsigned)rc);
    }
    hw->av_initialized = false;

    if (hw->ra_requested && hw->ra_request) {
        int rc = hw->ra_request(AVCAP2_RESOURCE_PROFILE_180, "STOP", NULL, getpid());
        LOG_INFO("CAPTURE", "ResourceArbitrator STOP(180) rc=0x%08x", (unsigned)rc);
    }
    hw->ra_requested = false;

    if (hw->ra_registered && hw->ra_unregister) {
        int rc = hw->ra_unregister(AVCAP2_RESOURCE_PROFILE_180);
        LOG_INFO("CAPTURE", "ResourceArbitrator unregister(180) rc=0x%08x", (unsigned)rc);
    }
    hw->ra_registered = false;

    atomic_store(&g_ra_granted, 0);
    atomic_store(&g_ra_revoked, 0);
    atomic_store(&g_ra_refused, 0);
}

static int ps5_hw_open(capture_ctx_t *ctx, ps5_avcap_hw_t *hw) {
    uint32_t fw = kernel_get_fw_version();
    pthread_mutex_lock(&ctx->state_lock);
    ctx->fw_version = fw;
    pthread_mutex_unlock(&ctx->state_lock);

    /* Locate sceKernelLoadStartModule dynamically */
    sce_load_start_fn load_fn = NULL;
    static const char *const k_kernels[] = {
        "libkernel_web.sprx", "libkernel_sys.sprx", "libkernel.sprx"
    };
    for (size_t i = 0; i < sizeof(k_kernels) / sizeof(k_kernels[0]) && !load_fn; i++) {
        uint32_t kh = 0;
        if (kernel_dynlib_handle(-1, k_kernels[i], &kh) == 0 && kh != 0) {
            load_fn = (sce_load_start_fn)kernel_dynlib_dlsym(-1, kh, "sceKernelLoadStartModule");
        }
    }

    /* CRITICAL PS5 14.23 MODULE LOAD ORDER:
     * 1) libSceIpmi.sprx FIRST (omitting this kills the process silently!)
     * 2) libSceAvcap2.sprx SECOND
     * 3) libSceResourceArbitrator.sprx THIRD */
    uint32_t h_ipmi = ps5_load_system_sprx(load_fn, "libSceIpmi.sprx");
    if (!h_ipmi) {
        set_status(ctx, CAPTURE_STATUS_ERROR, 0, "فشل تحميل libSceIpmi.sprx");
        LOG_ERROR("CAPTURE", "Failed loading libSceIpmi.sprx");
        return -1;
    }

    uint32_t h_avcap = ps5_load_system_sprx(load_fn, "libSceAvcap2.sprx");
    if (!h_avcap) {
        set_status(ctx, CAPTURE_STATUS_ERROR, 0, "فشل تحميل libSceAvcap2.sprx");
        LOG_ERROR("CAPTURE", "Failed loading libSceAvcap2.sprx");
        return -1;
    }

    uint32_t h_ra = ps5_load_system_sprx(load_fn, "libSceResourceArbitrator.sprx");
    if (!h_ra) {
        set_status(ctx, CAPTURE_STATUS_ERROR, 0, "فشل تحميل libSceResourceArbitrator.sprx");
        LOG_ERROR("CAPTURE", "Failed loading libSceResourceArbitrator.sprx");
        return -1;
    }

    /* Resolve ResourceArbitrator exports via verified NIDs (with retries) */
    intptr_t ra_ptrs[4] = {0, 0, 0, 0};
    for (int f = 0; f < 4; f++) {
        for (int tries = 0; tries < 4 && !ra_ptrs[f]; tries++) {
            ra_ptrs[f] = kernel_dynlib_resolve(-1, h_ra, k_ra_nids[f]);
            if (!ra_ptrs[f]) usleep(50000u);
        }
    }
    if (!ra_ptrs[0] || !ra_ptrs[1] || !ra_ptrs[2] || !ra_ptrs[3]) {
        set_status(ctx, CAPTURE_STATUS_ERROR, 0,
                   "تعذّر ربط دوال libSceResourceArbitrator.sprx عبر NID");
        LOG_ERROR("CAPTURE", "Failed resolving ResourceArbitrator NIDs on FW 0x%08x", fw);
        return -1;
    }
    hw->ra_register   = (int (*)(int, void *, void *))ra_ptrs[0];
    hw->ra_unregister = (int (*)(int))ra_ptrs[1];
    hw->ra_request    = (int (*)(int, const char *, void *, int))ra_ptrs[2];
    hw->ra_list       = (int (*)(int32_t *))ra_ptrs[3];

    /* Resolve libSceAvcap2.sprx functions dynamically */
    hw->av_init        = (int (*)(void))kernel_dynlib_dlsym(-1, h_avcap, "sceAvcap2Initialize");
    hw->av_term        = (int (*)(void))kernel_dynlib_dlsym(-1, h_avcap, "sceAvcap2Terminate");
    hw->av_get_mode    = (int (*)(int *))kernel_dynlib_dlsym(-1, h_avcap, "sceAvcap2GetVideoOutMode");
    hw->av_open_video  = (int (*)(intptr_t *, const void *, uint8_t))
                             kernel_dynlib_dlsym(-1, h_avcap, "sceAvcap2OpenVideo");
    hw->av_start       = (int (*)(intptr_t))kernel_dynlib_dlsym(-1, h_avcap, "sceAvcap2Start");
    hw->av_stop        = (int (*)(intptr_t))kernel_dynlib_dlsym(-1, h_avcap, "sceAvcap2Stop");
    hw->av_close       = (int (*)(intptr_t))kernel_dynlib_dlsym(-1, h_avcap, "sceAvcap2Close");
    hw->av_get_headers = (int (*)(intptr_t, void *))
                             kernel_dynlib_dlsym(-1, h_avcap, "sceAvcap2GetNonVclNalUnitStream");
    hw->av_read_video  = (int (*)(intptr_t, void *, size_t, void *, uint32_t))
                             kernel_dynlib_dlsym(-1, h_avcap, "sceAvcap2ReadVideo");

    if (!hw->av_init || !hw->av_term || !hw->av_get_mode || !hw->av_open_video ||
        !hw->av_start || !hw->av_stop || !hw->av_close || !hw->av_get_headers ||
        !hw->av_read_video) {
        set_status(ctx, CAPTURE_STATUS_ERROR, 0, "دوال libSceAvcap2.sprx غير مكتملة");
        LOG_ERROR("CAPTURE", "Missing required libSceAvcap2 exports on FW 0x%08x", fw);
        return -1;
    }

    /* Check if another tool currently holds ResourceArbitrator profile 180 */
    int32_t active[32] = {0};
    if (hw->ra_list(active) == 0) {
        for (int i = 0; i < 32; i++) {
            if (active[i] == AVCAP2_RESOURCE_PROFILE_180) {
                set_status(ctx, CAPTURE_STATUS_BUSY_PROFILE_180, 0,
                           "بروفايل التصوير 180 محجوز حالياً من أداة أو خدمة أخرى");
                LOG_WARN("CAPTURE", "Profile 180 is busy in ResourceArbitrator");
                return -1;
            }
        }
    }

    atomic_store(&g_ra_granted, 0);
    atomic_store(&g_ra_revoked, 0);
    atomic_store(&g_ra_refused, 0);

    int rc = hw->ra_register(AVCAP2_RESOURCE_PROFILE_180, (void *)ra_event_callback, NULL);
    if (rc != 0) {
        set_status(ctx, CAPTURE_STATUS_BUSY_PROFILE_180, 0,
                   "فشل تسجيل بروفايل 180 في ResourceArbitrator");
        LOG_WARN("CAPTURE", "ra_register(180) rc=0x%08x", (unsigned)rc);
        return -1;
    }
    hw->ra_registered = true;
    hw->ra_requested = true;

    rc = hw->ra_request(AVCAP2_RESOURCE_PROFILE_180, "RUNNING", NULL, getpid());
    if (rc < 0) {
        set_status(ctx, CAPTURE_STATUS_BUSY_PROFILE_180, 0,
                   "رفض ResourceArbitrator تفعيل بروفايل 180");
        LOG_WARN("CAPTURE", "ra_request(180, RUNNING) rc=0x%08x", (unsigned)rc);
        ps5_hw_close(hw);
        return -1;
    }

    /* Wait up to 4s for grant callback */
    for (int waited = 0; waited < 4000 && ctx->running; waited += 20) {
        if (atomic_load(&g_ra_granted) || atomic_load(&g_ra_revoked) || atomic_load(&g_ra_refused)) {
            break;
        }
        usleep(20000u);
    }

    if (!atomic_load(&g_ra_granted) || atomic_load(&g_ra_revoked)) {
        set_status(ctx, CAPTURE_STATUS_BUSY_PROFILE_180, 0,
                   atomic_load(&g_ra_refused)
                       ? "تم رفض صلاحية بروفايل 180 (قد تكون 120Hz أو Remote Play نشطة)"
                       : "انتهت مهلة منح بروفايل 180 من النظام");
        LOG_WARN("CAPTURE", "Profile 180 not granted (refused=%d revoked=%d)",
                 atomic_load(&g_ra_refused), atomic_load(&g_ra_revoked));
        ps5_hw_close(hw);
        return -1;
    }

    rc = hw->av_init();
    if (rc != 0) {
        set_status(ctx, CAPTURE_STATUS_ERROR, 0, "فشلت تهيئة sceAvcap2Initialize");
        LOG_WARN("CAPTURE", "sceAvcap2Initialize rc=0x%08x", (unsigned)rc);
        ps5_hw_close(hw);
        return -1;
    }
    hw->av_initialized = true;

    /* Query current video out mode (wait briefly during title transitions) */
    int out_mode = 0;
    for (int tries = 0; tries < 50 && ctx->running; tries++) {
        rc = hw->av_get_mode(&out_mode);
        if (rc != 0) break;
        if (out_mode != 0) break;
        usleep(20000u);
    }

    bool is_120hz = ((uint32_t)out_mode & AVCAP2_OUT_120HZ_BIT) != 0;
    pthread_mutex_lock(&ctx->state_lock);
    ctx->video_out_mode = (uint32_t)out_mode;
    ctx->is_120hz = is_120hz;
    pthread_mutex_unlock(&ctx->state_lock);

    if (out_mode == 0) {
        set_status(ctx, CAPTURE_STATUS_REOPENING, 0,
                   "الشاشة في وضع انتقال حالياً (سيُعاد الفتح تلقائياً)");
        ps5_hw_close(hw);
        return -1;
    }
    if ((out_mode & 3) != 0) {
        set_status(ctx, CAPTURE_STATUS_ERROR, 0, "وضع VR غير مدعوم للتصوير");
        ps5_hw_close(hw);
        return -1;
    }

    /* Try FW >= 13.40 (+8 / 0x2e8) layout first, then automatic fallback to shift 0 (0x2e0) */
    int shifts_to_try[2];
    int n_shifts = 0;
    if (hw->proven_shift >= 0) {
        shifts_to_try[n_shifts++] = hw->proven_shift;
    } else if (fw >= 0x13400000u) {
        shifts_to_try[n_shifts++] = 8;
        shifts_to_try[n_shifts++] = 0;
    } else {
        shifts_to_try[n_shifts++] = -1;
    }

    uint8_t av_cfg[AVCAP2_RECORD_MAX_CAPACITY];
    int open_rc = -1;
    for (int s = 0; s < n_shifts; s++) {
        size_t cfg_sz = capture_build_avcap2_config(
            av_cfg, sizeof(av_cfg), fw, shifts_to_try[s], (uint32_t)out_mode,
            AVCAP2_RESOURCE_PROFILE_180, CAPTURE_DEFAULT_BITRATE,
            CAPTURE_PEAK_BITRATE, CAPTURE_DEFAULT_FPS);
        if (cfg_sz == 0) continue;

        open_rc = hw->av_open_video(&hw->handle, av_cfg, 0);
        LOG_INFO("CAPTURE", "sceAvcap2OpenVideo(size=0x%zx mode=0x%x) rc=0x%08x",
                 cfg_sz, (unsigned)out_mode, (unsigned)open_rc);
        if (open_rc == 0) {
            hw->proven_shift = (shifts_to_try[s] >= 0) ? shifts_to_try[s]
                                                      : (fw >= 0x13400000u ? 8 : 0);
            break;
        }
        if (open_rc == AVCAP2_RC_STUCK) {
            break;
        }
    }

    if (open_rc != 0) {
        if (is_120hz) {
            set_status(ctx, CAPTURE_STATUS_PAUSED_120HZ, 0,
                       "تعذّر التصوير مع تفعيل 120Hz (أوقف 120Hz من إعدادات PS5 إذا استمر)");
        } else if (open_rc == AVCAP2_RC_RESOURCE_NOT_ACTIVE) {
            set_status(ctx, CAPTURE_STATUS_REOPENING, 0,
                       "النظام سحب مورد التصوير مؤقتاً أثناء الانتقال");
        } else {
            char msg[160];
            snprintf(msg, sizeof(msg), "فشل sceAvcap2OpenVideo برمز 0x%08x", (unsigned)open_rc);
            set_status(ctx, CAPTURE_STATUS_ERROR, 0, msg);
        }
        ps5_hw_close(hw);
        return -1;
    }
    hw->av_opened = true;

    rc = hw->av_start(hw->handle);
    LOG_INFO("CAPTURE", "sceAvcap2Start rc=0x%08x", (unsigned)rc);
    if (rc != 0) {
        char msg[160];
        snprintf(msg, sizeof(msg), "فشل sceAvcap2Start برمز 0x%08x", (unsigned)rc);
        set_status(ctx, is_120hz ? CAPTURE_STATUS_PAUSED_120HZ : CAPTURE_STATUS_ERROR, 0, msg);
        ps5_hw_close(hw);
        return -1;
    }
    hw->av_started = true;

    /* Extract non-VCL SPS/PPS headers right away and cache outside ring buffer */
    uint8_t nal_hdr[0x1a8];
    memset(nal_hdr, 0, sizeof(nal_hdr));
    write_u64_le(nal_hdr, 0, sizeof(nal_hdr));
    if (hw->av_get_headers(hw->handle, nal_hdr) == 0) {
        uint8_t annexb[512];
        size_t used = 0;
        static const size_t k_offsets[2] = { 0x10, 0x98 }; /* H.264 SPS, PPS */
        for (size_t i = 0; i < 2; i++) {
            uint64_t n = 0;
            memcpy(&n, nal_hdr + k_offsets[i], sizeof(n));
            if (n > 0 && n <= 0x80 && used + (size_t)n + 4u <= sizeof(annexb)) {
                annexb[used++] = 0x00;
                annexb[used++] = 0x00;
                annexb[used++] = 0x00;
                annexb[used++] = 0x01;
                memcpy(annexb + used, nal_hdr + k_offsets[i] + 8u, (size_t)n);
                used += (size_t)n;
            }
        }
        if (used > 0) {
            (void)capture_push_h264_frame(ctx, annexb, used, monotonic_now_us(), false);
        }
    }

    set_status(ctx, CAPTURE_STATUS_ACTIVE, 0,
               is_120hz ? "نشط (1080p SDR H.264 - وضع 120Hz)"
                        : "نشط (1080p SDR H.264 - جاهز لتصوير لحظة التروفي)");
    return 0;
}

static bool should_hw_capture_run(capture_ctx_t *ctx, capture_status_code_t *idle_code,
                                  const char **idle_reason) {
    pthread_mutex_lock(&ctx->state_lock);
    bool enabled = ctx->cfg.capture_enabled && (ctx->cfg.capture_mode != CAPTURE_MODE_OFF);
    bool games = ctx->games_present;
    pthread_mutex_unlock(&ctx->state_lock);

    if (!enabled) {
        *idle_code = CAPTURE_STATUS_DISABLED;
        *idle_reason = "التصوير متوقف من الإعدادات (تم تحرير Avcap2 وبروفايل 180)";
        return false;
    }
    if (!games) {
        *idle_code = CAPTURE_STATUS_PAUSED_NO_GAMES;
        *idle_reason = "بانتظار اكتشاف ألعاب Playden (مؤقتاً متوقف لتوفير الموارد)";
        return false;
    }
    return true;
}

static void interruptible_sleep_sec(capture_ctx_t *ctx, int seconds) {
    int total_ms = seconds * 1000;
    for (int elapsed = 0; elapsed < total_ms && ctx->running; elapsed += 100) {
        pthread_mutex_lock(&ctx->state_lock);
        bool dirty = ctx->config_dirty;
        pthread_mutex_unlock(&ctx->state_lock);
        if (dirty) break;
        usleep(100000u);
    }
}

static void *capture_thread_main(void *arg) {
    capture_ctx_t *ctx = (capture_ctx_t *)arg;
    static const int k_backoff_sec[4] = { 2, 5, 15, 30 };
    int backoff_idx = 0;

    ps5_avcap_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.proven_shift = -1;

    const size_t read_cap = 2u * 1024u * 1024u;
    uint8_t *frame_buf = malloc(read_cap);
    if (!frame_buf) {
        set_status(ctx, CAPTURE_STATUS_ERROR, 0, "نفاد الذاكرة لمخزن قراءة الإطارات");
        return NULL;
    }

    LOG_INFO("CAPTURE", "PS5 hardware capture thread started");

    while (ctx->running) {
        pthread_mutex_lock(&ctx->state_lock);
        ctx->config_dirty = false;
        pthread_mutex_unlock(&ctx->state_lock);

        capture_status_code_t idle_code = CAPTURE_STATUS_DISABLED;
        const char *idle_reason = "";
        if (!should_hw_capture_run(ctx, &idle_code, &idle_reason)) {
            if (hw.av_started || hw.av_opened || hw.av_initialized || hw.ra_registered) {
                ps5_hw_close(&hw);
                pthread_mutex_lock(&ctx->ring_lock);
                ring_clear_locked(ctx);
                pthread_mutex_unlock(&ctx->ring_lock);
            }
            backoff_idx = 0;
            set_status(ctx, idle_code, 0, idle_reason);
            interruptible_sleep_sec(ctx, 1);
            continue;
        }

        set_status(ctx, CAPTURE_STATUS_STARTING, 0, "جاري فتح libSceAvcap2 وبروفايل 180...");
        if (ps5_hw_open(ctx, &hw) != 0) {
            int delay = k_backoff_sec[backoff_idx];
            if (backoff_idx < 3) backoff_idx++;
            pthread_mutex_lock(&ctx->state_lock);
            ctx->backoff_sec = delay;
            pthread_mutex_unlock(&ctx->state_lock);
            LOG_INFO("CAPTURE", "Auto-reopen backoff: retrying in %d s", delay);
            interruptible_sleep_sec(ctx, delay);
            continue;
        }

        uint64_t opened_at_us = monotonic_now_us();

        /* Active frame reading loop */
        while (ctx->running) {
            if (!should_hw_capture_run(ctx, &idle_code, &idle_reason)) {
                break;
            }
            if (!atomic_load(&g_ra_granted) || atomic_load(&g_ra_revoked)) {
                LOG_INFO("CAPTURE", "Profile 180 revoked (title transition); scheduling auto-reopen");
                set_status(ctx, CAPTURE_STATUS_REOPENING, k_backoff_sec[0],
                           "سحب النظام بروفايل 180 عند تشغيل/إغلاق لعبة؛ جاري إعادة الفتح تلقائياً");
                break;
            }

            uint8_t desc[0x70];
            memset(desc, 0, sizeof(desc));
            write_u64_le(desc, 0, sizeof(desc));

            int rc = hw.av_read_video(hw.handle, frame_buf, read_cap, desc, 1);
            if (rc == AVCAP2_RC_AGAIN || rc == 0) {
                usleep(4000u);
                continue;
            }
            if (rc < 0 || (size_t)rc > read_cap) {
                LOG_WARN("CAPTURE", "sceAvcap2ReadVideo rc=0x%08x; reopening", (unsigned)rc);
                set_status(ctx, CAPTURE_STATUS_REOPENING, k_backoff_sec[backoff_idx],
                           "انقطع بث الهاردوير؛ جاري إعادة الفتح تلقائياً");
                break;
            }

            /* Descriptor w3 upper 32-bit (offset 0x1c) == 1 indicates IDR picture */
            uint32_t pic_type = 0;
            memcpy(&pic_type, desc + 0x1c, sizeof(pic_type));
            uint64_t now_us = monotonic_now_us();

            (void)capture_push_h264_frame(ctx, frame_buf, (size_t)rc, now_us, pic_type == 1u);

            /* Reset exponential backoff once stream runs stably for >2 seconds */
            if (backoff_idx > 0 && (now_us - opened_at_us) > 2000000ULL) {
                backoff_idx = 0;
            }
        }

        /* Guarantee immediate clean release of Avcap2 + profile 180 on exit/reopen */
        ps5_hw_close(&hw);

        if (ctx->running && should_hw_capture_run(ctx, &idle_code, &idle_reason)) {
            int delay = k_backoff_sec[backoff_idx];
            if (backoff_idx < 3) backoff_idx++;
            pthread_mutex_lock(&ctx->state_lock);
            ctx->backoff_sec = delay;
            pthread_mutex_unlock(&ctx->state_lock);
            interruptible_sleep_sec(ctx, delay);
        }
    }

    ps5_hw_close(&hw);
    free(frame_buf);
    LOG_INFO("CAPTURE", "PS5 hardware capture thread exited cleanly (profile 180 released)");
    return NULL;
}

#else
/* =========================================================================
 * Host Linux Standby Capture Thread (frames pushed via capture_push_h264_frame)
 * ========================================================================= */
static void *capture_thread_main(void *arg) {
    capture_ctx_t *ctx = (capture_ctx_t *)arg;
    while (ctx->running) {
        pthread_mutex_lock(&ctx->state_lock);
        bool enabled = ctx->cfg.capture_enabled && (ctx->cfg.capture_mode != CAPTURE_MODE_OFF);
        bool games = ctx->games_present;
        pthread_mutex_unlock(&ctx->state_lock);

        if (!enabled) {
            set_status(ctx, CAPTURE_STATUS_DISABLED, 0, "التصوير متوقف من الإعدادات");
        } else if (!games) {
            set_status(ctx, CAPTURE_STATUS_PAUSED_NO_GAMES, 0, "بانتظار اكتشاف ألعاب Playden");
        } else {
            set_status(ctx, CAPTURE_STATUS_ACTIVE, 0, "وضع المضيف التجريبي (Host Ring Buffer جاهز)");
        }
        usleep(100000u);
    }
    return NULL;
}
#endif

/* =========================================================================
 * Public Capture Engine API
 * ========================================================================= */
capture_ctx_t *capture_create(const playden_paths_t *paths,
                              const playden_config_t *cfg,
                              capture_saved_cb_t on_saved,
                              void *cb_user_data) {
    if (!paths || !cfg) return NULL;

    capture_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;

    ctx->paths = *paths;
    ctx->cfg = *cfg;
    ctx->on_saved = on_saved;
    ctx->cb_user_data = cb_user_data;

    ctx->max_bytes = CAPTURE_RING_MAX_BYTES;
    ctx->max_span_us = 18ULL * 1000000ULL; /* 15s + 3s headroom for 1.5s post-delay */
    ctx->width = CAPTURE_DEFAULT_WIDTH;
    ctx->height = CAPTURE_DEFAULT_HEIGHT;
    ctx->fps = CAPTURE_DEFAULT_FPS;
    ctx->post_delay_ms = CAPTURE_POST_DELAY_MS;
    ctx->games_present = true;
    ctx->status_code = CAPTURE_STATUS_DISABLED;
    snprintf(ctx->status_reason, sizeof(ctx->status_reason), "لم يبدأ بعد");

    if (pthread_mutex_init(&ctx->ring_lock, NULL) != 0) {
        free(ctx);
        return NULL;
    }
    if (pthread_mutex_init(&ctx->job_lock, NULL) != 0) {
        pthread_mutex_destroy(&ctx->ring_lock);
        free(ctx);
        return NULL;
    }
    if (pthread_mutex_init(&ctx->state_lock, NULL) != 0) {
        pthread_mutex_destroy(&ctx->job_lock);
        pthread_mutex_destroy(&ctx->ring_lock);
        free(ctx);
        return NULL;
    }
    if (pthread_cond_init(&ctx->job_cond, NULL) != 0 ||
        pthread_cond_init(&ctx->job_idle_cond, NULL) != 0) {
        pthread_cond_destroy(&ctx->job_cond);
        pthread_cond_destroy(&ctx->job_idle_cond);
        pthread_mutex_destroy(&ctx->state_lock);
        pthread_mutex_destroy(&ctx->job_lock);
        pthread_mutex_destroy(&ctx->ring_lock);
        free(ctx);
        return NULL;
    }

    return ctx;
}

void capture_destroy(capture_ctx_t *ctx) {
    if (!ctx) return;
    capture_stop(ctx);

    pthread_mutex_lock(&ctx->ring_lock);
    ring_clear_locked(ctx);
    free(ctx->cached_sps);
    free(ctx->cached_pps);
    ctx->cached_sps = NULL;
    ctx->cached_pps = NULL;
    pthread_mutex_unlock(&ctx->ring_lock);

    pthread_cond_destroy(&ctx->job_idle_cond);
    pthread_cond_destroy(&ctx->job_cond);
    pthread_mutex_destroy(&ctx->state_lock);
    pthread_mutex_destroy(&ctx->job_lock);
    pthread_mutex_destroy(&ctx->ring_lock);
    free(ctx);
}

int capture_start(capture_ctx_t *ctx) {
    if (!ctx) return -1;
    if (ctx->threads_started) return 0;

    ctx->running = 1;
    if (pthread_create(&ctx->job_thread, NULL, job_worker_main, ctx) != 0) {
        ctx->running = 0;
        LOG_ERROR("CAPTURE", "Failed starting capture job worker thread");
        return -1;
    }
    if (pthread_create(&ctx->capture_thread, NULL, capture_thread_main, ctx) != 0) {
        ctx->running = 0;
        pthread_mutex_lock(&ctx->job_lock);
        pthread_cond_broadcast(&ctx->job_cond);
        pthread_mutex_unlock(&ctx->job_lock);
        pthread_join(ctx->job_thread, NULL);
        LOG_ERROR("CAPTURE", "Failed starting capture thread");
        return -1;
    }
    ctx->threads_started = true;
    return 0;
}

void capture_stop(capture_ctx_t *ctx) {
    if (!ctx || !ctx->threads_started) return;

    ctx->running = 0;

    pthread_mutex_lock(&ctx->state_lock);
    ctx->config_dirty = true;
    pthread_mutex_unlock(&ctx->state_lock);

    pthread_mutex_lock(&ctx->job_lock);
    pthread_cond_broadcast(&ctx->job_cond);
    pthread_mutex_unlock(&ctx->job_lock);

    (void)pthread_join(ctx->capture_thread, NULL);
    (void)pthread_join(ctx->job_thread, NULL);
    ctx->threads_started = false;
}

void capture_apply_config(capture_ctx_t *ctx, const playden_config_t *cfg) {
    if (!ctx || !cfg) return;
    pthread_mutex_lock(&ctx->state_lock);
    ctx->cfg = *cfg;
    ctx->config_dirty = true;
    pthread_mutex_unlock(&ctx->state_lock);
}

void capture_set_games_present(capture_ctx_t *ctx, bool has_installed_games) {
    if (!ctx) return;
    pthread_mutex_lock(&ctx->state_lock);
    if (ctx->games_present != has_installed_games) {
        ctx->games_present = has_installed_games;
        ctx->config_dirty = true;
    }
    pthread_mutex_unlock(&ctx->state_lock);
}

void capture_set_post_delay_ms(capture_ctx_t *ctx, uint32_t delay_ms) {
    if (!ctx) return;
    pthread_mutex_lock(&ctx->job_lock);
    ctx->post_delay_ms = delay_ms;
    pthread_mutex_unlock(&ctx->job_lock);
}

int capture_trigger_trophy(capture_ctx_t *ctx,
                           const char *app_id,
                           const char *api_name,
                           trophy_grade_t grade,
                           bool is_platinum) {
    if (!ctx || !app_id || app_id[0] == '\0' || !api_name || api_name[0] == '\0') {
        return -1;
    }

    pthread_mutex_lock(&ctx->state_lock);
    bool enabled = ctx->cfg.capture_enabled;
    capture_mode_t mode = ctx->cfg.capture_mode;
    int cfg_dur = (ctx->cfg.clip_duration_sec == 10) ? 10 : 15;
    pthread_mutex_unlock(&ctx->state_lock);

    if (!enabled || mode == CAPTURE_MODE_OFF) {
        return 0;
    }

    bool screenshot_only = false;
    int duration_sec = cfg_dur;

    switch (mode) {
        case CAPTURE_MODE_VIDEO_15S:
            duration_sec = 15;
            screenshot_only = false;
            break;
        case CAPTURE_MODE_VIDEO_10S:
            duration_sec = 10;
            screenshot_only = false;
            break;
        case CAPTURE_MODE_SCREENSHOT_ONLY:
            duration_sec = 1;
            screenshot_only = true;
            break;
        case CAPTURE_MODE_GOLD_PLAT_ONLY:
            if (is_platinum || grade == TROPHY_GRADE_GOLD || grade == TROPHY_GRADE_PLATINUM) {
                duration_sec = cfg_dur;
                screenshot_only = false;
            } else {
                /* Bronze & Silver get lightweight single-IDR snapshot */
                duration_sec = 1;
                screenshot_only = true;
            }
            break;
        case CAPTURE_MODE_OFF:
        default:
            return 0;
    }

    char safe_api[256];
    sanitize_api_filename(api_name, safe_api, sizeof(safe_api));

    capture_job_t job;
    memset(&job, 0, sizeof(job));
    snprintf(job.app_id, sizeof(job.app_id), "%s", app_id);
    snprintf(job.api_name, sizeof(job.api_name), "%s", api_name);
    snprintf(job.clip_filename, sizeof(job.clip_filename), "%s.mp4", safe_api);
    if (snprintf(job.out_path, sizeof(job.out_path), "%s/%s/captures/%s",
                 ctx->paths.games_dir, app_id, job.clip_filename) >= (int)sizeof(job.out_path)) {
        return -1;
    }
    job.duration_sec = duration_sec;
    job.screenshot_only = screenshot_only;
    job.is_platinum = is_platinum;

    pthread_mutex_lock(&ctx->job_lock);
    if (ctx->job_count >= CAPTURE_JOB_QUEUE_MAX) {
        pthread_mutex_unlock(&ctx->job_lock);
        LOG_WARN("CAPTURE", "Capture job queue full (%d); dropping %s/%s",
                 CAPTURE_JOB_QUEUE_MAX, app_id, api_name);
        return -1;
    }

    job.ready_at_us = monotonic_now_us() + (uint64_t)ctx->post_delay_ms * 1000ULL;
    size_t tail = (ctx->job_head + ctx->job_count) % CAPTURE_JOB_QUEUE_MAX;
    ctx->jobs[tail] = job;
    ctx->job_count++;
    pthread_cond_signal(&ctx->job_cond);
    pthread_mutex_unlock(&ctx->job_lock);

    return 0;
}

void capture_wait_jobs_idle(capture_ctx_t *ctx, uint32_t timeout_ms) {
    if (!ctx) return;
    uint64_t deadline = monotonic_now_us() + (uint64_t)timeout_ms * 1000ULL;
    pthread_mutex_lock(&ctx->job_lock);
    while (ctx->job_count > 0 || ctx->job_active) {
        if (monotonic_now_us() >= deadline) break;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50000000L; /* 50 ms */
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        (void)pthread_cond_timedwait(&ctx->job_idle_cond, &ctx->job_lock, &ts);
    }
    pthread_mutex_unlock(&ctx->job_lock);
}

void capture_get_status(capture_ctx_t *ctx, capture_status_t *out) {
    if (!ctx || !out) return;
    memset(out, 0, sizeof(*out));

    pthread_mutex_lock(&ctx->state_lock);
    out->code = ctx->status_code;
    out->code_name = capture_status_code_name(ctx->status_code);
    snprintf(out->reason, sizeof(out->reason), "%s", ctx->status_reason);
    out->is_120hz_output = ctx->is_120hz;
    out->video_out_mode = ctx->video_out_mode;
    out->fw_version = ctx->fw_version;
    out->total_frames_captured = ctx->total_frames;
    out->total_clips_saved = ctx->total_clips;
    out->backoff_sec = ctx->backoff_sec;
    pthread_mutex_unlock(&ctx->state_lock);

    pthread_mutex_lock(&ctx->ring_lock);
    out->ring_bytes_used = ctx->bytes_used;
    out->ring_frame_count = ctx->count;
    if (ctx->count >= 2) {
        uint64_t t0 = ctx->slots[ctx->head].pts_us;
        uint64_t t1 = ctx->slots[(ctx->head + ctx->count - 1u) % CAPTURE_RING_MAX_FRAMES].pts_us;
        out->ring_duration_sec = (t1 > t0) ? ((double)(t1 - t0) / 1000000.0) : 0.0;
    }
    pthread_mutex_unlock(&ctx->ring_lock);

    pthread_mutex_lock(&ctx->job_lock);
    out->pending_jobs = (int)ctx->job_count + (ctx->job_active ? 1 : 0);
    pthread_mutex_unlock(&ctx->job_lock);
}
