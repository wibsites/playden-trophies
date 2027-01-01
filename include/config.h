#ifndef PLAYDEN_CONFIG_H
#define PLAYDEN_CONFIG_H

#include "playden_trophies.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    capture_mode_t capture_mode;
    int clip_duration_sec;          /* 10 or 15 */
    bool capture_enabled;           /* quick capture toggle */
    bool auto_install_tile;         /* Media Tab shortcut PLDT00001 */
    int watcher_interval_ms;        /* default 1500 ms */
    char steam_api_key[128];        /* optional Steam Web API key */
    char scan_paths[PLAYDEN_MAX_SCAN_PATHS][PLAYDEN_PATH_MAX];
    size_t scan_path_count;
    /* Playden metadata & artwork roots (default to PS5 /data/playden/ & /data/homebrew) */
    char playden_runtime_dir[PLAYDEN_PATH_MAX];
    char playden_user_dir[PLAYDEN_PATH_MAX];
    char playden_art_dir[PLAYDEN_PATH_MAX];
    char homebrew_dir[PLAYDEN_PATH_MAX];
} playden_config_t;

/* Initialize persistent data paths and create directory hierarchy.
 * If data_dir is NULL, uses PLAYDEN_DEFAULT_DATA_DIR (/data/playden-trophies). */
int playden_paths_init(playden_paths_t *paths, const char *data_dir);

/* Create directory recursively (mkdir -p). Returns 0 on success. */
int playden_mkdir_p(const char *path, unsigned int mode);

/* Populate config with Sony-like defaults and Playden scan roots. */
void config_set_defaults(playden_config_t *cfg);

/* Load config.json (falls back to defaults and writes initial file if absent). */
int config_load(const char *config_path, playden_config_t *cfg);

/* Atomically persist config.json via temporary file + rename. */
int config_save(const char *config_path, const playden_config_t *cfg);

/* Capture mode string helpers */
const char *capture_mode_to_str(capture_mode_t mode);
capture_mode_t capture_mode_from_str(const char *str);

/* Ensure default trophy.wav exists in <data_dir>/sounds/trophy.wav */
int config_ensure_default_sound(const playden_paths_t *paths);

#ifdef __cplusplus
}
#endif

#endif /* PLAYDEN_CONFIG_H */
