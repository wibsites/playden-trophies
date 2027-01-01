#include "watcher.h"
#include "archiver.h"
#include "logger.h"

#include "cJSON.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void trim_ws(char *s) {
    if (!s) return;
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
}

static char *read_file_bounded(const char *path, size_t max_bytes, size_t *out_len) {
    if (out_len) *out_len = 0;
    struct stat st;
    if (lstat(path, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
        return NULL;
    }
    if (st.st_size <= 0 || (size_t)st.st_size > max_bytes) return NULL;

    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t sz = (size_t)st.st_size;
    char *buf = malloc(sz + 1u);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, sz, f);
    fclose(f);
    buf[got] = '\0';
    if (out_len) *out_len = got;
    return buf;
}

static bool is_placeholder_text(const char *s) {
    if (!s) return true;
    /* Skip UTF-8 BOM */
    if ((unsigned char)s[0] == 0xEF &&
        (unsigned char)s[1] == 0xBB &&
        (unsigned char)s[2] == 0xBF) {
        s += 3;
    }
    while (*s && isspace((unsigned char)*s)) s++;
    if (*s == '\0') return true;
    /* Empty JSON object/array placeholder: "{}" or "[]" */
    if ((s[0] == '{' || s[0] == '[')) {
        const char *p = s + 1;
        while (*p && isspace((unsigned char)*p)) p++;
        if ((s[0] == '{' && *p == '}') || (s[0] == '[' && *p == ']')) {
            p++;
            while (*p && isspace((unsigned char)*p)) p++;
            if (*p == '\0') return true;
        }
    }
    return false;
}

static bool parse_earned_field(const cJSON *obj) {
    if (!obj || !cJSON_IsObject(obj)) return false;

    const cJSON *e = cJSON_GetObjectItemCaseSensitive(obj, "earned");
    if (!e) e = cJSON_GetObjectItemCaseSensitive(obj, "achieved");
    if (!e) e = cJSON_GetObjectItemCaseSensitive(obj, "Achieved");
    if (!e) return false;

    if (cJSON_IsBool(e)) return cJSON_IsTrue(e);
    if (cJSON_IsNumber(e)) return e->valueint != 0;
    if (cJSON_IsString(e) && e->valuestring) {
        return (strcmp(e->valuestring, "1") == 0 ||
                strcasecmp(e->valuestring, "true") == 0);
    }
    return false;
}

static int64_t parse_earned_time_field(const cJSON *obj) {
    if (!obj || !cJSON_IsObject(obj)) return 0;

    const cJSON *t = cJSON_GetObjectItemCaseSensitive(obj, "earned_time");
    if (!t) t = cJSON_GetObjectItemCaseSensitive(obj, "unlock_time");
    if (!t) t = cJSON_GetObjectItemCaseSensitive(obj, "UnlockTime");
    if (!t) return 0;

    if (cJSON_IsNumber(t) && t->valuedouble > 0.0) {
        return (int64_t)t->valuedouble;
    }
    if (cJSON_IsString(t) && t->valuestring && t->valuestring[0] != '\0') {
        long long v = strtoll(t->valuestring, NULL, 10);
        return (v > 0) ? (int64_t)v : 0;
    }
    return 0;
}

/* Parse GSE Saves/<AppID>/achievements.json with partial-write retry */
int watcher_parse_achievements_json(const char *path,
                                    watcher_saved_ach_t **out_list,
                                    size_t *out_count) {
    if (!path || !out_list || !out_count) return -1;
    *out_list = NULL;
    *out_count = 0;

    cJSON *root = NULL;
    static const unsigned int k_retry_us[3] = { 60000u, 120000u, 180000u };

    for (int attempt = 0; attempt <= 3; attempt++) {
        size_t len = 0;
        char *text = read_file_bounded(path, 4u * 1024u * 1024u, &len);
        if (!text) {
            /* Missing or empty placeholder file */
            return 0;
        }
        if (is_placeholder_text(text)) {
            free(text);
            return 0;
        }

        const char *start = text;
        if (len >= 3 && (unsigned char)start[0] == 0xEF &&
            (unsigned char)start[1] == 0xBB && (unsigned char)start[2] == 0xBF) {
            start += 3;
        }

        root = cJSON_Parse(start);
        free(text);
        if (root) break;

        if (attempt < 3) {
            /* Game may be mid-write; wait briefly and retry */
            usleep(k_retry_us[attempt]);
        }
    }

    if (!root) {
        LOG_WARN("WATCHER", "Failed to parse JSON after retries (possibly incomplete write): %s", path);
        return -1;
    }

    size_t cap = 32;
    size_t count = 0;
    watcher_saved_ach_t *list = calloc(cap, sizeof(*list));
    if (!list) {
        cJSON_Delete(root);
        return -1;
    }

    if (cJSON_IsObject(root)) {
        /* Standard gbe_fork format: { "API_NAME": { "earned": true, "earned_time": 1700000000 } } */
        const cJSON *child = NULL;
        cJSON_ArrayForEach(child, root) {
            if (!child->string || child->string[0] == '\0' || !cJSON_IsObject(child)) {
                continue;
            }
            if (count == cap) {
                cap *= 2;
                watcher_saved_ach_t *grown = realloc(list, cap * sizeof(*grown));
                if (!grown) {
                    free(list);
                    cJSON_Delete(root);
                    return -1;
                }
                list = grown;
            }
            watcher_saved_ach_t *e = &list[count++];
            memset(e, 0, sizeof(*e));
            snprintf(e->api_name, sizeof(e->api_name), "%s", child->string);
            e->earned = parse_earned_field(child);
            e->earned_time = parse_earned_time_field(child);
        }
    } else if (cJSON_IsArray(root)) {
        /* Alternate array format: [ { "name": "API_NAME", "earned": true, "earned_time": ... } ] */
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, root) {
            if (!cJSON_IsObject(item)) continue;
            const cJSON *nm = cJSON_GetObjectItemCaseSensitive(item, "name");
            if (!cJSON_IsString(nm) || !nm->valuestring || nm->valuestring[0] == '\0') continue;
            if (count == cap) {
                cap *= 2;
                watcher_saved_ach_t *grown = realloc(list, cap * sizeof(*grown));
                if (!grown) {
                    free(list);
                    cJSON_Delete(root);
                    return -1;
                }
                list = grown;
            }
            watcher_saved_ach_t *e = &list[count++];
            memset(e, 0, sizeof(*e));
            snprintf(e->api_name, sizeof(e->api_name), "%s", nm->valuestring);
            e->earned = parse_earned_field(item);
            e->earned_time = parse_earned_time_field(item);
        }
    }

    cJSON_Delete(root);
    *out_list = list;
    *out_count = count;
    return 0;
}

int watcher_parse_achievements_ini(const char *path,
                                   watcher_saved_ach_t **out_list,
                                   size_t *out_count) {
    if (!path || !out_list || !out_count) return -1;
    *out_list = NULL;
    *out_count = 0;

    size_t len = 0;
    char *text = read_file_bounded(path, 2u * 1024u * 1024u, &len);
    if (!text) return 0;

    char *cursor = text;
    if (len >= 3 && (unsigned char)cursor[0] == 0xEF &&
        (unsigned char)cursor[1] == 0xBB && (unsigned char)cursor[2] == 0xBF) {
        cursor += 3;
    }

    size_t cap = 32;
    size_t count = 0;
    watcher_saved_ach_t *list = calloc(cap, sizeof(*list));
    if (!list) {
        free(text);
        return -1;
    }

    watcher_saved_ach_t *cur = NULL;
    char *saveptr = NULL;
    for (char *line = strtok_r(cursor, "\r\n", &saveptr);
         line != NULL;
         line = strtok_r(NULL, "\r\n", &saveptr)) {
        trim_ws(line);
        if (line[0] == '\0' || line[0] == ';' || line[0] == '#') continue;

        if (line[0] == '[') {
            char *close = strchr(line, ']');
            if (!close) {
                cur = NULL;
                continue;
            }
            *close = '\0';
            char *section = line + 1;
            trim_ws(section);
            if (section[0] == '\0' || strcasecmp(section, "SteamAchievements") == 0) {
                cur = NULL;
                continue;
            }

            if (count == cap) {
                cap *= 2;
                watcher_saved_ach_t *grown = realloc(list, cap * sizeof(*grown));
                if (!grown) {
                    free(list);
                    free(text);
                    return -1;
                }
                list = grown;
            }
            cur = &list[count++];
            memset(cur, 0, sizeof(*cur));
            snprintf(cur->api_name, sizeof(cur->api_name), "%s", section);
            continue;
        }

        if (!cur) continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        trim_ws(key);
        trim_ws(val);

        if (strcasecmp(key, "Achieved") == 0 || strcasecmp(key, "earned") == 0) {
            cur->earned = (strcmp(val, "1") == 0 || strcasecmp(val, "true") == 0);
        } else if (strcasecmp(key, "UnlockTime") == 0 || strcasecmp(key, "earned_time") == 0) {
            long long ts = strtoll(val, NULL, 10);
            if (ts > 0) cur->earned_time = (int64_t)ts;
        }
    }

    free(text);
    *out_list = list;
    *out_count = count;
    return 0;
}

/* =========================================================================
 * Watcher Lifecycle & Atomic Polling
 * ========================================================================= */

static watcher_tracked_game_t *find_tracked_locked(watcher_t *w, const char *app_id) {
    for (size_t i = 0; i < w->tracked_count; i++) {
        if (strcmp(w->tracked[i].app_id, app_id) == 0) {
            return &w->tracked[i];
        }
    }
    return NULL;
}

static watcher_tracked_game_t *add_tracked_locked(watcher_t *w, const char *app_id) {
    if (w->tracked_count == w->tracked_cap) {
        size_t new_cap = (w->tracked_cap == 0) ? 16 : (w->tracked_cap * 2);
        watcher_tracked_game_t *grown = realloc(w->tracked, new_cap * sizeof(*grown));
        if (!grown) return NULL;
        w->tracked = grown;
        w->tracked_cap = new_cap;
    }
    watcher_tracked_game_t *t = &w->tracked[w->tracked_count++];
    memset(t, 0, sizeof(*t));
    snprintf(t->app_id, sizeof(t->app_id), "%s", app_id);
    t->last_size = -1;
    t->last_mtime = -1;
    return t;
}

static bool resolve_save_file_if_missing(watcher_tracked_game_t *t) {
    if (t->save_file_path[0] != '\0') return true;
    if (t->save_dir[0] == '\0') return false;

    char cand[PLAYDEN_PATH_MAX];
    struct stat st;
    if (snprintf(cand, sizeof(cand), "%s/achievements.json", t->save_dir) < (int)sizeof(cand) &&
        lstat(cand, &st) == 0 && !S_ISLNK(st.st_mode) && S_ISREG(st.st_mode)) {
        snprintf(t->save_file_path, sizeof(t->save_file_path), "%s", cand);
        t->is_ini = false;
        return true;
    }
    if (snprintf(cand, sizeof(cand), "%s/achievements.ini", t->save_dir) < (int)sizeof(cand) &&
        lstat(cand, &st) == 0 && !S_ISLNK(st.st_mode) && S_ISREG(st.st_mode)) {
        snprintf(t->save_file_path, sizeof(t->save_file_path), "%s", cand);
        t->is_ini = true;
        return true;
    }
    return false;
}

static int process_tracked_file(watcher_t *w, watcher_tracked_game_t *t, bool silent_import) {
    if (!resolve_save_file_if_missing(t)) return 0;

    struct stat st;
    if (lstat(t->save_file_path, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
        return 0;
    }

    int64_t cur_size = (int64_t)st.st_size;
    int64_t cur_mtime = (int64_t)st.st_mtime;

    /* Fast path: skip unchanged files by checking (size + mtime) first */
    if (!silent_import && t->last_size == cur_size && t->last_mtime == cur_mtime) {
        return 0;
    }

    if (cur_size == 0) {
        /* Empty placeholder file */
        t->last_size = cur_size;
        t->last_mtime = cur_mtime;
        return 0;
    }

    watcher_saved_ach_t *list = NULL;
    size_t count = 0;
    int parse_rc = t->is_ini
                       ? watcher_parse_achievements_ini(t->save_file_path, &list, &count)
                       : watcher_parse_achievements_json(t->save_file_path, &list, &count);
    if (parse_rc != 0) {
        /* Do NOT advance last_size/last_mtime on parse failure so next poll retries */
        return 0;
    }

    t->last_size = cur_size;
    t->last_mtime = cur_mtime;

    int dispatched = 0;
    for (size_t i = 0; i < count; i++) {
        if (!list[i].earned) continue;

        db_unlock_result_t res;
        if (db_apply_unlock(w->db, t->app_id, list[i].api_name,
                            list[i].earned_time, silent_import, &res) != 0) {
            continue;
        }

        if (res.newly_unlocked && res.should_notify) {
            if (w->on_unlock) {
                watcher_event_t ev;
                memset(&ev, 0, sizeof(ev));
                snprintf(ev.app_id, sizeof(ev.app_id), "%s", res.app_id);
                snprintf(ev.game_title, sizeof(ev.game_title), "%s", res.game_title);
                snprintf(ev.api_name, sizeof(ev.api_name), "%s", res.api_name);
                snprintf(ev.trophy_name, sizeof(ev.trophy_name), "%s", res.trophy_name);
                snprintf(ev.trophy_desc, sizeof(ev.trophy_desc), "%s", res.trophy_desc);
                ev.grade = res.grade;
                ev.rarity_pct = res.rarity_pct;
                ev.unlocked_at = res.unlocked_at;
                ev.is_platinum = false;
                w->on_unlock(&ev, w->cb_user_data);
            }
            (void)db_mark_notified(w->db, res.app_id, res.api_name);
            dispatched++;

            if (res.platinum_newly_unlocked) {
                if (w->on_unlock) {
                    watcher_event_t pev;
                    memset(&pev, 0, sizeof(pev));
                    snprintf(pev.app_id, sizeof(pev.app_id), "%s", res.app_id);
                    snprintf(pev.game_title, sizeof(pev.game_title), "%s", res.game_title);
                    snprintf(pev.api_name, sizeof(pev.api_name), "__platinum__");
                    snprintf(pev.trophy_name, sizeof(pev.trophy_name), "%s - بلاتيني", res.game_title);
                    snprintf(pev.trophy_desc, sizeof(pev.trophy_desc),
                             "حصلت على جميع تروفيز اللعبة بنسبة 100%%");
                    pev.grade = TROPHY_GRADE_PLATINUM;
                    pev.rarity_pct = 0.0;
                    pev.unlocked_at = res.unlocked_at;
                    pev.is_platinum = true;
                    w->on_unlock(&pev, w->cb_user_data);
                }
                dispatched++;
            }
        }
    }

    free(list);
    return dispatched;
}

int watcher_init(watcher_t *w, db_t *db, const playden_paths_t *paths,
                 playden_config_t *cfg, watcher_unlock_cb_t on_unlock,
                 void *user_data) {
    if (!w || !db || !paths || !cfg) return -1;
    memset(w, 0, sizeof(*w));
    if (pthread_mutex_init(&w->lock, NULL) != 0) return -1;

    w->db = db;
    w->paths = paths;
    w->cfg = cfg;
    w->on_unlock = on_unlock;
    w->cb_user_data = user_data;
    return 0;
}

void watcher_destroy(watcher_t *w) {
    if (!w) return;
    watcher_stop(w);
    pthread_mutex_lock(&w->lock);
    free(w->tracked);
    w->tracked = NULL;
    w->tracked_count = 0;
    w->tracked_cap = 0;
    pthread_mutex_unlock(&w->lock);
    pthread_mutex_destroy(&w->lock);
}

int watcher_rescan(watcher_t *w) {
    if (!w || !w->db || !w->paths || !w->cfg) return -1;

    scanner_result_t scan;
    if (scanner_scan_all(w->cfg, &scan) != 0) return -1;

    int newly_archived = 0;
    (void)archiver_sync_all(w->db, w->paths, &scan, &newly_archived);

    pthread_mutex_lock(&w->lock);
    w->installed_game_count = (int)scan.count;
    w->last_rescan_time = (int64_t)time(NULL);

    for (size_t i = 0; i < scan.count; i++) {
        const scanned_game_t *g = &scan.games[i];
        watcher_tracked_game_t *t = find_tracked_locked(w, g->app_id);
        bool first_time_tracking = false;
        if (!t) {
            t = add_tracked_locked(w, g->app_id);
            if (!t) continue;
            first_time_tracking = true;
        }

        if (g->save_dir[0] != '\0') {
            snprintf(t->save_dir, sizeof(t->save_dir), "%s", g->save_dir);
        }
        if (g->has_save_file && g->save_file_path[0] != '\0') {
            if (strcmp(t->save_file_path, g->save_file_path) != 0) {
                snprintf(t->save_file_path, sizeof(t->save_file_path), "%s", g->save_file_path);
                t->is_ini = g->is_ini_save;
                t->last_size = -1;
                t->last_mtime = -1;
            }
        }

        /* Prevent duplicate notifications & stale clips on first import / daemon boot:
         * any achievements already unlocked on disk before we started watching are
         * imported silently (notified=1); live notifications fire only for new unlocks. */
        if (first_time_tracking && !t->baseline_done) {
            (void)process_tracked_file(w, t, true);
            t->baseline_done = true;
        }
    }

    pthread_mutex_unlock(&w->lock);
    scanner_result_free(&scan);
    return 0;
}

int watcher_poll_once(watcher_t *w) {
    if (!w) return -1;

    int total_dispatched = 0;
    pthread_mutex_lock(&w->lock);
    for (size_t i = 0; i < w->tracked_count; i++) {
        total_dispatched += process_tracked_file(w, &w->tracked[i], false);
    }
    pthread_mutex_unlock(&w->lock);
    return total_dispatched;
}

int watcher_installed_games_count(watcher_t *w) {
    if (!w) return 0;
    pthread_mutex_lock(&w->lock);
    int n = w->installed_game_count;
    pthread_mutex_unlock(&w->lock);
    return n;
}

static void *watcher_thread_main(void *arg) {
    watcher_t *w = (watcher_t *)arg;
    LOG_INFO("WATCHER", "Background watcher thread started (interval=%d ms)",
             w->cfg->watcher_interval_ms);

    (void)watcher_rescan(w);

    while (w->running) {
        int interval = w->cfg->watcher_interval_ms;
        if (interval < 500) interval = 500;

        /* Sleep in 100 ms chunks so shutdown completes promptly */
        int slept = 0;
        while (w->running && slept < interval) {
            usleep(100000u);
            slept += 100;
        }
        if (!w->running) break;

        (void)watcher_poll_once(w);

        /* Periodic rescan every 30s for newly installed/uninstalled Playden games */
        int64_t now = (int64_t)time(NULL);
        if (now - w->last_rescan_time >= 30) {
            (void)watcher_rescan(w);
        }
    }

    LOG_INFO("WATCHER", "Background watcher thread stopped");
    return NULL;
}

int watcher_start(watcher_t *w) {
    if (!w) return -1;
    if (w->running) return 0;
    w->running = 1;
    if (pthread_create(&w->thread, NULL, watcher_thread_main, w) != 0) {
        w->running = 0;
        LOG_ERROR("WATCHER", "Failed to spawn watcher thread");
        return -1;
    }
    return 0;
}

void watcher_stop(watcher_t *w) {
    if (!w || !w->running) return;
    w->running = 0;
    (void)pthread_join(w->thread, NULL);
}
