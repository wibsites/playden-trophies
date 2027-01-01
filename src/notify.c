#include "notify.h"
#include "archiver.h"
#include "config.h"
#include "logger.h"
#include "scanner.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* Compile-time verification of the exact Sony Orbis/PS5 notification ABI */
_Static_assert(offsetof(orbis_notify_request_t, use_icon_image_uri) == 44,
               "OrbisNotificationRequest use_icon_image_uri offset must be 44");
_Static_assert(offsetof(orbis_notify_request_t, message) == 45,
               "OrbisNotificationRequest message offset must be 45");
_Static_assert(offsetof(orbis_notify_request_t, icon_uri) == 1069,
               "OrbisNotificationRequest icon_uri offset must be 1069");
_Static_assert(sizeof(orbis_notify_request_t) == 3120,
               "OrbisNotificationRequest total size must be 3120 bytes");

#if PLAYDEN_PLATFORM_PS5
extern int sceKernelSendNotificationRequest(int device,
                                            orbis_notify_request_t *req,
                                            size_t size, int blocking);
#endif

static const char *k_icon_trophy = "cxml://psnotification/tex_default_icon_trophy";
static const char *k_icon_info   = "cxml://psnotification/tex_default_icon_notification";

void notify_utf8_copy(char *dst, size_t dst_size, const char *src) {
    if (!dst || dst_size == 0) return;
    dst[0] = '\0';
    if (!src) return;

    size_t max_bytes = dst_size - 1u;
    size_t len = strlen(src);
    if (len <= max_bytes) {
        memcpy(dst, src, len + 1u);
        return;
    }

    /* Truncate safely at a valid UTF-8 codepoint boundary so Arabic/UTF-8 text never breaks */
    size_t cut = max_bytes;
    while (cut > 0 && ((unsigned char)src[cut] & 0xC0u) == 0x80u) {
        cut--;
    }
    memcpy(dst, src, cut);
    dst[cut] = '\0';
}

int notify_send_raw(const char *message, const char *icon_uri) {
    if (!message || message[0] == '\0') return -1;

    orbis_notify_request_t req;
    memset(&req, 0, sizeof(req));
    req.type = 0;
    req.req_id = 0;
    req.priority = 0;
    req.msg_id = 0;
    req.target_id = -1;
    req.user_id = -1;

    notify_utf8_copy(req.message, sizeof(req.message), message);
    if (icon_uri && icon_uri[0] != '\0') {
        req.use_icon_image_uri = 1;
        notify_utf8_copy(req.icon_uri, sizeof(req.icon_uri), icon_uri);
    }

    LOG_INFO("NOTIFY", "%s", req.message);

#if PLAYDEN_PLATFORM_PS5
    int rc = sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
    if (rc != 0) {
        LOG_WARN("NOTIFY", "sceKernelSendNotificationRequest returned 0x%08x", (unsigned)rc);
        return -1;
    }
#endif
    return 0;
}

static const char *grade_label_ar(trophy_grade_t grade) {
    switch (grade) {
        case TROPHY_GRADE_PLATINUM: return "تروفي بلاتيني";
        case TROPHY_GRADE_GOLD:     return "تروفي ذهبي";
        case TROPHY_GRADE_SILVER:   return "تروفي فضي";
        case TROPHY_GRADE_BRONZE:
        default:                    return "تروفي برونزي";
    }
}

int notify_send_trophy(const char *game_title, const char *trophy_name,
                       trophy_grade_t grade) {
    char msg[1024];
    const char *safe_game = (game_title && game_title[0] != '\0') ? game_title : "Playden";
    const char *safe_name = (trophy_name && trophy_name[0] != '\0') ? trophy_name : "Trophy";

    if (grade == TROPHY_GRADE_PLATINUM) {
        snprintf(msg, sizeof(msg), "%s!\n%s\n100%% %s",
                 grade_label_ar(grade), safe_name, safe_game);
    } else {
        snprintf(msg, sizeof(msg), "%s\n%s (%s)",
                 safe_name, grade_label_ar(grade), safe_game);
    }

    return notify_send_raw(msg, k_icon_trophy);
}

int notify_send_info(const char *message) {
    return notify_send_raw(message, k_icon_info);
}

int notify_install_gbe_sound(const playden_paths_t *paths,
                             const playden_config_t *cfg,
                             int *out_updated_games,
                             int *out_backups_created) {
    if (out_updated_games) *out_updated_games = 0;
    if (out_backups_created) *out_backups_created = 0;
    if (!paths || !cfg) return -1;

    /* Ensure persistent trophy.wav exists before installing */
    if (config_ensure_default_sound(paths) != 0) {
        LOG_ERROR("NOTIFY", "Missing trophy sound file: %s", paths->sound_path);
        return -1;
    }

    scanner_result_t scan;
    if (scanner_scan_all(cfg, &scan) != 0) return -1;

    int updated = 0;
    int backups = 0;

    for (size_t i = 0; i < scan.count; i++) {
        const scanned_game_t *g = &scan.games[i];
        if (g->steam_settings_dir[0] == '\0') continue;

        char sounds_dir[PLAYDEN_PATH_MAX];
        char dst_wav[PLAYDEN_PATH_MAX];
        char bak_wav[PLAYDEN_PATH_MAX];

        if (snprintf(sounds_dir, sizeof(sounds_dir), "%s/sounds",
                     g->steam_settings_dir) >= (int)sizeof(sounds_dir) ||
            snprintf(dst_wav, sizeof(dst_wav), "%s/overlay_achievement_notification.wav",
                     sounds_dir) >= (int)sizeof(dst_wav) ||
            snprintf(bak_wav, sizeof(bak_wav), "%s.bak", dst_wav) >= (int)sizeof(bak_wav)) {
            continue;
        }

        if (playden_mkdir_p(sounds_dir, 0755) != 0) {
            LOG_WARN("NOTIFY", "Failed creating sounds dir for %s: %s", g->app_id, sounds_dir);
            continue;
        }

        /* Back up existing WAV once before replacing (never overwrite original .bak) */
        struct stat st_dst, st_bak;
        if (lstat(dst_wav, &st_dst) == 0 && !S_ISLNK(st_dst.st_mode) && S_ISREG(st_dst.st_mode)) {
            if (lstat(bak_wav, &st_bak) != 0) {
                if (archiver_copy_file(dst_wav, bak_wav) == 0) {
                    backups++;
                } else {
                    LOG_WARN("NOTIFY", "Backup failed for %s; skipping replacement", dst_wav);
                    continue;
                }
            }
        }

        if (archiver_copy_file(paths->sound_path, dst_wav) == 0) {
            updated++;
            LOG_INFO("NOTIFY", "Installed trophy sound for app_id=%s -> %s", g->app_id, dst_wav);
        } else {
            LOG_WARN("NOTIFY", "Failed installing trophy sound -> %s", dst_wav);
        }
    }

    scanner_result_free(&scan);
    if (out_updated_games) *out_updated_games = updated;
    if (out_backups_created) *out_backups_created = backups;
    return 0;
}
