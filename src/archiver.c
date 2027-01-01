#include "archiver.h"
#include "config.h"
#include "logger.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static bool file_exists_nonempty(const char *path) {
    struct stat st;
    if (!path || path[0] == '\0') return false;
    if (lstat(path, &st) != 0) return false;
    return S_ISREG(st.st_mode) && st.st_size > 0;
}

int archiver_copy_file(const char *src_path, const char *dst_path) {
    if (!src_path || !dst_path || src_path[0] == '\0' || dst_path[0] == '\0') {
        return -1;
    }

    struct stat st;
    if (lstat(src_path, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
        return -1;
    }

    char tmp_path[PLAYDEN_PATH_MAX + 8];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", dst_path) >= (int)sizeof(tmp_path)) {
        return -1;
    }

    FILE *in = fopen(src_path, "rb");
    if (!in) return -1;

    FILE *out = fopen(tmp_path, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }

    uint8_t buf[32768];
    size_t nread;
    bool ok = true;
    while ((nread = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, nread, out) != nread) {
            ok = false;
            break;
        }
    }
    if (ferror(in)) ok = false;

    fclose(in);
    if (fflush(out) != 0) ok = false;
    if (fclose(out) != 0) ok = false;

    if (!ok) {
        (void)remove(tmp_path);
        return -1;
    }

    if (rename(tmp_path, dst_path) != 0) {
        (void)remove(tmp_path);
        return -1;
    }

    return 0;
}

static void sanitize_flat_filename(const char *src_ref, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!src_ref || src_ref[0] == '\0') return;

    /* Extract basename across both '/' and '\' */
    const char *base = src_ref;
    for (const char *p = src_ref; *p; p++) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }
    if (*base == '\0') return;

    size_t j = 0;
    for (const char *p = base; *p && j + 1 < out_size; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '_' || c == '-' || c == '.') {
            out[j++] = (char)c;
        } else {
            out[j++] = '_';
        }
    }
    out[j] = '\0';

    /* Prevent dot-only filenames */
    if (strcmp(out, ".") == 0 || strcmp(out, "..") == 0) {
        out[0] = '\0';
    }
}

static const char *cover_extension(const char *path) {
    if (!path) return ".png";
    const char *dot = strrchr(path, '.');
    if (!dot) return ".png";
    if (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0) {
        return ".jpg";
    }
    if (strcasecmp(dot, ".webp") == 0) {
        return ".webp";
    }
    return ".png";
}

int archiver_archive_game(db_t *db, const playden_paths_t *paths,
                          const scanned_game_t *game,
                          bool *out_was_new_game) {
    if (!db || !paths || !game || game->app_id[0] == '\0') return -1;

    db_game_t existing;
    bool already_in_db = (db_get_game(db, game->app_id, &existing) == 0);
    if (out_was_new_game) *out_was_new_game = !already_in_db;

    char game_dir[PLAYDEN_PATH_MAX];
    char icons_dir[PLAYDEN_PATH_MAX];
    char captures_dir[PLAYDEN_PATH_MAX];
    char schema_dst[PLAYDEN_PATH_MAX];

    if (snprintf(game_dir, sizeof(game_dir), "%s/%s",
                 paths->games_dir, game->app_id) >= (int)sizeof(game_dir) ||
        snprintf(icons_dir, sizeof(icons_dir), "%s/icons",
                 game_dir) >= (int)sizeof(icons_dir) ||
        snprintf(captures_dir, sizeof(captures_dir), "%s/captures",
                 game_dir) >= (int)sizeof(captures_dir) ||
        snprintf(schema_dst, sizeof(schema_dst), "%s/schema.json",
                 game_dir) >= (int)sizeof(schema_dst)) {
        return -1;
    }

    if (playden_mkdir_p(game_dir, 0755) != 0 ||
        playden_mkdir_p(icons_dir, 0755) != 0 ||
        playden_mkdir_p(captures_dir, 0755) != 0) {
        LOG_ERROR("ARCHIVER", "Failed creating archive dirs for app_id=%s", game->app_id);
        return -1;
    }

    /* 1. Archive game cover image once */
    char cover_filename[64] = "";
    if (already_in_db && existing.cover_file[0] != '\0') {
        char existing_cover[PLAYDEN_PATH_MAX];
        if (snprintf(existing_cover, sizeof(existing_cover), "%s/%s",
                     game_dir, existing.cover_file) < (int)sizeof(existing_cover) &&
            file_exists_nonempty(existing_cover)) {
            snprintf(cover_filename, sizeof(cover_filename), "%s", existing.cover_file);
        }
    }

    if (cover_filename[0] == '\0' && game->cover_src_path[0] != '\0') {
        const char *ext = cover_extension(game->cover_src_path);
        snprintf(cover_filename, sizeof(cover_filename), "cover%s", ext);
        char cover_dst[PLAYDEN_PATH_MAX];
        if (snprintf(cover_dst, sizeof(cover_dst), "%s/%s",
                     game_dir, cover_filename) < (int)sizeof(cover_dst)) {
            if (!file_exists_nonempty(cover_dst)) {
                if (archiver_copy_file(game->cover_src_path, cover_dst) != 0) {
                    cover_filename[0] = '\0';
                }
            }
        }
    }

    /* 2. Upsert game row as installed (preserves existing cover/platinum/timestamps) */
    if (db_upsert_game(db, game->app_id, game->title, cover_filename, "installed") != 0) {
        LOG_ERROR("ARCHIVER", "db_upsert_game failed for app_id=%s", game->app_id);
        return -1;
    }

    /* 3. Archive schema.json and trophy icons once */
    if (game->has_schema && game->schema_json_path[0] != '\0') {
        bool need_schema_copy = !file_exists_nonempty(schema_dst);
        if (!need_schema_copy) {
            struct stat s_src, s_dst;
            if (lstat(game->schema_json_path, &s_src) == 0 &&
                lstat(schema_dst, &s_dst) == 0 &&
                s_src.st_size != s_dst.st_size) {
                need_schema_copy = true;
            }
        }
        if (need_schema_copy) {
            (void)archiver_copy_file(game->schema_json_path, schema_dst);
        }

        const char *parse_src = file_exists_nonempty(schema_dst)
                                    ? schema_dst
                                    : game->schema_json_path;
        db_trophy_schema_t *entries = NULL;
        size_t count = 0;
        if (scanner_parse_schema_json(parse_src, &entries, &count) == 0) {
            for (size_t i = 0; i < count; i++) {
                /* Archive unlocked icon once */
                if (entries[i].icon_unlocked[0] != '\0') {
                    char src_icon[PLAYDEN_PATH_MAX];
                    char flat_name[256];
                    sanitize_flat_filename(entries[i].icon_unlocked, flat_name, sizeof(flat_name));
                    if (flat_name[0] != '\0') {
                        char dst_icon[PLAYDEN_PATH_MAX];
                        if (snprintf(dst_icon, sizeof(dst_icon), "%s/%s",
                                     icons_dir, flat_name) < (int)sizeof(dst_icon)) {
                            if (!file_exists_nonempty(dst_icon) &&
                                scanner_resolve_icon_path(game->steam_settings_dir,
                                                          entries[i].icon_unlocked,
                                                          src_icon, sizeof(src_icon))) {
                                (void)archiver_copy_file(src_icon, dst_icon);
                            }
                            if (file_exists_nonempty(dst_icon)) {
                                snprintf(entries[i].icon_unlocked,
                                         sizeof(entries[i].icon_unlocked), "%s", flat_name);
                            } else {
                                entries[i].icon_unlocked[0] = '\0';
                            }
                        }
                    } else {
                        entries[i].icon_unlocked[0] = '\0';
                    }
                }

                /* Archive locked/gray icon once */
                if (entries[i].icon_locked[0] != '\0') {
                    char src_icon[PLAYDEN_PATH_MAX];
                    char flat_name[256];
                    sanitize_flat_filename(entries[i].icon_locked, flat_name, sizeof(flat_name));
                    if (flat_name[0] != '\0') {
                        char dst_icon[PLAYDEN_PATH_MAX];
                        if (snprintf(dst_icon, sizeof(dst_icon), "%s/%s",
                                     icons_dir, flat_name) < (int)sizeof(dst_icon)) {
                            if (!file_exists_nonempty(dst_icon) &&
                                scanner_resolve_icon_path(game->steam_settings_dir,
                                                          entries[i].icon_locked,
                                                          src_icon, sizeof(src_icon))) {
                                (void)archiver_copy_file(src_icon, dst_icon);
                            }
                            if (file_exists_nonempty(dst_icon)) {
                                snprintf(entries[i].icon_locked,
                                         sizeof(entries[i].icon_locked), "%s", flat_name);
                            } else {
                                entries[i].icon_locked[0] = '\0';
                            }
                        }
                    } else {
                        entries[i].icon_locked[0] = '\0';
                    }
                }
            }

            if (db_upsert_trophy_schema(db, game->app_id, entries, count) != 0) {
                LOG_WARN("ARCHIVER", "Failed upserting %zu trophies for app_id=%s",
                         count, game->app_id);
            }
            free(entries);
        } else {
            LOG_WARN("ARCHIVER", "Failed parsing achievements schema for app_id=%s: %s",
                     game->app_id, parse_src);
        }
    }

    if (!already_in_db) {
        LOG_INFO("ARCHIVER", "Archived new Playden game: app_id=%s title='%s'",
                 game->app_id, game->title);
    }

    return 0;
}

int archiver_sync_all(db_t *db, const playden_paths_t *paths,
                      const scanner_result_t *scan,
                      int *out_newly_archived) {
    if (!db || !paths || !scan) return -1;

    int newly_archived = 0;
    const char **active_ids = NULL;
    if (scan->count > 0) {
        active_ids = calloc(scan->count, sizeof(*active_ids));
        if (!active_ids) return -1;
    }

    size_t active_count = 0;
    for (size_t i = 0; i < scan->count; i++) {
        bool was_new = false;
        if (archiver_archive_game(db, paths, &scan->games[i], &was_new) == 0) {
            if (was_new) newly_archived++;
            active_ids[active_count++] = scan->games[i].app_id;
        }
    }

    /* Any game previously archived that is no longer installed becomes 'archived'
     * without deleting any database records, icons, covers, or captures. */
    (void)db_mark_missing_games_archived(db, active_ids, active_count);

    free(active_ids);
    if (out_newly_archived) *out_newly_archived = newly_archived;
    return 0;
}
