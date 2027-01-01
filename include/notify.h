#ifndef PLAYDEN_NOTIFY_H
#define PLAYDEN_NOTIFY_H

#include "config.h"
#include "playden_trophies.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Verified Orbis/PS5 kernel notification request layout (3120 bytes). */
typedef struct {
    int32_t type;
    int32_t req_id;
    int32_t priority;
    int32_t msg_id;
    int32_t target_id;
    int32_t user_id;
    int32_t unk1;
    int32_t unk2;
    int32_t app_id;
    int32_t error_num;
    int32_t unk3;
    uint8_t use_icon_image_uri;
    char message[1024];
    char icon_uri[1024];
    char unk[1024];
} orbis_notify_request_t;

/* Safe UTF-8 string copy/truncation (never splits multi-byte codepoints). */
void notify_utf8_copy(char *dst, size_t dst_size, const char *src);

/* Send a native PS5 system notification (or log on Linux host tests). */
int notify_send_raw(const char *message, const char *icon_uri);

/* Send a PS5 Trophy unlock notification with grade label & trophy icon. */
int notify_send_trophy(const char *game_title, const char *trophy_name,
                       trophy_grade_t grade);

/* Send a general system status notification. */
int notify_send_info(const char *message);

/* Explicitly requested by user in Settings: copies <data_dir>/sounds/trophy.wav
 * into every installed Playden game's steam_settings/sounds/overlay_achievement_notification.wav
 * after backing up any existing file to .bak. Never touches game binaries. */
int notify_install_gbe_sound(const playden_paths_t *paths,
                             const playden_config_t *cfg,
                             int *out_updated_games,
                             int *out_backups_created);

#ifdef __cplusplus
}
#endif

#endif /* PLAYDEN_NOTIFY_H */
