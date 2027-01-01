#ifndef PLAYDEN_WATCHER_H
#define PLAYDEN_WATCHER_H

#include "config.h"
#include "db.h"
#include "scanner.h"
#include <pthread.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char app_id[64];
    char game_title[256];
    char api_name[256];
    char trophy_name[256];
    char trophy_desc[1024];
    trophy_grade_t grade;
    double rarity_pct;
    int64_t unlocked_at;
    bool is_platinum;
} watcher_event_t;

typedef void (*watcher_unlock_cb_t)(const watcher_event_t *ev, void *user_data);

typedef struct {
    char app_id[64];
    char save_file_path[PLAYDEN_PATH_MAX];
    char save_dir[PLAYDEN_PATH_MAX];
    bool is_ini;
    bool baseline_done;
    int64_t last_size;
    int64_t last_mtime;
} watcher_tracked_game_t;

typedef struct {
    db_t *db;
    const playden_paths_t *paths;
    playden_config_t *cfg;
    watcher_unlock_cb_t on_unlock;
    void *cb_user_data;

    watcher_tracked_game_t *tracked;
    size_t tracked_count;
    size_t tracked_cap;

    pthread_t thread;
    pthread_mutex_t lock;
    volatile int running;
    int installed_game_count;
    int64_t last_rescan_time;
} watcher_t;

int watcher_init(watcher_t *w, db_t *db, const playden_paths_t *paths,
                 playden_config_t *cfg, watcher_unlock_cb_t on_unlock,
                 void *user_data);
void watcher_destroy(watcher_t *w);

/* Scan Playden roots, archive games, and refresh tracked save list. */
int watcher_rescan(watcher_t *w);

/* Poll all tracked achievement save files once using size+mtime filtering.
 * Returns number of newly unlocked live events dispatched, or -1 on error. */
int watcher_poll_once(watcher_t *w);

/* Background polling thread lifecycle (1.5s default cadence). */
int watcher_start(watcher_t *w);
void watcher_stop(watcher_t *w);

/* Returns current number of installed Playden games detected. */
int watcher_installed_games_count(watcher_t *w);

/* Direct parsers exposed for thorough unit testing */
typedef struct {
    char api_name[256];
    bool earned;
    int64_t earned_time;
} watcher_saved_ach_t;

int watcher_parse_achievements_json(const char *path,
                                    watcher_saved_ach_t **out_list,
                                    size_t *out_count);
int watcher_parse_achievements_ini(const char *path,
                                   watcher_saved_ach_t **out_list,
                                   size_t *out_count);

#ifdef __cplusplus
}
#endif

#endif /* PLAYDEN_WATCHER_H */
