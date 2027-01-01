#ifndef PLAYDEN_DB_H
#define PLAYDEN_DB_H

#include "playden_trophies.h"
#include <pthread.h>
#include <sqlite3.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    sqlite3 *handle;
    pthread_mutex_t lock;
    bool initialized;
    char path[PLAYDEN_PATH_MAX];
} db_t;

typedef struct {
    char app_id[64];
    char title[256];
    char cover_file[256];
    char status[16]; /* "installed" or "archived" */
    int total_count;
    int unlocked_count;
    int platinum_unlocked;
    int64_t platinum_at;
    int64_t last_updated_at;
    /* Derived counts computed on query for Sony-style Game Cards */
    int bronze_unlocked;
    int silver_unlocked;
    int gold_unlocked;
} db_game_t;

typedef struct {
    int64_t id;
    char app_id[64];
    char api_name[256];
    char name[256];
    char description[1024];
    int hidden;
    char icon_unlocked[256];
    char icon_locked[256];
    double rarity_pct;
    trophy_grade_t grade;
    int unlocked;
    int64_t unlocked_at;
    int notified;
    char clip_file[256];
    char thumb_file[256];
} db_trophy_t;

typedef struct {
    char api_name[256];
    char name[256];
    char description[1024];
    int hidden;
    char icon_unlocked[256];
    char icon_locked[256];
    double rarity_pct;
} db_trophy_schema_t;

typedef struct {
    bool newly_unlocked;
    bool should_notify;
    bool platinum_newly_unlocked;
    trophy_grade_t grade;
    double rarity_pct;
    int64_t unlocked_at;
    char app_id[64];
    char game_title[256];
    char api_name[256];
    char trophy_name[256];
    char trophy_desc[1024];
} db_unlock_result_t;

typedef struct {
    int level;
    int progress_pct;
    int total_points;
    int points_in_level;
    int points_for_next;
    int bronze_count;
    int silver_count;
    int gold_count;
    int platinum_count;
    int total_trophies;
    int total_games;
    int installed_games;
    int archived_games;
} db_profile_summary_t;

int db_open(db_t *db, const char *db_path);
void db_close(db_t *db);
int db_checkpoint(db_t *db);
int db_backup_to_file(db_t *db, const char *dst_path);
int db_validate_file(const char *db_path);

/* Grade and Sony Trophy Level math */
trophy_grade_t db_grade_from_rarity(double rarity_pct);
const char *db_grade_to_str(trophy_grade_t grade);
trophy_grade_t db_grade_from_str(const char *str);
void db_calc_sony_level(int bronze, int silver, int gold, int platinum,
                        db_profile_summary_t *out);

/* Game & schema operations */
int db_upsert_game(db_t *db, const char *app_id, const char *title,
                   const char *cover_file, const char *status);
int db_mark_missing_games_archived(db_t *db, const char *const *active_app_ids,
                                   size_t active_count);
int db_upsert_trophy_schema(db_t *db, const char *app_id,
                            const db_trophy_schema_t *entries, size_t count);

/* Returns 1 if game already has trophies in DB, 0 if not, -1 on error */
int db_game_has_trophies(db_t *db, const char *app_id);
/* Returns 1 if game already has at least one unlocked trophy in DB */
int db_game_has_unlocks(db_t *db, const char *app_id);

/* Unlock & capture updates */
int db_apply_unlock(db_t *db, const char *app_id, const char *api_name,
                    int64_t unlocked_at, bool silent_import,
                    db_unlock_result_t *out);
int db_mark_notified(db_t *db, const char *app_id, const char *api_name);
int db_set_trophy_capture(db_t *db, const char *app_id, const char *api_name,
                          const char *clip_file, const char *thumb_file);

/* Read queries (caller must free *out_games / *out_trophies) */
int db_get_profile_summary(db_t *db, db_profile_summary_t *out);
int db_list_games(db_t *db, db_game_t **out_games, size_t *out_count);
int db_get_game(db_t *db, const char *app_id, db_game_t *out_game);
int db_list_trophies(db_t *db, const char *app_id,
                     db_trophy_t **out_trophies, size_t *out_count);
int db_get_trophy(db_t *db, const char *app_id, const char *api_name,
                  db_trophy_t *out_trophy);

#ifdef __cplusplus
}
#endif

#endif /* PLAYDEN_DB_H */
