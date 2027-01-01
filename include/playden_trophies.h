#ifndef PLAYDEN_TROPHIES_H
#define PLAYDEN_TROPHIES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Version & Platform Detection
 * ========================================================================= */
#ifndef PLAYDEN_TROPHIES_VERSION
#define PLAYDEN_TROPHIES_VERSION "1.1.0"
#endif

#if defined(__PROSPERO__) && !defined(PLAYDEN_PLATFORM_HOST)
#define PLAYDEN_PLATFORM_PS5 1
#else
#define PLAYDEN_PLATFORM_PS5 0
#endif

/* Process name used for SYS_thr_set_name and single-instance replacement.
 * Must stay <= 19 characters to fit FreeBSD struct kinfo_proc.ki_comm[20]. */
#define PLAYDEN_PROC_NAME "playden-trophies"

/* Media Tab Shortcut Title ID (written to /user/app/PLDT00001/sce_sys/) */
#define PLAYDEN_TITLE_ID "PLDT00001"

/* HTTP & WebSocket server port (bound on 0.0.0.0 so PS5 browser + phone QR work) */
#define PLAYDEN_HTTP_PORT 8190

/* =========================================================================
 * Persistent Storage Layout (never deleted when games are uninstalled)
 * ========================================================================= */
#define PLAYDEN_DEFAULT_DATA_DIR "/data/playden-trophies"
#define PLAYDEN_DB_FILENAME      "trophies.db"
#define PLAYDEN_CONFIG_FILENAME  "config.json"
#define PLAYDEN_LOG_FILENAME     "app.log"
#define PLAYDEN_LOG_MAX_BYTES    (2u * 1024u * 1024u) /* 2 MiB rotating log */
#define PLAYDEN_SOUNDS_SUBDIR    "sounds"
#define PLAYDEN_TROPHY_WAV_NAME  "trophy.wav"
#define PLAYDEN_GAMES_SUBDIR     "games"

/* Default Playden scan roots */
#define PLAYDEN_ROOT_BOTTLES     "/data/playden/games"
#define PLAYDEN_ROOT_DOWNLOADS   "/data/playden-games"
#define PLAYDEN_ROOT_IMPORTS     "/data/playden-import"

/* Default Playden metadata, artwork, and PS5 homebrew shortcut directories */
#define PLAYDEN_RUNTIME_STATE_DIR "/data/playden/runtime-state"
#define PLAYDEN_USER_DIR          "/data/playden/user"
#define PLAYDEN_ART_DIR           "/data/playden/art"
#define PLAYDEN_HOMEBREW_DIR      "/data/homebrew"

/* Watcher cadence */
#define PLAYDEN_WATCHER_INTERVAL_MS 1500

/* Path buffer limits */
#define PLAYDEN_PATH_MAX   1024
#define PLAYDEN_MAX_SCAN_PATHS 16

/* =========================================================================
 * Trophy Grades & Sony Level Scoring
 * ========================================================================= */
typedef enum {
    TROPHY_GRADE_BRONZE   = 0,
    TROPHY_GRADE_SILVER   = 1,
    TROPHY_GRADE_GOLD     = 2,
    TROPHY_GRADE_PLATINUM = 3
} trophy_grade_t;

#define TROPHY_POINTS_BRONZE   15
#define TROPHY_POINTS_SILVER   30
#define TROPHY_POINTS_GOLD     90
#define TROPHY_POINTS_PLATINUM 300

/* =========================================================================
 * Capture Modes (matching Sony PS5 Trophy Capture settings)
 * ========================================================================= */
typedef enum {
    CAPTURE_MODE_VIDEO_15S       = 0, /* 15s MP4 clip + thumbnail for all trophies */
    CAPTURE_MODE_VIDEO_10S       = 1, /* 10s MP4 clip + thumbnail for all trophies */
    CAPTURE_MODE_SCREENSHOT_ONLY = 2, /* Single IDR frame snapshot for all trophies */
    CAPTURE_MODE_GOLD_PLAT_ONLY  = 3, /* Video clip for Gold & Platinum only */
    CAPTURE_MODE_OFF             = 4  /* Disable automatic capture */
} capture_mode_t;

typedef enum {
    AVCAP_STATE_STOPPED = 0,
    AVCAP_STATE_STARTING,
    AVCAP_STATE_ACTIVE,
    AVCAP_STATE_REOPENING,
    AVCAP_STATE_PAUSED_NO_GAMES,
    AVCAP_STATE_ERROR
} avcap_state_t;

/* =========================================================================
 * Shared Runtime Paths Context (overridable for Linux unit tests)
 * ========================================================================= */
typedef struct {
    char data_dir[PLAYDEN_PATH_MAX];
    char db_path[PLAYDEN_PATH_MAX];
    char config_path[PLAYDEN_PATH_MAX];
    char log_path[PLAYDEN_PATH_MAX];
    char sound_path[PLAYDEN_PATH_MAX];
    char games_dir[PLAYDEN_PATH_MAX];
} playden_paths_t;

#ifdef __cplusplus
}
#endif

#endif /* PLAYDEN_TROPHIES_H */
