#include "db.h"
#include "logger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *k_schema_sql =
    "CREATE TABLE IF NOT EXISTS games ("
    "  app_id TEXT PRIMARY KEY,"
    "  title TEXT NOT NULL,"
    "  cover_file TEXT NOT NULL DEFAULT '',"
    "  status TEXT NOT NULL DEFAULT 'installed' CHECK(status IN ('installed','archived')),"
    "  total_count INTEGER NOT NULL DEFAULT 0,"
    "  unlocked_count INTEGER NOT NULL DEFAULT 0,"
    "  platinum_unlocked INTEGER NOT NULL DEFAULT 0,"
    "  platinum_at INTEGER NOT NULL DEFAULT 0,"
    "  last_updated_at INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE TABLE IF NOT EXISTS trophies ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  app_id TEXT NOT NULL REFERENCES games(app_id) ON DELETE CASCADE,"
    "  api_name TEXT NOT NULL,"
    "  name TEXT NOT NULL,"
    "  description TEXT NOT NULL DEFAULT '',"
    "  hidden INTEGER NOT NULL DEFAULT 0,"
    "  icon_unlocked TEXT NOT NULL DEFAULT '',"
    "  icon_locked TEXT NOT NULL DEFAULT '',"
    "  rarity_pct REAL NOT NULL DEFAULT -1.0,"
    "  grade TEXT NOT NULL DEFAULT 'bronze' CHECK(grade IN ('bronze','silver','gold')),"
    "  unlocked INTEGER NOT NULL DEFAULT 0,"
    "  unlocked_at INTEGER NOT NULL DEFAULT 0,"
    "  notified INTEGER NOT NULL DEFAULT 0,"
    "  clip_file TEXT NOT NULL DEFAULT '',"
    "  thumb_file TEXT NOT NULL DEFAULT '',"
    "  UNIQUE(app_id, api_name)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_trophies_app_id ON trophies(app_id);"
    "CREATE INDEX IF NOT EXISTS idx_games_last_updated ON games(last_updated_at DESC);";

static void safe_col_text(sqlite3_stmt *stmt, int col, char *dst, size_t dst_size) {
    if (!dst || dst_size == 0) return;
    const unsigned char *txt = sqlite3_column_text(stmt, col);
    if (!txt) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, dst_size, "%s", (const char *)txt);
}

static int exec_sql_locked(db_t *db, const char *sql) {
    char *errmsg = NULL;
    int rc = sqlite3_exec(db->handle, sql, NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        LOG_ERROR("DB", "SQLite exec failed (%d): %s", rc, errmsg ? errmsg : "unknown");
        if (errmsg) sqlite3_free(errmsg);
        return -1;
    }
    return 0;
}

trophy_grade_t db_grade_from_rarity(double rarity_pct) {
    if (rarity_pct >= 0.0 && rarity_pct < 15.0) {
        return TROPHY_GRADE_GOLD;
    }
    if (rarity_pct >= 15.0 && rarity_pct <= 45.0) {
        return TROPHY_GRADE_SILVER;
    }
    return TROPHY_GRADE_BRONZE;
}

const char *db_grade_to_str(trophy_grade_t grade) {
    switch (grade) {
        case TROPHY_GRADE_GOLD:     return "gold";
        case TROPHY_GRADE_SILVER:   return "silver";
        case TROPHY_GRADE_PLATINUM: return "platinum";
        case TROPHY_GRADE_BRONZE:
        default:                    return "bronze";
    }
}

trophy_grade_t db_grade_from_str(const char *str) {
    if (!str) return TROPHY_GRADE_BRONZE;
    if (strcmp(str, "gold") == 0)     return TROPHY_GRADE_GOLD;
    if (strcmp(str, "silver") == 0)   return TROPHY_GRADE_SILVER;
    if (strcmp(str, "platinum") == 0) return TROPHY_GRADE_PLATINUM;
    return TROPHY_GRADE_BRONZE;
}

/* Exact Sony PS5 Trophy Level progression (Levels 1-999):
 *   Bronze=15, Silver=30, Gold=90, Platinum=300
 *   Levels   1..99  :   60 pts / level (99 steps)
 *   Levels 100..199 :   90 pts / level (100 steps)
 *   Levels 200..299 :  450 pts / level
 *   Levels 300..399 :  900 pts / level
 *   Levels 400..499 : 1350 pts / level
 *   Levels 500..599 : 1800 pts / level
 *   Levels 600..699 : 2250 pts / level
 *   Levels 700..799 : 2700 pts / level
 *   Levels 800..899 : 3150 pts / level
 *   Levels 900..998 : 3600 pts / level (capped at 999) */
void db_calc_sony_level(int bronze, int silver, int gold, int platinum,
                        db_profile_summary_t *out) {
    if (!out) return;
    if (bronze < 0) bronze = 0;
    if (silver < 0) silver = 0;
    if (gold < 0) gold = 0;
    if (platinum < 0) platinum = 0;

    int total_pts = bronze * TROPHY_POINTS_BRONZE +
                    silver * TROPHY_POINTS_SILVER +
                    gold * TROPHY_POINTS_GOLD +
                    platinum * TROPHY_POINTS_PLATINUM;

    out->bronze_count = bronze;
    out->silver_count = silver;
    out->gold_count = gold;
    out->platinum_count = platinum;
    out->total_trophies = bronze + silver + gold + platinum;
    out->total_points = total_pts;

    static const struct {
        int levels;
        int pts_per_level;
    } k_tiers[] = {
        { 99,   60 }, /* 1 -> 100 */
        { 100,  90 }, /* 100 -> 200 */
        { 100, 450 }, /* 200 -> 300 */
        { 100, 900 }, /* 300 -> 400 */
        { 100, 1350 }, /* 400 -> 500 */
        { 100, 1800 }, /* 500 -> 600 */
        { 100, 2250 }, /* 600 -> 700 */
        { 100, 2700 }, /* 700 -> 800 */
        { 100, 3150 }, /* 800 -> 900 */
        { 99,  3600 }  /* 900 -> 999 */
    };

    int level = 1;
    int rem = total_pts;
    int next_cost = 60;

    for (size_t i = 0; i < sizeof(k_tiers) / sizeof(k_tiers[0]); i++) {
        int tier_span = k_tiers[i].levels * k_tiers[i].pts_per_level;
        next_cost = k_tiers[i].pts_per_level;
        if (rem >= tier_span) {
            rem -= tier_span;
            level += k_tiers[i].levels;
        } else {
            int gained = rem / k_tiers[i].pts_per_level;
            level += gained;
            rem -= gained * k_tiers[i].pts_per_level;
            break;
        }
    }

    if (level >= 999) {
        out->level = 999;
        out->points_in_level = 0;
        out->points_for_next = 0;
        out->progress_pct = 100;
    } else {
        out->level = level;
        out->points_in_level = rem;
        out->points_for_next = next_cost;
        out->progress_pct = (next_cost > 0) ? ((rem * 100) / next_cost) : 0;
    }
}

int db_open(db_t *db, const char *db_path) {
    if (!db || !db_path || db_path[0] == '\0') return -1;
    memset(db, 0, sizeof(*db));

    if (pthread_mutex_init(&db->lock, NULL) != 0) return -1;
    snprintf(db->path, sizeof(db->path), "%s", db_path);

    int rc = sqlite3_open_v2(
        db_path, &db->handle,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
        NULL);
    if (rc != SQLITE_OK) {
        LOG_ERROR("DB", "Failed to open %s: %s", db_path,
                  db->handle ? sqlite3_errmsg(db->handle) : "oom");
        if (db->handle) {
            sqlite3_close(db->handle);
            db->handle = NULL;
        }
        pthread_mutex_destroy(&db->lock);
        return -1;
    }

    sqlite3_busy_timeout(db->handle, 3000);

    /* Mandatory crash/power-loss safety pragmas for PS5 storage */
    if (exec_sql_locked(db, "PRAGMA journal_mode=TRUNCATE;") != 0 ||
        exec_sql_locked(db, "PRAGMA synchronous=FULL;") != 0 ||
        exec_sql_locked(db, "PRAGMA foreign_keys=ON;") != 0 ||
        exec_sql_locked(db, k_schema_sql) != 0) {
        sqlite3_close(db->handle);
        db->handle = NULL;
        pthread_mutex_destroy(&db->lock);
        return -1;
    }

    db->initialized = true;
    LOG_INFO("DB", "Opened SQLite database: %s", db_path);
    return 0;
}

void db_close(db_t *db) {
    if (!db || !db->initialized) return;
    pthread_mutex_lock(&db->lock);
    if (db->handle) {
        sqlite3_close(db->handle);
        db->handle = NULL;
    }
    db->initialized = false;
    pthread_mutex_unlock(&db->lock);
    pthread_mutex_destroy(&db->lock);
}

int db_checkpoint(db_t *db) {
    if (!db || !db->initialized) return -1;
    pthread_mutex_lock(&db->lock);
    int rc = exec_sql_locked(db, "PRAGMA integrity_check(1);");
    pthread_mutex_unlock(&db->lock);
    return rc;
}

int db_backup_to_file(db_t *db, const char *dst_path) {
    if (!db || !db->initialized || !dst_path || dst_path[0] == '\0') return -1;

    (void)remove(dst_path);

    sqlite3 *dst_db = NULL;
    int rc = sqlite3_open_v2(
        dst_path, &dst_db,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
    if (rc != SQLITE_OK || !dst_db) {
        if (dst_db) sqlite3_close(dst_db);
        return -1;
    }

    pthread_mutex_lock(&db->lock);
    sqlite3_backup *bk = sqlite3_backup_init(dst_db, "main", db->handle, "main");
    if (!bk) {
        pthread_mutex_unlock(&db->lock);
        sqlite3_close(dst_db);
        (void)remove(dst_path);
        return -1;
    }

    rc = sqlite3_backup_step(bk, -1);
    int finish_rc = sqlite3_backup_finish(bk);
    pthread_mutex_unlock(&db->lock);

    sqlite3_close(dst_db);

    if (rc != SQLITE_DONE || finish_rc != SQLITE_OK) {
        LOG_ERROR("DB", "sqlite3_backup failed (step=%d finish=%d)", rc, finish_rc);
        (void)remove(dst_path);
        return -1;
    }
    return 0;
}

int db_validate_file(const char *db_path) {
    if (!db_path || db_path[0] == '\0') return -1;

    /* 1. Verify exact 16-byte SQLite3 file magic header */
    FILE *f = fopen(db_path, "rb");
    if (!f) return -1;
    char hdr[16];
    size_t got = fread(hdr, 1, sizeof(hdr), f);
    fclose(f);
    if (got != sizeof(hdr) || memcmp(hdr, "SQLite format 3\0", 16) != 0) {
        return -1;
    }

    /* 2. Open read-only and verify integrity + presence of games & trophies tables */
    sqlite3 *chk = NULL;
    if (sqlite3_open_v2(db_path, &chk, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK || !chk) {
        if (chk) sqlite3_close(chk);
        return -1;
    }

    bool integrity_ok = false;
    bool has_games = false;
    bool has_trophies = false;

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(chk, "PRAGMA quick_check(1);", -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char *res = sqlite3_column_text(stmt, 0);
            if (res && strcmp((const char *)res, "ok") == 0) {
                integrity_ok = true;
            }
        }
        sqlite3_finalize(stmt);
    }

    if (integrity_ok &&
        sqlite3_prepare_v2(
            chk,
            "SELECT name FROM sqlite_master WHERE type='table' AND name IN ('games','trophies');",
            -1, &stmt, NULL) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char *nm = sqlite3_column_text(stmt, 0);
            if (nm && strcmp((const char *)nm, "games") == 0) has_games = true;
            if (nm && strcmp((const char *)nm, "trophies") == 0) has_trophies = true;
        }
        sqlite3_finalize(stmt);
    }

    sqlite3_close(chk);
    return (integrity_ok && has_games && has_trophies) ? 0 : -1;
}

static bool db_is_placeholder_title(const char *title, const char *app_id) {
    if (!title || title[0] == '\0') return true;
    if (app_id && strcmp(title, app_id) == 0) return true;
    if (app_id && strncmp(title, "App ", 4) == 0 && strcmp(title + 4, app_id) == 0) return true;
    bool all_digits = true;
    for (const char *p = title; *p; p++) {
        if (*p < '0' || *p > '9') {
            all_digits = false;
            break;
        }
    }
    return all_digits;
}

int db_upsert_game(db_t *db, const char *app_id, const char *title,
                   const char *cover_file, const char *status) {
    if (!db || !db->initialized || !app_id || app_id[0] == '\0') return -1;

    const char *safe_title = (title && title[0] != '\0') ? title : app_id;
    int incoming_is_placeholder = db_is_placeholder_title(safe_title, app_id) ? 1 : 0;
    const char *safe_cover = cover_file ? cover_file : "";
    const char *safe_status = (status && strcmp(status, "archived") == 0)
                                  ? "archived"
                                  : "installed";

    pthread_mutex_lock(&db->lock);

    /* Never overwrite a real saved game title (from Playden or Steam Schema)
     * with a numeric AppID placeholder during later rescans. */
    static const char *sql =
        "INSERT INTO games (app_id, title, cover_file, status) "
        "VALUES (?1, ?2, ?3, ?4) "
        "ON CONFLICT(app_id) DO UPDATE SET "
        "  title = CASE "
        "    WHEN length(excluded.title) > 0 AND ?5 = 0 THEN excluded.title "
        "    WHEN length(games.title) = 0 OR games.title = games.app_id THEN excluded.title "
        "    ELSE games.title "
        "  END, "
        "  cover_file = CASE WHEN length(excluded.cover_file) > 0 THEN excluded.cover_file ELSE games.cover_file END, "
        "  status = excluded.status;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        LOG_ERROR("DB", "Prepare db_upsert_game failed: %s", sqlite3_errmsg(db->handle));
        pthread_mutex_unlock(&db->lock);
        return -1;
    }

    sqlite3_bind_text(stmt, 1, app_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, safe_title, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, safe_cover, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, safe_status, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 5, incoming_is_placeholder);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&db->lock);

    return (rc == SQLITE_DONE) ? 0 : -1;
}

int db_mark_missing_games_archived(db_t *db, const char *const *active_app_ids,
                                   size_t active_count) {
    if (!db || !db->initialized) return -1;

    pthread_mutex_lock(&db->lock);

    if (exec_sql_locked(db, "BEGIN IMMEDIATE;") != 0) {
        pthread_mutex_unlock(&db->lock);
        return -1;
    }

    /* Mark all currently installed games as archived, then restore installed status
     * for active ones. No game or trophy row is ever deleted. */
    if (exec_sql_locked(db, "UPDATE games SET status = 'archived' WHERE status != 'archived';") != 0) {
        (void)exec_sql_locked(db, "ROLLBACK;");
        pthread_mutex_unlock(&db->lock);
        return -1;
    }

    if (active_count > 0 && active_app_ids) {
        sqlite3_stmt *stmt = NULL;
        int rc = sqlite3_prepare_v2(
            db->handle, "UPDATE games SET status = 'installed' WHERE app_id = ?1;",
            -1, &stmt, NULL);
        if (rc != SQLITE_OK) {
            (void)exec_sql_locked(db, "ROLLBACK;");
            pthread_mutex_unlock(&db->lock);
            return -1;
        }
        for (size_t i = 0; i < active_count; i++) {
            if (!active_app_ids[i] || active_app_ids[i][0] == '\0') continue;
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            sqlite3_bind_text(stmt, 1, active_app_ids[i], -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) != SQLITE_DONE) {
                sqlite3_finalize(stmt);
                (void)exec_sql_locked(db, "ROLLBACK;");
                pthread_mutex_unlock(&db->lock);
                return -1;
            }
        }
        sqlite3_finalize(stmt);
    }

    int rc = exec_sql_locked(db, "COMMIT;");
    pthread_mutex_unlock(&db->lock);
    return rc;
}

static int recount_game_locked(db_t *db, const char *app_id,
                               int *out_total, int *out_unlocked) {
    sqlite3_stmt *stmt = NULL;
    int total = 0, unlocked = 0;

    int rc = sqlite3_prepare_v2(
        db->handle,
        "SELECT COUNT(*), COALESCE(SUM(CASE WHEN unlocked != 0 THEN 1 ELSE 0 END), 0) "
        "FROM trophies WHERE app_id = ?1;",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) return -1;

    sqlite3_bind_text(stmt, 1, app_id, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        total = sqlite3_column_int(stmt, 0);
        unlocked = sqlite3_column_int(stmt, 1);
    }
    sqlite3_finalize(stmt);

    rc = sqlite3_prepare_v2(
        db->handle,
        "UPDATE games SET total_count = ?1, unlocked_count = ?2 WHERE app_id = ?3;",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) return -1;

    sqlite3_bind_int(stmt, 1, total);
    sqlite3_bind_int(stmt, 2, unlocked);
    sqlite3_bind_text(stmt, 3, app_id, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (out_total) *out_total = total;
    if (out_unlocked) *out_unlocked = unlocked;
    return (rc == SQLITE_DONE) ? 0 : -1;
}

int db_upsert_trophy_schema(db_t *db, const char *app_id,
                            const db_trophy_schema_t *entries, size_t count) {
    if (!db || !db->initialized || !app_id || app_id[0] == '\0') return -1;
    if (count > 0 && !entries) return -1;

    pthread_mutex_lock(&db->lock);

    if (exec_sql_locked(db, "BEGIN IMMEDIATE;") != 0) {
        pthread_mutex_unlock(&db->lock);
        return -1;
    }

    static const char *sql =
        "INSERT INTO trophies "
        "  (app_id, api_name, name, description, hidden, icon_unlocked, icon_locked, rarity_pct, grade) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9) "
        "ON CONFLICT(app_id, api_name) DO UPDATE SET "
        "  name = excluded.name, "
        "  description = excluded.description, "
        "  hidden = excluded.hidden, "
        "  icon_unlocked = CASE WHEN length(excluded.icon_unlocked) > 0 THEN excluded.icon_unlocked ELSE trophies.icon_unlocked END, "
        "  icon_locked = CASE WHEN length(excluded.icon_locked) > 0 THEN excluded.icon_locked ELSE trophies.icon_locked END, "
        "  rarity_pct = CASE WHEN excluded.rarity_pct >= 0.0 THEN excluded.rarity_pct ELSE trophies.rarity_pct END, "
        "  grade = CASE WHEN excluded.rarity_pct >= 0.0 THEN excluded.grade ELSE trophies.grade END;";

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL) != SQLITE_OK) {
        (void)exec_sql_locked(db, "ROLLBACK;");
        pthread_mutex_unlock(&db->lock);
        return -1;
    }

    for (size_t i = 0; i < count; i++) {
        const db_trophy_schema_t *e = &entries[i];
        if (e->api_name[0] == '\0') continue;

        trophy_grade_t g = db_grade_from_rarity(e->rarity_pct);
        const char *name = (e->name[0] != '\0') ? e->name : e->api_name;

        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
        sqlite3_bind_text(stmt, 1, app_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, e->api_name, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, name, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, e->description, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 5, e->hidden ? 1 : 0);
        sqlite3_bind_text(stmt, 6, e->icon_unlocked, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 7, e->icon_locked, -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(stmt, 8, e->rarity_pct);
        sqlite3_bind_text(stmt, 9, db_grade_to_str(g), -1, SQLITE_STATIC);

        if (sqlite3_step(stmt) != SQLITE_DONE) {
            LOG_ERROR("DB", "Failed upserting trophy %s/%s: %s",
                      app_id, e->api_name, sqlite3_errmsg(db->handle));
            sqlite3_finalize(stmt);
            (void)exec_sql_locked(db, "ROLLBACK;");
            pthread_mutex_unlock(&db->lock);
            return -1;
        }
    }

    sqlite3_finalize(stmt);

    if (recount_game_locked(db, app_id, NULL, NULL) != 0) {
        (void)exec_sql_locked(db, "ROLLBACK;");
        pthread_mutex_unlock(&db->lock);
        return -1;
    }

    int rc = exec_sql_locked(db, "COMMIT;");
    pthread_mutex_unlock(&db->lock);
    return rc;
}

int db_game_has_trophies(db_t *db, const char *app_id) {
    if (!db || !db->initialized || !app_id) return -1;
    pthread_mutex_lock(&db->lock);
    sqlite3_stmt *stmt = NULL;
    int result = 0;
    if (sqlite3_prepare_v2(db->handle,
                           "SELECT 1 FROM trophies WHERE app_id = ?1 LIMIT 1;",
                           -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, app_id, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) result = 1;
        sqlite3_finalize(stmt);
    } else {
        result = -1;
    }
    pthread_mutex_unlock(&db->lock);
    return result;
}

int db_game_has_unlocks(db_t *db, const char *app_id) {
    if (!db || !db->initialized || !app_id) return -1;
    pthread_mutex_lock(&db->lock);
    sqlite3_stmt *stmt = NULL;
    int result = 0;
    if (sqlite3_prepare_v2(db->handle,
                           "SELECT 1 FROM trophies WHERE app_id = ?1 AND unlocked != 0 LIMIT 1;",
                           -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, app_id, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) result = 1;
        sqlite3_finalize(stmt);
    } else {
        result = -1;
    }
    pthread_mutex_unlock(&db->lock);
    return result;
}

int db_apply_unlock(db_t *db, const char *app_id, const char *api_name,
                    int64_t unlocked_at, bool silent_import,
                    db_unlock_result_t *out) {
    if (!db || !db->initialized || !app_id || !api_name ||
        app_id[0] == '\0' || api_name[0] == '\0') {
        return -1;
    }
    if (out) memset(out, 0, sizeof(*out));

    int64_t ts = (unlocked_at > 0) ? unlocked_at : (int64_t)time(NULL);

    pthread_mutex_lock(&db->lock);

    if (exec_sql_locked(db, "BEGIN IMMEDIATE;") != 0) {
        pthread_mutex_unlock(&db->lock);
        return -1;
    }

    /* Check if trophy exists and whether it is already unlocked */
    sqlite3_stmt *stmt = NULL;
    int already_unlocked = 0;
    int already_notified = 0;
    bool exists = false;
    char trophy_name[256] = "";
    char trophy_desc[1024] = "";
    char grade_str[16] = "bronze";
    double rarity_pct = -1.0;

    if (sqlite3_prepare_v2(
            db->handle,
            "SELECT unlocked, notified, name, description, grade, rarity_pct "
            "FROM trophies WHERE app_id = ?1 AND api_name = ?2;",
            -1, &stmt, NULL) != SQLITE_OK) {
        (void)exec_sql_locked(db, "ROLLBACK;");
        pthread_mutex_unlock(&db->lock);
        return -1;
    }

    sqlite3_bind_text(stmt, 1, app_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, api_name, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        exists = true;
        already_unlocked = sqlite3_column_int(stmt, 0);
        already_notified = sqlite3_column_int(stmt, 1);
        safe_col_text(stmt, 2, trophy_name, sizeof(trophy_name));
        safe_col_text(stmt, 3, trophy_desc, sizeof(trophy_desc));
        safe_col_text(stmt, 4, grade_str, sizeof(grade_str));
        rarity_pct = sqlite3_column_double(stmt, 5);
    }
    sqlite3_finalize(stmt);

    if (exists && already_unlocked) {
        /* Already recorded -> idempotent no-op, never duplicate notify/capture */
        (void)exec_sql_locked(db, "COMMIT;");
        pthread_mutex_unlock(&db->lock);
        return 0;
    }

    if (!exists) {
        /* Trophy appeared in save file without being in schema.json; insert fallback row */
        if (sqlite3_prepare_v2(
                db->handle,
                "INSERT INTO trophies "
                "  (app_id, api_name, name, description, grade, unlocked, unlocked_at, notified) "
                "VALUES (?1, ?2, ?2, '', 'bronze', 1, ?3, ?4);",
                -1, &stmt, NULL) != SQLITE_OK) {
            (void)exec_sql_locked(db, "ROLLBACK;");
            pthread_mutex_unlock(&db->lock);
            return -1;
        }
        sqlite3_bind_text(stmt, 1, app_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, api_name, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 3, ts);
        sqlite3_bind_int(stmt, 4, silent_import ? 1 : 0);
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            sqlite3_finalize(stmt);
            (void)exec_sql_locked(db, "ROLLBACK;");
            pthread_mutex_unlock(&db->lock);
            return -1;
        }
        sqlite3_finalize(stmt);
        snprintf(trophy_name, sizeof(trophy_name), "%s", api_name);
    } else {
        if (sqlite3_prepare_v2(
                db->handle,
                "UPDATE trophies SET unlocked = 1, unlocked_at = ?1, "
                "  notified = CASE WHEN ?2 != 0 THEN 1 ELSE notified END "
                "WHERE app_id = ?3 AND api_name = ?4;",
                -1, &stmt, NULL) != SQLITE_OK) {
            (void)exec_sql_locked(db, "ROLLBACK;");
            pthread_mutex_unlock(&db->lock);
            return -1;
        }
        sqlite3_bind_int64(stmt, 1, ts);
        sqlite3_bind_int(stmt, 2, silent_import ? 1 : 0);
        sqlite3_bind_text(stmt, 3, app_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, api_name, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            sqlite3_finalize(stmt);
            (void)exec_sql_locked(db, "ROLLBACK;");
            pthread_mutex_unlock(&db->lock);
            return -1;
        }
        sqlite3_finalize(stmt);
    }

    int total = 0, unlocked = 0;
    if (recount_game_locked(db, app_id, &total, &unlocked) != 0) {
        (void)exec_sql_locked(db, "ROLLBACK;");
        pthread_mutex_unlock(&db->lock);
        return -1;
    }

    /* Update last_updated_at (keep max timestamp so game sorting mirrors Sony PS5) */
    if (sqlite3_prepare_v2(
            db->handle,
            "UPDATE games SET last_updated_at = MAX(last_updated_at, ?1) WHERE app_id = ?2;",
            -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, ts);
        sqlite3_bind_text(stmt, 2, app_id, -1, SQLITE_TRANSIENT);
        (void)sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    /* Fetch game title and check auto-Platinum condition (100% completion) */
    char game_title[256] = "";
    int plat_already = 0;
    if (sqlite3_prepare_v2(
            db->handle,
            "SELECT title, platinum_unlocked FROM games WHERE app_id = ?1;",
            -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, app_id, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            safe_col_text(stmt, 0, game_title, sizeof(game_title));
            plat_already = sqlite3_column_int(stmt, 1);
        }
        sqlite3_finalize(stmt);
    }

    bool plat_newly_unlocked = false;
    if (total > 0 && unlocked == total && !plat_already) {
        if (sqlite3_prepare_v2(
                db->handle,
                "UPDATE games SET platinum_unlocked = 1, platinum_at = ?1, "
                "  last_updated_at = MAX(last_updated_at, ?1) WHERE app_id = ?2;",
                -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(stmt, 1, ts);
            sqlite3_bind_text(stmt, 2, app_id, -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_DONE) {
                plat_newly_unlocked = true;
            }
            sqlite3_finalize(stmt);
        }
    }

    if (exec_sql_locked(db, "COMMIT;") != 0) {
        pthread_mutex_unlock(&db->lock);
        return -1;
    }

    pthread_mutex_unlock(&db->lock);

    if (out) {
        out->newly_unlocked = true;
        out->should_notify = (!silent_import && !already_notified);
        out->platinum_newly_unlocked = (plat_newly_unlocked && !silent_import);
        out->grade = db_grade_from_str(grade_str);
        out->rarity_pct = rarity_pct;
        out->unlocked_at = ts;
        snprintf(out->app_id, sizeof(out->app_id), "%s", app_id);
        snprintf(out->game_title, sizeof(out->game_title), "%s",
                 game_title[0] ? game_title : app_id);
        snprintf(out->api_name, sizeof(out->api_name), "%s", api_name);
        snprintf(out->trophy_name, sizeof(out->trophy_name), "%s", trophy_name);
        snprintf(out->trophy_desc, sizeof(out->trophy_desc), "%s", trophy_desc);
    }

    return 0;
}

int db_mark_notified(db_t *db, const char *app_id, const char *api_name) {
    if (!db || !db->initialized || !app_id || !api_name) return -1;
    pthread_mutex_lock(&db->lock);
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(
        db->handle,
        "UPDATE trophies SET notified = 1 WHERE app_id = ?1 AND api_name = ?2;",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        pthread_mutex_unlock(&db->lock);
        return -1;
    }
    sqlite3_bind_text(stmt, 1, app_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, api_name, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&db->lock);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

int db_set_trophy_capture(db_t *db, const char *app_id, const char *api_name,
                          const char *clip_file, const char *thumb_file) {
    if (!db || !db->initialized || !app_id || !api_name) return -1;
    pthread_mutex_lock(&db->lock);

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(
        db->handle,
        "UPDATE trophies SET "
        "  clip_file  = CASE WHEN ?1 IS NOT NULL THEN ?1 ELSE clip_file END, "
        "  thumb_file = CASE WHEN ?2 IS NOT NULL THEN ?2 ELSE thumb_file END "
        "WHERE app_id = ?3 AND api_name = ?4;",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        pthread_mutex_unlock(&db->lock);
        return -1;
    }

    if (clip_file) sqlite3_bind_text(stmt, 1, clip_file, -1, SQLITE_TRANSIENT);
    else           sqlite3_bind_null(stmt, 1);

    if (thumb_file) sqlite3_bind_text(stmt, 2, thumb_file, -1, SQLITE_TRANSIENT);
    else            sqlite3_bind_null(stmt, 2);

    sqlite3_bind_text(stmt, 3, app_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, api_name, -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&db->lock);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

int db_get_profile_summary(db_t *db, db_profile_summary_t *out) {
    if (!db || !db->initialized || !out) return -1;
    memset(out, 0, sizeof(*out));

    int bronze = 0, silver = 0, gold = 0, platinum = 0;

    pthread_mutex_lock(&db->lock);

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(
            db->handle,
            "SELECT "
            "  COALESCE(SUM(CASE WHEN grade='bronze' THEN 1 ELSE 0 END), 0), "
            "  COALESCE(SUM(CASE WHEN grade='silver' THEN 1 ELSE 0 END), 0), "
            "  COALESCE(SUM(CASE WHEN grade='gold'   THEN 1 ELSE 0 END), 0) "
            "FROM trophies WHERE unlocked != 0;",
            -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            bronze = sqlite3_column_int(stmt, 0);
            silver = sqlite3_column_int(stmt, 1);
            gold = sqlite3_column_int(stmt, 2);
        }
        sqlite3_finalize(stmt);
    }

    if (sqlite3_prepare_v2(
            db->handle,
            "SELECT COUNT(*), "
            "  COALESCE(SUM(CASE WHEN status='installed' THEN 1 ELSE 0 END), 0), "
            "  COALESCE(SUM(CASE WHEN status='archived'  THEN 1 ELSE 0 END), 0), "
            "  COALESCE(SUM(CASE WHEN platinum_unlocked != 0 THEN 1 ELSE 0 END), 0) "
            "FROM games;",
            -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            out->total_games = sqlite3_column_int(stmt, 0);
            out->installed_games = sqlite3_column_int(stmt, 1);
            out->archived_games = sqlite3_column_int(stmt, 2);
            platinum = sqlite3_column_int(stmt, 3);
        }
        sqlite3_finalize(stmt);
    }

    pthread_mutex_unlock(&db->lock);

    db_calc_sony_level(bronze, silver, gold, platinum, out);
    return 0;
}

static void fill_game_from_row(sqlite3_stmt *stmt, db_game_t *g) {
    memset(g, 0, sizeof(*g));
    safe_col_text(stmt, 0, g->app_id, sizeof(g->app_id));
    safe_col_text(stmt, 1, g->title, sizeof(g->title));
    safe_col_text(stmt, 2, g->cover_file, sizeof(g->cover_file));
    safe_col_text(stmt, 3, g->status, sizeof(g->status));
    g->total_count = sqlite3_column_int(stmt, 4);
    g->unlocked_count = sqlite3_column_int(stmt, 5);
    g->platinum_unlocked = sqlite3_column_int(stmt, 6);
    g->platinum_at = sqlite3_column_int64(stmt, 7);
    g->last_updated_at = sqlite3_column_int64(stmt, 8);
    g->bronze_unlocked = sqlite3_column_int(stmt, 9);
    g->silver_unlocked = sqlite3_column_int(stmt, 10);
    g->gold_unlocked = sqlite3_column_int(stmt, 11);
}

int db_list_games(db_t *db, db_game_t **out_games, size_t *out_count) {
    if (!db || !db->initialized || !out_games || !out_count) return -1;
    *out_games = NULL;
    *out_count = 0;

    static const char *sql =
        "SELECT g.app_id, g.title, g.cover_file, g.status, g.total_count, "
        "  g.unlocked_count, g.platinum_unlocked, g.platinum_at, g.last_updated_at, "
        "  COALESCE(SUM(CASE WHEN t.unlocked != 0 AND t.grade='bronze' THEN 1 ELSE 0 END), 0), "
        "  COALESCE(SUM(CASE WHEN t.unlocked != 0 AND t.grade='silver' THEN 1 ELSE 0 END), 0), "
        "  COALESCE(SUM(CASE WHEN t.unlocked != 0 AND t.grade='gold'   THEN 1 ELSE 0 END), 0) "
        "FROM games g "
        "LEFT JOIN trophies t ON t.app_id = g.app_id "
        "GROUP BY g.app_id "
        "ORDER BY g.last_updated_at DESC, g.title COLLATE NOCASE ASC;";

    pthread_mutex_lock(&db->lock);

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&db->lock);
        return -1;
    }

    size_t cap = 16;
    db_game_t *list = malloc(cap * sizeof(*list));
    if (!list) {
        sqlite3_finalize(stmt);
        pthread_mutex_unlock(&db->lock);
        return -1;
    }

    size_t count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        if (count == cap) {
            cap *= 2;
            db_game_t *grown = realloc(list, cap * sizeof(*list));
            if (!grown) {
                free(list);
                sqlite3_finalize(stmt);
                pthread_mutex_unlock(&db->lock);
                return -1;
            }
            list = grown;
        }
        fill_game_from_row(stmt, &list[count++]);
    }

    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&db->lock);

    *out_games = list;
    *out_count = count;
    return 0;
}

int db_get_game(db_t *db, const char *app_id, db_game_t *out_game) {
    if (!db || !db->initialized || !app_id || !out_game) return -1;

    static const char *sql =
        "SELECT g.app_id, g.title, g.cover_file, g.status, g.total_count, "
        "  g.unlocked_count, g.platinum_unlocked, g.platinum_at, g.last_updated_at, "
        "  COALESCE(SUM(CASE WHEN t.unlocked != 0 AND t.grade='bronze' THEN 1 ELSE 0 END), 0), "
        "  COALESCE(SUM(CASE WHEN t.unlocked != 0 AND t.grade='silver' THEN 1 ELSE 0 END), 0), "
        "  COALESCE(SUM(CASE WHEN t.unlocked != 0 AND t.grade='gold'   THEN 1 ELSE 0 END), 0) "
        "FROM games g "
        "LEFT JOIN trophies t ON t.app_id = g.app_id "
        "WHERE g.app_id = ?1 "
        "GROUP BY g.app_id;";

    pthread_mutex_lock(&db->lock);

    sqlite3_stmt *stmt = NULL;
    int found = -1;
    if (sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, app_id, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            fill_game_from_row(stmt, out_game);
            found = 0;
        }
        sqlite3_finalize(stmt);
    }

    pthread_mutex_unlock(&db->lock);
    return found;
}

static void fill_trophy_from_row(sqlite3_stmt *stmt, db_trophy_t *t) {
    char grade_str[16] = "bronze";
    memset(t, 0, sizeof(*t));
    t->id = sqlite3_column_int64(stmt, 0);
    safe_col_text(stmt, 1, t->app_id, sizeof(t->app_id));
    safe_col_text(stmt, 2, t->api_name, sizeof(t->api_name));
    safe_col_text(stmt, 3, t->name, sizeof(t->name));
    safe_col_text(stmt, 4, t->description, sizeof(t->description));
    t->hidden = sqlite3_column_int(stmt, 5);
    safe_col_text(stmt, 6, t->icon_unlocked, sizeof(t->icon_unlocked));
    safe_col_text(stmt, 7, t->icon_locked, sizeof(t->icon_locked));
    t->rarity_pct = sqlite3_column_double(stmt, 8);
    safe_col_text(stmt, 9, grade_str, sizeof(grade_str));
    t->grade = db_grade_from_str(grade_str);
    t->unlocked = sqlite3_column_int(stmt, 10);
    t->unlocked_at = sqlite3_column_int64(stmt, 11);
    t->notified = sqlite3_column_int(stmt, 12);
    safe_col_text(stmt, 13, t->clip_file, sizeof(t->clip_file));
    safe_col_text(stmt, 14, t->thumb_file, sizeof(t->thumb_file));
}

int db_list_trophies(db_t *db, const char *app_id,
                     db_trophy_t **out_trophies, size_t *out_count) {
    if (!db || !db->initialized || !app_id || !out_trophies || !out_count) return -1;
    *out_trophies = NULL;
    *out_count = 0;

    static const char *sql =
        "SELECT id, app_id, api_name, name, description, hidden, "
        "  icon_unlocked, icon_locked, rarity_pct, grade, unlocked, "
        "  unlocked_at, notified, clip_file, thumb_file "
        "FROM trophies WHERE app_id = ?1 "
        "ORDER BY unlocked DESC, unlocked_at DESC, id ASC;";

    pthread_mutex_lock(&db->lock);

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&db->lock);
        return -1;
    }

    sqlite3_bind_text(stmt, 1, app_id, -1, SQLITE_TRANSIENT);

    size_t cap = 32;
    db_trophy_t *list = malloc(cap * sizeof(*list));
    if (!list) {
        sqlite3_finalize(stmt);
        pthread_mutex_unlock(&db->lock);
        return -1;
    }

    size_t count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        if (count == cap) {
            cap *= 2;
            db_trophy_t *grown = realloc(list, cap * sizeof(*list));
            if (!grown) {
                free(list);
                sqlite3_finalize(stmt);
                pthread_mutex_unlock(&db->lock);
                return -1;
            }
            list = grown;
        }
        fill_trophy_from_row(stmt, &list[count++]);
    }

    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&db->lock);

    *out_trophies = list;
    *out_count = count;
    return 0;
}

int db_get_trophy(db_t *db, const char *app_id, const char *api_name,
                  db_trophy_t *out_trophy) {
    if (!db || !db->initialized || !app_id || !api_name || !out_trophy) return -1;

    static const char *sql =
        "SELECT id, app_id, api_name, name, description, hidden, "
        "  icon_unlocked, icon_locked, rarity_pct, grade, unlocked, "
        "  unlocked_at, notified, clip_file, thumb_file "
        "FROM trophies WHERE app_id = ?1 AND api_name = ?2;";

    pthread_mutex_lock(&db->lock);

    sqlite3_stmt *stmt = NULL;
    int found = -1;
    if (sqlite3_prepare_v2(db->handle, sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, app_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, api_name, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            fill_trophy_from_row(stmt, out_trophy);
            found = 0;
        }
        sqlite3_finalize(stmt);
    }

    pthread_mutex_unlock(&db->lock);
    return found;
}
