#include "steam_schema.h"
#include "archiver.h"
#include "logger.h"
#include "scanner.h"

#include "cJSON.h"
#include "miniz.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#if PLAYDEN_PLATFORM_PS5
#include <dlfcn.h>
#include <ps5/kernel.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#endif

#define SCHEMA_MAX_JSON_BYTES (4u * 1024u * 1024u)
#define SCHEMA_MAX_ICON_BYTES (2u * 1024u * 1024u)
#define SCHEMA_MAX_ZIP_ENTRIES 4096u

static steam_http_get_hook_t g_http_hook = NULL;
static void *g_http_hook_ud = NULL;

void steam_schema_set_http_hook(steam_http_get_hook_t hook, void *user_data) {
    g_http_hook = hook;
    g_http_hook_ud = user_data;
}

/* =========================================================================
 * Common Safe Filesystem & Ownership Preservation Helpers (Playden Safe!)
 * ========================================================================= */

static bool is_numeric_str(const char *s) {
    if (!s || s[0] == '\0') return false;
    size_t n = 0;
    for (const char *p = s; *p; p++) {
        if (!isdigit((unsigned char)*p)) return false;
        n++;
    }
    return n >= 1 && n <= 16;
}

static bool has_suffix_ci(const char *s, const char *suf) {
    if (!s || !suf) return false;
    size_t sl = strlen(s), sufl = strlen(suf);
    if (sl < sufl) return false;
    return strcasecmp(s + sl - sufl, suf) == 0;
}

static bool is_image_ext(const char *name) {
    return has_suffix_ci(name, ".jpg") || has_suffix_ci(name, ".jpeg") ||
           has_suffix_ci(name, ".png") || has_suffix_ci(name, ".webp");
}

static bool file_exists_regular(const char *path) {
    struct stat st;
    if (!path || path[0] == '\0') return false;
    if (lstat(path, &st) != 0) return false;
    return !S_ISLNK(st.st_mode) && S_ISREG(st.st_mode) && st.st_size > 0;
}

static void sanitize_flat_name(const char *src, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!src || src[0] == '\0') return;

    const char *base = src;
    for (const char *p = src; *p; p++) {
        if (*p == '/' || *p == '\\') base = p + 1;
    }
    /* Strip query string if URL */
    size_t j = 0;
    for (const char *p = base; *p && *p != '?' && *p != '#' && j + 1 < out_size; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '_' || c == '-' || c == '.') {
            out[j++] = (char)c;
        } else {
            out[j++] = '_';
        }
    }
    out[j] = '\0';
    if (strcmp(out, ".") == 0 || strcmp(out, "..") == 0) out[0] = '\0';
}

/* Recursively create directories with strict 0755 mode and preserve uid/gid.
 * NEVER uses chmod 0777 so Playden owner-only directories stay intact. */
static int mkdir_p_owned(const char *path, uid_t uid, gid_t gid, bool apply_owner) {
    if (!path || path[0] == '\0') return -1;

    char tmp[PLAYDEN_PATH_MAX];
    int n = snprintf(tmp, sizeof(tmp), "%s", path);
    if (n <= 0 || (size_t)n >= sizeof(tmp)) return -1;

    size_t len = (size_t)n;
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            struct stat st;
            if (lstat(tmp, &st) != 0) {
                if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
                (void)chmod(tmp, 0755);
                if (apply_owner) {
                    (void)chown(tmp, uid, gid);
                }
            }
            *p = '/';
        }
    }

    struct stat st;
    if (lstat(tmp, &st) != 0) {
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
        (void)chmod(tmp, 0755);
        if (apply_owner) {
            (void)chown(tmp, uid, gid);
        }
    }
    return 0;
}

/* Atomic write with 0644 mode and optional uid/gid preservation */
static int write_bytes_atomic_owned(const char *dst_path,
                                    const uint8_t *data,
                                    size_t len,
                                    uid_t uid,
                                    gid_t gid,
                                    bool apply_owner) {
    if (!dst_path || dst_path[0] == '\0' || (!data && len > 0)) return -1;

    char tmp_path[PLAYDEN_PATH_MAX + 8];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", dst_path) >= (int)sizeof(tmp_path)) {
        return -1;
    }

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;

    size_t written = 0;
    while (written < len) {
        ssize_t w = write(fd, data + written, len - written);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            (void)remove(tmp_path);
            return -1;
        }
        written += (size_t)w;
    }

    (void)fchmod(fd, 0644);
    if (apply_owner) {
        (void)fchown(fd, uid, gid);
    }
    int sync_rc = fsync(fd);
    int close_rc = close(fd);
    if (sync_rc != 0 || close_rc != 0) {
        (void)remove(tmp_path);
        return -1;
    }

    if (rename(tmp_path, dst_path) != 0) {
        (void)remove(tmp_path);
        return -1;
    }
    (void)chmod(dst_path, 0644);
    if (apply_owner) {
        (void)chown(dst_path, uid, gid);
    }
    return 0;
}

/* Backup an existing file inside <settings_dir>/.ptv-backup/<rel_path> ONCE
 * before Playden Trophies overwrites it, preserving uid/gid & 0644/0755 modes. */
static void backup_playden_file_once(const char *settings_dir,
                                     const char *rel_path,
                                     const char *existing_path,
                                     uid_t uid,
                                     gid_t gid,
                                     bool apply_owner) {
    if (!file_exists_regular(existing_path)) return;

    char bk_path[PLAYDEN_PATH_MAX];
    if (snprintf(bk_path, sizeof(bk_path), "%s/.ptv-backup/%s",
                 settings_dir, rel_path) >= (int)sizeof(bk_path)) {
        return;
    }

    /* Never clobber the original pre-PTV backup */
    if (file_exists_regular(bk_path)) return;

    /* Create parent backup directories with 0755 + original owner */
    char bk_dir[PLAYDEN_PATH_MAX];
    snprintf(bk_dir, sizeof(bk_dir), "%s", bk_path);
    char *slash = strrchr(bk_dir, '/');
    if (slash) {
        *slash = '\0';
        if (mkdir_p_owned(bk_dir, uid, gid, apply_owner) != 0) return;
    }

    if (archiver_copy_file(existing_path, bk_path) == 0) {
        (void)chmod(bk_path, 0644);
        if (apply_owner) {
            (void)chown(bk_path, uid, gid);
        }
    }
}

/* Safe Playden writer:
 * 1) Back up existing file to <settings_dir>/.ptv-backup/<rel_path>
 * 2) Create parent dirs with 0755 + original uid:gid
 * 3) Atomically write file with 0644 + original uid:gid */
static int playden_write_safe(const char *settings_dir,
                              const char *rel_path,
                              const uint8_t *data,
                              size_t len,
                              uid_t uid,
                              gid_t gid,
                              bool apply_owner) {
    if (!settings_dir || settings_dir[0] == '\0' || !rel_path || rel_path[0] == '\0') {
        return -1;
    }

    char dst_path[PLAYDEN_PATH_MAX];
    if (snprintf(dst_path, sizeof(dst_path), "%s/%s",
                 settings_dir, rel_path) >= (int)sizeof(dst_path)) {
        return -1;
    }

    char parent[PLAYDEN_PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", dst_path);
    char *slash = strrchr(parent, '/');
    if (slash) {
        *slash = '\0';
        if (mkdir_p_owned(parent, uid, gid, apply_owner) != 0) {
            return -1;
        }
    }

    backup_playden_file_once(settings_dir, rel_path, dst_path, uid, gid, apply_owner);
    return write_bytes_atomic_owned(dst_path, data, len, uid, gid, apply_owner);
}

/* Resolve live game's steam_settings target directory and capture its original uid/gid via lstat() */
static bool resolve_playden_settings_target(const playden_config_t *cfg,
                                            const char *app_id,
                                            char *out_settings_dir,
                                            size_t out_size,
                                            uid_t *out_uid,
                                            gid_t *out_gid,
                                            bool *out_has_owner) {
    if (out_settings_dir && out_size > 0) out_settings_dir[0] = '\0';
    if (out_uid) *out_uid = 0;
    if (out_gid) *out_gid = 0;
    if (out_has_owner) *out_has_owner = false;

    scanned_game_t sg;
    if (!scanner_find_game_by_appid(cfg, app_id, &sg)) {
        return false;
    }

    char target[PLAYDEN_PATH_MAX] = "";
    if (sg.steam_settings_dir[0] != '\0') {
        snprintf(target, sizeof(target), "%s", sg.steam_settings_dir);
    } else if (sg.dll_dir[0] != '\0') {
        snprintf(target, sizeof(target), "%s/steam_settings", sg.dll_dir);
    } else if (sg.game_root[0] != '\0') {
        snprintf(target, sizeof(target), "%s/steam_settings", sg.game_root);
    } else {
        return false;
    }

    /* Probe lstat() in priority order: steam_settings -> dll_dir -> game_root */
    struct stat st;
    const char *probes[3] = { sg.steam_settings_dir, sg.dll_dir, sg.game_root };
    for (int i = 0; i < 3; i++) {
        if (probes[i] && probes[i][0] != '\0' && lstat(probes[i], &st) == 0 && !S_ISLNK(st.st_mode)) {
            if (out_uid) *out_uid = st.st_uid;
            if (out_gid) *out_gid = st.st_gid;
            if (out_has_owner) *out_has_owner = true;
            break;
        }
    }

    snprintf(out_settings_dir, out_size, "%s", target);
    return true;
}

bool steam_schema_check_live_ready(const playden_config_t *cfg,
                                   const char *app_id,
                                   char *out_settings_dir,
                                   size_t out_dir_size) {
    if (out_settings_dir && out_dir_size > 0) out_settings_dir[0] = '\0';
    if (!cfg || !app_id || app_id[0] == '\0') return false;

    scanned_game_t sg;
    if (!scanner_find_game_by_appid(cfg, app_id, &sg)) return false;

    if (out_settings_dir && out_dir_size > 0) {
        if (sg.steam_settings_dir[0] != '\0') {
            snprintf(out_settings_dir, out_dir_size, "%s", sg.steam_settings_dir);
        } else if (sg.dll_dir[0] != '\0') {
            snprintf(out_settings_dir, out_dir_size, "%s/steam_settings", sg.dll_dir);
        }
    }

    if (!sg.has_schema || sg.schema_json_path[0] == '\0') return false;

    db_trophy_schema_t *entries = NULL;
    size_t count = 0;
    bool valid = (scanner_parse_schema_json(sg.schema_json_path, &entries, &count) == 0 && count > 0);
    free(entries);
    return valid;
}

/* =========================================================================
 * Runtime-Only HTTPS Client (PS5: libSceHttp2 + libSceSsl; Host: hook/HTTP)
 * ZERO static DT_NEEDED entries added on PS5!
 * ========================================================================= */

typedef struct {
    bool initialized;
#if PLAYDEN_PLATFORM_PS5
    int net_pool_id;
    int ssl_ctx_id;
    int http_ctx_id;
    int tmpl_id;

    int (*net_init)(void);
    int (*net_pool_create)(const char *, int, int);
    int (*net_pool_destroy)(int);

    int (*ssl_init)(size_t);
    int (*ssl_term)(int);

    int (*http2_init)(int, int, size_t, int);
    int (*http2_term)(int);
    int (*http2_create_tmpl)(int, const char *, int, int);
    int (*http2_delete_tmpl)(int);
    int (*http2_set_redirect)(int, int);
    int (*http2_set_resolve_to)(int, uint32_t);
    int (*http2_set_connect_to)(int, uint32_t);
    int (*http2_set_send_to)(int, uint32_t);
    int (*http2_set_recv_to)(int, uint32_t);
    int (*http2_set_ssl_cb)(int, void *, void *);
    int (*http2_create_req)(int, const char *, const char *, uint64_t);
    int (*http2_delete_req)(int);
    int (*http2_send_req)(int, const void *, size_t);
    int (*http2_get_status)(int, int *);
    int (*http2_read_data)(int, void *, size_t);
#else
    int dummy;
#endif
} http_session_t;

#if PLAYDEN_PLATFORM_PS5
typedef int (*ps5_load_start_fn)(const char *, size_t, const void *, uint32_t, void *, int *);
typedef int (*ps5_sysmod_load_fn)(uint32_t);

/* Permissive SSL verify callback for PS5 systems with outdated CA stores/clock */
static int ps5_http2_ssl_cb(int libssl_id, uint32_t verify_err, void *const ssl_cert[],
                            int cert_num, void *user_arg) {
    (void)libssl_id;
    (void)verify_err;
    (void)ssl_cert;
    (void)cert_num;
    (void)user_arg;
    return 0;
}

static uint32_t ps5_load_sprx_runtime(const char *name, uint32_t sysmod_id) {
    uint32_t h = 0;
    if (kernel_dynlib_handle(-1, name, &h) == 0 && h != 0) return h;

    uint32_t sys_h = 0;
    if (sysmod_id != 0 &&
        kernel_dynlib_handle(-1, "libSceSysmodule.sprx", &sys_h) == 0 && sys_h != 0) {
        ps5_sysmod_load_fn sys_load = (ps5_sysmod_load_fn)
            kernel_dynlib_dlsym(-1, sys_h, "sceSysmoduleLoadModuleInternal");
        if (sys_load) {
            int src = sys_load(sysmod_id);
            LOG_INFO("STEAM", "sceSysmoduleLoadModuleInternal(%s/0x%08x) rc=0x%08x",
                     name, (unsigned)sysmod_id, (unsigned)src);
        }
    }
    if (kernel_dynlib_handle(-1, name, &h) == 0 && h != 0) return h;

    uint32_t lk = 0x1u;
    if (!kernel_dynlib_dlsym(-1, lk, "sceKernelLoadStartModule")) lk = 0x2001u;
    ps5_load_start_fn load_fn = (ps5_load_start_fn)
        kernel_dynlib_dlsym(-1, lk, "sceKernelLoadStartModule");
    if (load_fn) {
        char path[160];
        snprintf(path, sizeof(path), "/system/common/lib/%s", name);
        int res = -1;
        int rc = load_fn(path, 0, NULL, 0, NULL, &res);
        LOG_INFO("STEAM", "sceKernelLoadStartModule(%s) rc=0x%08x res=0x%08x",
                 name, (unsigned)rc, (unsigned)res);
    }
    if (kernel_dynlib_handle(-1, name, &h) == 0 && h != 0) return h;

    void *dl = dlopen(name, RTLD_LAZY);
    if (dl && kernel_dynlib_handle(-1, name, &h) == 0 && h != 0) return h;
    return 0;
}

static int http_session_open(http_session_t *s, char *err_buf, size_t err_size) {
    memset(s, 0, sizeof(*s));
    s->net_pool_id = -1;
    s->ssl_ctx_id = -1;
    s->http_ctx_id = -1;
    s->tmpl_id = -1;

    uint32_t h_net = ps5_load_sprx_runtime("libSceNet.sprx", 0x8000001cu);
    uint32_t h_ssl = ps5_load_sprx_runtime("libSceSsl.sprx", 0x8000000bu);
    uint32_t h_http = ps5_load_sprx_runtime("libSceHttp2.sprx", 0x8000008cu);
    if (!h_net || !h_ssl || !h_http) {
        snprintf(err_buf, err_size, "تعذّر تحميل مكتبات الشبكة (libSceHttp2/libSceSsl) وقت التشغيل");
        return -1;
    }

    s->net_init = (int (*)(void))kernel_dynlib_dlsym(-1, h_net, "sceNetInit");
    s->net_pool_create = (int (*)(const char *, int, int))kernel_dynlib_dlsym(-1, h_net, "sceNetPoolCreate");
    s->net_pool_destroy = (int (*)(int))kernel_dynlib_dlsym(-1, h_net, "sceNetPoolDestroy");

    s->ssl_init = (int (*)(size_t))kernel_dynlib_dlsym(-1, h_ssl, "sceSslInit");
    s->ssl_term = (int (*)(int))kernel_dynlib_dlsym(-1, h_ssl, "sceSslTerm");

    s->http2_init = (int (*)(int, int, size_t, int))kernel_dynlib_dlsym(-1, h_http, "sceHttp2Init");
    s->http2_term = (int (*)(int))kernel_dynlib_dlsym(-1, h_http, "sceHttp2Term");
    s->http2_create_tmpl = (int (*)(int, const char *, int, int))kernel_dynlib_dlsym(-1, h_http, "sceHttp2CreateTemplate");
    s->http2_delete_tmpl = (int (*)(int))kernel_dynlib_dlsym(-1, h_http, "sceHttp2DeleteTemplate");
    s->http2_set_redirect = (int (*)(int, int))kernel_dynlib_dlsym(-1, h_http, "sceHttp2SetAutoRedirect");
    s->http2_set_resolve_to = (int (*)(int, uint32_t))kernel_dynlib_dlsym(-1, h_http, "sceHttp2SetResolveTimeOut");
    s->http2_set_connect_to = (int (*)(int, uint32_t))kernel_dynlib_dlsym(-1, h_http, "sceHttp2SetConnectTimeOut");
    s->http2_set_send_to = (int (*)(int, uint32_t))kernel_dynlib_dlsym(-1, h_http, "sceHttp2SetSendTimeOut");
    s->http2_set_recv_to = (int (*)(int, uint32_t))kernel_dynlib_dlsym(-1, h_http, "sceHttp2SetRecvTimeOut");
    s->http2_set_ssl_cb = (int (*)(int, void *, void *))kernel_dynlib_dlsym(-1, h_http, "sceHttp2SetSslCallback");
    s->http2_create_req = (int (*)(int, const char *, const char *, uint64_t))kernel_dynlib_dlsym(-1, h_http, "sceHttp2CreateRequestWithURL");
    s->http2_delete_req = (int (*)(int))kernel_dynlib_dlsym(-1, h_http, "sceHttp2DeleteRequest");
    s->http2_send_req = (int (*)(int, const void *, size_t))kernel_dynlib_dlsym(-1, h_http, "sceHttp2SendRequest");
    s->http2_get_status = (int (*)(int, int *))kernel_dynlib_dlsym(-1, h_http, "sceHttp2GetStatusCode");
    s->http2_read_data = (int (*)(int, void *, size_t))kernel_dynlib_dlsym(-1, h_http, "sceHttp2ReadData");

    if (!s->net_init || !s->net_pool_create || !s->net_pool_destroy ||
        !s->ssl_init || !s->ssl_term || !s->http2_init || !s->http2_term ||
        !s->http2_create_tmpl || !s->http2_delete_tmpl || !s->http2_create_req ||
        !s->http2_delete_req || !s->http2_send_req || !s->http2_get_status ||
        !s->http2_read_data) {
        snprintf(err_buf, err_size, "تعذّر ربط دوال libSceHttp2/libSceSsl");
        return -1;
    }

    (void)s->net_init();
    s->net_pool_id = s->net_pool_create("ptv_http2", 64 * 1024, 0);
    if (s->net_pool_id < 0) {
        snprintf(err_buf, err_size, "فشل sceNetPoolCreate (0x%08x)", (unsigned)s->net_pool_id);
        return -1;
    }

    s->ssl_ctx_id = s->ssl_init(256 * 1024);
    if (s->ssl_ctx_id < 0) {
        s->net_pool_destroy(s->net_pool_id);
        s->net_pool_id = -1;
        snprintf(err_buf, err_size, "فشل sceSslInit (0x%08x)", (unsigned)s->ssl_ctx_id);
        return -1;
    }

    s->http_ctx_id = s->http2_init(s->net_pool_id, s->ssl_ctx_id, 256 * 1024, 4);
    if (s->http_ctx_id < 0) {
        s->ssl_term(s->ssl_ctx_id);
        s->net_pool_destroy(s->net_pool_id);
        s->ssl_ctx_id = -1;
        s->net_pool_id = -1;
        snprintf(err_buf, err_size, "فشل sceHttp2Init (0x%08x)", (unsigned)s->http_ctx_id);
        return -1;
    }

    s->tmpl_id = s->http2_create_tmpl(s->http_ctx_id, "PlaydenTrophies/1.1", 3, 1);
    if (s->tmpl_id < 0) {
        s->http2_term(s->http_ctx_id);
        s->ssl_term(s->ssl_ctx_id);
        s->net_pool_destroy(s->net_pool_id);
        s->http_ctx_id = s->ssl_ctx_id = s->net_pool_id = -1;
        snprintf(err_buf, err_size, "فشل sceHttp2CreateTemplate (0x%08x)", (unsigned)s->tmpl_id);
        return -1;
    }

    if (s->http2_set_redirect) (void)s->http2_set_redirect(s->tmpl_id, 1);
    if (s->http2_set_resolve_to) (void)s->http2_set_resolve_to(s->tmpl_id, 15u * 1000000u);
    if (s->http2_set_connect_to) (void)s->http2_set_connect_to(s->tmpl_id, 15u * 1000000u);
    if (s->http2_set_send_to) (void)s->http2_set_send_to(s->tmpl_id, 15u * 1000000u);
    if (s->http2_set_recv_to) (void)s->http2_set_recv_to(s->tmpl_id, 20u * 1000000u);
    if (s->http2_set_ssl_cb) (void)s->http2_set_ssl_cb(s->tmpl_id, (void *)ps5_http2_ssl_cb, NULL);

    s->initialized = true;
    return 0;
}

static void http_session_close(http_session_t *s) {
    if (!s) return;
    if (s->tmpl_id >= 0 && s->http2_delete_tmpl) {
        (void)s->http2_delete_tmpl(s->tmpl_id);
        s->tmpl_id = -1;
    }
    if (s->http_ctx_id >= 0 && s->http2_term) {
        (void)s->http2_term(s->http_ctx_id);
        s->http_ctx_id = -1;
    }
    if (s->ssl_ctx_id >= 0 && s->ssl_term) {
        (void)s->ssl_term(s->ssl_ctx_id);
        s->ssl_ctx_id = -1;
    }
    if (s->net_pool_id >= 0 && s->net_pool_destroy) {
        (void)s->net_pool_destroy(s->net_pool_id);
        s->net_pool_id = -1;
    }
    s->initialized = false;
}

static int http_session_get(http_session_t *s, const char *url, size_t max_bytes,
                            uint8_t **out_body, size_t *out_len, int *out_status) {
    *out_body = NULL;
    *out_len = 0;
    if (out_status) *out_status = 0;

    if (g_http_hook) {
        return g_http_hook(url, out_body, out_len, out_status, g_http_hook_ud);
    }
    if (!s || !s->initialized || !url) return -1;

    int req_id = s->http2_create_req(s->tmpl_id, "GET", url, 0);
    if (req_id < 0) return -1;

    int rc = s->http2_send_req(req_id, NULL, 0);
    if (rc < 0) {
        (void)s->http2_delete_req(req_id);
        return -1;
    }

    int status = 0;
    if (s->http2_get_status(req_id, &status) < 0) {
        (void)s->http2_delete_req(req_id);
        return -1;
    }
    if (out_status) *out_status = status;

    size_t cap = 16384u;
    size_t used = 0;
    uint8_t *buf = malloc(cap + 1u);
    if (!buf) {
        (void)s->http2_delete_req(req_id);
        return -1;
    }

    uint8_t chunk[8192];
    for (;;) {
        int n = s->http2_read_data(req_id, chunk, sizeof(chunk));
        if (n < 0) {
            free(buf);
            (void)s->http2_delete_req(req_id);
            return -1;
        }
        if (n == 0) break;
        if (used + (size_t)n > max_bytes) {
            free(buf);
            (void)s->http2_delete_req(req_id);
            return -1;
        }
        if (used + (size_t)n > cap) {
            size_t ncap = cap * 2u;
            while (ncap < used + (size_t)n) ncap *= 2u;
            if (ncap > max_bytes) ncap = max_bytes;
            uint8_t *grown = realloc(buf, ncap + 1u);
            if (!grown) {
                free(buf);
                (void)s->http2_delete_req(req_id);
                return -1;
            }
            buf = grown;
            cap = ncap;
        }
        memcpy(buf + used, chunk, (size_t)n);
        used += (size_t)n;
    }

    (void)s->http2_delete_req(req_id);
    buf[used] = '\0';
    *out_body = buf;
    *out_len = used;
    return 0;
}

#else /* Host Linux build */

static int http_session_open(http_session_t *s, char *err_buf, size_t err_size) {
    (void)err_buf;
    (void)err_size;
    memset(s, 0, sizeof(*s));
    s->initialized = true;
    return 0;
}

static void http_session_close(http_session_t *s) {
    if (s) s->initialized = false;
}

static int http_session_get(http_session_t *s, const char *url, size_t max_bytes,
                            uint8_t **out_body, size_t *out_len, int *out_status) {
    (void)s;
    *out_body = NULL;
    *out_len = 0;
    if (out_status) *out_status = 0;

    if (g_http_hook) {
        int rc = g_http_hook(url, out_body, out_len, out_status, g_http_hook_ud);
        if (rc == 0 && *out_len > max_bytes) {
            free(*out_body);
            *out_body = NULL;
            *out_len = 0;
            return -1;
        }
        return rc;
    }

    /* Localhost HTTP/1.1 fallback for host integration tests (http://127.0.0.1:PORT/...) */
    if (!url || strncmp(url, "http://127.0.0.1:", 17) != 0) {
        return -1;
    }
    const char *port_s = url + 17;
    const char *slash = strchr(port_s, '/');
    int port = atoi(port_s);
    const char *path = slash ? slash : "/";
    if (port <= 0 || port > 65535) return -1;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = { 10, 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }

    char req[1024];
    int rn = snprintf(req, sizeof(req),
                      "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nConnection: close\r\n\r\n",
                      path, port);
    if (rn <= 0 || (size_t)rn >= sizeof(req) || send(fd, req, (size_t)rn, 0) != rn) {
        close(fd);
        return -1;
    }

    size_t cap = 16384u, used = 0;
    uint8_t *raw = malloc(cap + 1u);
    if (!raw) {
        close(fd);
        return -1;
    }
    for (;;) {
        uint8_t chunk[4096];
        ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
        if (n <= 0) break;
        if (used + (size_t)n > max_bytes + 8192u) {
            free(raw);
            close(fd);
            return -1;
        }
        if (used + (size_t)n > cap) {
            size_t ncap = cap * 2u;
            while (ncap < used + (size_t)n) ncap *= 2u;
            uint8_t *g = realloc(raw, ncap + 1u);
            if (!g) {
                free(raw);
                close(fd);
                return -1;
            }
            raw = g;
            cap = ncap;
        }
        memcpy(raw + used, chunk, (size_t)n);
        used += (size_t)n;
    }
    close(fd);
    raw[used] = '\0';

    char *hdr_end = strstr((char *)raw, "\r\n\r\n");
    if (!hdr_end) {
        free(raw);
        return -1;
    }
    int status = 0;
    (void)sscanf((char *)raw, "HTTP/%*d.%*d %d", &status);
    if (out_status) *out_status = status;

    size_t hdr_len = (size_t)(hdr_end - (char *)raw) + 4u;
    size_t blen = used - hdr_len;
    uint8_t *body = malloc(blen + 1u);
    if (!body) {
        free(raw);
        return -1;
    }
    if (blen > 0) memcpy(body, raw + hdr_len, blen);
    body[blen] = '\0';
    free(raw);
    *out_body = body;
    *out_len = blen;
    return 0;
}
#endif

/* =========================================================================
 * Canonical gbe_fork achievements.json Serialization & DB Sync
 * ========================================================================= */

typedef struct {
    char api_name[256];
    char display_name[256];
    char description[1024];
    int hidden;
    char icon_url[512];
    char icongray_url[512];
    char icon_file[256];      /* flat archived filename */
    char icongray_file[256];  /* flat archived filename */
    double unlock_pct;        /* -1.0 if unknown */
} schema_item_t;

static void pick_icon_filename(const char *api_name, const char *url_or_ref,
                               bool is_gray, char *out, size_t out_size) {
    char clean_ref[256] = "";
    sanitize_flat_name(url_or_ref, clean_ref, sizeof(clean_ref));
    if (clean_ref[0] != '\0' && is_image_ext(clean_ref)) {
        snprintf(out, out_size, "%s", clean_ref);
        return;
    }

    char safe_api[180] = "";
    sanitize_flat_name(api_name, safe_api, sizeof(safe_api));
    if (safe_api[0] == '\0') snprintf(safe_api, sizeof(safe_api), "ach");
    snprintf(out, out_size, "%s%s.jpg", safe_api, is_gray ? "_gray" : "");
}

static char *serialize_gbe_fork_json(const schema_item_t *items, size_t count) {
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return NULL;

    for (size_t i = 0; i < count; i++) {
        const schema_item_t *it = &items[i];
        cJSON *o = cJSON_CreateObject();
        if (!o) continue;

        cJSON_AddStringToObject(o, "name", it->api_name);
        cJSON_AddStringToObject(o, "displayName",
                                it->display_name[0] ? it->display_name : it->api_name);
        cJSON_AddStringToObject(o, "description", it->description);
        cJSON_AddNumberToObject(o, "hidden", it->hidden ? 1 : 0);

        char icon_rel[300] = "";
        char gray_rel[300] = "";
        if (it->icon_file[0] != '\0') {
            snprintf(icon_rel, sizeof(icon_rel), "images/%s", it->icon_file);
        }
        if (it->icongray_file[0] != '\0') {
            snprintf(gray_rel, sizeof(gray_rel), "images/%s", it->icongray_file);
        }
        cJSON_AddStringToObject(o, "icon", icon_rel);
        cJSON_AddStringToObject(o, "icongray", gray_rel);
        if (it->unlock_pct >= 0.0 && it->unlock_pct <= 100.0) {
            cJSON_AddNumberToObject(o, "unlock_percentage", it->unlock_pct);
        }
        cJSON_AddItemToArray(arr, o);
    }

    char *printed = cJSON_Print(arr);
    cJSON_Delete(arr);
    return printed;
}

static int persist_schema_everywhere(db_t *db,
                                     const playden_paths_t *paths,
                                     const playden_config_t *cfg,
                                     const char *app_id,
                                     const char *game_title,
                                     const char *cover_file,
                                     const schema_item_t *items,
                                     size_t count,
                                     const char *settings_dir,
                                     uid_t ref_uid,
                                     gid_t ref_gid,
                                     bool has_owner,
                                     steam_schema_result_t *out) {
    char *json_str = serialize_gbe_fork_json(items, count);
    if (!json_str) {
        snprintf(out->error_msg, sizeof(out->error_msg), "فشل توليد achievements.json");
        return -1;
    }
    size_t json_len = strlen(json_str);

    /* 1. Write permanent archive <data_dir>/games/<app_id>/schema.json */
    char game_dir[PLAYDEN_PATH_MAX];
    char icons_dir[PLAYDEN_PATH_MAX];
    char schema_archive[PLAYDEN_PATH_MAX];
    snprintf(game_dir, sizeof(game_dir), "%s/%s", paths->games_dir, app_id);
    snprintf(icons_dir, sizeof(icons_dir), "%s/icons", game_dir);
    snprintf(schema_archive, sizeof(schema_archive), "%s/schema.json", game_dir);

    (void)playden_mkdir_p(game_dir, 0755);
    (void)playden_mkdir_p(icons_dir, 0755);

    if (write_bytes_atomic_owned(schema_archive, (const uint8_t *)json_str, json_len,
                                 0, 0, false) != 0) {
        free(json_str);
        snprintf(out->error_msg, sizeof(out->error_msg), "فشل حفظ schema.json في الأرشيف الدائم");
        return -1;
    }

    /* 2. Write Playden game's <steam_settings_dir>/achievements.json safely
     * (preserving uid:gid, 0644/0755 modes, and .ptv-backup/ before overwrite) */
    bool wrote_game = false;
    if (settings_dir && settings_dir[0] != '\0') {
        if (playden_write_safe(settings_dir, "achievements.json",
                               (const uint8_t *)json_str, json_len,
                               ref_uid, ref_gid, has_owner) == 0) {
            wrote_game = true;
            LOG_INFO("STEAM", "Wrote gbe_fork achievements.json (%zu trophies) -> %s/achievements.json",
                     count, settings_dir);
        } else {
            LOG_WARN("STEAM", "Could not write %s/achievements.json (errno=%d); archived in vault only",
                     settings_dir, errno);
        }
    }
    free(json_str);

    /* 3. Update SQLite game title (if non-placeholder) and upsert all trophies */
    db_game_t existing;
    bool in_db = (db_get_game(db, app_id, &existing) == 0);
    const char *status = (in_db && existing.status[0]) ? existing.status : "installed";
    const char *title_to_save = (game_title && !scanner_is_placeholder_title(game_title, app_id))
                                    ? game_title
                                    : (in_db ? existing.title : app_id);
    const char *cover_to_save = (cover_file && cover_file[0])
                                    ? cover_file
                                    : (in_db ? existing.cover_file : "");

    if (db_upsert_game(db, app_id, title_to_save, cover_to_save, status) != 0) {
        snprintf(out->error_msg, sizeof(out->error_msg), "فشل تحديث سجل اللعبة في قاعدة البيانات");
        return -1;
    }

    db_trophy_schema_t *db_entries = calloc(count > 0 ? count : 1u, sizeof(*db_entries));
    if (!db_entries) {
        snprintf(out->error_msg, sizeof(out->error_msg), "نفدت الذاكرة");
        return -1;
    }
    for (size_t i = 0; i < count; i++) {
        snprintf(db_entries[i].api_name, sizeof(db_entries[i].api_name), "%s", items[i].api_name);
        snprintf(db_entries[i].name, sizeof(db_entries[i].name), "%s",
                 items[i].display_name[0] ? items[i].display_name : items[i].api_name);
        snprintf(db_entries[i].description, sizeof(db_entries[i].description), "%s", items[i].description);
        db_entries[i].hidden = items[i].hidden;
        db_entries[i].rarity_pct = items[i].unlock_pct;

        char chk[PLAYDEN_PATH_MAX];
        if (items[i].icon_file[0] != '\0' &&
            snprintf(chk, sizeof(chk), "%s/%s", icons_dir, items[i].icon_file) < (int)sizeof(chk) &&
            file_exists_regular(chk)) {
            snprintf(db_entries[i].icon_unlocked, sizeof(db_entries[i].icon_unlocked),
                     "%s", items[i].icon_file);
        }
        if (items[i].icongray_file[0] != '\0' &&
            snprintf(chk, sizeof(chk), "%s/%s", icons_dir, items[i].icongray_file) < (int)sizeof(chk) &&
            file_exists_regular(chk)) {
            snprintf(db_entries[i].icon_locked, sizeof(db_entries[i].icon_locked),
                     "%s", items[i].icongray_file);
        }
    }

    int drc = db_upsert_trophy_schema(db, app_id, db_entries, count);
    free(db_entries);
    if (drc != 0) {
        snprintf(out->error_msg, sizeof(out->error_msg), "فشل حفظ التروفيز في قاعدة البيانات");
        return -1;
    }

    out->ok = true;
    snprintf(out->app_id, sizeof(out->app_id), "%s", app_id);
    snprintf(out->title, sizeof(out->title), "%s", title_to_save);
    if (settings_dir) {
        snprintf(out->target_settings_dir, sizeof(out->target_settings_dir), "%s", settings_dir);
    }
    out->written_to_game = wrote_game;
    out->trophies_count = (int)count;
    out->schema_ready = wrote_game || steam_schema_check_live_ready(cfg, app_id, NULL, 0);
    return 0;
}

/* =========================================================================
 * Method A: Automatic Steam Web API Fetch (l=arabic + l=english fallback)
 * ========================================================================= */

static int parse_steam_schema_response(const uint8_t *body,
                                       size_t body_len,
                                       char *out_game_name,
                                       size_t out_name_size,
                                       schema_item_t **io_items,
                                       size_t *io_count,
                                       bool fill_missing_only) {
    cJSON *root = cJSON_ParseWithLength((const char *)body, body_len);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return -1;
    }

    const cJSON *game = cJSON_GetObjectItemCaseSensitive(root, "game");
    if (!cJSON_IsObject(game)) {
        cJSON_Delete(root);
        return -1;
    }

    const cJSON *gname = cJSON_GetObjectItemCaseSensitive(game, "gameName");
    if (cJSON_IsString(gname) && gname->valuestring && gname->valuestring[0] != '\0') {
        if (!fill_missing_only || out_game_name[0] == '\0') {
            snprintf(out_game_name, out_name_size, "%s", gname->valuestring);
        }
    }

    const cJSON *stats = cJSON_GetObjectItemCaseSensitive(game, "availableGameStats");
    const cJSON *achs = cJSON_IsObject(stats)
                            ? cJSON_GetObjectItemCaseSensitive(stats, "achievements")
                            : NULL;
    if (!cJSON_IsArray(achs)) {
        cJSON_Delete(root);
        return -1;
    }

    int n = cJSON_GetArraySize(achs);
    if (n <= 0) {
        cJSON_Delete(root);
        return 0;
    }

    if (!fill_missing_only || *io_items == NULL) {
        schema_item_t *list = calloc((size_t)n, sizeof(*list));
        if (!list) {
            cJSON_Delete(root);
            return -1;
        }
        size_t cnt = 0;
        const cJSON *a = NULL;
        cJSON_ArrayForEach(a, achs) {
            if (!cJSON_IsObject(a)) continue;
            const cJSON *nm = cJSON_GetObjectItemCaseSensitive(a, "name");
            if (!cJSON_IsString(nm) || !nm->valuestring || !nm->valuestring[0]) continue;

            schema_item_t *it = &list[cnt++];
            it->unlock_pct = -1.0;
            snprintf(it->api_name, sizeof(it->api_name), "%s", nm->valuestring);

            const cJSON *dn = cJSON_GetObjectItemCaseSensitive(a, "displayName");
            if (cJSON_IsString(dn) && dn->valuestring) {
                snprintf(it->display_name, sizeof(it->display_name), "%s", dn->valuestring);
            }
            const cJSON *ds = cJSON_GetObjectItemCaseSensitive(a, "description");
            if (cJSON_IsString(ds) && ds->valuestring) {
                snprintf(it->description, sizeof(it->description), "%s", ds->valuestring);
            }
            const cJSON *hd = cJSON_GetObjectItemCaseSensitive(a, "hidden");
            if (cJSON_IsNumber(hd)) it->hidden = (hd->valueint != 0) ? 1 : 0;
            else if (cJSON_IsBool(hd)) it->hidden = cJSON_IsTrue(hd) ? 1 : 0;

            const cJSON *ic = cJSON_GetObjectItemCaseSensitive(a, "icon");
            if (cJSON_IsString(ic) && ic->valuestring) {
                snprintf(it->icon_url, sizeof(it->icon_url), "%s", ic->valuestring);
                pick_icon_filename(it->api_name, it->icon_url, false,
                                   it->icon_file, sizeof(it->icon_file));
            }
            const cJSON *ig = cJSON_GetObjectItemCaseSensitive(a, "icongray");
            if (cJSON_IsString(ig) && ig->valuestring) {
                snprintf(it->icongray_url, sizeof(it->icongray_url), "%s", ig->valuestring);
                pick_icon_filename(it->api_name, it->icongray_url, true,
                                   it->icongray_file, sizeof(it->icongray_file));
            }
        }
        free(*io_items);
        *io_items = list;
        *io_count = cnt;
    } else {
        /* English fallback pass: fill any missing displayName / description / icon URLs */
        const cJSON *a = NULL;
        cJSON_ArrayForEach(a, achs) {
            if (!cJSON_IsObject(a)) continue;
            const cJSON *nm = cJSON_GetObjectItemCaseSensitive(a, "name");
            if (!cJSON_IsString(nm) || !nm->valuestring) continue;
            for (size_t i = 0; i < *io_count; i++) {
                schema_item_t *it = &(*io_items)[i];
                if (strcmp(it->api_name, nm->valuestring) != 0) continue;
                const cJSON *dn = cJSON_GetObjectItemCaseSensitive(a, "displayName");
                if (it->display_name[0] == '\0' && cJSON_IsString(dn) && dn->valuestring) {
                    snprintf(it->display_name, sizeof(it->display_name), "%s", dn->valuestring);
                }
                const cJSON *ds = cJSON_GetObjectItemCaseSensitive(a, "description");
                if (it->description[0] == '\0' && cJSON_IsString(ds) && ds->valuestring) {
                    snprintf(it->description, sizeof(it->description), "%s", ds->valuestring);
                }
                const cJSON *ic = cJSON_GetObjectItemCaseSensitive(a, "icon");
                if (it->icon_url[0] == '\0' && cJSON_IsString(ic) && ic->valuestring) {
                    snprintf(it->icon_url, sizeof(it->icon_url), "%s", ic->valuestring);
                    pick_icon_filename(it->api_name, it->icon_url, false,
                                       it->icon_file, sizeof(it->icon_file));
                }
                const cJSON *ig = cJSON_GetObjectItemCaseSensitive(a, "icongray");
                if (it->icongray_url[0] == '\0' && cJSON_IsString(ig) && ig->valuestring) {
                    snprintf(it->icongray_url, sizeof(it->icongray_url), "%s", ig->valuestring);
                    pick_icon_filename(it->api_name, it->icongray_url, true,
                                       it->icongray_file, sizeof(it->icongray_file));
                }
                break;
            }
        }
    }

    cJSON_Delete(root);
    return 0;
}

static void apply_steam_percentages(const uint8_t *body, size_t body_len,
                                    schema_item_t *items, size_t count) {
    cJSON *root = cJSON_ParseWithLength((const char *)body, body_len);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return;
    }

    const cJSON *ap = cJSON_GetObjectItemCaseSensitive(root, "achievementpercentages");
    const cJSON *achs = cJSON_IsObject(ap)
                            ? cJSON_GetObjectItemCaseSensitive(ap, "achievements")
                            : NULL;
    if (cJSON_IsArray(achs)) {
        const cJSON *a = NULL;
        cJSON_ArrayForEach(a, achs) {
            if (!cJSON_IsObject(a)) continue;
            const cJSON *nm = cJSON_GetObjectItemCaseSensitive(a, "name");
            const cJSON *pc = cJSON_GetObjectItemCaseSensitive(a, "percent");
            if (!cJSON_IsString(nm) || !nm->valuestring || !pc) continue;

            double pct = -1.0;
            if (cJSON_IsNumber(pc)) {
                pct = pc->valuedouble;
            } else if (cJSON_IsString(pc) && pc->valuestring) {
                char *endp = NULL;
                double v = strtod(pc->valuestring, &endp);
                if (endp != pc->valuestring) pct = v;
            }
            if (pct < 0.0 || pct > 100.0) continue;

            for (size_t i = 0; i < count; i++) {
                if (strcmp(items[i].api_name, nm->valuestring) == 0) {
                    items[i].unlock_pct = pct;
                    break;
                }
            }
        }
    }
    cJSON_Delete(root);
}

static bool download_and_store_icon(http_session_t *http,
                                    const char *url,
                                    const char *icons_dir,
                                    const char *settings_dir,
                                    const char *flat_name,
                                    uid_t uid,
                                    gid_t gid,
                                    bool has_owner) {
    if (!flat_name || flat_name[0] == '\0') return false;

    char archive_path[PLAYDEN_PATH_MAX];
    if (snprintf(archive_path, sizeof(archive_path), "%s/%s",
                 icons_dir, flat_name) >= (int)sizeof(archive_path)) {
        return false;
    }

    char rel_img[300];
    snprintf(rel_img, sizeof(rel_img), "images/%s", flat_name);

    /* If already cached in permanent vault, mirror to steam_settings/images/ if missing */
    if (file_exists_regular(archive_path)) {
        if (settings_dir && settings_dir[0] != '\0') {
            char game_img[PLAYDEN_PATH_MAX];
            if (snprintf(game_img, sizeof(game_img), "%s/%s",
                         settings_dir, rel_img) < (int)sizeof(game_img) &&
                !file_exists_regular(game_img)) {
                FILE *f = fopen(archive_path, "rb");
                if (f) {
                    fseek(f, 0, SEEK_END);
                    long sz = ftell(f);
                    fseek(f, 0, SEEK_SET);
                    if (sz > 0 && (size_t)sz <= SCHEMA_MAX_ICON_BYTES) {
                        uint8_t *buf = malloc((size_t)sz);
                        if (buf) {
                            if (fread(buf, 1, (size_t)sz, f) == (size_t)sz) {
                                (void)playden_write_safe(settings_dir, rel_img, buf, (size_t)sz,
                                                         uid, gid, has_owner);
                            }
                            free(buf);
                        }
                    }
                    fclose(f);
                }
            }
        }
        return true;
    }

    if (!url || strncmp(url, "http", 4) != 0) return false;

    uint8_t *data = NULL;
    size_t len = 0;
    int status = 0;
    if (http_session_get(http, url, SCHEMA_MAX_ICON_BYTES, &data, &len, &status) != 0 ||
        status != 200 || !data || len < 32) {
        free(data);
        return false;
    }

    bool ok = (write_bytes_atomic_owned(archive_path, data, len, 0, 0, false) == 0);
    if (ok && settings_dir && settings_dir[0] != '\0') {
        (void)playden_write_safe(settings_dir, rel_img, data, len, uid, gid, has_owner);
    }
    free(data);
    return ok;
}

int steam_schema_fetch_from_steam(db_t *db,
                                  const playden_paths_t *paths,
                                  const playden_config_t *cfg,
                                  const char *app_id,
                                  const char *api_key_override,
                                  steam_schema_result_t *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!db || !paths || !cfg || !is_numeric_str(app_id)) {
        snprintf(out->error_msg, sizeof(out->error_msg), "معرّف اللعبة AppID غير صالح");
        return -1;
    }

    const char *key = (api_key_override && api_key_override[0] != '\0')
                          ? api_key_override
                          : cfg->steam_api_key;
    if (!key || key[0] == '\0') {
        snprintf(out->error_msg, sizeof(out->error_msg),
                 "يرجى إدخال مفتاح Steam Web API في الإعدادات أولاً أو استخدام الاستيراد اليدوي");
        return -1;
    }

    /* Validate API key characters to avoid URL injection */
    for (const char *p = key; *p; p++) {
        if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_') {
            snprintf(out->error_msg, sizeof(out->error_msg), "صيغة مفتاح Steam Web API غير صالحة");
            return -1;
        }
    }

    http_session_t http;
    if (http_session_open(&http, out->error_msg, sizeof(out->error_msg)) != 0) {
        return -1;
    }

    LOG_INFO("STEAM", "Fetching Steam schema for app_id=%s (l=arabic + l=english fallback)", app_id);

    schema_item_t *items = NULL;
    size_t count = 0;
    char game_name[256] = "";

    /* 1. Fetch GetSchemaForGame/v2 in Arabic first */
    char url[512];
    snprintf(url, sizeof(url),
             "https://api.steampowered.com/ISteamUserStats/GetSchemaForGame/v2/"
             "?key=%s&appid=%s&l=arabic",
             key, app_id);

    uint8_t *body = NULL;
    size_t blen = 0;
    int status = 0;
    bool ar_ok = (http_session_get(&http, url, SCHEMA_MAX_JSON_BYTES, &body, &blen, &status) == 0 &&
                  status == 200 && body && blen > 0);
    if (ar_ok) {
        (void)parse_steam_schema_response(body, blen, game_name, sizeof(game_name),
                                          &items, &count, false);
    }
    free(body);
    body = NULL;

    /* Check if English fallback is needed (failed, empty, or any missing displayName/description) */
    bool need_en = (!ar_ok || count == 0 || game_name[0] == '\0');
    if (!need_en) {
        for (size_t i = 0; i < count; i++) {
            if (items[i].display_name[0] == '\0' || items[i].description[0] == '\0') {
                need_en = true;
                break;
            }
        }
    }

    if (need_en) {
        snprintf(url, sizeof(url),
                 "https://api.steampowered.com/ISteamUserStats/GetSchemaForGame/v2/"
                 "?key=%s&appid=%s&l=english",
                 key, app_id);
        int en_status = 0;
        if (http_session_get(&http, url, SCHEMA_MAX_JSON_BYTES, &body, &blen, &en_status) == 0 &&
            en_status == 200 && body && blen > 0) {
            (void)parse_steam_schema_response(body, blen, game_name, sizeof(game_name),
                                              &items, &count, (count > 0));
        } else if (status == 403 || en_status == 403 || status == 401 || en_status == 401) {
            free(body);
            free(items);
            http_session_close(&http);
            snprintf(out->error_msg, sizeof(out->error_msg),
                     "مفتاح Steam Web API مرفوض (HTTP %d) — تحقق من صحة المفتاح",
                     en_status ? en_status : status);
            return -1;
        }
        free(body);
        body = NULL;
    }

    if (count == 0) {
        free(items);
        http_session_close(&http);
        snprintf(out->error_msg, sizeof(out->error_msg),
                 "لم يتم العثور على تروفيز لهذه اللعبة في Steam (أو تعذّر الاتصال بـ api.steampowered.com)");
        return -1;
    }

    /* 2. Fetch global rarity percentages (non-fatal if unreachable) */
    snprintf(url, sizeof(url),
             "https://api.steampowered.com/ISteamUserStats/"
             "GetGlobalAchievementPercentagesForApp/v2/?gameid=%s",
             app_id);
    if (http_session_get(&http, url, SCHEMA_MAX_JSON_BYTES, &body, &blen, &status) == 0 &&
        status == 200 && body && blen > 0) {
        apply_steam_percentages(body, blen, items, count);
    }
    free(body);
    body = NULL;

    /* 3. Resolve live Playden steam_settings directory & original owner uid/gid */
    char settings_dir[PLAYDEN_PATH_MAX] = "";
    uid_t ref_uid = 0;
    gid_t ref_gid = 0;
    bool has_owner = false;
    (void)resolve_playden_settings_target(cfg, app_id, settings_dir, sizeof(settings_dir),
                                          &ref_uid, &ref_gid, &has_owner);

    char icons_dir[PLAYDEN_PATH_MAX];
    snprintf(icons_dir, sizeof(icons_dir), "%s/%s/icons", paths->games_dir, app_id);
    (void)playden_mkdir_p(icons_dir, 0755);

    /* 4. Download trophy icons (icon & icongray) into vault + steam_settings/images/ */
    int icons_saved = 0;
    for (size_t i = 0; i < count; i++) {
        if (items[i].icon_url[0] != '\0') {
            if (download_and_store_icon(&http, items[i].icon_url, icons_dir,
                                        settings_dir, items[i].icon_file,
                                        ref_uid, ref_gid, has_owner)) {
                icons_saved++;
            }
        }
        if (items[i].icongray_url[0] != '\0') {
            if (download_and_store_icon(&http, items[i].icongray_url, icons_dir,
                                        settings_dir, items[i].icongray_file,
                                        ref_uid, ref_gid, has_owner)) {
                icons_saved++;
            }
        }
    }
    http_session_close(&http);

    out->icons_saved = icons_saved;
    int prc = persist_schema_everywhere(db, paths, cfg, app_id, game_name, NULL,
                                        items, count, settings_dir,
                                        ref_uid, ref_gid, has_owner, out);
    free(items);
    return prc;
}

/* =========================================================================
 * Method B: Manual Offline Import (achievements.json or steam_settings.zip)
 * ========================================================================= */

static bool is_safe_zip_member(const char *name) {
    if (!name || name[0] == '\0') return false;
    if (name[0] == '/' || name[0] == '\\') return false;
    if (strstr(name, "..") != NULL) return false;
    if (strchr(name, '\\') != NULL) return false;
    if (strchr(name, ':') != NULL) return false;
    return true;
}

static int parse_imported_json_file(const char *json_path,
                                    char *out_game_name,
                                    size_t out_name_size,
                                    schema_item_t **out_items,
                                    size_t *out_count) {
    *out_items = NULL;
    *out_count = 0;
    if (out_game_name && out_name_size > 0) out_game_name[0] = '\0';

    /* Check if raw file has Steam game.gameName */
    FILE *f = fopen(json_path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz > 0 && (size_t)sz <= SCHEMA_MAX_JSON_BYTES) {
            char *buf = malloc((size_t)sz + 1u);
            if (buf) {
                size_t got = fread(buf, 1, (size_t)sz, f);
                buf[got] = '\0';
                const char *p = buf;
                if (got >= 3 && (unsigned char)p[0] == 0xEF &&
                    (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
                    p += 3;
                }
                cJSON *root = cJSON_Parse(p);
                if (root && cJSON_IsObject(root)) {
                    const cJSON *gm = cJSON_GetObjectItemCaseSensitive(root, "game");
                    if (cJSON_IsObject(gm)) {
                        const cJSON *gn = cJSON_GetObjectItemCaseSensitive(gm, "gameName");
                        if (cJSON_IsString(gn) && gn->valuestring && gn->valuestring[0]) {
                            snprintf(out_game_name, out_name_size, "%s", gn->valuestring);
                        }
                    }
                }
                if (root) cJSON_Delete(root);
                free(buf);
            }
        }
        fclose(f);
    }

    db_trophy_schema_t *parsed = NULL;
    size_t count = 0;
    if (scanner_parse_schema_json(json_path, &parsed, &count) != 0 || count == 0) {
        free(parsed);
        return -1;
    }

    schema_item_t *items = calloc(count, sizeof(*items));
    if (!items) {
        free(parsed);
        return -1;
    }

    for (size_t i = 0; i < count; i++) {
        snprintf(items[i].api_name, sizeof(items[i].api_name), "%s", parsed[i].api_name);
        snprintf(items[i].display_name, sizeof(items[i].display_name), "%s", parsed[i].name);
        snprintf(items[i].description, sizeof(items[i].description), "%s", parsed[i].description);
        items[i].hidden = parsed[i].hidden;
        items[i].unlock_pct = parsed[i].rarity_pct;
        if (parsed[i].icon_unlocked[0] != '\0') {
            sanitize_flat_name(parsed[i].icon_unlocked,
                               items[i].icon_file, sizeof(items[i].icon_file));
        }
        if (parsed[i].icon_locked[0] != '\0') {
            sanitize_flat_name(parsed[i].icon_locked,
                               items[i].icongray_file, sizeof(items[i].icongray_file));
        }
    }
    free(parsed);

    *out_items = items;
    *out_count = count;
    return 0;
}

int steam_schema_import_file(db_t *db,
                             const playden_paths_t *paths,
                             const playden_config_t *cfg,
                             const char *app_id,
                             const char *uploaded_path,
                             steam_schema_result_t *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!db || !paths || !cfg || !is_numeric_str(app_id) || !file_exists_regular(uploaded_path)) {
        snprintf(out->error_msg, sizeof(out->error_msg), "ملف الاستيراد أو AppID غير صالح");
        return -1;
    }

    /* Peek first 4 bytes to distinguish ZIP vs JSON */
    uint8_t magic[4] = {0, 0, 0, 0};
    FILE *mf = fopen(uploaded_path, "rb");
    if (!mf) {
        snprintf(out->error_msg, sizeof(out->error_msg), "تعذّر فتح الملف المرفوع");
        return -1;
    }
    size_t mgot = fread(magic, 1, sizeof(magic), mf);
    fclose(mf);
    if (mgot < 2) {
        snprintf(out->error_msg, sizeof(out->error_msg), "الملف المرفوع فارغ أو تالف");
        return -1;
    }

    char settings_dir[PLAYDEN_PATH_MAX] = "";
    uid_t ref_uid = 0;
    gid_t ref_gid = 0;
    bool has_owner = false;
    (void)resolve_playden_settings_target(cfg, app_id, settings_dir, sizeof(settings_dir),
                                          &ref_uid, &ref_gid, &has_owner);

    char game_dir[PLAYDEN_PATH_MAX];
    char icons_dir[PLAYDEN_PATH_MAX];
    snprintf(game_dir, sizeof(game_dir), "%s/%s", paths->games_dir, app_id);
    snprintf(icons_dir, sizeof(icons_dir), "%s/icons", game_dir);
    (void)playden_mkdir_p(game_dir, 0755);
    (void)playden_mkdir_p(icons_dir, 0755);

    char game_name[256] = "";
    char cover_file[64] = "";
    schema_item_t *items = NULL;
    size_t count = 0;

    bool is_zip = (mgot >= 4 && magic[0] == 'P' && magic[1] == 'K' &&
                   magic[2] == 0x03 && magic[3] == 0x04);

    if (is_zip) {
        mz_zip_archive zip;
        memset(&zip, 0, sizeof(zip));
        if (!mz_zip_reader_init_file(&zip, uploaded_path, 0)) {
            snprintf(out->error_msg, sizeof(out->error_msg), "ملف ZIP غير صالح أو تالف");
            return -1;
        }

        mz_uint num = mz_zip_reader_get_num_files(&zip);
        if (num == 0 || num > SCHEMA_MAX_ZIP_ENTRIES) {
            mz_zip_reader_end(&zip);
            snprintf(out->error_msg, sizeof(out->error_msg), "عدد ملفات أرشيف ZIP غير مقبول");
            return -1;
        }

        /* Pass 1: Strict Zip Slip validation on EVERY entry before touching disk */
        int schema_idx = -1;
        int gamename_idx = -1;
        int cover_idx = -1;
        for (mz_uint i = 0; i < num; i++) {
            mz_zip_archive_file_stat st;
            if (!mz_zip_reader_file_stat(&zip, i, &st)) {
                mz_zip_reader_end(&zip);
                snprintf(out->error_msg, sizeof(out->error_msg), "فشل قراءة فهرس أرشيف ZIP");
                return -1;
            }
            if (!is_safe_zip_member(st.m_filename)) {
                mz_zip_reader_end(&zip);
                snprintf(out->error_msg, sizeof(out->error_msg),
                         "تم رفض أرشيف ZIP لاحتوائه على مسار غير آمن (Zip Slip)");
                return -1;
            }
            if (mz_zip_reader_is_file_a_directory(&zip, i)) continue;

            const char *base = strrchr(st.m_filename, '/');
            base = base ? (base + 1) : st.m_filename;
            if (strcasecmp(base, "achievements.json") == 0) {
                schema_idx = (int)i;
            } else if (schema_idx < 0 && strcasecmp(base, "schema.json") == 0) {
                schema_idx = (int)i;
            } else if (strcasecmp(base, "game_name.txt") == 0) {
                gamename_idx = (int)i;
            } else if (cover_idx < 0 &&
                       (strcasecmp(base, "cover.jpg") == 0 || strcasecmp(base, "cover.jpeg") == 0 ||
                        strcasecmp(base, "cover.png") == 0 || strcasecmp(base, "cover.webp") == 0)) {
                cover_idx = (int)i;
            }
        }

        if (schema_idx < 0) {
            mz_zip_reader_end(&zip);
            snprintf(out->error_msg, sizeof(out->error_msg),
                     "لم يتم العثور على ملف achievements.json داخل أرشيف ZIP");
            return -1;
        }

        /* Extract achievements.json to temp file and parse */
        char tmp_json[PLAYDEN_PATH_MAX];
        snprintf(tmp_json, sizeof(tmp_json), "%s/tmp_import_schema.json", paths->data_dir);
        if (!mz_zip_reader_extract_to_file(&zip, (mz_uint)schema_idx, tmp_json, 0)) {
            mz_zip_reader_end(&zip);
            (void)remove(tmp_json);
            snprintf(out->error_msg, sizeof(out->error_msg), "فشل استخراج achievements.json من ZIP");
            return -1;
        }

        int prc = parse_imported_json_file(tmp_json, game_name, sizeof(game_name), &items, &count);
        (void)remove(tmp_json);
        if (prc != 0 || count == 0) {
            mz_zip_reader_end(&zip);
            free(items);
            snprintf(out->error_msg, sizeof(out->error_msg),
                     "ملف achievements.json داخل ZIP فارغ أو غير صالح");
            return -1;
        }

        /* Optional game_name.txt */
        if (gamename_idx >= 0 && game_name[0] == '\0') {
            size_t gsz = 0;
            void *gbuf = mz_zip_reader_extract_to_heap(&zip, (mz_uint)gamename_idx, &gsz, 0);
            if (gbuf && gsz > 0 && gsz < sizeof(game_name)) {
                memcpy(game_name, gbuf, gsz);
                game_name[gsz] = '\0';
                while (gsz > 0 && isspace((unsigned char)game_name[gsz - 1])) {
                    game_name[--gsz] = '\0';
                }
            }
            mz_free(gbuf);
        }

        /* Optional cover image */
        if (cover_idx >= 0) {
            mz_zip_archive_file_stat cst;
            if (mz_zip_reader_file_stat(&zip, (mz_uint)cover_idx, &cst) &&
                cst.m_uncomp_size > 0 && cst.m_uncomp_size <= 8u * 1024u * 1024u) {
                const char *ext = ".png";
                if (has_suffix_ci(cst.m_filename, ".jpg") || has_suffix_ci(cst.m_filename, ".jpeg")) {
                    ext = ".jpg";
                } else if (has_suffix_ci(cst.m_filename, ".webp")) {
                    ext = ".webp";
                }
                snprintf(cover_file, sizeof(cover_file), "cover%s", ext);
                char cdst[PLAYDEN_PATH_MAX];
                snprintf(cdst, sizeof(cdst), "%s/%s", game_dir, cover_file);
                if (!mz_zip_reader_extract_to_file(&zip, (mz_uint)cover_idx, cdst, 0)) {
                    cover_file[0] = '\0';
                }
            }
        }

        /* Pass 2: Extract all trophy image files into vault/icons + steam_settings/images */
        int icons_saved = 0;
        for (mz_uint i = 0; i < num; i++) {
            if ((int)i == cover_idx) continue;
            if (mz_zip_reader_is_file_a_directory(&zip, i)) continue;

            mz_zip_archive_file_stat st;
            if (!mz_zip_reader_file_stat(&zip, i, &st)) continue;
            if (!is_image_ext(st.m_filename)) continue;
            if (st.m_uncomp_size == 0 || st.m_uncomp_size > SCHEMA_MAX_ICON_BYTES) continue;

            char flat[256] = "";
            sanitize_flat_name(st.m_filename, flat, sizeof(flat));
            if (flat[0] == '\0') continue;

            size_t isz = 0;
            void *ibuf = mz_zip_reader_extract_to_heap(&zip, i, &isz, 0);
            if (!ibuf || isz == 0) {
                mz_free(ibuf);
                continue;
            }

            char vault_icon[PLAYDEN_PATH_MAX];
            snprintf(vault_icon, sizeof(vault_icon), "%s/%s", icons_dir, flat);
            if (write_bytes_atomic_owned(vault_icon, (const uint8_t *)ibuf, isz, 0, 0, false) == 0) {
                icons_saved++;
                if (settings_dir[0] != '\0') {
                    char rel_img[300];
                    snprintf(rel_img, sizeof(rel_img), "images/%s", flat);
                    (void)playden_write_safe(settings_dir, rel_img, (const uint8_t *)ibuf, isz,
                                             ref_uid, ref_gid, has_owner);
                }
            }
            mz_free(ibuf);
        }

        mz_zip_reader_end(&zip);
        out->icons_saved = icons_saved;
    } else {
        /* Direct achievements.json import */
        if (parse_imported_json_file(uploaded_path, game_name, sizeof(game_name),
                                     &items, &count) != 0 || count == 0) {
            free(items);
            snprintf(out->error_msg, sizeof(out->error_msg),
                     "الملف ليس achievements.json صالحاً ولا أرشيف ZIP صحيحاً");
            return -1;
        }
    }

    int rc = persist_schema_everywhere(db, paths, cfg, app_id, game_name, cover_file,
                                       items, count, settings_dir,
                                       ref_uid, ref_gid, has_owner, out);
    free(items);
    return rc;
}
