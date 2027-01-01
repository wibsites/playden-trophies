#ifndef PLAYDEN_ARCHIVER_H
#define PLAYDEN_ARCHIVER_H

#include "db.h"
#include "playden_trophies.h"
#include "scanner.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Archive a single discovered game (cover, icons, schema.json) permanently into
 * <data_dir>/games/<app_id>/ and upsert game + trophy schema into SQLite.
 * Existing archived assets are copied once and never lost if the game is uninstalled. */
int archiver_archive_game(db_t *db, const playden_paths_t *paths,
                          const scanned_game_t *game,
                          bool *out_was_new_game);

/* Sync all currently scanned games into permanent storage and transition any
 * uninstalled games in SQLite to status='archived' without deleting any files. */
int archiver_sync_all(db_t *db, const playden_paths_t *paths,
                      const scanner_result_t *scan,
                      int *out_newly_archived);

/* Copy file atomically (src -> dst.tmp -> rename). */
int archiver_copy_file(const char *src_path, const char *dst_path);

#ifdef __cplusplus
}
#endif

#endif /* PLAYDEN_ARCHIVER_H */
