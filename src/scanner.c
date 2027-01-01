#include "scanner.h"
#include "logger.h"

#include "cJSON.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

/* =========================================================================
 * Strict Symlink-Free Filesystem Helpers (Wine bottle loop protection)
 * ========================================================================= */

static bool is_skipped_wine_dir(const char *name) {
    if (!name || name[0] == '\0') return true;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return true;
    if (strcasecmp(name, "dosdevices") == 0) return true;
    if (strcasecmp(name, "windows") == 0) return true;
    if (strcasecmp(name, "ProgramData") == 0) return true;
    if (strcasecmp(name, "$RECYCLE.BIN") == 0) return true;
    if (strcasecmp(name, "System Volume Information") == 0) return true;
    return false;
}

static bool has_suffix_ci(const char *str, const char *suffix) {
    if (!str || !suffix) return false;
    size_t slen = strlen(str);
    size_t suflen = strlen(suffix);
    if (slen < suflen) return false;
    return strcasecmp(str + slen - suflen, suffix) == 0;
}

static bool is_regular_file_nosymlink(const char *path) {
    struct stat st;
    if (!path || path[0] == '\0') return false;
    if (lstat(path, &st) != 0) return false;
    if (S_ISLNK(st.st_mode)) return false;
    return S_ISREG(st.st_mode);
}

static bool is_dir_nosymlink(const char *path) {
    struct stat st;
    if (!path || path[0] == '\0') return false;
    if (lstat(path, &st) != 0) return false;
    if (S_ISLNK(st.st_mode)) return false;
    return S_ISDIR(st.st_mode);
}

static bool join_path(char *dst, size_t dst_size, const char *a, const char *b) {
    if (!dst || dst_size == 0 || !a || !b) return false;
    size_t alen = strlen(a);
    while (alen > 1 && a[alen - 1] == '/') alen--;
    int n = snprintf(dst, dst_size, "%.*s/%s", (int)alen, a, b);
    return (n > 0 && (size_t)n < dst_size);
}

static void trim_whitespace(char *s) {
    if (!s) return;
    char *start = s;
    while (*start && isspace((unsigned char)*start)) start++;
    if (start != s) memmove(s, start, strlen(start) + 1);
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
}

static bool is_numeric_appid(const char *s) {
    if (!s || s[0] == '\0') return false;
    size_t len = 0;
    for (const char *p = s; *p; p++) {
        if (!isdigit((unsigned char)*p)) return false;
        len++;
    }
    return len >= 1 && len <= 16;
}

static bool read_small_text_file(const char *path, char *out, size_t out_size) {
    if (!is_regular_file_nosymlink(path) || !out || out_size == 0) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(out, 1, out_size - 1u, f);
    fclose(f);
    out[n] = '\0';
    /* Strip UTF-8 BOM if present */
    if (n >= 3 && (unsigned char)out[0] == 0xEF &&
        (unsigned char)out[1] == 0xBB && (unsigned char)out[2] == 0xBF) {
        memmove(out, out + 3, n - 2);
    }
    trim_whitespace(out);
    return out[0] != '\0';
}

static char *read_entire_file_nosymlink(const char *path, size_t max_bytes) {
    struct stat st;
    if (lstat(path, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
        return NULL;
    }
    if (st.st_size < 0 || (size_t)st.st_size > max_bytes) return NULL;

    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t sz = (size_t)st.st_size;
    char *buf = malloc(sz + 1u);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = (sz > 0) ? fread(buf, 1, sz, f) : 0;
    fclose(f);
    buf[got] = '\0';
    return buf;
}

/* =========================================================================
 * Localized String Extractor (gbe_fork achievements.json)
 * Supports direct string OR language object:
 *   Priority: "arabic" -> "english" -> case-insensitive ar/en -> first string
 * ========================================================================= */

static void extract_localized_text(const cJSON *item, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!item) return;

    if (cJSON_IsString(item) && item->valuestring) {
        snprintf(out, out_size, "%s", item->valuestring);
        return;
    }

    if (!cJSON_IsObject(item)) return;

    /* 1. Exact priority: "arabic" */
    const cJSON *ar = cJSON_GetObjectItemCaseSensitive(item, "arabic");
    if (cJSON_IsString(ar) && ar->valuestring && ar->valuestring[0] != '\0') {
        snprintf(out, out_size, "%s", ar->valuestring);
        return;
    }

    /* 2. Exact priority: "english" */
    const cJSON *en = cJSON_GetObjectItemCaseSensitive(item, "english");
    if (cJSON_IsString(en) && en->valuestring && en->valuestring[0] != '\0') {
        snprintf(out, out_size, "%s", en->valuestring);
        return;
    }

    /* 3. Case-insensitive fallback for arabic / ar / english / en */
    const cJSON *ar_ci = NULL;
    const cJSON *en_ci = NULL;
    const cJSON *first_str = NULL;
    const cJSON *child = NULL;
    cJSON_ArrayForEach(child, item) {
        if (!cJSON_IsString(child) || !child->valuestring || child->valuestring[0] == '\0') {
            continue;
        }
        if (!first_str) first_str = child;
        if (child->string) {
            if (!ar_ci && (strcasecmp(child->string, "arabic") == 0 ||
                           strcasecmp(child->string, "ar") == 0 ||
                           strncasecmp(child->string, "ar-", 3) == 0 ||
                           strncasecmp(child->string, "ar_", 3) == 0)) {
                ar_ci = child;
            } else if (!en_ci && (strcasecmp(child->string, "english") == 0 ||
                                  strcasecmp(child->string, "en") == 0 ||
                                  strncasecmp(child->string, "en-", 3) == 0 ||
                                  strncasecmp(child->string, "en_", 3) == 0)) {
                en_ci = child;
            }
        }
    }

    const cJSON *chosen = ar_ci ? ar_ci : (en_ci ? en_ci : first_str);
    if (chosen && chosen->valuestring) {
        snprintf(out, out_size, "%s", chosen->valuestring);
    }
}

static int parse_hidden_flag(const cJSON *item) {
    if (!item) return 0;
    if (cJSON_IsBool(item)) return cJSON_IsTrue(item) ? 1 : 0;
    if (cJSON_IsNumber(item)) return (item->valueint != 0) ? 1 : 0;
    if (cJSON_IsString(item) && item->valuestring) {
        if (strcmp(item->valuestring, "1") == 0 ||
            strcasecmp(item->valuestring, "true") == 0) {
            return 1;
        }
    }
    return 0;
}

static double parse_rarity_pct(const cJSON *obj) {
    static const char *const k_keys[] = {
        "unlock_percentage", "rarity", "rarity_pct", "percent", "global_percent"
    };
    for (size_t i = 0; i < sizeof(k_keys) / sizeof(k_keys[0]); i++) {
        const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, k_keys[i]);
        if (!it) continue;
        if (cJSON_IsNumber(it)) {
            double v = it->valuedouble;
            if (v >= 0.0 && v <= 100.0) return v;
        } else if (cJSON_IsString(it) && it->valuestring && it->valuestring[0] != '\0') {
            char *endp = NULL;
            double v = strtod(it->valuestring, &endp);
            if (endp != it->valuestring && v >= 0.0 && v <= 100.0) return v;
        }
    }
    return -1.0;
}

int scanner_parse_schema_json(const char *schema_path,
                              db_trophy_schema_t **out_entries,
                              size_t *out_count) {
    if (!schema_path || !out_entries || !out_count) return -1;
    *out_entries = NULL;
    *out_count = 0;

    char *text = read_entire_file_nosymlink(schema_path, 8u * 1024u * 1024u);
    if (!text) return -1;

    /* Strip UTF-8 BOM if present */
    const char *json_start = text;
    if ((unsigned char)json_start[0] == 0xEF &&
        (unsigned char)json_start[1] == 0xBB &&
        (unsigned char)json_start[2] == 0xBF) {
        json_start += 3;
    }

    cJSON *root = cJSON_Parse(json_start);
    free(text);
    if (!root) return -1;

    /* Support root array (standard gbe_fork), {"achievements": [...]}, or
     * Steam GetSchemaForGame wrapper {"game":{"availableGameStats":{"achievements":[...]}}} */
    const cJSON *arr = NULL;
    if (cJSON_IsArray(root)) {
        arr = root;
    } else if (cJSON_IsObject(root)) {
        const cJSON *inner = cJSON_GetObjectItemCaseSensitive(root, "achievements");
        if (cJSON_IsArray(inner)) {
            arr = inner;
        } else {
            const cJSON *game_obj = cJSON_GetObjectItemCaseSensitive(root, "game");
            if (cJSON_IsObject(game_obj)) {
                const cJSON *stats = cJSON_GetObjectItemCaseSensitive(game_obj, "availableGameStats");
                if (cJSON_IsObject(stats)) {
                    const cJSON *achs = cJSON_GetObjectItemCaseSensitive(stats, "achievements");
                    if (cJSON_IsArray(achs)) arr = achs;
                }
            }
        }
    }

    if (!arr) {
        cJSON_Delete(root);
        return -1;
    }

    int n = cJSON_GetArraySize(arr);
    if (n <= 0) {
        cJSON_Delete(root);
        return 0;
    }

    db_trophy_schema_t *list = calloc((size_t)n, sizeof(*list));
    if (!list) {
        cJSON_Delete(root);
        return -1;
    }

    size_t count = 0;
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, arr) {
        if (!cJSON_IsObject(item)) continue;

        const cJSON *name_key = cJSON_GetObjectItemCaseSensitive(item, "name");
        if (!cJSON_IsString(name_key) || !name_key->valuestring || name_key->valuestring[0] == '\0') {
            continue;
        }

        db_trophy_schema_t *e = &list[count];
        snprintf(e->api_name, sizeof(e->api_name), "%s", name_key->valuestring);

        const cJSON *disp = cJSON_GetObjectItemCaseSensitive(item, "displayName");
        extract_localized_text(disp, e->name, sizeof(e->name));
        if (e->name[0] == '\0') {
            snprintf(e->name, sizeof(e->name), "%s", e->api_name);
        }

        const cJSON *desc = cJSON_GetObjectItemCaseSensitive(item, "description");
        extract_localized_text(desc, e->description, sizeof(e->description));

        e->hidden = parse_hidden_flag(cJSON_GetObjectItemCaseSensitive(item, "hidden"));
        e->rarity_pct = parse_rarity_pct(item);

        const cJSON *icon = cJSON_GetObjectItemCaseSensitive(item, "icon");
        if (cJSON_IsString(icon) && icon->valuestring) {
            snprintf(e->icon_unlocked, sizeof(e->icon_unlocked), "%s", icon->valuestring);
        }

        const cJSON *icongray = cJSON_GetObjectItemCaseSensitive(item, "icon_gray");
        if (!icongray) icongray = cJSON_GetObjectItemCaseSensitive(item, "icongray");
        if (cJSON_IsString(icongray) && icongray->valuestring) {
            snprintf(e->icon_locked, sizeof(e->icon_locked), "%s", icongray->valuestring);
        }

        count++;
    }

    cJSON_Delete(root);
    *out_entries = list;
    *out_count = count;
    return 0;
}

bool scanner_resolve_icon_path(const char *steam_settings_dir,
                               const char *icon_ref,
                               char *out_path, size_t out_size) {
    if (!steam_settings_dir || !icon_ref || icon_ref[0] == '\0' || !out_path || out_size == 0) {
        return false;
    }

    /* Normalize Windows backslashes and block directory traversal */
    char rel[512];
    snprintf(rel, sizeof(rel), "%s", icon_ref);
    for (char *p = rel; *p; p++) {
        if (*p == '\\') *p = '/';
    }
    if (strstr(rel, "..") != NULL) return false;

    const char *base = strrchr(rel, '/');
    base = base ? (base + 1) : rel;

    char cand[PLAYDEN_PATH_MAX];

    /* 1. Direct relative to steam_settings/ (e.g. images/ach1.jpg) */
    if (join_path(cand, sizeof(cand), steam_settings_dir, rel) &&
        is_regular_file_nosymlink(cand)) {
        snprintf(out_path, out_size, "%s", cand);
        return true;
    }

    /* 2. steam_settings/images/<basename> */
    char sub[PLAYDEN_PATH_MAX];
    if (join_path(sub, sizeof(sub), steam_settings_dir, "images") &&
        join_path(cand, sizeof(cand), sub, base) &&
        is_regular_file_nosymlink(cand)) {
        snprintf(out_path, out_size, "%s", cand);
        return true;
    }

    /* 3. steam_settings/achievement_images/<rel or basename> */
    if (join_path(sub, sizeof(sub), steam_settings_dir, "achievement_images")) {
        if (join_path(cand, sizeof(cand), sub, rel) && is_regular_file_nosymlink(cand)) {
            snprintf(out_path, out_size, "%s", cand);
            return true;
        }
        if (join_path(cand, sizeof(cand), sub, base) && is_regular_file_nosymlink(cand)) {
            snprintf(out_path, out_size, "%s", cand);
            return true;
        }
    }

    return false;
}

/* =========================================================================
 * Game Discovery Helpers (steam_api*.dll, steam_appid, local_save, covers)
 * ========================================================================= */

static bool is_steam_api_dll_name(const char *name) {
    if (!name) return false;
    if (has_suffix_ci(name, ".orig")) return false;
    return (strcasecmp(name, "steam_api.dll") == 0 ||
            strcasecmp(name, "steam_api64.dll") == 0);
}

static bool find_steam_api_recursive(const char *dir_path, int depth,
                                     char *out_dll_dir, size_t out_dll_size,
                                     char *out_settings_dir, size_t out_settings_size) {
    if (depth > SCANNER_MAX_DEPTH) return false;
    if (!is_dir_nosymlink(dir_path)) return false;

    DIR *d = opendir(dir_path);
    if (!d) return false;

    bool found_dll_here = false;
    bool has_settings_here = false;
    char settings_here[PLAYDEN_PATH_MAX] = "";

    /* Pass 1: inspect files and immediate steam_settings in current dir */
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (is_skipped_wine_dir(ent->d_name)) continue;

        char child[PLAYDEN_PATH_MAX];
        if (!join_path(child, sizeof(child), dir_path, ent->d_name)) continue;

        struct stat st;
        if (lstat(child, &st) != 0) continue;
        if (S_ISLNK(st.st_mode)) continue; /* NEVER follow symlinks */

        if (S_ISREG(st.st_mode) && is_steam_api_dll_name(ent->d_name)) {
            found_dll_here = true;
        } else if (S_ISDIR(st.st_mode) && strcasecmp(ent->d_name, "steam_settings") == 0) {
            has_settings_here = true;
            snprintf(settings_here, sizeof(settings_here), "%s", child);
        }
    }

    if (found_dll_here && has_settings_here) {
        snprintf(out_dll_dir, out_dll_size, "%s", dir_path);
        snprintf(out_settings_dir, out_settings_size, "%s", settings_here);
        closedir(d);
        return true;
    }

    /* Record fallback if steam_api*.dll is found without adjacent steam_settings */
    bool recorded_fallback = false;
    if (found_dll_here && out_dll_dir[0] == '\0') {
        snprintf(out_dll_dir, out_dll_size, "%s", dir_path);
        recorded_fallback = true;
    }
    if (has_settings_here && out_settings_dir[0] == '\0') {
        snprintf(out_settings_dir, out_settings_size, "%s", settings_here);
        if (out_dll_dir[0] == '\0') {
            snprintf(out_dll_dir, out_dll_size, "%s", dir_path);
        }
    }

    /* Pass 2: recurse into subdirectories up to SCANNER_MAX_DEPTH */
    if (depth < SCANNER_MAX_DEPTH) {
        rewinddir(d);
        while ((ent = readdir(d)) != NULL) {
            if (is_skipped_wine_dir(ent->d_name)) continue;
            if (strcasecmp(ent->d_name, "steam_settings") == 0) continue;

            char child[PLAYDEN_PATH_MAX];
            if (!join_path(child, sizeof(child), dir_path, ent->d_name)) continue;

            struct stat st;
            if (lstat(child, &st) != 0) continue;
            if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) continue;

            if (find_steam_api_recursive(child, depth + 1,
                                         out_dll_dir, out_dll_size,
                                         out_settings_dir, out_settings_size)) {
                closedir(d);
                return true;
            }
        }
    }

    closedir(d);
    return recorded_fallback && out_settings_dir[0] != '\0';
}

static bool detect_appid_for_game(const char *game_root, const char *dll_dir,
                                  const char *steam_settings_dir,
                                  char *out_appid, size_t out_size) {
    char cand[PLAYDEN_PATH_MAX];
    char buf[128];

    /* 1. steam_settings/steam_appid.txt */
    if (steam_settings_dir && steam_settings_dir[0] != '\0' &&
        join_path(cand, sizeof(cand), steam_settings_dir, "steam_appid.txt") &&
        read_small_text_file(cand, buf, sizeof(buf)) && is_numeric_appid(buf)) {
        snprintf(out_appid, out_size, "%s", buf);
        return true;
    }

    /* 2. <dll_dir>/steam_appid.txt */
    if (dll_dir && dll_dir[0] != '\0' &&
        join_path(cand, sizeof(cand), dll_dir, "steam_appid.txt") &&
        read_small_text_file(cand, buf, sizeof(buf)) && is_numeric_appid(buf)) {
        snprintf(out_appid, out_size, "%s", buf);
        return true;
    }

    /* 3. <game_root>/steam_appid.txt */
    if (game_root && game_root[0] != '\0' &&
        join_path(cand, sizeof(cand), game_root, "steam_appid.txt") &&
        read_small_text_file(cand, buf, sizeof(buf)) && is_numeric_appid(buf)) {
        snprintf(out_appid, out_size, "%s", buf);
        return true;
    }

    /* 4. Numeric folder basename (e.g. /data/playden-games/1245620) */
    if (game_root) {
        const char *base = strrchr(game_root, '/');
        base = base ? (base + 1) : game_root;
        if (is_numeric_appid(base)) {
            snprintf(out_appid, out_size, "%s", base);
            return true;
        }
    }

    return false;
}

static void detect_game_title(const char *game_root, const char *steam_settings_dir,
                              const char *app_id, char *out_title, size_t out_size) {
    char cand[PLAYDEN_PATH_MAX];
    char buf[256];

    if (steam_settings_dir && steam_settings_dir[0] != '\0' &&
        join_path(cand, sizeof(cand), steam_settings_dir, "game_name.txt") &&
        read_small_text_file(cand, buf, sizeof(buf))) {
        snprintf(out_title, out_size, "%s", buf);
        return;
    }

    /* Check Playden metadata JSON files if present */
    static const char *const k_meta_files[] = {"playden.json", "metadata.json", "game.json"};
    for (size_t i = 0; i < sizeof(k_meta_files) / sizeof(k_meta_files[0]); i++) {
        if (join_path(cand, sizeof(cand), game_root, k_meta_files[i])) {
            char *txt = read_entire_file_nosymlink(cand, 256u * 1024u);
            if (txt) {
                cJSON *root = cJSON_Parse(txt);
                free(txt);
                if (root && cJSON_IsObject(root)) {
                    const cJSON *t = cJSON_GetObjectItemCaseSensitive(root, "name");
                    if (!t) t = cJSON_GetObjectItemCaseSensitive(root, "title");
                    if (cJSON_IsString(t) && t->valuestring && t->valuestring[0] != '\0') {
                        snprintf(out_title, out_size, "%s", t->valuestring);
                        cJSON_Delete(root);
                        return;
                    }
                }
                if (root) cJSON_Delete(root);
            }
        }
    }

    const char *base = strrchr(game_root, '/');
    base = base ? (base + 1) : game_root;
    if (base && base[0] != '\0') {
        snprintf(out_title, out_size, "%s", base);
    } else {
        snprintf(out_title, out_size, "App %s", app_id);
    }
}

static void detect_game_cover(const char *game_root, char *out_cover, size_t out_size) {
    static const char *const k_cover_names[] = {
        "cover.png", "cover.jpg", "cover.jpeg",
        "header.jpg", "header.png",
        "library_600x900.jpg", "library_600x900.png",
        "icon0.png", "sce_sys/icon0.png", "sce_sys/pic0.png"
    };
    char cand[PLAYDEN_PATH_MAX];
    for (size_t i = 0; i < sizeof(k_cover_names) / sizeof(k_cover_names[0]); i++) {
        if (join_path(cand, sizeof(cand), game_root, k_cover_names[i]) &&
            is_regular_file_nosymlink(cand)) {
            snprintf(out_cover, out_size, "%s", cand);
            return;
        }
    }
}

static bool probe_save_dir_for_file(const char *save_dir,
                                    char *out_file, size_t out_size,
                                    bool *out_is_ini) {
    char cand[PLAYDEN_PATH_MAX];
    if (!is_dir_nosymlink(save_dir)) return false;

    if (join_path(cand, sizeof(cand), save_dir, "achievements.json") &&
        is_regular_file_nosymlink(cand)) {
        snprintf(out_file, out_size, "%s", cand);
        if (out_is_ini) *out_is_ini = false;
        return true;
    }
    if (join_path(cand, sizeof(cand), save_dir, "achievements.ini") &&
        is_regular_file_nosymlink(cand)) {
        snprintf(out_file, out_size, "%s", cand);
        if (out_is_ini) *out_is_ini = true;
        return true;
    }
    return false;
}

static bool parse_local_save_path(const char *steam_settings_dir,
                                  const char *dll_dir,
                                  const char *app_id,
                                  char *out_save_dir, size_t out_dir_size) {
    if (!steam_settings_dir || steam_settings_dir[0] == '\0') return false;

    char raw_path[PLAYDEN_PATH_MAX] = "";
    char cand[PLAYDEN_PATH_MAX];

    /* 1. steam_settings/local_save.txt */
    if (join_path(cand, sizeof(cand), steam_settings_dir, "local_save.txt")) {
        (void)read_small_text_file(cand, raw_path, sizeof(raw_path));
    }

    /* 2. steam_settings/configs.user.ini -> local_save_path=... */
    if (raw_path[0] == '\0' &&
        join_path(cand, sizeof(cand), steam_settings_dir, "configs.user.ini")) {
        char *txt = read_entire_file_nosymlink(cand, 64u * 1024u);
        if (txt) {
            char *saveptr = NULL;
            for (char *line = strtok_r(txt, "\r\n", &saveptr);
                 line != NULL;
                 line = strtok_r(NULL, "\r\n", &saveptr)) {
                trim_whitespace(line);
                if (line[0] == '#' || line[0] == ';' || line[0] == '[') continue;
                char *eq = strchr(line, '=');
                if (!eq) continue;
                *eq = '\0';
                char *key = line;
                char *val = eq + 1;
                trim_whitespace(key);
                trim_whitespace(val);
                if (strcasecmp(key, "local_save_path") == 0 && val[0] != '\0') {
                    snprintf(raw_path, sizeof(raw_path), "%s", val);
                    break;
                }
            }
            free(txt);
        }
    }

    if (raw_path[0] == '\0') return false;

    for (char *p = raw_path; *p; p++) {
        if (*p == '\\') *p = '/';
    }

    /* Strip trailing slash */
    size_t rlen = strlen(raw_path);
    while (rlen > 1 && raw_path[rlen - 1] == '/') raw_path[--rlen] = '\0';

    char base_dir[PLAYDEN_PATH_MAX];
    if (raw_path[0] == '/') {
        snprintf(base_dir, sizeof(base_dir), "%s", raw_path);
    } else if (dll_dir && dll_dir[0] != '\0') {
        if (!join_path(base_dir, sizeof(base_dir), dll_dir, raw_path)) return false;
    } else {
        return false;
    }

    /* Try <base_dir>/<app_id> first, then <base_dir> directly */
    char with_app[PLAYDEN_PATH_MAX];
    if (app_id && app_id[0] != '\0' &&
        join_path(with_app, sizeof(with_app), base_dir, app_id) &&
        is_dir_nosymlink(with_app)) {
        snprintf(out_save_dir, out_dir_size, "%s", with_app);
        return true;
    }

    if (is_dir_nosymlink(base_dir)) {
        snprintf(out_save_dir, out_dir_size, "%s", base_dir);
        return true;
    }

    return false;
}

static bool probe_roaming_dir_for_appid(const char *roaming_dir, const char *app_id,
                                        char *out_save_dir, size_t out_dir_size,
                                        char *out_save_file, size_t out_file_size,
                                        bool *out_is_ini) {
    static const char *const k_emu_folders[] = {
        "GSE Saves", "Goldberg SteamEmu Saves"
    };
    char emu_dir[PLAYDEN_PATH_MAX];
    char app_dir[PLAYDEN_PATH_MAX];

    for (size_t i = 0; i < sizeof(k_emu_folders) / sizeof(k_emu_folders[0]); i++) {
        if (!join_path(emu_dir, sizeof(emu_dir), roaming_dir, k_emu_folders[i])) continue;
        if (!is_dir_nosymlink(emu_dir)) continue;

        if (!join_path(app_dir, sizeof(app_dir), emu_dir, app_id)) continue;
        if (!is_dir_nosymlink(app_dir)) continue;

        snprintf(out_save_dir, out_dir_size, "%s", app_dir);
        (void)probe_save_dir_for_file(app_dir, out_save_file, out_file_size, out_is_ini);
        return true;
    }
    return false;
}

/* Search a Wine bottle directory for AppData/Roaming/(GSE Saves|Goldberg SteamEmu Saves)/<app_id>
 * using lstat() ONLY and explicitly skipping dosdevices/windows/ProgramData. */
static bool find_save_in_bottle(const char *bottle_dir, const char *app_id,
                                char *out_save_dir, size_t out_dir_size,
                                char *out_save_file, size_t out_file_size,
                                bool *out_is_ini) {
    if (!is_dir_nosymlink(bottle_dir)) return false;

    char cand[PLAYDEN_PATH_MAX];

    /* Pattern A: <bottle>/AppData/Roaming/... (direct Playden user folder mount) */
    if (join_path(cand, sizeof(cand), bottle_dir, "AppData/Roaming") &&
        is_dir_nosymlink(cand)) {
        if (probe_roaming_dir_for_appid(cand, app_id, out_save_dir, out_dir_size,
                                        out_save_file, out_file_size, out_is_ini)) {
            return true;
        }
    }

    /* Pattern B: <bottle>/drive_c/users/<user>/AppData/Roaming/...
     * (also support <bottle>/pfx/drive_c/users/<user>/AppData/Roaming/...) */
    static const char *const k_users_rel[] = {
        "drive_c/users", "pfx/drive_c/users", "users"
    };
    for (size_t i = 0; i < sizeof(k_users_rel) / sizeof(k_users_rel[0]); i++) {
        char users_dir[PLAYDEN_PATH_MAX];
        if (!join_path(users_dir, sizeof(users_dir), bottle_dir, k_users_rel[i])) continue;
        if (!is_dir_nosymlink(users_dir)) continue;

        DIR *ud = opendir(users_dir);
        if (!ud) continue;
        struct dirent *uent;
        while ((uent = readdir(ud)) != NULL) {
            if (is_skipped_wine_dir(uent->d_name)) continue;
            char user_dir[PLAYDEN_PATH_MAX];
            if (!join_path(user_dir, sizeof(user_dir), users_dir, uent->d_name)) continue;
            if (!is_dir_nosymlink(user_dir)) continue;

            char roaming[PLAYDEN_PATH_MAX];
            if (join_path(roaming, sizeof(roaming), user_dir, "AppData/Roaming") &&
                is_dir_nosymlink(roaming)) {
                if (probe_roaming_dir_for_appid(roaming, app_id, out_save_dir, out_dir_size,
                                                out_save_file, out_file_size, out_is_ini)) {
                    closedir(ud);
                    return true;
                }
            }
            if (join_path(roaming, sizeof(roaming), user_dir, "Application Data") &&
                is_dir_nosymlink(roaming)) {
                if (probe_roaming_dir_for_appid(roaming, app_id, out_save_dir, out_dir_size,
                                                out_save_file, out_file_size, out_is_ini)) {
                    closedir(ud);
                    return true;
                }
            }
        }
        closedir(ud);
    }

    return false;
}

static scanned_game_t *find_or_add_game(scanner_result_t *res, const char *app_id) {
    for (size_t i = 0; i < res->count; i++) {
        if (strcmp(res->games[i].app_id, app_id) == 0) {
            return &res->games[i];
        }
    }
    if (res->count == res->capacity) {
        size_t new_cap = (res->capacity == 0) ? 16 : (res->capacity * 2);
        scanned_game_t *grown = realloc(res->games, new_cap * sizeof(*grown));
        if (!grown) return NULL;
        res->games = grown;
        res->capacity = new_cap;
    }
    scanned_game_t *g = &res->games[res->count++];
    memset(g, 0, sizeof(*g));
    snprintf(g->app_id, sizeof(g->app_id), "%s", app_id);
    return g;
}

static void scan_game_candidate_dir(const char *game_dir, scanner_result_t *out,
                                    int *root_game_counter) {
    if (!is_dir_nosymlink(game_dir)) return;

    char dll_dir[PLAYDEN_PATH_MAX] = "";
    char settings_dir[PLAYDEN_PATH_MAX] = "";

    (void)find_steam_api_recursive(game_dir, 0, dll_dir, sizeof(dll_dir),
                                   settings_dir, sizeof(settings_dir));

    char app_id[64] = "";
    bool has_appid = detect_appid_for_game(game_dir, dll_dir, settings_dir,
                                           app_id, sizeof(app_id));

    /* If we found a steam_settings dir and app_id, register/merge the game */
    if (has_appid && (settings_dir[0] != '\0' || dll_dir[0] != '\0')) {
        scanned_game_t *g = find_or_add_game(out, app_id);
        if (!g) return;

        if (g->game_root[0] == '\0') {
            snprintf(g->game_root, sizeof(g->game_root), "%s", game_dir);
            if (root_game_counter) (*root_game_counter)++;
        }
        if (dll_dir[0] != '\0' && g->dll_dir[0] == '\0') {
            snprintf(g->dll_dir, sizeof(g->dll_dir), "%s", dll_dir);
        }
        if (settings_dir[0] != '\0' && g->steam_settings_dir[0] == '\0') {
            snprintf(g->steam_settings_dir, sizeof(g->steam_settings_dir), "%s", settings_dir);
        }

        if (g->steam_settings_dir[0] != '\0' && !g->has_schema) {
            char schema_path[PLAYDEN_PATH_MAX];
            if (join_path(schema_path, sizeof(schema_path),
                          g->steam_settings_dir, "achievements.json") &&
                is_regular_file_nosymlink(schema_path)) {
                snprintf(g->schema_json_path, sizeof(g->schema_json_path), "%s", schema_path);
                g->has_schema = true;
            }
        }

        if (g->title[0] == '\0' || strcmp(g->title, g->app_id) == 0) {
            detect_game_title(game_dir, g->steam_settings_dir, g->app_id,
                              g->title, sizeof(g->title));
        }

        if (g->cover_src_path[0] == '\0') {
            detect_game_cover(game_dir, g->cover_src_path, sizeof(g->cover_src_path));
        }

        /* Respect local_save.txt / configs.user.ini local_save_path first */
        if (!g->has_save_file && g->steam_settings_dir[0] != '\0') {
            char local_dir[PLAYDEN_PATH_MAX] = "";
            if (parse_local_save_path(g->steam_settings_dir, g->dll_dir, g->app_id,
                                      local_dir, sizeof(local_dir))) {
                snprintf(g->save_dir, sizeof(g->save_dir), "%s", local_dir);
                if (probe_save_dir_for_file(local_dir, g->save_file_path,
                                            sizeof(g->save_file_path), &g->is_ini_save)) {
                    g->has_save_file = true;
                }
            }
        }

        /* Also probe inside game_dir itself if it contains a Wine bottle */
        if (!g->has_save_file) {
            char sdir[PLAYDEN_PATH_MAX] = "";
            char sfile[PLAYDEN_PATH_MAX] = "";
            bool is_ini = false;
            if (find_save_in_bottle(game_dir, g->app_id, sdir, sizeof(sdir),
                                    sfile, sizeof(sfile), &is_ini)) {
                snprintf(g->save_dir, sizeof(g->save_dir), "%s", sdir);
                if (sfile[0] != '\0') {
                    snprintf(g->save_file_path, sizeof(g->save_file_path), "%s", sfile);
                    g->has_save_file = true;
                    g->is_ini_save = is_ini;
                }
            }
        }
    }
}

/* Second pass: match Wine bottle saves under scan roots (e.g. /data/playden/games/<bottle>)
 * to games whose install folder lives in /data/playden-games/ or /data/playden-import/. */
static void match_bottles_to_games(const playden_config_t *cfg, scanner_result_t *res) {
    for (size_t i = 0; i < res->count; i++) {
        scanned_game_t *g = &res->games[i];
        if (g->has_save_file) continue;

        for (size_t r = 0; r < cfg->scan_path_count; r++) {
            const char *root = cfg->scan_paths[r];
            if (!is_dir_nosymlink(root)) continue;

            /* Direct probe if root itself is a bottle */
            char sdir[PLAYDEN_PATH_MAX] = "";
            char sfile[PLAYDEN_PATH_MAX] = "";
            bool is_ini = false;
            if (find_save_in_bottle(root, g->app_id, sdir, sizeof(sdir),
                                    sfile, sizeof(sfile), &is_ini)) {
                snprintf(g->save_dir, sizeof(g->save_dir), "%s", sdir);
                if (sfile[0] != '\0') {
                    snprintf(g->save_file_path, sizeof(g->save_file_path), "%s", sfile);
                    g->has_save_file = true;
                    g->is_ini_save = is_ini;
                }
                if (g->cover_src_path[0] == '\0') {
                    detect_game_cover(root, g->cover_src_path, sizeof(g->cover_src_path));
                }
                if (g->has_save_file) break;
            }

            DIR *d = opendir(root);
            if (!d) continue;
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                if (is_skipped_wine_dir(ent->d_name)) continue;
                char bottle[PLAYDEN_PATH_MAX];
                if (!join_path(bottle, sizeof(bottle), root, ent->d_name)) continue;
                if (!is_dir_nosymlink(bottle)) continue;

                sdir[0] = '\0';
                sfile[0] = '\0';
                is_ini = false;
                if (find_save_in_bottle(bottle, g->app_id, sdir, sizeof(sdir),
                                        sfile, sizeof(sfile), &is_ini)) {
                    if (g->save_dir[0] == '\0' || sfile[0] != '\0') {
                        snprintf(g->save_dir, sizeof(g->save_dir), "%s", sdir);
                    }
                    if (sfile[0] != '\0') {
                        snprintf(g->save_file_path, sizeof(g->save_file_path), "%s", sfile);
                        g->has_save_file = true;
                        g->is_ini_save = is_ini;
                    }
                    if (g->cover_src_path[0] == '\0') {
                        detect_game_cover(bottle, g->cover_src_path, sizeof(g->cover_src_path));
                    }
                    if (g->has_save_file) break;
                }
            }
            closedir(d);
            if (g->has_save_file) break;
        }
    }
}

/* =========================================================================
 * Playden Offline Metadata & Artwork Enrichment
 *  1) /data/playden/runtime-state/installs.json & JSON files in runtime-state/ and user/
 *  2) /data/playden/art/<app_id>.(jpg|jpeg|png|webp)
 *  3) /data/homebrew/FAKE78... / sce_sys/param.json + icon0.png / pic0.png
 * ========================================================================= */

bool scanner_is_placeholder_title(const char *title, const char *app_id) {
    if (!title || title[0] == '\0') return true;
    if (app_id && app_id[0] != '\0') {
        if (strcmp(title, app_id) == 0) return true;
        if (strncmp(title, "App ", 4) == 0 && strcmp(title + 4, app_id) == 0) return true;
    }
    return is_numeric_appid(title);
}

static bool is_supported_image_file(const char *name) {
    return has_suffix_ci(name, ".jpg") || has_suffix_ci(name, ".jpeg") ||
           has_suffix_ci(name, ".png") || has_suffix_ci(name, ".webp");
}

static bool is_fake_title_id(const char *s) {
    if (!s) return false;
    size_t len = strlen(s);
    if (len < 7 || len > 16) return false;
    if (strncasecmp(s, "FAKE", 4) != 0) return false;
    for (size_t i = 4; i < len; i++) {
        if (!isalnum((unsigned char)s[i])) return false;
    }
    return true;
}

static const cJSON *get_obj_field_ci(const cJSON *obj, const char *const *keys, size_t nkeys) {
    if (!obj || !cJSON_IsObject(obj)) return NULL;
    for (size_t i = 0; i < nkeys; i++) {
        const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, keys[i]);
        if (it) return it;
    }
    const cJSON *child = NULL;
    cJSON_ArrayForEach(child, obj) {
        if (!child->string) continue;
        for (size_t i = 0; i < nkeys; i++) {
            if (strcasecmp(child->string, keys[i]) == 0) return child;
        }
    }
    return NULL;
}

static bool json_item_to_appid(const cJSON *it, char *out, size_t out_size) {
    if (!it || !out || out_size == 0) return false;
    out[0] = '\0';
    if (cJSON_IsString(it) && it->valuestring) {
        char buf[64];
        snprintf(buf, sizeof(buf), "%s", it->valuestring);
        trim_whitespace(buf);
        if (is_numeric_appid(buf)) {
            snprintf(out, out_size, "%s", buf);
            return true;
        }
    } else if (cJSON_IsNumber(it) && it->valuedouble > 0.0) {
        long long v = (long long)(it->valuedouble + 0.5);
        if (v > 0 && v < 9999999999LL) {
            snprintf(out, out_size, "%lld", v);
            return true;
        }
    }
    return false;
}

static bool json_item_to_string(const cJSON *it, char *out, size_t out_size) {
    if (!it || !out || out_size == 0) return false;
    out[0] = '\0';
    if (!cJSON_IsString(it) || !it->valuestring) return false;
    snprintf(out, out_size, "%s", it->valuestring);
    trim_whitespace(out);
    return out[0] != '\0';
}

typedef struct {
    char app_id[64];
    char title[256];
    char fake_title_id[32];
    char install_path[PLAYDEN_PATH_MAX];
    char cover_path[PLAYDEN_PATH_MAX];
} playden_meta_entry_t;

typedef struct {
    playden_meta_entry_t *items;
    size_t count;
    size_t cap;
} playden_meta_list_t;

static playden_meta_entry_t *meta_find_or_add(playden_meta_list_t *list,
                                              const char *app_id,
                                              const char *fake_title_id) {
    for (size_t i = 0; i < list->count; i++) {
        if (app_id && app_id[0] != '\0' && strcmp(list->items[i].app_id, app_id) == 0) {
            return &list->items[i];
        }
        if (fake_title_id && fake_title_id[0] != '\0' &&
            list->items[i].fake_title_id[0] != '\0' &&
            strcasecmp(list->items[i].fake_title_id, fake_title_id) == 0) {
            return &list->items[i];
        }
    }
    if (list->count == list->cap) {
        size_t ncap = (list->cap == 0) ? 16 : (list->cap * 2);
        playden_meta_entry_t *grown = realloc(list->items, ncap * sizeof(*grown));
        if (!grown) return NULL;
        list->items = grown;
        list->cap = ncap;
    }
    playden_meta_entry_t *e = &list->items[list->count++];
    memset(e, 0, sizeof(*e));
    if (app_id && app_id[0] != '\0') {
        snprintf(e->app_id, sizeof(e->app_id), "%s", app_id);
    }
    if (fake_title_id && fake_title_id[0] != '\0') {
        snprintf(e->fake_title_id, sizeof(e->fake_title_id), "%s", fake_title_id);
    }
    return e;
}

static void extract_playden_meta_recursive(const cJSON *node, const char *parent_key,
                                           int depth, playden_meta_list_t *out) {
    if (!node || depth > 6) return;

    if (cJSON_IsArray(node)) {
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, node) {
            extract_playden_meta_recursive(it, NULL, depth + 1, out);
        }
        return;
    }

    if (!cJSON_IsObject(node)) return;

    static const char *const k_appid_keys[] = {
        "app_id", "appId", "appid", "steam_app_id", "steamAppId", "steamAppID",
        "steam_id", "steamId", "id"
    };
    static const char *const k_title_keys[] = {
        "name", "title", "game_name", "gameName", "display_name", "displayName", "titleName"
    };
    static const char *const k_fake_keys[] = {
        "title_id", "titleId", "titleID", "fake_title_id", "fakeTitleId",
        "homebrew_id", "homebrewId", "ps5_title_id", "ps5TitleId", "package_id", "shortcut_id"
    };
    static const char *const k_path_keys[] = {
        "install_path", "installPath", "game_path", "gamePath", "install_dir",
        "installDir", "game_dir", "gameDir", "bottle_path", "bottlePath", "path", "dir", "root"
    };
    static const char *const k_cover_keys[] = {
        "cover", "cover_path", "coverPath", "art", "art_path", "artPath",
        "poster", "poster_path", "boxart", "icon", "icon_path", "iconPath"
    };

    char app_id[64] = "";
    char fake_id[32] = "";
    char title[256] = "";
    char inst_path[PLAYDEN_PATH_MAX] = "";
    char cover_path[PLAYDEN_PATH_MAX] = "";

    const cJSON *it_app = get_obj_field_ci(node, k_appid_keys, sizeof(k_appid_keys) / sizeof(k_appid_keys[0]));
    (void)json_item_to_appid(it_app, app_id, sizeof(app_id));
    if (app_id[0] == '\0' && parent_key && is_numeric_appid(parent_key)) {
        snprintf(app_id, sizeof(app_id), "%s", parent_key);
    }

    const cJSON *it_fake = get_obj_field_ci(node, k_fake_keys, sizeof(k_fake_keys) / sizeof(k_fake_keys[0]));
    if (json_item_to_string(it_fake, fake_id, sizeof(fake_id)) && !is_fake_title_id(fake_id)) {
        fake_id[0] = '\0';
    }
    if (fake_id[0] == '\0' && parent_key && is_fake_title_id(parent_key)) {
        snprintf(fake_id, sizeof(fake_id), "%s", parent_key);
    }

    const cJSON *it_title = get_obj_field_ci(node, k_title_keys, sizeof(k_title_keys) / sizeof(k_title_keys[0]));
    (void)json_item_to_string(it_title, title, sizeof(title));

    const cJSON *it_path = get_obj_field_ci(node, k_path_keys, sizeof(k_path_keys) / sizeof(k_path_keys[0]));
    (void)json_item_to_string(it_path, inst_path, sizeof(inst_path));

    const cJSON *it_cover = get_obj_field_ci(node, k_cover_keys, sizeof(k_cover_keys) / sizeof(k_cover_keys[0]));
    (void)json_item_to_string(it_cover, cover_path, sizeof(cover_path));

    /* If we couldn't extract app_id explicitly, check if install_path basename is numeric */
    if (app_id[0] == '\0' && inst_path[0] == '/') {
        const char *base = strrchr(inst_path, '/');
        base = base ? (base + 1) : inst_path;
        if (is_numeric_appid(base)) {
            snprintf(app_id, sizeof(app_id), "%s", base);
        }
    }

    if ((app_id[0] != '\0' || fake_id[0] != '\0') &&
        (!scanner_is_placeholder_title(title, app_id) || fake_id[0] != '\0' ||
         inst_path[0] != '\0' || cover_path[0] != '\0')) {
        playden_meta_entry_t *e = meta_find_or_add(out, app_id, fake_id);
        if (e) {
            if (e->app_id[0] == '\0' && app_id[0] != '\0') {
                snprintf(e->app_id, sizeof(e->app_id), "%s", app_id);
            }
            if (e->fake_title_id[0] == '\0' && fake_id[0] != '\0') {
                snprintf(e->fake_title_id, sizeof(e->fake_title_id), "%s", fake_id);
            }
            if (scanner_is_placeholder_title(e->title, e->app_id) &&
                !scanner_is_placeholder_title(title, e->app_id)) {
                snprintf(e->title, sizeof(e->title), "%s", title);
            }
            if (e->install_path[0] == '\0' && inst_path[0] == '/') {
                snprintf(e->install_path, sizeof(e->install_path), "%s", inst_path);
            }
            if (e->cover_path[0] == '\0' && cover_path[0] != '\0') {
                snprintf(e->cover_path, sizeof(e->cover_path), "%s", cover_path);
            }
        }
    }

    /* Recurse into child objects/arrays (e.g. {"installs": [...]}, {"games": {"1326470": {...}}}) */
    const cJSON *child = NULL;
    cJSON_ArrayForEach(child, node) {
        if (cJSON_IsObject(child) || cJSON_IsArray(child)) {
            extract_playden_meta_recursive(child, child->string, depth + 1, out);
        }
    }
}

static void parse_playden_json_file(const char *path, playden_meta_list_t *out) {
    char *txt = read_entire_file_nosymlink(path, 2u * 1024u * 1024u);
    if (!txt) return;

    const char *p = txt;
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
        p += 3;
    }

    cJSON *root = cJSON_Parse(p);
    free(txt);
    if (!root) return;

    extract_playden_meta_recursive(root, NULL, 0, out);
    cJSON_Delete(root);
}

static void scan_playden_json_dir(const char *dir_path, playden_meta_list_t *out) {
    if (!dir_path || dir_path[0] == '\0' || !is_dir_nosymlink(dir_path)) return;

    /* Priority: installs.json first if present */
    char installs[PLAYDEN_PATH_MAX];
    if (join_path(installs, sizeof(installs), dir_path, "installs.json") &&
        is_regular_file_nosymlink(installs)) {
        parse_playden_json_file(installs, out);
    }

    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (is_skipped_wine_dir(ent->d_name)) continue;
        if (!has_suffix_ci(ent->d_name, ".json")) continue;
        if (strcasecmp(ent->d_name, "installs.json") == 0) continue;

        char full[PLAYDEN_PATH_MAX];
        if (join_path(full, sizeof(full), dir_path, ent->d_name) &&
            is_regular_file_nosymlink(full)) {
            parse_playden_json_file(full, out);
        }
    }
    closedir(d);
}

static bool find_cover_in_art_dir(const char *art_dir, const char *key,
                                  char *out_path, size_t out_size) {
    if (!art_dir || art_dir[0] == '\0' || !key || key[0] == '\0' || !is_dir_nosymlink(art_dir)) {
        return false;
    }

    static const char *const k_exts[] = { ".jpg", ".jpeg", ".png", ".webp" };
    char cand[PLAYDEN_PATH_MAX];
    char fname[160];

    /* 1. Direct <art_dir>/<key>.(jpg|jpeg|png|webp) */
    for (size_t i = 0; i < sizeof(k_exts) / sizeof(k_exts[0]); i++) {
        snprintf(fname, sizeof(fname), "%s%s", key, k_exts[i]);
        if (join_path(cand, sizeof(cand), art_dir, fname) && is_regular_file_nosymlink(cand)) {
            snprintf(out_path, out_size, "%s", cand);
            return true;
        }
    }

    /* 2. Subdirectory <art_dir>/<key>/(cover|header|library|poster|icon0).* */
    char sub[PLAYDEN_PATH_MAX];
    if (join_path(sub, sizeof(sub), art_dir, key) && is_dir_nosymlink(sub)) {
        static const char *const k_names[] = {
            "cover", "library_600x900", "poster", "header", "icon0", "pic0"
        };
        for (size_t n = 0; n < sizeof(k_names) / sizeof(k_names[0]); n++) {
            for (size_t i = 0; i < sizeof(k_exts) / sizeof(k_exts[0]); i++) {
                snprintf(fname, sizeof(fname), "%s%s", k_names[n], k_exts[i]);
                if (join_path(cand, sizeof(cand), sub, fname) && is_regular_file_nosymlink(cand)) {
                    snprintf(out_path, out_size, "%s", cand);
                    return true;
                }
            }
        }
    }

    /* 3. Prefix match <art_dir>/<key>_(cover|header|...).* or <key>-*.* */
    size_t klen = strlen(key);
    DIR *d = opendir(art_dir);
    if (!d) return false;

    bool found = false;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (is_skipped_wine_dir(ent->d_name)) continue;
        if (!is_supported_image_file(ent->d_name)) continue;
        if (strncasecmp(ent->d_name, key, klen) == 0 &&
            (ent->d_name[klen] == '.' || ent->d_name[klen] == '_' || ent->d_name[klen] == '-')) {
            if (join_path(cand, sizeof(cand), art_dir, ent->d_name) &&
                is_regular_file_nosymlink(cand)) {
                snprintf(out_path, out_size, "%s", cand);
                found = true;
                break;
            }
        }
    }
    closedir(d);
    return found;
}

static bool extract_param_json_title(const cJSON *root, char *out, size_t out_size) {
    if (!root || !cJSON_IsObject(root) || !out || out_size == 0) return false;
    out[0] = '\0';

    const cJSON *loc = cJSON_GetObjectItemCaseSensitive(root, "localizedParameters");
    if (cJSON_IsObject(loc)) {
        static const char *const k_locales[] = { "ar-AE", "ar-SA", "en-US", "en-GB" };
        for (size_t i = 0; i < sizeof(k_locales) / sizeof(k_locales[0]); i++) {
            const cJSON *lobj = cJSON_GetObjectItemCaseSensitive(loc, k_locales[i]);
            if (cJSON_IsObject(lobj)) {
                const cJSON *tn = cJSON_GetObjectItemCaseSensitive(lobj, "titleName");
                if (json_item_to_string(tn, out, out_size)) return true;
            }
        }
        const cJSON *child = NULL;
        cJSON_ArrayForEach(child, loc) {
            if (!cJSON_IsObject(child)) continue;
            const cJSON *tn = cJSON_GetObjectItemCaseSensitive(child, "titleName");
            if (json_item_to_string(tn, out, out_size)) return true;
        }
    }

    static const char *const k_top[] = { "titleName", "title", "name" };
    const cJSON *t = get_obj_field_ci(root, k_top, sizeof(k_top) / sizeof(k_top[0]));
    return json_item_to_string(t, out, out_size);
}

static bool extract_appid_from_text_blob(const char *text, const scanner_result_t *res,
                                         char *out_appid, size_t out_size) {
    if (!text || !res || !out_appid || out_size == 0) return false;
    /* Check if any known scanned game's app_id appears bounded in this metadata text */
    for (size_t i = 0; i < res->count; i++) {
        const char *aid = res->games[i].app_id;
        size_t alen = strlen(aid);
        if (alen == 0) continue;
        const char *p = text;
        while ((p = strstr(p, aid)) != NULL) {
            bool left_ok = (p == text) || !isdigit((unsigned char)p[-1]);
            bool right_ok = !isdigit((unsigned char)p[alen]);
            if (left_ok && right_ok) {
                snprintf(out_appid, out_size, "%s", aid);
                return true;
            }
            p += alen;
        }
    }
    return false;
}

static void scan_homebrew_fake_cards(const char *homebrew_dir,
                                     const playden_meta_list_t *meta,
                                     scanner_result_t *res) {
    if (!homebrew_dir || homebrew_dir[0] == '\0' || !is_dir_nosymlink(homebrew_dir)) return;

    DIR *d = opendir(homebrew_dir);
    if (!d) return;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (is_skipped_wine_dir(ent->d_name)) continue;

        /* Match Playden FAKE78* shortcut cards or any fake_title_id known from installs.json */
        bool is_target_card = (strncasecmp(ent->d_name, "FAKE78", 6) == 0);
        const char *known_appid = NULL;

        if (meta) {
            for (size_t m = 0; m < meta->count; m++) {
                if (meta->items[m].fake_title_id[0] != '\0' &&
                    strcasecmp(meta->items[m].fake_title_id, ent->d_name) == 0) {
                    is_target_card = true;
                    if (meta->items[m].app_id[0] != '\0') {
                        known_appid = meta->items[m].app_id;
                    }
                    break;
                }
            }
        }
        if (!is_target_card) continue;

        char card_dir[PLAYDEN_PATH_MAX];
        char sce_sys[PLAYDEN_PATH_MAX];
        if (!join_path(card_dir, sizeof(card_dir), homebrew_dir, ent->d_name) ||
            !is_dir_nosymlink(card_dir)) {
            continue;
        }
        if (!join_path(sce_sys, sizeof(sce_sys), card_dir, "sce_sys") ||
            !is_dir_nosymlink(sce_sys)) {
            continue;
        }

        char param_path[PLAYDEN_PATH_MAX];
        char card_title[256] = "";
        char card_appid[64] = "";
        if (known_appid) {
            snprintf(card_appid, sizeof(card_appid), "%s", known_appid);
        }

        if (join_path(param_path, sizeof(param_path), sce_sys, "param.json") &&
            is_regular_file_nosymlink(param_path)) {
            char *txt = read_entire_file_nosymlink(param_path, 256u * 1024u);
            if (txt) {
                cJSON *root = cJSON_Parse(txt);
                if (root && cJSON_IsObject(root)) {
                    (void)extract_param_json_title(root, card_title, sizeof(card_title));
                    if (card_appid[0] == '\0') {
                        static const char *const k_ak[] = { "app_id", "appId", "steamAppId", "appid" };
                        (void)json_item_to_appid(get_obj_field_ci(root, k_ak, 4),
                                                 card_appid, sizeof(card_appid));
                    }
                    cJSON_Delete(root);
                } else if (root) {
                    cJSON_Delete(root);
                }
                if (card_appid[0] == '\0') {
                    (void)extract_appid_from_text_blob(txt, res, card_appid, sizeof(card_appid));
                }
                free(txt);
            }
        }

        /* Probe optional launch/config files inside FAKE78* card to link app_id */
        if (card_appid[0] == '\0') {
            static const char *const k_card_files[] = {
                "steam_appid.txt", "app_id.txt", "playden.json", "launch.json",
                "config.json", "args.txt", "sce_sys/playden.json"
            };
            for (size_t i = 0; i < sizeof(k_card_files) / sizeof(k_card_files[0]); i++) {
                char fpath[PLAYDEN_PATH_MAX];
                if (!join_path(fpath, sizeof(fpath), card_dir, k_card_files[i])) continue;
                char *blob = read_entire_file_nosymlink(fpath, 64u * 1024u);
                if (!blob) continue;
                bool matched = extract_appid_from_text_blob(blob, res, card_appid, sizeof(card_appid));
                free(blob);
                if (matched) break;
            }
        }

        /* Locate cover artwork in <card>/sce_sys/ (icon0.png or pic0.png) */
        char card_cover[PLAYDEN_PATH_MAX] = "";
        static const char *const k_card_art[] = {
            "icon0.png", "pic0.png", "icon0.jpg", "pic0.jpg", "pic1.png"
        };
        for (size_t i = 0; i < sizeof(k_card_art) / sizeof(k_card_art[0]); i++) {
            char ap[PLAYDEN_PATH_MAX];
            if (join_path(ap, sizeof(ap), sce_sys, k_card_art[i]) &&
                is_regular_file_nosymlink(ap)) {
                snprintf(card_cover, sizeof(card_cover), "%s", ap);
                break;
            }
        }

        /* Match card to a scanned game by app_id, fake_title_id, or exact non-placeholder title */
        scanned_game_t *target = NULL;
        for (size_t i = 0; i < res->count; i++) {
            scanned_game_t *g = &res->games[i];
            if (card_appid[0] != '\0' && strcmp(g->app_id, card_appid) == 0) {
                target = g;
                break;
            }
            if (g->fake_title_id[0] != '\0' && strcasecmp(g->fake_title_id, ent->d_name) == 0) {
                target = g;
                break;
            }
            if (card_title[0] != '\0' && !scanner_is_placeholder_title(g->title, g->app_id) &&
                strcasecmp(g->title, card_title) == 0) {
                target = g;
                break;
            }
        }

        if (target) {
            if (target->fake_title_id[0] == '\0') {
                snprintf(target->fake_title_id, sizeof(target->fake_title_id), "%s", ent->d_name);
            }
            if (card_title[0] != '\0' &&
                !scanner_is_placeholder_title(card_title, target->app_id) &&
                scanner_is_placeholder_title(target->title, target->app_id)) {
                snprintf(target->title, sizeof(target->title), "%s", card_title);
            }
            if (target->cover_src_path[0] == '\0' && card_cover[0] != '\0') {
                snprintf(target->cover_src_path, sizeof(target->cover_src_path), "%s", card_cover);
            }
        }
    }

    closedir(d);
}

static void enrich_games_with_playden_metadata(const playden_config_t *cfg,
                                               scanner_result_t *res) {
    if (!cfg || !res) return;

    const char *rt_dir = cfg->playden_runtime_dir[0] ? cfg->playden_runtime_dir : PLAYDEN_RUNTIME_STATE_DIR;
    const char *usr_dir = cfg->playden_user_dir[0] ? cfg->playden_user_dir : PLAYDEN_USER_DIR;
    const char *art_dir = cfg->playden_art_dir[0] ? cfg->playden_art_dir : PLAYDEN_ART_DIR;
    const char *hb_dir = cfg->homebrew_dir[0] ? cfg->homebrew_dir : PLAYDEN_HOMEBREW_DIR;

    /* 1. Read Playden runtime-state/installs.json and user/ JSON files */
    playden_meta_list_t meta;
    memset(&meta, 0, sizeof(meta));
    scan_playden_json_dir(rt_dir, &meta);
    scan_playden_json_dir(usr_dir, &meta);

    /* If installs.json references an existing game path not yet scanned, scan it too */
    for (size_t m = 0; m < meta.count; m++) {
        const playden_meta_entry_t *e = &meta.items[m];
        if (e->install_path[0] == '/' && is_dir_nosymlink(e->install_path)) {
            bool already = false;
            for (size_t i = 0; i < res->count; i++) {
                if ((e->app_id[0] != '\0' && strcmp(res->games[i].app_id, e->app_id) == 0) ||
                    strcmp(res->games[i].game_root, e->install_path) == 0) {
                    already = true;
                    break;
                }
            }
            if (!already) {
                scan_game_candidate_dir(e->install_path, res, NULL);
            }
        }
    }

    /* Apply installs.json metadata onto matched games */
    for (size_t m = 0; m < meta.count; m++) {
        const playden_meta_entry_t *e = &meta.items[m];
        for (size_t i = 0; i < res->count; i++) {
            scanned_game_t *g = &res->games[i];
            bool match = false;
            if (e->app_id[0] != '\0' && strcmp(g->app_id, e->app_id) == 0) {
                match = true;
            } else if (e->install_path[0] == '/' && g->game_root[0] != '\0' &&
                       strcmp(g->game_root, e->install_path) == 0) {
                match = true;
            }
            if (!match) continue;

            if (e->title[0] != '\0' &&
                !scanner_is_placeholder_title(e->title, g->app_id) &&
                scanner_is_placeholder_title(g->title, g->app_id)) {
                snprintf(g->title, sizeof(g->title), "%s", e->title);
            }
            if (e->fake_title_id[0] != '\0' && g->fake_title_id[0] == '\0') {
                snprintf(g->fake_title_id, sizeof(g->fake_title_id), "%s", e->fake_title_id);
            }
            if (g->cover_src_path[0] == '\0' && e->cover_path[0] != '\0') {
                if (e->cover_path[0] == '/' && is_regular_file_nosymlink(e->cover_path)) {
                    snprintf(g->cover_src_path, sizeof(g->cover_src_path), "%s", e->cover_path);
                } else {
                    char joined[PLAYDEN_PATH_MAX];
                    if (join_path(joined, sizeof(joined), art_dir, e->cover_path) &&
                        is_regular_file_nosymlink(joined)) {
                        snprintf(g->cover_src_path, sizeof(g->cover_src_path), "%s", joined);
                    }
                }
            }
        }
    }

    /* 2. Search /data/playden/art/ for <app_id> (and <fake_title_id>) artwork */
    for (size_t i = 0; i < res->count; i++) {
        scanned_game_t *g = &res->games[i];
        char art_path[PLAYDEN_PATH_MAX] = "";
        if (find_cover_in_art_dir(art_dir, g->app_id, art_path, sizeof(art_path))) {
            /* Prefer official Playden art/ box art over generic fallback */
            snprintf(g->cover_src_path, sizeof(g->cover_src_path), "%s", art_path);
        } else if (g->cover_src_path[0] == '\0' && g->fake_title_id[0] != '\0' &&
                   find_cover_in_art_dir(art_dir, g->fake_title_id, art_path, sizeof(art_path))) {
            snprintf(g->cover_src_path, sizeof(g->cover_src_path), "%s", art_path);
        }
    }

    /* 3. Scan /data/homebrew/FAKE78* / sce_sys/param.json + icon0.png / pic0.png */
    scan_homebrew_fake_cards(hb_dir, &meta, res);

    free(meta.items);
}

int scanner_scan_all(const playden_config_t *cfg, scanner_result_t *out) {
    if (!cfg || !out) return -1;
    memset(out, 0, sizeof(*out));

    for (size_t r = 0; r < cfg->scan_path_count && r < PLAYDEN_MAX_SCAN_PATHS; r++) {
        const char *root = cfg->scan_paths[r];
        if (!root || root[0] == '\0') continue;
        if (!is_dir_nosymlink(root)) continue;

        DIR *d = opendir(root);
        if (!d) continue;

        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (is_skipped_wine_dir(ent->d_name)) continue;
            char game_dir[PLAYDEN_PATH_MAX];
            if (!join_path(game_dir, sizeof(game_dir), root, ent->d_name)) continue;
            if (!is_dir_nosymlink(game_dir)) continue;

            scan_game_candidate_dir(game_dir, out, NULL);
        }
        closedir(d);
    }

    match_bottles_to_games(cfg, out);
    enrich_games_with_playden_metadata(cfg, out);
    return 0;
}

bool scanner_find_game_by_appid(const playden_config_t *cfg, const char *app_id,
                                scanned_game_t *out_game) {
    if (!cfg || !app_id || app_id[0] == '\0' || !out_game) return false;
    memset(out_game, 0, sizeof(*out_game));

    scanner_result_t res;
    if (scanner_scan_all(cfg, &res) != 0) return false;

    bool found = false;
    for (size_t i = 0; i < res.count; i++) {
        if (strcmp(res.games[i].app_id, app_id) == 0) {
            *out_game = res.games[i];
            found = true;
            break;
        }
    }
    scanner_result_free(&res);
    return found;
}

void scanner_result_free(scanner_result_t *res) {
    if (!res) return;
    free(res->games);
    res->games = NULL;
    res->count = 0;
    res->capacity = 0;
}

int scanner_check_health(const playden_config_t *cfg, scanner_health_t *out,
                         scanner_result_t *optional_games) {
    if (!cfg || !out) return -1;
    memset(out, 0, sizeof(*out));

    scanner_result_t local_res;
    scanner_result_t *res = optional_games ? optional_games : &local_res;
    memset(res, 0, sizeof(*res));

    for (size_t r = 0; r < cfg->scan_path_count && r < PLAYDEN_MAX_SCAN_PATHS; r++) {
        const char *root = cfg->scan_paths[r];
        scanner_root_status_t *rs = &out->roots[out->root_count++];
        snprintf(rs->root_path, sizeof(rs->root_path), "%s", root);
        rs->exists = is_dir_nosymlink(root);
        rs->games_found = 0;

        if (!rs->exists) continue;
        DIR *d = opendir(root);
        if (!d) continue;

        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (is_skipped_wine_dir(ent->d_name)) continue;
            char game_dir[PLAYDEN_PATH_MAX];
            if (!join_path(game_dir, sizeof(game_dir), root, ent->d_name)) continue;
            if (!is_dir_nosymlink(game_dir)) continue;
            scan_game_candidate_dir(game_dir, res, &rs->games_found);
        }
        closedir(d);
    }

    match_bottles_to_games(cfg, res);
    enrich_games_with_playden_metadata(cfg, res);

    out->total_games_found = (int)res->count;
    for (size_t i = 0; i < res->count; i++) {
        if (res->games[i].has_schema) out->games_with_schema++;
        if (res->games[i].has_save_file) out->games_with_saves++;
    }

    if (!optional_games) {
        scanner_result_free(&local_res);
    }
    return 0;
}
