#ifndef PLAYDEN_MEDIA_TILE_H
#define PLAYDEN_MEDIA_TILE_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MEDIA_TILE_OK_ALREADY_INSTALLED = 0,
    MEDIA_TILE_OK_INSTALLED         = 1,
    MEDIA_TILE_ERR_FAILED           = -1
} media_tile_status_t;

/* Non-fatal registration of Media Tab shortcut PLDT00001 ("Playden Trophies").
 * Checks /user/appmeta/PLDT00001/param.json first to skip redundant installs.
 * Uses sceAppInstUtilAppInstallAll(NULL) on FW >= 12.00 (never imports removed
 * sceAppInstUtilAppInstallTitleDir), always restores elfldr authid and terminates
 * AppInstUtil in every code path. */
media_tile_status_t media_tile_ensure_installed(void);

/* Testable variant allowing custom app_root and appmeta_root on host tests. */
media_tile_status_t media_tile_ensure_installed_at(const char *app_root,
                                                   const char *appmeta_root);

#ifdef __cplusplus
}
#endif

#endif /* PLAYDEN_MEDIA_TILE_H */
