#include "archiver.h"
#include "capture_avcap.h"
#include "config.h"
#include "db.h"
#include "logger.h"
#include "media_tile.h"
#include "notify.h"
#include "playden_trophies.h"
#include "scanner.h"
#include "watcher.h"
#include "web_server.h"

#include "cJSON.h"

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if PLAYDEN_PLATFORM_PS5
#include <sys/syscall.h>
extern int sceNetCtlInit(void);
extern int sceUserServiceInitialize(void *init_param);
extern int sceUserServiceTerminate(void);
#endif

static volatile sig_atomic_t g_stop_requested = 0;

static void handle_stop_signal(int sig) {
    (void)sig;
    g_stop_requested = 1;
}

typedef struct {
    playden_paths_t paths;
    playden_config_t cfg;
    db_t db;
    watcher_t watcher;
    capture_ctx_t *capture;
    web_server_t *web;
    char pid_file[PLAYDEN_PATH_MAX];
} app_runtime_t;

/* =========================================================================
 * Clean Previous-Instance Replacement via /data/playden-trophies/app.pid
 * Sends SIGTERM -> waits up to 3 seconds -> SIGKILL only if unresponsive.
 * ========================================================================= */
static void replace_previous_instance(const char *pid_file) {
    FILE *f = fopen(pid_file, "rb");
    if (f) {
        long long old_val = 0;
        if (fscanf(f, "%lld", &old_val) == 1 && old_val > 1) {
            pid_t old_pid = (pid_t)old_val;
            if (old_pid != getpid() && kill(old_pid, 0) == 0) {
                LOG_INFO("MAIN", "Stopping previous instance (pid=%d) with SIGTERM", (int)old_pid);
                (void)kill(old_pid, SIGTERM);

                bool exited = false;
                for (int i = 0; i < 30; i++) { /* up to 3.0 seconds */
                    usleep(100000u);
                    if (kill(old_pid, 0) != 0 && errno == ESRCH) {
                        exited = true;
                        break;
                    }
                }

                if (!exited && kill(old_pid, 0) == 0) {
                    LOG_WARN("MAIN", "Previous instance pid=%d did not exit in 3s; sending SIGKILL",
                             (int)old_pid);
                    (void)kill(old_pid, SIGKILL);
                    for (int i = 0; i < 5; i++) {
                        usleep(100000u);
                        if (kill(old_pid, 0) != 0 && errno == ESRCH) break;
                    }
                }
            }
        }
        fclose(f);
    }

    char tmp[PLAYDEN_PATH_MAX + 8];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", pid_file) < (int)sizeof(tmp)) {
        FILE *out = fopen(tmp, "wb");
        if (out) {
            fprintf(out, "%d\n", (int)getpid());
            (void)fflush(out);
            if (fclose(out) == 0) {
                (void)rename(tmp, pid_file);
            } else {
                (void)remove(tmp);
            }
        }
    }
}

/* =========================================================================
 * Runtime Callbacks: Watcher -> Notify + Capture + WebSocket
 * ========================================================================= */
static void on_trophy_unlocked(const watcher_event_t *ev, void *user_data) {
    app_runtime_t *rt = (app_runtime_t *)user_data;
    if (!rt || !ev) return;

    LOG_INFO("MAIN", "Trophy unlocked: [%s] %s (%s)%s",
             ev->app_id, ev->trophy_name, db_grade_to_str(ev->grade),
             ev->is_platinum ? " [PLATINUM]" : "");

    /* 1. Native PS5 OS notification */
    (void)notify_send_trophy(ev->game_title, ev->trophy_name, ev->grade);

    /* 2. Queue asynchronous hardware moment capture (non-blocking) */
    if (rt->capture) {
        (void)capture_trigger_trophy(rt->capture, ev->app_id, ev->api_name,
                                     ev->grade, ev->is_platinum);
    }

    /* 3. Push live event to connected PS5/Mobile browsers over WebSocket */
    if (rt->web) {
        cJSON *msg = cJSON_CreateObject();
        if (msg) {
            cJSON_AddStringToObject(msg, "type", "trophy_unlocked");
            cJSON_AddStringToObject(msg, "app_id", ev->app_id);
            cJSON_AddStringToObject(msg, "api_name", ev->api_name);
            cJSON_AddStringToObject(msg, "game_title", ev->game_title);
            cJSON_AddStringToObject(msg, "trophy_name", ev->trophy_name);
            cJSON_AddStringToObject(msg, "grade", db_grade_to_str(ev->grade));
            cJSON_AddBoolToObject(msg, "is_platinum", ev->is_platinum);
            char *txt = cJSON_PrintUnformatted(msg);
            if (txt) {
                web_server_broadcast_json(rt->web, txt);
                free(txt);
            }
            cJSON_Delete(msg);
        }
    }
}

static void on_clip_saved(const char *app_id,
                          const char *api_name,
                          const char *clip_filename,
                          bool is_screenshot_only,
                          bool is_platinum,
                          void *user_data) {
    app_runtime_t *rt = (app_runtime_t *)user_data;
    if (!rt || !app_id || !api_name || !clip_filename) return;

    if (!is_platinum && strcmp(api_name, "__platinum__") != 0) {
        (void)db_set_trophy_capture(&rt->db, app_id, api_name, clip_filename, NULL);
    }

    if (rt->web) {
        cJSON *msg = cJSON_CreateObject();
        if (msg) {
            cJSON_AddStringToObject(msg, "type", "clip_saved");
            cJSON_AddStringToObject(msg, "app_id", app_id);
            cJSON_AddStringToObject(msg, "api_name", api_name);
            cJSON_AddStringToObject(msg, "clip_file", clip_filename);
            cJSON_AddBoolToObject(msg, "screenshot_only", is_screenshot_only);
            cJSON_AddBoolToObject(msg, "is_platinum", is_platinum);
            char *txt = cJSON_PrintUnformatted(msg);
            if (txt) {
                web_server_broadcast_json(rt->web, txt);
                free(txt);
            }
            cJSON_Delete(msg);
        }
    }
}

/* =========================================================================
 * Self-Test Mode (--selftest): Verifies storage write & SQLite integrity
 * ========================================================================= */
static int run_selftest(const char *data_dir_override) {
    playden_paths_t paths;
    if (playden_paths_init(&paths, data_dir_override) != 0) {
        fprintf(stderr, "[SELFTEST] FAIL: cannot initialize %s\n",
                data_dir_override ? data_dir_override : PLAYDEN_DEFAULT_DATA_DIR);
        return 1;
    }

    /* Probe write/fsync/read/delete inside persistent storage */
    char probe[PLAYDEN_PATH_MAX];
    snprintf(probe, sizeof(probe), "%s/.selftest_probe", paths.data_dir);
    FILE *fp = fopen(probe, "wb");
    if (!fp) {
        fprintf(stderr, "[SELFTEST] FAIL: cannot write to %s (errno=%d)\n", probe, errno);
        return 1;
    }
    const char *magic = "playden-trophies-ok";
    bool ok = (fwrite(magic, 1, strlen(magic), fp) == strlen(magic)) &&
              (fflush(fp) == 0) && (fsync(fileno(fp)) == 0);
    if (fclose(fp) != 0) ok = false;
    (void)remove(probe);
    if (!ok) {
        fprintf(stderr, "[SELFTEST] FAIL: storage write/fsync failed\n");
        return 1;
    }

    db_t db;
    if (db_open(&db, paths.db_path) != 0) {
        fprintf(stderr, "[SELFTEST] FAIL: db_open(%s) failed\n", paths.db_path);
        return 1;
    }
    int chk = db_checkpoint(&db);
    db_close(&db);

    if (chk != 0 || db_validate_file(paths.db_path) != 0) {
        fprintf(stderr, "[SELFTEST] FAIL: SQLite integrity/schema check failed\n");
        return 1;
    }

    printf("[SELFTEST] PASS: storage=%s db=%s (Playden Trophies v%s)\n",
           paths.data_dir, paths.db_path, PLAYDEN_TROPHIES_VERSION);
    return 0;
}

/* =========================================================================
 * Main Entry Point
 * ========================================================================= */
int main(int argc, char *argv[]) {
    bool selftest = false;
    const char *data_dir_override = NULL;
    uint16_t port = PLAYDEN_HTTP_PORT;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--selftest") == 0) {
            selftest = true;
        } else if (strcmp(argv[i], "--data-dir") == 0 && i + 1 < argc) {
            data_dir_override = argv[++i];
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            int p = atoi(argv[++i]);
            if (p > 0 && p <= 65535) port = (uint16_t)p;
        }
    }

    if (selftest) {
        return run_selftest(data_dir_override);
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_stop_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

#if PLAYDEN_PLATFORM_PS5
    syscall(SYS_thr_set_name, -1, PLAYDEN_PROC_NAME);
    (void)sceNetCtlInit();
    int user_prio = 256;
    bool user_svc_ok = (sceUserServiceInitialize(&user_prio) == 0);
#endif

    app_runtime_t rt;
    memset(&rt, 0, sizeof(rt));

    if (playden_paths_init(&rt.paths, data_dir_override) != 0) {
        return 1;
    }
    if (logger_init(rt.paths.log_path, PLAYDEN_LOG_MAX_BYTES) != 0) {
        return 1;
    }

    LOG_INFO("MAIN", "Starting Playden Trophies v%s (pid=%d)",
             PLAYDEN_TROPHIES_VERSION, (int)getpid());

    /* Cleanly replace any existing instance before binding port 8190 or opening Avcap2 */
    snprintf(rt.pid_file, sizeof(rt.pid_file), "%s/app.pid", rt.paths.data_dir);
    replace_previous_instance(rt.pid_file);

    /* 1. Initialize config, default trophy.wav, and persistent SQLite database */
    (void)config_load(rt.paths.config_path, &rt.cfg);
    (void)config_ensure_default_sound(&rt.paths);

    if (db_open(&rt.db, rt.paths.db_path) != 0) {
        LOG_ERROR("MAIN", "Fatal: failed opening SQLite database %s", rt.paths.db_path);
        (void)unlink(rt.pid_file);
        logger_shutdown();
        return 1;
    }

    /* 2. Non-fatal Media Tab tile (PLDT00001) check/registration */
    if (rt.cfg.auto_install_tile) {
        (void)media_tile_ensure_installed();
    }

    /* Prepare capture engine and watcher structures before wiring to web server */
    rt.capture = capture_create(&rt.paths, &rt.cfg, on_clip_saved, &rt);
    if (!rt.capture) {
        LOG_WARN("MAIN", "Capture engine creation failed; continuing without video capture");
    }

    if (watcher_init(&rt.watcher, &rt.db, &rt.paths, &rt.cfg,
                     on_trophy_unlocked, &rt) != 0) {
        LOG_ERROR("MAIN", "Failed initializing watcher");
        capture_destroy(rt.capture);
        db_close(&rt.db);
        (void)unlink(rt.pid_file);
        logger_shutdown();
        return 1;
    }

    /* 3. Start HTTP + Range + WebSocket server on port 8190 */
    web_server_opts_t wopts;
    memset(&wopts, 0, sizeof(wopts));
    wopts.db = &rt.db;
    wopts.paths = &rt.paths;
    wopts.cfg = &rt.cfg;
    wopts.watcher = &rt.watcher;
    wopts.capture = rt.capture;
    wopts.port = port;

    rt.web = web_server_create(&wopts);
    if (!rt.web || web_server_start(rt.web) != 0) {
        LOG_ERROR("MAIN", "Failed starting HTTP server on port %u", (unsigned)port);
        (void)notify_send_info("Playden Trophies: تعذّر تشغيل خادم الويب على المنفذ 8190");
        web_server_destroy(rt.web);
        watcher_destroy(&rt.watcher);
        capture_destroy(rt.capture);
        db_close(&rt.db);
        (void)unlink(rt.pid_file);
        logger_shutdown();
        return 1;
    }

    /* 4. Single PS5 startup notification with real LAN IP */
    char lan_ip[64];
    web_server_detect_lan_ip(lan_ip, sizeof(lan_ip));
    char start_msg[256];
    snprintf(start_msg, sizeof(start_msg),
             "Playden Trophies يعمل على http://%s:%u",
             lan_ip, (unsigned)web_server_port(rt.web));
    (void)notify_send_info(start_msg);

    /* 5. Start watcher and hardware capture engine */
    (void)watcher_start(&rt.watcher);
    if (rt.capture) {
        capture_set_games_present(rt.capture,
                                  watcher_installed_games_count(&rt.watcher) > 0);
        (void)capture_start(rt.capture);
    }

    /* Main daemon supervision loop */
    int last_games_count = -1;
    while (!g_stop_requested) {
        usleep(250000u);
        if (rt.capture) {
            int cur_games = watcher_installed_games_count(&rt.watcher);
            if (cur_games != last_games_count) {
                last_games_count = cur_games;
                capture_set_games_present(rt.capture, cur_games > 0);
            }
        }
    }

    /* Graceful teardown sequence on SIGTERM / SIGINT */
    LOG_INFO("MAIN", "Shutdown signal received; cleaning up resources...");
    web_server_stop(rt.web);
    web_server_destroy(rt.web);
    rt.web = NULL;

    watcher_stop(&rt.watcher);
    watcher_destroy(&rt.watcher);

    if (rt.capture) {
        capture_destroy(rt.capture); /* Immediately releases Avcap2 & profile 180 */
        rt.capture = NULL;
    }

    db_close(&rt.db);
    (void)unlink(rt.pid_file);

    LOG_INFO("MAIN", "Playden Trophies exited cleanly");
    logger_shutdown();

#if PLAYDEN_PLATFORM_PS5
    if (user_svc_ok) {
        (void)sceUserServiceTerminate();
    }
#endif
    return 0;
}
