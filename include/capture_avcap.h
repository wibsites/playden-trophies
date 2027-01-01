#ifndef PLAYDEN_CAPTURE_AVCAP_H
#define PLAYDEN_CAPTURE_AVCAP_H

#include "config.h"
#include "playden_trophies.h"
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CAPTURE_JOB_QUEUE_MAX   8
#define CAPTURE_DEFAULT_WIDTH   1920
#define CAPTURE_DEFAULT_HEIGHT  1080
#define CAPTURE_DEFAULT_FPS     60
#define CAPTURE_DEFAULT_BITRATE 8000000ULL  /* 8 Mbps (~15 MB per 15s clip) */
#define CAPTURE_PEAK_BITRATE    10000000ULL /* 10 Mbps peak */
#define CAPTURE_RING_MAX_BYTES  (16u * 1024u * 1024u)
#define CAPTURE_RING_MAX_FRAMES 1200u       /* 20s @ 60fps */
#define CAPTURE_POST_DELAY_MS   1500u       /* 1.5s post-unlock so PS5 toast appears in clip */

/* PS5 Avcap2 FW 14.23 / 13.40+ record sizing */
#define AVCAP2_RECORD_BASE_SIZE     0x2e0u
#define AVCAP2_RECORD_1340_SIZE     0x2e8u
#define AVCAP2_RECORD_MAX_CAPACITY  0x300u
#define AVCAP2_RESOURCE_PROFILE_180 180
#define AVCAP2_OUT_120HZ_BIT        0x40u

typedef enum {
    CAPTURE_STATUS_DISABLED = 0,
    CAPTURE_STATUS_PAUSED_NO_GAMES,
    CAPTURE_STATUS_STARTING,
    CAPTURE_STATUS_ACTIVE,
    CAPTURE_STATUS_REOPENING,
    CAPTURE_STATUS_PAUSED_120HZ,
    CAPTURE_STATUS_BUSY_PROFILE_180,
    CAPTURE_STATUS_ERROR
} capture_status_code_t;

typedef struct {
    capture_status_code_t code;
    const char *code_name;
    char reason[256];
    bool is_120hz_output;
    uint32_t video_out_mode;
    uint32_t fw_version;
    size_t ring_bytes_used;
    size_t ring_frame_count;
    double ring_duration_sec;
    uint64_t total_frames_captured;
    uint64_t total_clips_saved;
    int backoff_sec;
    int pending_jobs;
} capture_status_t;

/* Callback invoked on job thread after an MP4 clip/snapshot is atomically written */
typedef void (*capture_saved_cb_t)(const char *app_id,
                                   const char *api_name,
                                   const char *clip_filename,
                                   bool is_screenshot_only,
                                   bool is_platinum,
                                   void *user_data);

/* Opaque capture engine handle */
typedef struct capture_ctx capture_ctx_t;

/* Lifecycle */
capture_ctx_t *capture_create(const playden_paths_t *paths,
                              const playden_config_t *cfg,
                              capture_saved_cb_t on_saved,
                              void *cb_user_data);
void capture_destroy(capture_ctx_t *ctx);

/* Start / stop background capture & job worker threads.
 * Stop immediately tears down Avcap2 and releases ResourceArbitrator profile 180. */
int capture_start(capture_ctx_t *ctx);
void capture_stop(capture_ctx_t *ctx);

/* Live configuration updates from Settings or Watcher */
void capture_apply_config(capture_ctx_t *ctx, const playden_config_t *cfg);
void capture_set_games_present(capture_ctx_t *ctx, bool has_installed_games);
void capture_set_post_delay_ms(capture_ctx_t *ctx, uint32_t delay_ms);

/* Queue a trophy moment capture (non-blocking; processed on dedicated job thread).
 * Respects current capture_mode (15s, 10s, screenshot_only, gold_plat_only, off).
 * Returns 0 if queued (or cleanly skipped due to mode=off), -1 if queue full/invalid. */
int capture_trigger_trophy(capture_ctx_t *ctx,
                           const char *app_id,
                           const char *api_name,
                           trophy_grade_t grade,
                           bool is_platinum);

/* Query live diagnostic state for Settings UI */
void capture_get_status(capture_ctx_t *ctx, capture_status_t *out);
const char *capture_status_code_name(capture_status_code_t code);

/* =========================================================================
 * Testable / Portable Low-Level Helpers (H.264 Ring Buffer, MP4 Muxer,
 * and FW 14.23 Avcap2 Config Builder)
 * ========================================================================= */

/* Push a raw H.264 Annex-B access unit (or SPS/PPS header buffer) into the ring buffer.
 * Automatically parses 00 00 01 & 00 00 00 01 NAL units, caches latest SPS (type 7)
 * and PPS (type 8) outside the ring buffer, and tags IDR frames (type 5). */
int capture_push_h264_frame(capture_ctx_t *ctx,
                            const uint8_t *data,
                            size_t size,
                            uint64_t pts_us,
                            bool force_idr_hint);

/* Wait until all queued capture jobs finish draining (useful for graceful shutdown & tests). */
void capture_wait_jobs_idle(capture_ctx_t *ctx, uint32_t timeout_ms);

/* Build PS5 sceAvcap2OpenVideo configuration buffer for a given firmware version.
 * Uses +8 / 0x2e8 layout for FW >= 13.40 (including 14.23) when shift_override < 0,
 * or explicit shift (0 or 8) for fallback testing, and 64-bit bitrate calculations
 * preventing 32-bit overflow (error 0x80c78000).
 * Returns total record size written (0x2e8, 0x2e0, or 0x2c0), or 0 on error. */
size_t capture_build_avcap2_config(uint8_t *buf,
                                   size_t buf_cap,
                                   uint32_t fw_version,
                                   int shift_override,
                                   uint32_t video_out_mode,
                                   uint32_t resource_id,
                                   uint64_t avg_bps,
                                   uint64_t peak_bps,
                                   uint32_t fps);

#ifdef __cplusplus
}
#endif

#endif /* PLAYDEN_CAPTURE_AVCAP_H */
