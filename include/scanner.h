#ifndef PLAYDEN_SCANNER_H
#define PLAYDEN_SCANNER_H

#include "config.h"
#include "db.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SCANNER_MAX_DEPTH 6

typedef struct {
    char app_id[64];
    char title[256];
    char fake_title_id[32];
    char game_root[PLAYDEN_PATH_MAX];
    char dll_dir[PLAYDEN_PATH_MAX];
    char steam_settings_dir[PLAYDEN_PATH_MAX];
    char schema_json_path[PLAYDEN_PATH_MAX];
    char save_dir[PLAYDEN_PATH_MAX];
    char save_file_path[PLAYDEN_PATH_MAX]; /* achievements.json or achievements.ini */
    char cover_src_path[PLAYDEN_PATH_MAX];
    bool has_schema;
    bool has_save_file;
    bool is_ini_save;
} scanned_game_t;

typedef struct {
    scanned_game_t *games;
    size_t count;
    size_t capacity;
} scanner_result_t;

typedef struct {
    char root_path[PLAYDEN_PATH_MAX];
    bool exists;
    int games_found;
} scanner_root_status_t;

typedef struct {
    scanner_root_status_t roots[PLAYDEN_MAX_SCAN_PATHS];
    size_t root_count;
    int total_games_found;
    int games_with_schema;
    int games_with_saves;
} scanner_health_t;

/* Scan all configured Playden directories safely (lstat only, zero symlink
 * traversal, skips dosdevices/windows/ProgramData, max depth 6, ignores .orig)
 * and enrich titles & covers from Playden runtime-state, art/, and FAKE78* cards. */
int scanner_scan_all(const playden_config_t *cfg, scanner_result_t *out);
void scanner_result_free(scanner_result_t *res);

/* Find a single live installed game by app_id. Returns true if found. */
bool scanner_find_game_by_appid(const playden_config_t *cfg, const char *app_id,
                                scanned_game_t *out_game);

/* Returns true if title is empty, all digits, or "App <app_id>". */
bool scanner_is_placeholder_title(const char *title, const char *app_id);

/* Parse gbe_fork steam_settings/achievements.json schema array (or Steam wrapper).
 * Handles displayName & description as string or language object
 * (priority: "arabic" -> "english" -> first string value). */
int scanner_parse_schema_json(const char *schema_path,
                              db_trophy_schema_t **out_entries,
                              size_t *out_count);

/* Locate an achievement icon file relative to steam_settings/. */
bool scanner_resolve_icon_path(const char *steam_settings_dir,
                               const char *icon_ref,
                               char *out_path, size_t out_size);

/* Run path health diagnostic for Settings UI. */
int scanner_check_health(const playden_config_t *cfg, scanner_health_t *out,
                         scanner_result_t *optional_games);

#ifdef __cplusplus
}
#endif

#endif /* PLAYDEN_SCANNER_H */
