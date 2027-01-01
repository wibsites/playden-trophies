#include "media_tile.h"
#include "config.h"
#include "embedded_assets.h"
#include "logger.h"
#include "playden_trophies.h"

#include "cJSON.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if PLAYDEN_PLATFORM_PS5
#include <dlfcn.h>
#include <ps5/kernel.h>

/* Elevated Sony system AuthID required by SceAppInstUtil */
#define PS5_APPINST_AUTHID 0x4801000000000013ULL

typedef int (*tile_load_start_fn)(const char *, size_t, const void *, uint32_t, void *, int *);
typedef int (*tile_sysmod_load_fn)(uint32_t);
typedef int (*tile_appinst_init_fn)(void);
typedef int (*tile_appinst_term_fn)(void);
typedef int (*tile_appinst_install_all_fn)(void *);

/* Runtime-only SPRX loader: NEVER add libSceIpmi or libSceAppInstUtil to DT_NEEDED. */
static uint32_t tile_load_system_sprx(const char *name, uint32_t sysmod_id) {
    uint32_t handle = 0;
    if (kernel_dynlib_handle(-1, name, &handle) == 0 && handle != 0) {
        return handle;
    }

    /* Try sceSysmoduleLoadModuleInternal if libSceSysmodule.sprx is already present */
    uint32_t sysmod_h = 0;
    if (sysmod_id != 0 &&
        kernel_dynlib_handle(-1, "libSceSysmodule.sprx", &sysmod_h) == 0 && sysmod_h != 0) {
        tile_sysmod_load_fn sys_load = (tile_sysmod_load_fn)
            kernel_dynlib_dlsym(-1, sysmod_h, "sceSysmoduleLoadModuleInternal");
        if (sys_load) {
            int src = sys_load(sysmod_id);
            LOG_INFO("TILE", "sceSysmoduleLoadModuleInternal(0x%08x) rc=0x%08x",
                     (unsigned)sysmod_id, (unsigned)src);
        }
    }

    if (kernel_dynlib_handle(-1, name, &handle) == 0 && handle != 0) {
        return handle;
    }

    /* Resolve sceKernelLoadStartModule dynamically from libkernel */
    uint32_t lk = 0x1u;
    if (!kernel_dynlib_dlsym(-1, lk, "sceKernelLoadStartModule")) {
        lk = 0x2001u;
    }
    tile_load_start_fn load_fn = (tile_load_start_fn)
        kernel_dynlib_dlsym(-1, lk, "sceKernelLoadStartModule");
    if (load_fn) {
        char path[160];
        snprintf(path, sizeof(path), "/system/common/lib/%s", name);
        int res = -1;
        int rc = load_fn(path, 0, NULL, 0, NULL, &res);
        LOG_INFO("TILE", "sceKernelLoadStartModule(%s) rc=0x%08x res=0x%08x",
                 name, (unsigned)rc, (unsigned)res);
    }

    if (kernel_dynlib_handle(-1, name, &handle) == 0 && handle != 0) {
        return handle;
    }

    void *dl = dlopen(name, RTLD_LAZY);
    if (dl && kernel_dynlib_handle(-1, name, &handle) == 0 && handle != 0) {
        return handle;
    }
    return 0;
}
#endif

static bool file_matches_bytes(const char *path, const uint8_t *expected, size_t expected_size) {
    struct stat st;
    if (lstat(path, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
        return false;
    }
    if ((size_t)st.st_size != expected_size) return false;

    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t *buf = malloc(expected_size > 0 ? expected_size : 1u);
    if (!buf) {
        fclose(f);
        return false;
    }
    size_t got = (expected_size > 0) ? fread(buf, 1, expected_size, f) : 0;
    fclose(f);

    bool eq = (got == expected_size) && (memcmp(buf, expected, expected_size) == 0);
    free(buf);
    return eq;
}

static int write_bytes_atomic(const char *path, const uint8_t *data, size_t size) {
    char tmp_path[PLAYDEN_PATH_MAX + 8];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path) >= (int)sizeof(tmp_path)) {
        return -1;
    }

    FILE *f = fopen(tmp_path, "wb");
    if (!f) return -1;

    size_t written = (size > 0) ? fwrite(data, 1, size, f) : 0;
    int flush_rc = fflush(f);
    int close_rc = fclose(f);

    if (written != size || flush_rc != 0 || close_rc != 0) {
        (void)remove(tmp_path);
        return -1;
    }

    if (rename(tmp_path, path) != 0) {
        (void)remove(tmp_path);
        return -1;
    }
    return 0;
}

/* Verify /user/appmeta/PLDT00001/param.json matches our Media Tab shortcut spec */
static bool is_appmeta_registered_and_current(const char *appmeta_param_path) {
    struct stat st;
    if (lstat(appmeta_param_path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > 65536) {
        return false;
    }

    FILE *f = fopen(appmeta_param_path, "rb");
    if (!f) return false;
    size_t sz = (size_t)st.st_size;
    char *buf = malloc(sz + 1u);
    if (!buf) {
        fclose(f);
        return false;
    }
    size_t got = fread(buf, 1, sz, f);
    fclose(f);
    buf[got] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return false;
    }

    const cJSON *tid = cJSON_GetObjectItemCaseSensitive(root, "titleId");
    const cJSON *cat = cJSON_GetObjectItemCaseSensitive(root, "applicationCategoryType");
    const cJSON *uri = cJSON_GetObjectItemCaseSensitive(root, "deeplinkUri");

    char expected_uri[64];
    snprintf(expected_uri, sizeof(expected_uri), "http://127.0.0.1:%d/", PLAYDEN_HTTP_PORT);

    bool matches = cJSON_IsString(tid) && tid->valuestring &&
                   strcmp(tid->valuestring, PLAYDEN_TITLE_ID) == 0 &&
                   cJSON_IsNumber(cat) && cat->valueint == 65536 &&
                   cJSON_IsString(uri) && uri->valuestring &&
                   strcmp(uri->valuestring, expected_uri) == 0;

    cJSON_Delete(root);
    return matches;
}

media_tile_status_t media_tile_ensure_installed_at(const char *app_root,
                                                   const char *appmeta_root) {
    if (!app_root || !appmeta_root) return MEDIA_TILE_ERR_FAILED;

    char sce_sys_dir[PLAYDEN_PATH_MAX];
    char param_path[PLAYDEN_PATH_MAX];
    char icon_path[PLAYDEN_PATH_MAX];
    char appmeta_param_path[PLAYDEN_PATH_MAX];

    if (snprintf(sce_sys_dir, sizeof(sce_sys_dir), "%s/%s/sce_sys",
                 app_root, PLAYDEN_TITLE_ID) >= (int)sizeof(sce_sys_dir) ||
        snprintf(param_path, sizeof(param_path), "%s/param.json",
                 sce_sys_dir) >= (int)sizeof(param_path) ||
        snprintf(icon_path, sizeof(icon_path), "%s/icon0.png",
                 sce_sys_dir) >= (int)sizeof(icon_path) ||
        snprintf(appmeta_param_path, sizeof(appmeta_param_path), "%s/%s/param.json",
                 appmeta_root, PLAYDEN_TITLE_ID) >= (int)sizeof(appmeta_param_path)) {
        return MEDIA_TILE_ERR_FAILED;
    }

    /* Fast skip: already registered in /user/appmeta/PLDT00001/param.json AND files match */
    if (is_appmeta_registered_and_current(appmeta_param_path) &&
        file_matches_bytes(param_path, embedded_param_json, embedded_param_json_size) &&
        file_matches_bytes(icon_path, embedded_icon0_png, embedded_icon0_png_size)) {
        LOG_INFO("TILE", "Media Tab tile %s is already registered and up to date", PLAYDEN_TITLE_ID);
        return MEDIA_TILE_OK_ALREADY_INSTALLED;
    }

    if (playden_mkdir_p(sce_sys_dir, 0755) != 0) {
        LOG_WARN("TILE", "Non-fatal: failed creating %s (errno=%d)", sce_sys_dir, errno);
        return MEDIA_TILE_ERR_FAILED;
    }

    if (write_bytes_atomic(param_path, embedded_param_json, embedded_param_json_size) != 0) {
        LOG_WARN("TILE", "Non-fatal: failed writing %s", param_path);
        return MEDIA_TILE_ERR_FAILED;
    }

    if (write_bytes_atomic(icon_path, embedded_icon0_png, embedded_icon0_png_size) != 0) {
        LOG_WARN("TILE", "Non-fatal: failed writing %s", icon_path);
        return MEDIA_TILE_ERR_FAILED;
    }

#if PLAYDEN_PLATFORM_PS5
    media_tile_status_t status = MEDIA_TILE_ERR_FAILED;
    pid_t self_pid = getpid();
    uint64_t orig_authid = kernel_get_ucred_authid(self_pid);
    bool authid_changed = false;
    bool appinst_inited = false;
    tile_appinst_term_fn appinst_term = NULL;

    if (kernel_set_ucred_authid(self_pid, PS5_APPINST_AUTHID) == 0) {
        authid_changed = true;
    } else {
        LOG_WARN("TILE", "Non-fatal: failed elevating authid for SceAppInstUtil");
        goto cleanup;
    }

    /* CRITICAL load order: libSceIpmi.sprx MUST be loaded BEFORE libSceAppInstUtil.sprx */
    if (tile_load_system_sprx("libSceIpmi.sprx", 0x8000001du) == 0) {
        LOG_WARN("TILE", "Non-fatal: failed loading libSceIpmi.sprx at runtime");
        goto cleanup;
    }

    uint32_t appinst_h = tile_load_system_sprx("libSceAppInstUtil.sprx", 0x80000014u);
    if (appinst_h == 0) {
        LOG_WARN("TILE", "Non-fatal: failed loading libSceAppInstUtil.sprx at runtime");
        goto cleanup;
    }

    tile_appinst_init_fn appinst_init = (tile_appinst_init_fn)
        kernel_dynlib_dlsym(-1, appinst_h, "sceAppInstUtilInitialize");
    appinst_term = (tile_appinst_term_fn)
        kernel_dynlib_dlsym(-1, appinst_h, "sceAppInstUtilTerminate");
    tile_appinst_install_all_fn appinst_install_all = (tile_appinst_install_all_fn)
        kernel_dynlib_dlsym(-1, appinst_h, "sceAppInstUtilAppInstallAll");

    if (!appinst_init || !appinst_term || !appinst_install_all) {
        LOG_WARN("TILE", "Non-fatal: failed resolving AppInstUtil symbols dynamically");
        goto cleanup;
    }

    int err = appinst_init();
    if (err != 0) {
        LOG_WARN("TILE", "Non-fatal: sceAppInstUtilInitialize failed: 0x%08x", (unsigned)err);
        goto cleanup;
    }
    appinst_inited = true;

    uint32_t fw = kernel_get_fw_version();
    LOG_INFO("TILE", "Registering Media Tab tile %s on PS5 FW 0x%08x", PLAYDEN_TITLE_ID, fw);

    if (fw >= 0x12000000u) {
        /* FW >= 12.00 (including 14.23): sceAppInstUtilAppInstallAll(NULL) only */
        err = appinst_install_all(NULL);
    } else {
        /* Legacy FW < 12.00 fallback via dynamic NID lookup (never statically imported) */
        int (*install_title_dir)(const char *, const char *, void *) =
            (int (*)(const char *, const char *, void *))
                kernel_dynlib_resolve(-1, appinst_h, "Wudg3Xe3heE");
        if (install_title_dir) {
            char dir_slash[PLAYDEN_PATH_MAX + 2];
            snprintf(dir_slash, sizeof(dir_slash), "%s/", app_root);
            err = install_title_dir(PLAYDEN_TITLE_ID, dir_slash, NULL);
        } else {
            err = appinst_install_all(NULL);
        }
    }

    if (err != 0) {
        LOG_WARN("TILE", "Non-fatal: AppInstUtil install returned 0x%08x", (unsigned)err);
        goto cleanup;
    }

    LOG_INFO("TILE", "Media Tab tile %s registered successfully", PLAYDEN_TITLE_ID);
    status = MEDIA_TILE_OK_INSTALLED;

cleanup:
    if (appinst_inited && appinst_term) {
        (void)appinst_term();
    }
    if (authid_changed && orig_authid != 0) {
        if (kernel_set_ucred_authid(self_pid, orig_authid) != 0) {
            LOG_ERROR("TILE", "Failed restoring original elfldr authid 0x%016llx",
                      (unsigned long long)orig_authid);
        }
    }
    return status;
#else
    /* Host simulation: mirror param.json to appmeta so repeat-call skip is unit-testable */
    char appmeta_dir[PLAYDEN_PATH_MAX];
    if (snprintf(appmeta_dir, sizeof(appmeta_dir), "%s/%s",
                 appmeta_root, PLAYDEN_TITLE_ID) < (int)sizeof(appmeta_dir) &&
        playden_mkdir_p(appmeta_dir, 0755) == 0) {
        (void)write_bytes_atomic(appmeta_param_path,
                                 embedded_param_json, embedded_param_json_size);
    }
    LOG_INFO("TILE", "[HOST] Media Tab tile %s staged to %s", PLAYDEN_TITLE_ID, sce_sys_dir);
    return MEDIA_TILE_OK_INSTALLED;
#endif
}

media_tile_status_t media_tile_ensure_installed(void) {
    return media_tile_ensure_installed_at("/user/app", "/user/appmeta");
}
