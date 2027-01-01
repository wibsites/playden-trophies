#include "test_framework.h"

#include "capture_avcap.h"
#include "config.h"
#include "logger.h"

/* Isolate third-party minimp4.h declarations from -Werror */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#endif
#include "minimp4.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* =========================================================================
 * Valid H.264 Baseline Profile Annex-B NAL Units (1920x1080)
 * Syntactically valid Exp-Golomb bitstreams verified by minimp4 transcode_nalu:
 *   - SPS (NAL type 7, 0x67): profile_idc=66, level=40, sps_id=0, 1920x1080
 *   - PPS (NAL type 8, 0x68): pps_id=0, sps_id=0, CAVLC
 *   - IDR (NAL type 5, 0x65): first_mb_in_slice=0, slice_type=7(I), pps_id=0
 *   - P   (NAL type 1, 0x41): first_mb_in_slice=0, slice_type=5(P), pps_id=0
 * ========================================================================= */

/* 4-byte start code + SPS (1920x1080 Baseline) */
static const uint8_t k_nal_sps_4sc[] = {
    0x00, 0x00, 0x00, 0x01,
    0x67, 0x42, 0xc0, 0x28, 0xd9, 0x00, 0x78, 0x02, 0x27, 0xe5, 0x84, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0xf0, 0x3c, 0x60, 0xc6, 0x58
};

/* 3-byte start code + PPS (tests 00 00 01 Annex-B parsing explicitly!) */
static const uint8_t k_nal_pps_3sc[] = {
    0x00, 0x00, 0x01,
    0x68, 0xce, 0x3c, 0x80
};

/* 4-byte start code + IDR slice (first_mb=0 -> bit 1, slice_type=7 -> 0001000, pps_id=0 -> 1) */
static const uint8_t k_nal_idr_4sc[] = {
    0x00, 0x00, 0x00, 0x01,
    0x65, 0x88, 0x84, 0x00, 0x33, 0xff, 0xfe, 0xf6, 0xf0, 0xaa, 0x55, 0x80
};

/* 3-byte start code + P slice (first_mb=0 -> bit 1, slice_type=5 -> 00110, pps_id=0 -> 1) */
static const uint8_t k_nal_p_3sc[] = {
    0x00, 0x00, 0x01,
    0x41, 0x9a, 0x24, 0x6c, 0x40, 0x11, 0x22, 0x33, 0x80
};

typedef struct {
    const uint8_t *buf;
    size_t size;
} mem_reader_t;

static int mem_read_cb(int64_t offset, void *buffer, size_t size, void *token) {
    mem_reader_t *r = (mem_reader_t *)token;
    if (!r || offset < 0 || (size_t)offset + size > r->size) return 1;
    memcpy(buffer, r->buf + (size_t)offset, size);
    return 0;
}

static uint8_t *load_file_bytes(const char *path, size_t *out_size) {
    *out_size = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long len = ftell(f);
    if (len <= 0) {
        fclose(f);
        return NULL;
    }
    (void)fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)len);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)len, f);
    fclose(f);
    if (got != (size_t)len) {
        free(buf);
        return NULL;
    }
    *out_size = got;
    return buf;
}

static int rm_rf_dir(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return unlink(path);
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[PLAYDEN_PATH_MAX];
        snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        (void)rm_rf_dir(child);
    }
    closedir(d);
    return rmdir(path);
}

static void make_sandbox(char *out, size_t out_size) {
    snprintf(out, out_size, "/tmp/playden_mp4_test_XXXXXX");
    if (!mkdtemp(out)) {
        snprintf(out, out_size, "./tests/tmp_g3_XXXXXX");
        (void)playden_mkdir_p("./tests", 0755);
        if (!mkdtemp(out)) exit(2);
    }
}

typedef struct {
    pthread_mutex_t lock;
    int count;
    char api_names[8][256];
    char clip_files[8][280];
    bool screenshot_flags[8];
    bool platinum_flags[8];
} saved_events_t;

static void on_clip_saved_test(const char *app_id,
                               const char *api_name,
                               const char *clip_filename,
                               bool is_screenshot_only,
                               bool is_platinum,
                               void *user_data) {
    (void)app_id;
    saved_events_t *ev = (saved_events_t *)user_data;
    pthread_mutex_lock(&ev->lock);
    if (ev->count < 8) {
        int idx = ev->count++;
        snprintf(ev->api_names[idx], sizeof(ev->api_names[idx]), "%s", api_name);
        snprintf(ev->clip_files[idx], sizeof(ev->clip_files[idx]), "%s", clip_filename);
        ev->screenshot_flags[idx] = is_screenshot_only;
        ev->platinum_flags[idx] = is_platinum;
    }
    pthread_mutex_unlock(&ev->lock);
}

/* =========================================================================
 * Test 1: FW 14.23 Avcap2 Struct Layout (+8 / 0x2e8), Fallback (0x2e0),
 *         and 64-bit Bitrate Budget Overflow Prevention (no 0x80c78000)
 * ========================================================================= */
static void test_avcap2_fw1423_config_layout(void) {
    uint8_t cfg[AVCAP2_RECORD_MAX_CAPACITY];

    /* FW 14.23 (0x14230000) -> 0x2e8 bytes (+8 shift) */
    size_t sz = capture_build_avcap2_config(cfg, sizeof(cfg), 0x14230000u, -1,
                                            0x138u, 180u, 8000000ULL, 10000000ULL, 60u);
    TEST_ASSERT_EQ_INT(0x2e8, (int)sz);

    uint64_t hdr0 = 0, hdr_b8 = 0;
    uint32_t avg = 0, peak = 0, bpf = 0, mode = 0, res_id = 0;
    memcpy(&hdr0, cfg + 0x00, 8);
    memcpy(&hdr_b8, cfg + 0xb8, 8);
    memcpy(&res_id, cfg + 0x28, 4);
    memcpy(&avg, cfg + 0xc8, 4);
    memcpy(&peak, cfg + 0xcc, 4);
    memcpy(&bpf, cfg + 0xd0, 4);
    memcpy(&mode, cfg + 0x2a8, 4); /* 0x2a0 + 8 */

    TEST_ASSERT_EQ_INT(0x2e8, (long long)hdr0);
    TEST_ASSERT_EQ_INT(0x0e8, (long long)hdr_b8);
    TEST_ASSERT_EQ_INT(180, (int)res_id);
    TEST_ASSERT_EQ_INT(8000000, (int)avg);
    TEST_ASSERT_EQ_INT(10000000, (int)peak);
    /* 10,000,000 * 1001 = 10,010,000,000 (overflows uint32_t!); / 60,000 = 166833 */
    TEST_ASSERT_EQ_INT(166833, (int)bpf);
    TEST_ASSERT_EQ_INT(0x138, (int)mode);

    /* Explicit fallback shift = 0 -> 0x2e0 bytes, mode at 0x2a0 */
    size_t sz_fb = capture_build_avcap2_config(cfg, sizeof(cfg), 0x14230000u, 0,
                                               0x138u, 180u, 8000000ULL, 10000000ULL, 60u);
    TEST_ASSERT_EQ_INT(0x2e0, (int)sz_fb);
    memcpy(&mode, cfg + 0x2a0, 4);
    TEST_ASSERT_EQ_INT(0x138, (int)mode);
}

/* =========================================================================
 * Test 2: Ring Buffer Wraparound, External SPS/PPS Cache & Auto-Injection,
 *         IDR Mid-Stream Cut, and Real MP4D_open Demux Verification (1x Timing)
 * ========================================================================= */
static void test_ring_wraparound_sps_pps_injection_and_mp4d_demux(void) {
    char root[PLAYDEN_PATH_MAX];
    make_sandbox(root, sizeof(root));

    playden_paths_t paths;
    TEST_ASSERT_EQ_INT(0, playden_paths_init(&paths, root));
    TEST_ASSERT_EQ_INT(0, logger_init(paths.log_path, PLAYDEN_LOG_MAX_BYTES));

    playden_config_t cfg;
    config_set_defaults(&cfg);
    cfg.capture_mode = CAPTURE_MODE_VIDEO_10S;
    cfg.clip_duration_sec = 10;
    cfg.capture_enabled = true;

    saved_events_t ev;
    memset(&ev, 0, sizeof(ev));
    pthread_mutex_init(&ev.lock, NULL);

    capture_ctx_t *ctx = capture_create(&paths, &cfg, on_clip_saved_test, &ev);
    TEST_ASSERT(ctx != NULL);
    capture_set_post_delay_ms(ctx, 20u); /* fast deterministic test delay */
    TEST_ASSERT_EQ_INT(0, capture_start(ctx));

    /* Feed SPS (4-byte SC) and PPS (3-byte SC) ONLY ONCE at t=0,
     * then push 25 seconds of 60fps frames (1500 frames > CAPTURE_RING_MAX_FRAMES=1200)
     * WITHOUT SPS/PPS in later frames to force full Ring Buffer wraparound! */
    uint8_t init_headers[sizeof(k_nal_sps_4sc) + sizeof(k_nal_pps_3sc)];
    memcpy(init_headers, k_nal_sps_4sc, sizeof(k_nal_sps_4sc));
    memcpy(init_headers + sizeof(k_nal_sps_4sc), k_nal_pps_3sc, sizeof(k_nal_pps_3sc));
    TEST_ASSERT_EQ_INT(0, capture_push_h264_frame(ctx, init_headers, sizeof(init_headers), 1000000ULL, false));

    /* 1500 frames at 60 fps (~16667 us/frame), IDR every 60 frames (1 second) */
    const uint64_t frame_step_us = 16667ULL;
    for (int f = 0; f < 1500; f++) {
        uint64_t pts_us = 1000000ULL + (uint64_t)f * frame_step_us;
        if (f % 60 == 0) {
            TEST_ASSERT_EQ_INT(0, capture_push_h264_frame(ctx, k_nal_idr_4sc, sizeof(k_nal_idr_4sc), pts_us, false));
        } else {
            TEST_ASSERT_EQ_INT(0, capture_push_h264_frame(ctx, k_nal_p_3sc, sizeof(k_nal_p_3sc), pts_us, false));
        }
    }

    /* Trigger 10s video clip capture */
    TEST_ASSERT_EQ_INT(0, capture_trigger_trophy(ctx, "1245620", "ACH_WRAP", TROPHY_GRADE_GOLD, false));
    capture_wait_jobs_idle(ctx, 5000u);

    TEST_ASSERT_EQ_INT(1, ev.count);
    TEST_ASSERT_EQ_STR("ACH_WRAP", ev.api_names[0]);
    TEST_ASSERT_EQ_STR("ACH_WRAP.mp4", ev.clip_files[0]);
    TEST_ASSERT(!ev.screenshot_flags[0]);

    /* Verify no leftover .tmp file exists (atomic rename succeeded) */
    char mp4_path[PLAYDEN_PATH_MAX];
    char tmp_path[PLAYDEN_PATH_MAX + 8];
    snprintf(mp4_path, sizeof(mp4_path), "%s/1245620/captures/ACH_WRAP.mp4", paths.games_dir);
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", mp4_path);
    struct stat st;
    TEST_ASSERT_EQ_INT(0, stat(mp4_path, &st));
    TEST_ASSERT(st.st_size > 1024);
    TEST_ASSERT(stat(tmp_path, &st) != 0);

    /* REAL DEMUX VERIFICATION via minimp4's MP4D_open! */
    size_t file_size = 0;
    uint8_t *mp4_bytes = load_file_bytes(mp4_path, &file_size);
    TEST_ASSERT(mp4_bytes != NULL);

    mem_reader_t reader = { mp4_bytes, file_size };
    MP4D_demux_t demux;
    memset(&demux, 0, sizeof(demux));
    TEST_ASSERT_EQ_INT(1, MP4D_open(&demux, mem_read_cb, &reader, (int64_t)file_size));

    /* Verify 1 video track, valid SPS + PPS injected into avcC DSI, >= 600 frames (~10s @ 60fps),
     * first sample is a sync (IDR) frame, and duration matches ~10.0s real-time 1x speed! */
    TEST_ASSERT_EQ_INT(1, (int)demux.track_count);
    TEST_ASSERT_EQ_INT(90000, (int)demux.track[0].timescale);

    int sps_bytes = 0, pps_bytes = 0;
    const void *sps_ptr = MP4D_read_sps(&demux, 0, 0, &sps_bytes);
    const void *pps_ptr = MP4D_read_pps(&demux, 0, 0, &pps_bytes);
    TEST_ASSERT(sps_ptr != NULL && sps_bytes > 4);
    TEST_ASSERT(pps_ptr != NULL && pps_bytes > 2);

    unsigned sample_count = demux.track[0].sample_count;
    /* 10s requested with 1s GOP -> cut at IDR <= cutoff yields ~600..660 frames */
    TEST_ASSERT(sample_count >= 600u && sample_count <= 670u);

    unsigned frame_bytes = 0, dts = 0, pts = 0, dur = 0;
    int is_sync = 0;
    (void)MP4D_frame_offset(&demux, 0, 0, &frame_bytes, &dts, &pts, &dur, &is_sync);
    TEST_ASSERT(frame_bytes > 0);
    TEST_ASSERT_EQ_INT(1, is_sync); /* First frame MUST be an IDR sync sample */
    TEST_ASSERT(dur >= 1490u && dur <= 1510u); /* 16667 us * 90000 / 1e6 = 1500 ticks */

    /* Verify total movie duration in seconds is ~10.0..11.2s (1x speed, NOT sped up) */
    double dur_sec = (demux.timescale > 0)
                         ? ((double)demux.duration_lo / (double)demux.timescale)
                         : 0.0;
    TEST_ASSERT(dur_sec >= 9.9 && dur_sec <= 11.5);

    MP4D_close(&demux);
    free(mp4_bytes);

    capture_destroy(ctx);
    pthread_mutex_destroy(&ev.lock);
    logger_shutdown();
    (void)rm_rf_dir(root);
}

/* =========================================================================
 * Test 3: Simultaneous Trophy + Platinum Queue, Screenshot-Only Mode,
 *         Gold/Platinum Mode Split, and capture_get_status()
 * ========================================================================= */
static void test_simultaneous_queue_screenshot_only_and_modes(void) {
    char root[PLAYDEN_PATH_MAX];
    make_sandbox(root, sizeof(root));

    playden_paths_t paths;
    TEST_ASSERT_EQ_INT(0, playden_paths_init(&paths, root));
    TEST_ASSERT_EQ_INT(0, logger_init(paths.log_path, PLAYDEN_LOG_MAX_BYTES));

    playden_config_t cfg;
    config_set_defaults(&cfg);
    cfg.capture_mode = CAPTURE_MODE_GOLD_PLAT_ONLY;
    cfg.clip_duration_sec = 10;
    cfg.capture_enabled = true;

    saved_events_t ev;
    memset(&ev, 0, sizeof(ev));
    pthread_mutex_init(&ev.lock, NULL);

    capture_ctx_t *ctx = capture_create(&paths, &cfg, on_clip_saved_test, &ev);
    TEST_ASSERT(ctx != NULL);
    capture_set_post_delay_ms(ctx, 20u);
    TEST_ASSERT_EQ_INT(0, capture_start(ctx));

    /* Feed SPS/PPS + 3 seconds of 60fps frames (180 frames, 3 IDRs) */
    TEST_ASSERT_EQ_INT(0, capture_push_h264_frame(ctx, k_nal_sps_4sc, sizeof(k_nal_sps_4sc), 2000000ULL, false));
    TEST_ASSERT_EQ_INT(0, capture_push_h264_frame(ctx, k_nal_pps_3sc, sizeof(k_nal_pps_3sc), 2000000ULL, false));
    for (int f = 0; f < 180; f++) {
        uint64_t pts = 2000000ULL + (uint64_t)f * 16667ULL;
        const uint8_t *nal = (f % 60 == 0) ? k_nal_idr_4sc : k_nal_p_3sc;
        size_t nlen = (f % 60 == 0) ? sizeof(k_nal_idr_4sc) : sizeof(k_nal_p_3sc);
        TEST_ASSERT_EQ_INT(0, capture_push_h264_frame(ctx, nal, nlen, pts, false));
    }

    /* Fire Bronze + Gold + Platinum at the EXACT same instant (simultaneous queue stress) */
    TEST_ASSERT_EQ_INT(0, capture_trigger_trophy(ctx, "88001", "ACH_BRONZE", TROPHY_GRADE_BRONZE, false));
    TEST_ASSERT_EQ_INT(0, capture_trigger_trophy(ctx, "88001", "ACH_GOLD", TROPHY_GRADE_GOLD, false));
    TEST_ASSERT_EQ_INT(0, capture_trigger_trophy(ctx, "88001", "__platinum__", TROPHY_GRADE_PLATINUM, true));

    capture_wait_jobs_idle(ctx, 5000u);

    TEST_ASSERT_EQ_INT(3, ev.count);
    /* Under GOLD_PLAT_ONLY: Bronze -> screenshot_only (1 IDR), Gold & Platinum -> full video */
    TEST_ASSERT_EQ_STR("ACH_BRONZE", ev.api_names[0]);
    TEST_ASSERT(ev.screenshot_flags[0]);
    TEST_ASSERT_EQ_STR("ACH_GOLD", ev.api_names[1]);
    TEST_ASSERT(!ev.screenshot_flags[1]);
    TEST_ASSERT_EQ_STR("__platinum__", ev.api_names[2]);
    TEST_ASSERT(!ev.screenshot_flags[2]);
    TEST_ASSERT(ev.platinum_flags[2]);

    /* Demux Bronze screenshot-only MP4 -> MUST contain exactly 1 sync IDR frame + valid SPS/PPS! */
    char bronze_path[PLAYDEN_PATH_MAX];
    snprintf(bronze_path, sizeof(bronze_path), "%s/88001/captures/ACH_BRONZE.mp4", paths.games_dir);
    size_t bsize = 0;
    uint8_t *bbytes = load_file_bytes(bronze_path, &bsize);
    TEST_ASSERT(bbytes != NULL && bsize > 200);

    mem_reader_t br = { bbytes, bsize };
    MP4D_demux_t bdemux;
    memset(&bdemux, 0, sizeof(bdemux));
    TEST_ASSERT_EQ_INT(1, MP4D_open(&bdemux, mem_read_cb, &br, (int64_t)bsize));
    TEST_ASSERT_EQ_INT(1, (int)bdemux.track_count);
    TEST_ASSERT_EQ_INT(1, (int)bdemux.track[0].sample_count);

    int sps_b = 0, pps_b = 0;
    TEST_ASSERT(MP4D_read_sps(&bdemux, 0, 0, &sps_b) != NULL && sps_b > 0);
    TEST_ASSERT(MP4D_read_pps(&bdemux, 0, 0, &pps_b) != NULL && pps_b > 0);
    MP4D_close(&bdemux);
    free(bbytes);

    /* Demux Platinum MP4 -> MUST contain full 180 frames */
    char plat_path[PLAYDEN_PATH_MAX];
    snprintf(plat_path, sizeof(plat_path), "%s/88001/captures/__platinum__.mp4", paths.games_dir);
    size_t psize = 0;
    uint8_t *pbytes = load_file_bytes(plat_path, &psize);
    TEST_ASSERT(pbytes != NULL);
    mem_reader_t pr = { pbytes, psize };
    MP4D_demux_t pdemux;
    memset(&pdemux, 0, sizeof(pdemux));
    TEST_ASSERT_EQ_INT(1, MP4D_open(&pdemux, mem_read_cb, &pr, (int64_t)psize));
    TEST_ASSERT_EQ_INT(180, (int)pdemux.track[0].sample_count);
    MP4D_close(&pdemux);
    free(pbytes);

    /* Switch mode to OFF -> status transitions to DISABLED and trigger cleanly skips */
    cfg.capture_mode = CAPTURE_MODE_OFF;
    capture_apply_config(ctx, &cfg);
    usleep(200000u);

    capture_status_t st;
    capture_get_status(ctx, &st);
    TEST_ASSERT_EQ_INT(CAPTURE_STATUS_DISABLED, st.code);
    TEST_ASSERT_EQ_STR("DISABLED", st.code_name);
    TEST_ASSERT_EQ_INT(3, (int)st.total_clips_saved);

    TEST_ASSERT_EQ_INT(0, capture_trigger_trophy(ctx, "88001", "ACH_SKIPPED", TROPHY_GRADE_GOLD, false));
    capture_wait_jobs_idle(ctx, 1000u);
    TEST_ASSERT_EQ_INT(3, ev.count); /* Still 3 */

    capture_destroy(ctx);
    pthread_mutex_destroy(&ev.lock);
    logger_shutdown();
    (void)rm_rf_dir(root);
}

int main(void) {
    RUN_TEST(test_avcap2_fw1423_config_layout);
    RUN_TEST(test_ring_wraparound_sps_pps_injection_and_mp4d_demux);
    RUN_TEST(test_simultaneous_queue_screenshot_only_and_modes);
    TEST_SUMMARY();
}
