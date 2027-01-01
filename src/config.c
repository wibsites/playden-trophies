#include "config.h"
#include "embedded_assets.h"
#include "logger.h"

#include "cJSON.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

int playden_mkdir_p(const char *path, unsigned int mode) {
    if (!path || path[0] == '\0') return -1;

    char tmp[PLAYDEN_PATH_MAX];
    int n = snprintf(tmp, sizeof(tmp), "%s", path);
    if (n <= 0 || (size_t)n >= sizeof(tmp)) return -1;

    size_t len = (size_t)n;
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }

    for (char *p = tmp + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, (mode_t)mode) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }

    if (mkdir(tmp, (mode_t)mode) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

int playden_paths_init(playden_paths_t *paths, const char *data_dir) {
    if (!paths) return -1;
    memset(paths, 0, sizeof(*paths));

    const char *root = (data_dir && data_dir[0] != '\0')
                           ? data_dir
                           : PLAYDEN_DEFAULT_DATA_DIR;

    size_t root_len = strlen(root);
    while (root_len > 1 && root[root_len - 1] == '/') {
        root_len--;
    }
    if (root_len >= sizeof(paths->data_dir)) return -1;

    memcpy(paths->data_dir, root, root_len);
    paths->data_dir[root_len] = '\0';

    char sounds_dir[PLAYDEN_PATH_MAX];
    if (snprintf(paths->db_path, sizeof(paths->db_path), "%s/%s",
                 paths->data_dir, PLAYDEN_DB_FILENAME) >= (int)sizeof(paths->db_path) ||
        snprintf(paths->config_path, sizeof(paths->config_path), "%s/%s",
                 paths->data_dir, PLAYDEN_CONFIG_FILENAME) >= (int)sizeof(paths->config_path) ||
        snprintf(paths->log_path, sizeof(paths->log_path), "%s/%s",
                 paths->data_dir, PLAYDEN_LOG_FILENAME) >= (int)sizeof(paths->log_path) ||
        snprintf(sounds_dir, sizeof(sounds_dir), "%s/%s",
                 paths->data_dir, PLAYDEN_SOUNDS_SUBDIR) >= (int)sizeof(sounds_dir) ||
        snprintf(paths->sound_path, sizeof(paths->sound_path), "%s/%s/%s",
                 paths->data_dir, PLAYDEN_SOUNDS_SUBDIR, PLAYDEN_TROPHY_WAV_NAME) >= (int)sizeof(paths->sound_path) ||
        snprintf(paths->games_dir, sizeof(paths->games_dir), "%s/%s",
                 paths->data_dir, PLAYDEN_GAMES_SUBDIR) >= (int)sizeof(paths->games_dir)) {
        return -1;
    }

    if (playden_mkdir_p(paths->data_dir, 0755) != 0) return -1;
    if (playden_mkdir_p(sounds_dir, 0755) != 0) return -1;
    if (playden_mkdir_p(paths->games_dir, 0755) != 0) return -1;

    return 0;
}

const char *capture_mode_to_str(capture_mode_t mode) {
    switch (mode) {
        case CAPTURE_MODE_VIDEO_15S:       return "video_15s";
        case CAPTURE_MODE_VIDEO_10S:       return "video_10s";
        case CAPTURE_MODE_SCREENSHOT_ONLY: return "screenshot_only";
        case CAPTURE_MODE_GOLD_PLAT_ONLY:  return "gold_platinum_only";
        case CAPTURE_MODE_OFF:             return "off";
        default:                           return "off";
    }
}

capture_mode_t capture_mode_from_str(const char *str) {
    if (!str) return CAPTURE_MODE_OFF;
    if (strcmp(str, "video_15s") == 0)          return CAPTURE_MODE_VIDEO_15S;
    if (strcmp(str, "video_10s") == 0)          return CAPTURE_MODE_VIDEO_10S;
    if (strcmp(str, "screenshot_only") == 0)    return CAPTURE_MODE_SCREENSHOT_ONLY;
    if (strcmp(str, "gold_platinum_only") == 0) return CAPTURE_MODE_GOLD_PLAT_ONLY;
    if (strcmp(str, "off") == 0)                return CAPTURE_MODE_OFF;
    return CAPTURE_MODE_OFF;
}

void config_set_defaults(playden_config_t *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));

    /* Safe FW 14.23 defaults: capture OFF until user enables it, and no auto media_tile at boot */
    cfg->capture_mode = CAPTURE_MODE_OFF;
    cfg->clip_duration_sec = 15;
    cfg->capture_enabled = false;
    cfg->auto_install_tile = false;
    cfg->watcher_interval_ms = PLAYDEN_WATCHER_INTERVAL_MS;
    cfg->steam_api_key[0] = '\0';

    snprintf(cfg->scan_paths[0], PLAYDEN_PATH_MAX, "%s", PLAYDEN_ROOT_BOTTLES);
    snprintf(cfg->scan_paths[1], PLAYDEN_PATH_MAX, "%s", PLAYDEN_ROOT_DOWNLOADS);
    snprintf(cfg->scan_paths[2], PLAYDEN_PATH_MAX, "%s", PLAYDEN_ROOT_IMPORTS);
    cfg->scan_path_count = 3;

    snprintf(cfg->playden_runtime_dir, PLAYDEN_PATH_MAX, "%s", PLAYDEN_RUNTIME_STATE_DIR);
    snprintf(cfg->playden_user_dir, PLAYDEN_PATH_MAX, "%s", PLAYDEN_USER_DIR);
    snprintf(cfg->playden_art_dir, PLAYDEN_PATH_MAX, "%s", PLAYDEN_ART_DIR);
    snprintf(cfg->homebrew_dir, PLAYDEN_PATH_MAX, "%s", PLAYDEN_HOMEBREW_DIR);
}

static char *read_file_text(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long len = ftell(f);
    if (len < 0 || len > 1024 * 1024) {
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    char *buf = malloc((size_t)len + 1u);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = (len > 0) ? fread(buf, 1, (size_t)len, f) : 0;
    fclose(f);
    buf[got] = '\0';
    return buf;
}

int config_load(const char *config_path, playden_config_t *cfg) {
    if (!cfg) return -1;
    config_set_defaults(cfg);
    if (!config_path || config_path[0] == '\0') return -1;

    char *text = read_file_text(config_path);
    if (!text) {
        /* First boot: persist default config.json */
        (void)config_save(config_path, cfg);
        return 0;
    }

    cJSON *root = cJSON_Parse(text);
    free(text);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        LOG_WARN("CONFIG", "Invalid config.json; falling back to defaults");
        return -1;
    }

    const cJSON *mode = cJSON_GetObjectItemCaseSensitive(root, "capture_mode");
    if (cJSON_IsString(mode) && mode->valuestring) {
        cfg->capture_mode = capture_mode_from_str(mode->valuestring);
    }

    const cJSON *dur = cJSON_GetObjectItemCaseSensitive(root, "clip_duration_sec");
    if (cJSON_IsNumber(dur)) {
        int v = dur->valueint;
        cfg->clip_duration_sec = (v == 10 || v == 15) ? v : 15;
    }
    if (cfg->capture_mode == CAPTURE_MODE_VIDEO_10S) {
        cfg->clip_duration_sec = 10;
    } else if (cfg->capture_mode == CAPTURE_MODE_VIDEO_15S) {
        cfg->clip_duration_sec = 15;
    }

    const cJSON *en = cJSON_GetObjectItemCaseSensitive(root, "capture_enabled");
    if (cJSON_IsBool(en)) {
        cfg->capture_enabled = cJSON_IsTrue(en);
    }

    const cJSON *tile = cJSON_GetObjectItemCaseSensitive(root, "auto_install_tile");
    if (cJSON_IsBool(tile)) {
        cfg->auto_install_tile = cJSON_IsTrue(tile);
    }

    const cJSON *interval = cJSON_GetObjectItemCaseSensitive(root, "watcher_interval_ms");
    if (cJSON_IsNumber(interval) && interval->valueint >= 500 && interval->valueint <= 10000) {
        cfg->watcher_interval_ms = interval->valueint;
    }

    const cJSON *skey = cJSON_GetObjectItemCaseSensitive(root, "steam_api_key");
    if (cJSON_IsString(skey) && skey->valuestring) {
        snprintf(cfg->steam_api_key, sizeof(cfg->steam_api_key), "%s", skey->valuestring);
    }

    const cJSON *paths = cJSON_GetObjectItemCaseSensitive(root, "scan_paths");
    if (cJSON_IsArray(paths) && cJSON_GetArraySize(paths) > 0) {
        cfg->scan_path_count = 0;
        const cJSON *entry = NULL;
        cJSON_ArrayForEach(entry, paths) {
            if (cfg->scan_path_count >= PLAYDEN_MAX_SCAN_PATHS) break;
            if (cJSON_IsString(entry) && entry->valuestring && entry->valuestring[0] != '\0') {
                snprintf(cfg->scan_paths[cfg->scan_path_count], PLAYDEN_PATH_MAX,
                         "%s", entry->valuestring);
                cfg->scan_path_count++;
            }
        }
    }

    const cJSON *rt_dir = cJSON_GetObjectItemCaseSensitive(root, "playden_runtime_dir");
    if (cJSON_IsString(rt_dir) && rt_dir->valuestring && rt_dir->valuestring[0] == '/') {
        snprintf(cfg->playden_runtime_dir, sizeof(cfg->playden_runtime_dir), "%s", rt_dir->valuestring);
    }
    const cJSON *u_dir = cJSON_GetObjectItemCaseSensitive(root, "playden_user_dir");
    if (cJSON_IsString(u_dir) && u_dir->valuestring && u_dir->valuestring[0] == '/') {
        snprintf(cfg->playden_user_dir, sizeof(cfg->playden_user_dir), "%s", u_dir->valuestring);
    }
    const cJSON *a_dir = cJSON_GetObjectItemCaseSensitive(root, "playden_art_dir");
    if (cJSON_IsString(a_dir) && a_dir->valuestring && a_dir->valuestring[0] == '/') {
        snprintf(cfg->playden_art_dir, sizeof(cfg->playden_art_dir), "%s", a_dir->valuestring);
    }
    const cJSON *hb_dir = cJSON_GetObjectItemCaseSensitive(root, "homebrew_dir");
    if (cJSON_IsString(hb_dir) && hb_dir->valuestring && hb_dir->valuestring[0] == '/') {
        snprintf(cfg->homebrew_dir, sizeof(cfg->homebrew_dir), "%s", hb_dir->valuestring);
    }

    cJSON_Delete(root);
    return 0;
}

int config_save(const char *config_path, const playden_config_t *cfg) {
    if (!config_path || config_path[0] == '\0' || !cfg) return -1;

    cJSON *root = cJSON_CreateObject();
    if (!root) return -1;

    cJSON_AddStringToObject(root, "capture_mode", capture_mode_to_str(cfg->capture_mode));
    cJSON_AddNumberToObject(root, "clip_duration_sec",
                            (cfg->clip_duration_sec == 10) ? 10 : 15);
    cJSON_AddBoolToObject(root, "capture_enabled", cfg->capture_enabled);
    cJSON_AddBoolToObject(root, "auto_install_tile", cfg->auto_install_tile);
    cJSON_AddNumberToObject(root, "watcher_interval_ms", cfg->watcher_interval_ms);
    cJSON_AddStringToObject(root, "steam_api_key", cfg->steam_api_key);

    cJSON *paths = cJSON_AddArrayToObject(root, "scan_paths");
    for (size_t i = 0; i < cfg->scan_path_count && i < PLAYDEN_MAX_SCAN_PATHS; i++) {
        if (cfg->scan_paths[i][0] != '\0') {
            cJSON_AddItemToArray(paths, cJSON_CreateString(cfg->scan_paths[i]));
        }
    }

    if (cfg->playden_runtime_dir[0] == '/' &&
        strcmp(cfg->playden_runtime_dir, PLAYDEN_RUNTIME_STATE_DIR) != 0) {
        cJSON_AddStringToObject(root, "playden_runtime_dir", cfg->playden_runtime_dir);
    }
    if (cfg->playden_user_dir[0] == '/' &&
        strcmp(cfg->playden_user_dir, PLAYDEN_USER_DIR) != 0) {
        cJSON_AddStringToObject(root, "playden_user_dir", cfg->playden_user_dir);
    }
    if (cfg->playden_art_dir[0] == '/' &&
        strcmp(cfg->playden_art_dir, PLAYDEN_ART_DIR) != 0) {
        cJSON_AddStringToObject(root, "playden_art_dir", cfg->playden_art_dir);
    }
    if (cfg->homebrew_dir[0] == '/' &&
        strcmp(cfg->homebrew_dir, PLAYDEN_HOMEBREW_DIR) != 0) {
        cJSON_AddStringToObject(root, "homebrew_dir", cfg->homebrew_dir);
    }

    char *printed = cJSON_Print(root);
    cJSON_Delete(root);
    if (!printed) return -1;

    char tmp_path[PLAYDEN_PATH_MAX + 8];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", config_path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
        free(printed);
        return -1;
    }

    FILE *f = fopen(tmp_path, "wb");
    if (!f) {
        free(printed);
        return -1;
    }

    size_t len = strlen(printed);
    bool write_ok = (fwrite(printed, 1, len, f) == len) && (fputc('\n', f) != EOF);
    int flush_rc = fflush(f);
    int close_rc = fclose(f);
    free(printed);

    if (!write_ok || flush_rc != 0 || close_rc != 0) {
        (void)remove(tmp_path);
        return -1;
    }

    if (rename(tmp_path, config_path) != 0) {
        (void)remove(tmp_path);
        return -1;
    }

    return 0;
}

int config_ensure_default_sound(const playden_paths_t *paths) {
    if (!paths || paths->sound_path[0] == '\0') return -1;

    struct stat st;
    if (stat(paths->sound_path, &st) == 0 && st.st_size > 44) {
        /* User may have replaced trophy.wav; keep existing file untouched */
        return 0;
    }

    char tmp_path[PLAYDEN_PATH_MAX + 8];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", paths->sound_path) >= (int)sizeof(tmp_path)) {
        return -1;
    }

    FILE *f = fopen(tmp_path, "wb");
    if (!f) return -1;

    size_t written = fwrite(embedded_trophy_wav, 1, embedded_trophy_wav_size, f);
    int close_rc = fclose(f);
    if (written != embedded_trophy_wav_size || close_rc != 0) {
        (void)remove(tmp_path);
        return -1;
    }

    if (rename(tmp_path, paths->sound_path) != 0) {
        (void)remove(tmp_path);
        return -1;
    }

    LOG_INFO("CONFIG", "Installed default trophy sound (%zu bytes) -> %s",
             embedded_trophy_wav_size, paths->sound_path);
    return 0;
}
