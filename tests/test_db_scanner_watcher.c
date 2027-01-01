#include "test_framework.h"

#include "archiver.h"
#include "config.h"
#include "db.h"
#include "logger.h"
#include "media_tile.h"
#include "notify.h"
#include "scanner.h"
#include "watcher.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

static int write_text_file(const char *path, const char *content) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t len = strlen(content);
    if (len > 0 && fwrite(content, 1, len, f) != len) {
        fclose(f);
        return -1;
    }
    return fclose(f);
}

static int rm_rf_nosymlink(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
        return unlink(path);
    }
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[PLAYDEN_PATH_MAX];
        snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        (void)rm_rf_nosymlink(child);
    }
    closedir(d);
    return rmdir(path);
}

static bool path_exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

static void make_temp_sandbox(char *out, size_t out_size) {
    snprintf(out, out_size, "/tmp/playden_trophies_test_XXXXXX");
    if (!mkdtemp(out)) {
        /* Fallback inside current directory if /tmp is restricted (e.g. Android sandbox) */
        snprintf(out, out_size, "./tests/tmp_g2_XXXXXX");
        (void)playden_mkdir_p("./tests", 0755);
        if (!mkdtemp(out)) {
            fprintf(stderr, "Failed creating temp test directory\n");
            exit(2);
        }
    }
}

/* =========================================================================
 * Test 1: Symlink Loop Protection (dosdevices/z: -> /, windows, ProgramData),
 *         .orig Ignore, and Deep Binaries/Win64 Discovery
 * ========================================================================= */
static void test_scanner_wine_symlink_loop_and_deep_binaries(void) {
    char root[PLAYDEN_PATH_MAX];
    make_temp_sandbox(root, sizeof(root));

    char dl_root[PLAYDEN_PATH_MAX];
    char bottle_root[PLAYDEN_PATH_MAX];
    char game_dir[PLAYDEN_PATH_MAX];
    char win64_dir[PLAYDEN_PATH_MAX];
    char settings_dir[PLAYDEN_PATH_MAX];
    char images_dir[PLAYDEN_PATH_MAX];
    char dosdev_dir[PLAYDEN_PATH_MAX];
    char windows_decoy[PLAYDEN_PATH_MAX];
    char progdata_decoy[PLAYDEN_PATH_MAX];
    char bottle_dir[PLAYDEN_PATH_MAX];
    char gse_dir[PLAYDEN_PATH_MAX];

    snprintf(dl_root, sizeof(dl_root), "%s/playden-games", root);
    snprintf(bottle_root, sizeof(bottle_root), "%s/playden-bottles", root);
    snprintf(game_dir, sizeof(game_dir), "%s/EldenTest", dl_root);
    snprintf(win64_dir, sizeof(win64_dir), "%s/Game/Binaries/Win64", game_dir);
    snprintf(settings_dir, sizeof(settings_dir), "%s/steam_settings", win64_dir);
    snprintf(images_dir, sizeof(images_dir), "%s/images", settings_dir);
    snprintf(dosdev_dir, sizeof(dosdev_dir), "%s/dosdevices", game_dir);
    snprintf(windows_decoy, sizeof(windows_decoy), "%s/windows/System32", game_dir);
    snprintf(progdata_decoy, sizeof(progdata_decoy), "%s/ProgramData/Steam", game_dir);
    snprintf(bottle_dir, sizeof(bottle_dir), "%s/1245620", bottle_root);
    snprintf(gse_dir, sizeof(gse_dir),
             "%s/drive_c/users/steamuser/AppData/Roaming/GSE Saves/1245620", bottle_dir);

    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(images_dir, 0755));
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(dosdev_dir, 0755));
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(windows_decoy, 0755));
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(progdata_decoy, 0755));
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(gse_dir, 0755));

    char bottle_dosdev[PLAYDEN_PATH_MAX];
    snprintf(bottle_dosdev, sizeof(bottle_dosdev), "%s/dosdevices", bottle_dir);
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(bottle_dosdev, 0755));

    /* Create dangerous Wine symlink loops: dosdevices/z: -> / and self-parent loop */
    char z_link1[PLAYDEN_PATH_MAX];
    char z_link2[PLAYDEN_PATH_MAX];
    char rogue_loop[PLAYDEN_PATH_MAX];
    snprintf(z_link1, sizeof(z_link1), "%s/z:", dosdev_dir);
    snprintf(z_link2, sizeof(z_link2), "%s/z:", bottle_dosdev);
    snprintf(rogue_loop, sizeof(rogue_loop), "%s/self_loop", game_dir);
    TEST_ASSERT_EQ_INT(0, symlink("/", z_link1));
    TEST_ASSERT_EQ_INT(0, symlink("/", z_link2));
    TEST_ASSERT_EQ_INT(0, symlink(root, rogue_loop));

    /* Decoy steam_api.dll inside windows/ and ProgramData/ MUST be skipped */
    char p[PLAYDEN_PATH_MAX];
    snprintf(p, sizeof(p), "%s/steam_api64.dll", windows_decoy);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "decoy"));
    snprintf(p, sizeof(p), "%s/steam_api64.dll", progdata_decoy);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "decoy"));

    /* .orig backup at game root MUST be ignored */
    snprintf(p, sizeof(p), "%s/steam_api64.dll.orig", game_dir);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "orig_backup"));

    /* Real steam_api64.dll inside nested Game/Binaries/Win64/ */
    snprintf(p, sizeof(p), "%s/steam_api64.dll", win64_dir);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "real_gbe_fork"));
    snprintf(p, sizeof(p), "%s/steam_appid.txt", settings_dir);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "1245620\n"));
    snprintf(p, sizeof(p), "%s/achievements.json", settings_dir);
    TEST_ASSERT_EQ_INT(0, write_text_file(
        p,
        "[{\"name\":\"ACH_BOSS\",\"displayName\":\"Defeat Boss\","
        "\"description\":\"Beat the first boss\",\"hidden\":0,"
        "\"icon\":\"images/boss.jpg\",\"icongray\":\"images/boss_gray.jpg\","
        "\"unlock_percentage\":12.5}]"));
    snprintf(p, sizeof(p), "%s/boss.jpg", images_dir);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "JPGDATA_UNLOCKED"));
    snprintf(p, sizeof(p), "%s/boss_gray.jpg", images_dir);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "JPGDATA_LOCKED"));
    snprintf(p, sizeof(p), "%s/cover.png", game_dir);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "PNGCOVERDATA"));
    snprintf(p, sizeof(p), "%s/achievements.json", gse_dir);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "{}"));

    playden_config_t cfg;
    config_set_defaults(&cfg);
    cfg.scan_path_count = 2;
    snprintf(cfg.scan_paths[0], PLAYDEN_PATH_MAX, "%s", dl_root);
    snprintf(cfg.scan_paths[1], PLAYDEN_PATH_MAX, "%s", bottle_root);

    scanner_result_t res;
    TEST_ASSERT_EQ_INT(0, scanner_scan_all(&cfg, &res));
    TEST_ASSERT_EQ_INT(1, (int)res.count);
    TEST_ASSERT_EQ_STR("1245620", res.games[0].app_id);
    TEST_ASSERT_EQ_STR("EldenTest", res.games[0].title);
    TEST_ASSERT_EQ_STR(win64_dir, res.games[0].dll_dir);
    TEST_ASSERT_EQ_STR(settings_dir, res.games[0].steam_settings_dir);
    TEST_ASSERT(res.games[0].has_schema);
    TEST_ASSERT(res.games[0].has_save_file);
    TEST_ASSERT(!res.games[0].is_ini_save);

    scanner_result_free(&res);
    (void)rm_rf_nosymlink(root);
}

/* =========================================================================
 * Test 2: Localized displayName / description Object (Arabic -> English -> First)
 * ========================================================================= */
static void test_gbe_fork_localized_schema_parser(void) {
    char root[PLAYDEN_PATH_MAX];
    make_temp_sandbox(root, sizeof(root));

    char schema_path[PLAYDEN_PATH_MAX];
    snprintf(schema_path, sizeof(schema_path), "%s/achievements.json", root);

    const char *json =
        "[\n"
        "  {\n"
        "    \"name\": \"ACH_AR_PRIO\",\n"
        "    \"displayName\": {\"french\": \"Victoire\", \"english\": \"Victory\", \"arabic\": \"النصر العظيم\"},\n"
        "    \"description\": {\"english\": \"Win the battle\", \"arabic\": \"اربح المعركة الأولى\"},\n"
        "    \"hidden\": \"1\",\n"
        "    \"unlock_percentage\": 8.4\n"
        "  },\n"
        "  {\n"
        "    \"name\": \"ACH_EN_FALLBACK\",\n"
        "    \"displayName\": {\"german\": \"Meister\", \"english\": \"Grand Master\"},\n"
        "    \"description\": {\"german\": \"Alles abschließen\", \"english\": \"Complete all trials\"},\n"
        "    \"hidden\": false,\n"
        "    \"unlock_percentage\": 25.0\n"
        "  },\n"
        "  {\n"
        "    \"name\": \"ACH_FIRST_FALLBACK\",\n"
        "    \"displayName\": {\"japanese\": \"勇者\"},\n"
        "    \"description\": \"Direct string description\",\n"
        "    \"hidden\": 0,\n"
        "    \"unlock_percentage\": 67.2\n"
        "  }\n"
        "]\n";
    TEST_ASSERT_EQ_INT(0, write_text_file(schema_path, json));

    db_trophy_schema_t *entries = NULL;
    size_t count = 0;
    TEST_ASSERT_EQ_INT(0, scanner_parse_schema_json(schema_path, &entries, &count));
    TEST_ASSERT_EQ_INT(3, (int)count);

    /* Entry 0: Arabic chosen over English & French */
    TEST_ASSERT_EQ_STR("ACH_AR_PRIO", entries[0].api_name);
    TEST_ASSERT_EQ_STR("النصر العظيم", entries[0].name);
    TEST_ASSERT_EQ_STR("اربح المعركة الأولى", entries[0].description);
    TEST_ASSERT_EQ_INT(1, entries[0].hidden);
    TEST_ASSERT_EQ_INT(TROPHY_GRADE_GOLD, db_grade_from_rarity(entries[0].rarity_pct));

    /* Entry 1: English chosen when Arabic absent */
    TEST_ASSERT_EQ_STR("ACH_EN_FALLBACK", entries[1].api_name);
    TEST_ASSERT_EQ_STR("Grand Master", entries[1].name);
    TEST_ASSERT_EQ_STR("Complete all trials", entries[1].description);
    TEST_ASSERT_EQ_INT(0, entries[1].hidden);
    TEST_ASSERT_EQ_INT(TROPHY_GRADE_SILVER, db_grade_from_rarity(entries[1].rarity_pct));

    /* Entry 2: First string when neither Arabic nor English exists + direct string */
    TEST_ASSERT_EQ_STR("ACH_FIRST_FALLBACK", entries[2].api_name);
    TEST_ASSERT_EQ_STR("勇者", entries[2].name);
    TEST_ASSERT_EQ_STR("Direct string description", entries[2].description);
    TEST_ASSERT_EQ_INT(TROPHY_GRADE_BRONZE, db_grade_from_rarity(entries[2].rarity_pct));

    free(entries);
    (void)rm_rf_nosymlink(root);
}

/* =========================================================================
 * Test 3 & 4 & 5: Archiving, Deletion Survival, JSON+INI Watching,
 *                 No Duplicate Notifications, Auto-Platinum & Sony Level
 * ========================================================================= */
typedef struct {
    int count;
    watcher_event_t events[16];
} callback_capture_t;

static void on_test_unlock(const watcher_event_t *ev, void *user_data) {
    callback_capture_t *cap = (callback_capture_t *)user_data;
    if (cap->count < 16) {
        cap->events[cap->count++] = *ev;
    }
}

static void bump_file_mtime(const char *path, time_t t) {
    struct utimbuf ut;
    ut.actime = t;
    ut.modtime = t;
    (void)utime(path, &ut);
}

static void test_archiver_watcher_uninstall_survival_and_platinum(void) {
    char root[PLAYDEN_PATH_MAX];
    make_temp_sandbox(root, sizeof(root));

    char data_dir[PLAYDEN_PATH_MAX];
    char playden_games[PLAYDEN_PATH_MAX];
    snprintf(data_dir, sizeof(data_dir), "%s/persistent", root);
    snprintf(playden_games, sizeof(playden_games), "%s/playden-games", root);

    playden_paths_t paths;
    TEST_ASSERT_EQ_INT(0, playden_paths_init(&paths, data_dir));
    TEST_ASSERT_EQ_INT(0, logger_init(paths.log_path, PLAYDEN_LOG_MAX_BYTES));

    /* Build Game 1 (JSON save via local_save.txt) with 3 trophies */
    char g1_dir[PLAYDEN_PATH_MAX], g1_win64[PLAYDEN_PATH_MAX], g1_set[PLAYDEN_PATH_MAX];
    char g1_imgs[PLAYDEN_PATH_MAX], g1_save[PLAYDEN_PATH_MAX];
    snprintf(g1_dir, sizeof(g1_dir), "%s/ArabianKnight", playden_games);
    snprintf(g1_win64, sizeof(g1_win64), "%s/Binaries/Win64", g1_dir);
    snprintf(g1_set, sizeof(g1_set), "%s/steam_settings", g1_win64);
    snprintf(g1_imgs, sizeof(g1_imgs), "%s/images", g1_set);
    snprintf(g1_save, sizeof(g1_save), "%s/local_saves/99001", g1_win64);

    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(g1_imgs, 0755));
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(g1_save, 0755));

    char p[PLAYDEN_PATH_MAX];
    snprintf(p, sizeof(p), "%s/steam_api64.dll", g1_win64);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "gbe_fork"));
    snprintf(p, sizeof(p), "%s/steam_appid.txt", g1_set);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "99001"));
    snprintf(p, sizeof(p), "%s/local_save.txt", g1_set);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "local_saves"));
    snprintf(p, sizeof(p), "%s/cover.jpg", g1_dir);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "FAKE_COVER_JPG"));
    snprintf(p, sizeof(p), "%s/t1.jpg", g1_imgs);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "ICON1"));
    snprintf(p, sizeof(p), "%s/t1_gray.jpg", g1_imgs);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "ICON1_GRAY"));

    snprintf(p, sizeof(p), "%s/achievements.json", g1_set);
    TEST_ASSERT_EQ_INT(0, write_text_file(
        p,
        "["
        "  {\"name\":\"T_BRONZE\",\"displayName\":{\"arabic\":\"البداية\",\"english\":\"First Step\"},"
        "   \"description\":\"Start\",\"hidden\":0,\"icon\":\"images/t1.jpg\",\"icongray\":\"images/t1_gray.jpg\",\"unlock_percentage\":80.0},"
        "  {\"name\":\"T_SILVER\",\"displayName\":\"Silver Blade\",\"description\":\"Mid\",\"hidden\":0,\"unlock_percentage\":30.0},"
        "  {\"name\":\"T_GOLD\",\"displayName\":{\"arabic\":\"أسطورة الصحراء\"},\"description\":\"End\",\"hidden\":1,\"unlock_percentage\":5.5}"
        "]"));

    /* Pre-existing unlock BEFORE watcher starts -> must import silently (notified=1, 0 callbacks!) */
    char g1_save_file[PLAYDEN_PATH_MAX];
    snprintf(g1_save_file, sizeof(g1_save_file), "%s/achievements.json", g1_save);
    TEST_ASSERT_EQ_INT(0, write_text_file(
        g1_save_file,
        "{\"T_BRONZE\": {\"earned\": true, \"earned_time\": 1700000100}}"));
    bump_file_mtime(g1_save_file, 1700000100);

    /* Build Game 2 (achievements.ini save) */
    char g2_dir[PLAYDEN_PATH_MAX], g2_set[PLAYDEN_PATH_MAX], g2_save[PLAYDEN_PATH_MAX];
    snprintf(g2_dir, sizeof(g2_dir), "%s/IniQuest", playden_games);
    snprintf(g2_set, sizeof(g2_set), "%s/steam_settings", g2_dir);
    snprintf(g2_save, sizeof(g2_save),
             "%s/drive_c/users/player/AppData/Roaming/Goldberg SteamEmu Saves/99002", g2_dir);
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(g2_set, 0755));
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(g2_save, 0755));

    snprintf(p, sizeof(p), "%s/steam_api.dll", g2_dir);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "gbe_fork"));
    snprintf(p, sizeof(p), "%s/steam_appid.txt", g2_set);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "99002"));
    snprintf(p, sizeof(p), "%s/achievements.json", g2_set);
    TEST_ASSERT_EQ_INT(0, write_text_file(
        p,
        "[{\"name\":\"INI_WIN\",\"displayName\":\"INI Victory\",\"description\":\"Win\",\"unlock_percentage\":20.0}]"));

    char g2_ini_file[PLAYDEN_PATH_MAX];
    snprintf(g2_ini_file, sizeof(g2_ini_file), "%s/achievements.ini", g2_save);
    TEST_ASSERT_EQ_INT(0, write_text_file(g2_ini_file, "")); /* empty placeholder */
    bump_file_mtime(g2_ini_file, 1700000100);

    playden_config_t cfg;
    config_set_defaults(&cfg);
    cfg.scan_path_count = 1;
    snprintf(cfg.scan_paths[0], PLAYDEN_PATH_MAX, "%s", playden_games);

    db_t db;
    TEST_ASSERT_EQ_INT(0, db_open(&db, paths.db_path));

    callback_capture_t cap;
    memset(&cap, 0, sizeof(cap));

    watcher_t w;
    TEST_ASSERT_EQ_INT(0, watcher_init(&w, &db, &paths, &cfg, on_test_unlock, &cap));
    TEST_ASSERT_EQ_INT(0, watcher_rescan(&w));

    /* Verify initial pre-unlocked trophy was imported silently with ZERO callbacks */
    TEST_ASSERT_EQ_INT(0, cap.count);
    db_trophy_t tb;
    TEST_ASSERT_EQ_INT(0, db_get_trophy(&db, "99001", "T_BRONZE", &tb));
    TEST_ASSERT_EQ_INT(1, tb.unlocked);
    TEST_ASSERT_EQ_INT(1, tb.notified);
    TEST_ASSERT_EQ_STR("البداية", tb.name);
    TEST_ASSERT_EQ_STR("t1.jpg", tb.icon_unlocked);
    TEST_ASSERT_EQ_STR("t1_gray.jpg", tb.icon_locked);

    /* Verify permanent archive copies exist */
    snprintf(p, sizeof(p), "%s/99001/cover.jpg", paths.games_dir);
    TEST_ASSERT(path_exists(p));
    snprintf(p, sizeof(p), "%s/99001/schema.json", paths.games_dir);
    TEST_ASSERT(path_exists(p));
    snprintf(p, sizeof(p), "%s/99001/icons/t1.jpg", paths.games_dir);
    TEST_ASSERT(path_exists(p));

    /* Polling with unchanged files dispatches 0 events */
    TEST_ASSERT_EQ_INT(0, watcher_poll_once(&w));
    TEST_ASSERT_EQ_INT(0, cap.count);

    /* Live unlock T_SILVER (using integer earned=1) */
    TEST_ASSERT_EQ_INT(0, write_text_file(
        g1_save_file,
        "{\"T_BRONZE\": {\"earned\": true, \"earned_time\": 1700000100},"
        " \"T_SILVER\": {\"earned\": 1, \"earned_time\": 1700000200}}"));
    bump_file_mtime(g1_save_file, 1700000200);

    TEST_ASSERT_EQ_INT(1, watcher_poll_once(&w));
    TEST_ASSERT_EQ_INT(1, cap.count);
    TEST_ASSERT_EQ_STR("T_SILVER", cap.events[0].api_name);
    TEST_ASSERT_EQ_INT(TROPHY_GRADE_SILVER, cap.events[0].grade);
    TEST_ASSERT(!cap.events[0].is_platinum);

    /* Re-polling must NOT duplicate T_SILVER */
    TEST_ASSERT_EQ_INT(0, watcher_poll_once(&w));
    TEST_ASSERT_EQ_INT(1, cap.count);

    /* Live unlock final trophy T_GOLD -> must unlock T_GOLD AND auto-award PLATINUM! */
    TEST_ASSERT_EQ_INT(0, write_text_file(
        g1_save_file,
        "{\"T_BRONZE\": {\"earned\": true, \"earned_time\": 1700000100},"
        " \"T_SILVER\": {\"earned\": 1, \"earned_time\": 1700000200},"
        " \"T_GOLD\":   {\"earned\": true, \"earned_time\": 1700000300}}"));
    bump_file_mtime(g1_save_file, 1700000300);

    TEST_ASSERT_EQ_INT(2, watcher_poll_once(&w));
    TEST_ASSERT_EQ_INT(3, cap.count);
    TEST_ASSERT_EQ_STR("T_GOLD", cap.events[1].api_name);
    TEST_ASSERT_EQ_INT(TROPHY_GRADE_GOLD, cap.events[1].grade);
    TEST_ASSERT(!cap.events[1].is_platinum);

    TEST_ASSERT(cap.events[2].is_platinum);
    TEST_ASSERT_EQ_INT(TROPHY_GRADE_PLATINUM, cap.events[2].grade);

    /* Live unlock in Game 2 via achievements.ini */
    TEST_ASSERT_EQ_INT(0, write_text_file(
        g2_ini_file,
        "[SteamAchievements]\nCount=1\n\n[INI_WIN]\nAchieved=1\nUnlockTime=1700000400\n"));
    bump_file_mtime(g2_ini_file, 1700000400);

    TEST_ASSERT_EQ_INT(2, watcher_poll_once(&w)); /* INI_WIN + Platinum (1/1 = 100%) */
    TEST_ASSERT_EQ_INT(5, cap.count);
    TEST_ASSERT_EQ_STR("INI_WIN", cap.events[3].api_name);
    TEST_ASSERT(cap.events[4].is_platinum);

    /* Check profile summary: 1 Bronze (15) + 2 Silver (60) + 1 Gold (90) + 2 Platinum (600) = 765 pts */
    /* Level 1 + floor(765 / 60) = 1 + 12 = 13, rem = 45/60 = 75% */
    db_profile_summary_t prof;
    TEST_ASSERT_EQ_INT(0, db_get_profile_summary(&db, &prof));
    TEST_ASSERT_EQ_INT(1, prof.bronze_count);
    TEST_ASSERT_EQ_INT(2, prof.silver_count);
    TEST_ASSERT_EQ_INT(1, prof.gold_count);
    TEST_ASSERT_EQ_INT(2, prof.platinum_count);
    TEST_ASSERT_EQ_INT(765, prof.total_points);
    TEST_ASSERT_EQ_INT(13, prof.level);
    TEST_ASSERT_EQ_INT(75, prof.progress_pct);

    /* Simulate UNINSTALLING Game 1 from Playden completely, then rescan! */
    TEST_ASSERT_EQ_INT(0, rm_rf_nosymlink(g1_dir));
    TEST_ASSERT_EQ_INT(0, watcher_rescan(&w));

    /* Game 1 MUST remain in SQLite with status='archived' AND all trophies & archived assets intact! */
    db_game_t g1_after;
    TEST_ASSERT_EQ_INT(0, db_get_game(&db, "99001", &g1_after));
    TEST_ASSERT_EQ_STR("archived", g1_after.status);
    TEST_ASSERT_EQ_INT(3, g1_after.total_count);
    TEST_ASSERT_EQ_INT(3, g1_after.unlocked_count);
    TEST_ASSERT_EQ_INT(1, g1_after.platinum_unlocked);

    snprintf(p, sizeof(p), "%s/99001/cover.jpg", paths.games_dir);
    TEST_ASSERT(path_exists(p));
    snprintf(p, sizeof(p), "%s/99001/icons/t1.jpg", paths.games_dir);
    TEST_ASSERT(path_exists(p));

    /* Game 2 must still be 'installed' */
    db_game_t g2_after;
    TEST_ASSERT_EQ_INT(0, db_get_game(&db, "99002", &g2_after));
    TEST_ASSERT_EQ_STR("installed", g2_after.status);

    watcher_destroy(&w);
    db_close(&db);
    logger_shutdown();
    (void)rm_rf_nosymlink(root);
}

/* =========================================================================
 * Test 6: Sony PS5 Trophy Level Curve Boundaries
 * ========================================================================= */
static void test_sony_trophy_level_math(void) {
    db_profile_summary_t s;

    /* 0 points -> Level 1, 0% */
    db_calc_sony_level(0, 0, 0, 0, &s);
    TEST_ASSERT_EQ_INT(1, s.level);
    TEST_ASSERT_EQ_INT(0, s.total_points);
    TEST_ASSERT_EQ_INT(0, s.progress_pct);

    /* 1 Platinum (300 pts) -> 300 / 60 = 5 levels -> Level 6 */
    db_calc_sony_level(0, 0, 0, 1, &s);
    TEST_ASSERT_EQ_INT(6, s.level);
    TEST_ASSERT_EQ_INT(300, s.total_points);
    TEST_ASSERT_EQ_INT(0, s.progress_pct);

    /* Exact Level 100 boundary: 99 * 60 = 5940 pts (66 Gold trophies) */
    db_calc_sony_level(0, 0, 66, 0, &s);
    TEST_ASSERT_EQ_INT(5940, s.total_points);
    TEST_ASSERT_EQ_INT(100, s.level);
    TEST_ASSERT_EQ_INT(90, s.points_for_next);

    /* Level 101: 5940 + 90 = 6030 pts (67 Gold) */
    db_calc_sony_level(0, 0, 67, 0, &s);
    TEST_ASSERT_EQ_INT(101, s.level);
    TEST_ASSERT_EQ_INT(0, s.points_in_level);
}

/* =========================================================================
 * Test 7: UTF-8 Arabic Notification Truncation & gbe_fork Sound Installer (.bak)
 * ========================================================================= */
static void test_notify_utf8_and_sound_installer(void) {
    /* UTF-8 Arabic truncation must never leave a broken multi-byte sequence */
    const char *ar = "تروفي بلاتيني أسطوري"; /* each Arabic char is 2 UTF-8 bytes */
    char trunc[10];
    notify_utf8_copy(trunc, sizeof(trunc), ar);
    size_t len = strlen(trunc);
    TEST_ASSERT(len <= 9);
    /* Verify last byte is not a dangling UTF-8 lead byte (0xC0..0xFF) */
    if (len > 0) {
        TEST_ASSERT(((unsigned char)trunc[len - 1] & 0xC0u) != 0xC0u);
    }

    char root[PLAYDEN_PATH_MAX];
    make_temp_sandbox(root, sizeof(root));

    char data_dir[PLAYDEN_PATH_MAX];
    char games_root[PLAYDEN_PATH_MAX];
    char g_set[PLAYDEN_PATH_MAX];
    char g_snd[PLAYDEN_PATH_MAX];
    snprintf(data_dir, sizeof(data_dir), "%s/data", root);
    snprintf(games_root, sizeof(games_root), "%s/playden-games", root);
    snprintf(g_set, sizeof(g_set), "%s/MyGame/steam_settings", games_root);
    snprintf(g_snd, sizeof(g_snd), "%s/sounds", g_set);
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(g_snd, 0755));

    playden_paths_t paths;
    TEST_ASSERT_EQ_INT(0, playden_paths_init(&paths, data_dir));

    char p[PLAYDEN_PATH_MAX];
    snprintf(p, sizeof(p), "%s/MyGame/steam_api64.dll", games_root);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "dll"));
    snprintf(p, sizeof(p), "%s/steam_appid.txt", g_set);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "55555"));
    snprintf(p, sizeof(p), "%s/overlay_achievement_notification.wav", g_snd);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "OLD_WAV_ORIGINAL"));

    playden_config_t cfg;
    config_set_defaults(&cfg);
    cfg.scan_path_count = 1;
    snprintf(cfg.scan_paths[0], PLAYDEN_PATH_MAX, "%s", games_root);

    int updated = 0, backups = 0;
    TEST_ASSERT_EQ_INT(0, notify_install_gbe_sound(&paths, &cfg, &updated, &backups));
    TEST_ASSERT_EQ_INT(1, updated);
    TEST_ASSERT_EQ_INT(1, backups);

    /* Confirm .bak contains original content and new WAV has real RIFF header */
    char bak[PLAYDEN_PATH_MAX];
    snprintf(bak, sizeof(bak), "%s/overlay_achievement_notification.wav.bak", g_snd);
    TEST_ASSERT(path_exists(bak));

    FILE *f = fopen(p, "rb");
    TEST_ASSERT(f != NULL);
    char hdr[4] = {0};
    TEST_ASSERT_EQ_INT(4, (int)fread(hdr, 1, 4, f));
    fclose(f);
    TEST_ASSERT(memcmp(hdr, "RIFF", 4) == 0);

    (void)rm_rf_nosymlink(root);
}

/* =========================================================================
 * Test 8: Media Tab Tile PLDT00001 Registration & Redundant-Install Skip
 * ========================================================================= */
static void test_media_tile_skip_when_registered(void) {
    char root[PLAYDEN_PATH_MAX];
    make_temp_sandbox(root, sizeof(root));

    char app_root[PLAYDEN_PATH_MAX];
    char meta_root[PLAYDEN_PATH_MAX];
    snprintf(app_root, sizeof(app_root), "%s/user_app", root);
    snprintf(meta_root, sizeof(meta_root), "%s/user_appmeta", root);

    /* First call stages PLDT00001 */
    TEST_ASSERT_EQ_INT(MEDIA_TILE_OK_INSTALLED,
                       media_tile_ensure_installed_at(app_root, meta_root));

    /* Second call sees matching /user/appmeta/PLDT00001/param.json & skips cleanly */
    TEST_ASSERT_EQ_INT(MEDIA_TILE_OK_ALREADY_INSTALLED,
                       media_tile_ensure_installed_at(app_root, meta_root));

    (void)rm_rf_nosymlink(root);
}

/* =========================================================================
 * Test 9: SQLite Multithreaded Concurrent Access (Watcher + Web Server)
 * ========================================================================= */
typedef struct {
    db_t *db;
    int errors;
} mt_ctx_t;

static void *writer_worker(void *arg) {
    mt_ctx_t *ctx = (mt_ctx_t *)arg;
    for (int i = 0; i < 40; i++) {
        char api[32];
        snprintf(api, sizeof(api), "MT_ACH_%d", i);
        if (db_apply_unlock(ctx->db, "77777", api, 1700001000 + i, false, NULL) != 0) {
            ctx->errors++;
        }
    }
    return NULL;
}

static void *reader_worker(void *arg) {
    mt_ctx_t *ctx = (mt_ctx_t *)arg;
    for (int i = 0; i < 40; i++) {
        db_profile_summary_t s;
        if (db_get_profile_summary(ctx->db, &s) != 0) {
            ctx->errors++;
        }
        db_trophy_t *list = NULL;
        size_t n = 0;
        if (db_list_trophies(ctx->db, "77777", &list, &n) != 0) {
            ctx->errors++;
        }
        free(list);
    }
    return NULL;
}

static void test_db_multithreaded_safety(void) {
    char root[PLAYDEN_PATH_MAX];
    make_temp_sandbox(root, sizeof(root));

    char db_path[PLAYDEN_PATH_MAX];
    snprintf(db_path, sizeof(db_path), "%s/mt.db", root);

    db_t db;
    TEST_ASSERT_EQ_INT(0, db_open(&db, db_path));
    TEST_ASSERT_EQ_INT(0, db_upsert_game(&db, "77777", "Thread Test", "", "installed"));

    mt_ctx_t wctx = { &db, 0 };
    mt_ctx_t rctx = { &db, 0 };
    pthread_t tw, tr;
    TEST_ASSERT_EQ_INT(0, pthread_create(&tw, NULL, writer_worker, &wctx));
    TEST_ASSERT_EQ_INT(0, pthread_create(&tr, NULL, reader_worker, &rctx));
    pthread_join(tw, NULL);
    pthread_join(tr, NULL);

    TEST_ASSERT_EQ_INT(0, wctx.errors);
    TEST_ASSERT_EQ_INT(0, rctx.errors);

    db_game_t g;
    TEST_ASSERT_EQ_INT(0, db_get_game(&db, "77777", &g));
    TEST_ASSERT_EQ_INT(40, g.unlocked_count);

    db_close(&db);
    (void)rm_rf_nosymlink(root);
}

/* =========================================================================
 * Test 8: Playden offline metadata & cover discovery
 * (/data/playden/runtime-state/installs.json, /data/playden/art/,
 *  and /data/homebrew/FAKE78xxx/sce_sys/param.json + icon0.png)
 * ========================================================================= */
static void test_playden_metadata_installs_art_and_fake_cards(void) {
    char root[PLAYDEN_PATH_MAX];
    make_temp_sandbox(root, sizeof(root));

    char data_dir[PLAYDEN_PATH_MAX];
    char games_root[PLAYDEN_PATH_MAX];
    char rt_dir[PLAYDEN_PATH_MAX];
    char user_dir[PLAYDEN_PATH_MAX];
    char art_dir[PLAYDEN_PATH_MAX];
    char hb_dir[PLAYDEN_PATH_MAX];
    char p[PLAYDEN_PATH_MAX];

    snprintf(data_dir, sizeof(data_dir), "%s/vault", root);
    snprintf(games_root, sizeof(games_root), "%s/playden-games", root);
    snprintf(rt_dir, sizeof(rt_dir), "%s/playden/runtime-state", root);
    snprintf(user_dir, sizeof(user_dir), "%s/playden/user", root);
    snprintf(art_dir, sizeof(art_dir), "%s/playden/art", root);
    snprintf(hb_dir, sizeof(hb_dir), "%s/homebrew", root);

    /* Simulate two Playden games with numeric folders & NO achievements.json yet:
     * 1) 1326470 -> title from installs.json + cover from art/1326470.webp
     * 2) 620     -> linked to FAKE78002 via installs.json, title + icon0.png from FAKE78002/sce_sys/ */
    snprintf(p, sizeof(p), "%s/1326470/steam_settings", games_root);
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(p, 0755));
    snprintf(p, sizeof(p), "%s/1326470/steam_api64.dll", games_root);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "dll"));
    snprintf(p, sizeof(p), "%s/1326470/steam_settings/steam_appid.txt", games_root);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "1326470\n"));

    snprintf(p, sizeof(p), "%s/620/bin/steam_settings", games_root);
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(p, 0755));
    snprintf(p, sizeof(p), "%s/620/bin/steam_api.dll", games_root);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "dll"));
    snprintf(p, sizeof(p), "%s/620/bin/steam_settings/steam_appid.txt", games_root);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "620\n"));

    /* Playden runtime-state/installs.json */
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(rt_dir, 0755));
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(user_dir, 0755));
    snprintf(p, sizeof(p), "%s/installs.json", rt_dir);
    TEST_ASSERT_EQ_INT(0, write_text_file(
        p,
        "{\n"
        "  \"installs\": [\n"
        "    {\"appId\": 1326470, \"name\": \"Sons Of The Forest\", \"titleId\": \"FAKE78001\"},\n"
        "    {\"appId\": \"620\", \"titleId\": \"FAKE78002\"}\n"
        "  ]\n"
        "}\n"));

    /* Playden /data/playden/art/1326470.webp */
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(art_dir, 0755));
    snprintf(p, sizeof(p), "%s/1326470.webp", art_dir);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "RIFF....WEBPfakewebpbytes"));

    /* Playden /data/homebrew/FAKE78002/sce_sys/param.json + icon0.png */
    snprintf(p, sizeof(p), "%s/FAKE78002/sce_sys", hb_dir);
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(p, 0755));
    snprintf(p, sizeof(p), "%s/FAKE78002/sce_sys/param.json", hb_dir);
    TEST_ASSERT_EQ_INT(0, write_text_file(
        p,
        "{\n"
        "  \"titleId\": \"FAKE78002\",\n"
        "  \"localizedParameters\": {\n"
        "    \"en-US\": { \"titleName\": \"Portal 2\" }\n"
        "  }\n"
        "}\n"));
    snprintf(p, sizeof(p), "%s/FAKE78002/sce_sys/icon0.png", hb_dir);
    TEST_ASSERT_EQ_INT(0, write_text_file(p, "\x89PNG\r\n\x1a\nfakeicon0bytes"));

    playden_paths_t paths;
    TEST_ASSERT_EQ_INT(0, playden_paths_init(&paths, data_dir));

    playden_config_t cfg;
    config_set_defaults(&cfg);
    cfg.scan_path_count = 1;
    snprintf(cfg.scan_paths[0], sizeof(cfg.scan_paths[0]), "%s", games_root);
    snprintf(cfg.playden_runtime_dir, sizeof(cfg.playden_runtime_dir), "%s", rt_dir);
    snprintf(cfg.playden_user_dir, sizeof(cfg.playden_user_dir), "%s", user_dir);
    snprintf(cfg.playden_art_dir, sizeof(cfg.playden_art_dir), "%s", art_dir);
    snprintf(cfg.homebrew_dir, sizeof(cfg.homebrew_dir), "%s", hb_dir);

    scanner_result_t scan;
    TEST_ASSERT_EQ_INT(0, scanner_scan_all(&cfg, &scan));
    TEST_ASSERT_EQ_INT(2, (int)scan.count);

    db_t db;
    TEST_ASSERT_EQ_INT(0, db_open(&db, paths.db_path));
    int newly = 0;
    TEST_ASSERT_EQ_INT(0, archiver_sync_all(&db, &paths, &scan, &newly));
    TEST_ASSERT_EQ_INT(2, newly);
    scanner_result_free(&scan);

    /* Verify real titles & archived covers (including .webp and FAKE78002 icon0.png) */
    db_game_t g1, g2;
    TEST_ASSERT_EQ_INT(0, db_get_game(&db, "1326470", &g1));
    TEST_ASSERT_EQ_STR("Sons Of The Forest", g1.title);
    TEST_ASSERT_EQ_STR("cover.webp", g1.cover_file);
    TEST_ASSERT_EQ_INT(0, g1.total_count);

    TEST_ASSERT_EQ_INT(0, db_get_game(&db, "620", &g2));
    TEST_ASSERT_EQ_STR("Portal 2", g2.title);
    TEST_ASSERT_EQ_STR("cover.png", g2.cover_file);
    TEST_ASSERT_EQ_INT(0, g2.total_count);

    struct stat st;
    snprintf(p, sizeof(p), "%s/1326470/cover.webp", paths.games_dir);
    TEST_ASSERT_EQ_INT(0, lstat(p, &st));
    snprintf(p, sizeof(p), "%s/620/cover.png", paths.games_dir);
    TEST_ASSERT_EQ_INT(0, lstat(p, &st));

    /* Verify numeric placeholder rescan NEVER overwrites saved real title */
    TEST_ASSERT_EQ_INT(0, db_upsert_game(&db, "1326470", "1326470", "", "installed"));
    TEST_ASSERT_EQ_INT(0, db_get_game(&db, "1326470", &g1));
    TEST_ASSERT_EQ_STR("Sons Of The Forest", g1.title);

    db_close(&db);
    (void)rm_rf_nosymlink(root);
}

int main(void) {
    RUN_TEST(test_scanner_wine_symlink_loop_and_deep_binaries);
    RUN_TEST(test_gbe_fork_localized_schema_parser);
    RUN_TEST(test_archiver_watcher_uninstall_survival_and_platinum);
    RUN_TEST(test_sony_trophy_level_math);
    RUN_TEST(test_notify_utf8_and_sound_installer);
    RUN_TEST(test_media_tile_skip_when_registered);
    RUN_TEST(test_db_multithreaded_safety);
    RUN_TEST(test_playden_metadata_installs_art_and_fake_cards);
    TEST_SUMMARY();
}
