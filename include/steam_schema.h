#ifndef PLAYDEN_STEAM_SCHEMA_H
#define PLAYDEN_STEAM_SCHEMA_H

#include "config.h"
#include "db.h"
#include "playden_trophies.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool ok;
    char app_id[64];
    char title[256];
    char target_settings_dir[PLAYDEN_PATH_MAX];
    bool written_to_game;
    bool schema_ready;
    int trophies_count;
    int icons_saved;
    char error_msg[256];
} steam_schema_result_t;

/* Method A: Fetch schema (l=arabic + l=english fallback), global rarity %,
 * and trophy icons from Steam Web API using runtime-loaded libSceHttp2/libSceSsl
 * on PS5 (zero DT_NEEDED additions). Writes both permanent archive and Playden's
 * steam_settings/achievements.json preserving original uid/gid & 0644/0755 modes. */
int steam_schema_fetch_from_steam(db_t *db,
                                  const playden_paths_t *paths,
                                  const playden_config_t *cfg,
                                  const char *app_id,
                                  const char *api_key_override,
                                  steam_schema_result_t *out);

/* Method B: Offline manual import from uploaded achievements.json or .zip bundle
 * (steam_settings.zip). Validates against Zip Slip, extracts icons, normalizes
 * gbe_fork achievements.json, preserves Playden uid/gid + .ptv-backup/, and
 * updates SQLite immediately. */
int steam_schema_import_file(db_t *db,
                             const playden_paths_t *paths,
                             const playden_config_t *cfg,
                             const char *app_id,
                             const char *uploaded_path,
                             steam_schema_result_t *out);

/* Check whether an installed game currently has a valid non-empty
 * steam_settings/achievements.json ready for gbe_fork trophy tracking. */
bool steam_schema_check_live_ready(const playden_config_t *cfg,
                                   const char *app_id,
                                   char *out_settings_dir,
                                   size_t out_dir_size);

/* Injectable HTTP GET callback for deterministic offline Linux host unit tests.
 * Must allocate *out_body via malloc() (caller frees) and set *out_len & *out_status. */
typedef int (*steam_http_get_hook_t)(const char *url,
                                     uint8_t **out_body,
                                     size_t *out_len,
                                     int *out_http_status,
                                     void *user_data);

void steam_schema_set_http_hook(steam_http_get_hook_t hook, void *user_data);

#ifdef __cplusplus
}
#endif

#endif /* PLAYDEN_STEAM_SCHEMA_H */
