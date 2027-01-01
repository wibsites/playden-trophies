#include "web_server.h"
#include "archiver.h"
#include "embedded_assets.h"
#include "logger.h"
#include "notify.h"
#include "scanner.h"
#include "steam_schema.h"

#include "cJSON.h"
#include "miniz.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* =========================================================================
 * Minimal Self-Contained RFC 3174 SHA-1 & Base64 (for RFC 6455 WebSocket)
 * ========================================================================= */
typedef struct {
    uint32_t state[5];
    uint64_t count_bits;
    uint8_t buffer[64];
} sha1_ctx_t;

static uint32_t rol32(uint32_t v, unsigned int n) {
    return (v << n) | (v >> (32u - n));
}

static void sha1_transform(uint32_t state[5], const uint8_t block[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 80; i++) {
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1u);
    }

    uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999u;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1u;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCu;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6u;
        }
        uint32_t tmp = rol32(a, 5u) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b, 30u);
        b = a;
        a = tmp;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

static void sha1_compute(const uint8_t *data, size_t len, uint8_t out[20]) {
    sha1_ctx_t ctx;
    ctx.state[0] = 0x67452301u;
    ctx.state[1] = 0xEFCDAB89u;
    ctx.state[2] = 0x98BADCFEu;
    ctx.state[3] = 0x10325476u;
    ctx.state[4] = 0xC3D2E1F0u;
    ctx.count_bits = (uint64_t)len * 8ULL;

    size_t pos = 0;
    while (len - pos >= 64u) {
        sha1_transform(ctx.state, data + pos);
        pos += 64u;
    }

    size_t rem = len - pos;
    memset(ctx.buffer, 0, sizeof(ctx.buffer));
    if (rem > 0) memcpy(ctx.buffer, data + pos, rem);
    ctx.buffer[rem] = 0x80u;

    if (rem >= 56u) {
        sha1_transform(ctx.state, ctx.buffer);
        memset(ctx.buffer, 0, sizeof(ctx.buffer));
    }

    for (int i = 0; i < 8; i++) {
        ctx.buffer[56 + i] = (uint8_t)(ctx.count_bits >> (56 - i * 8));
    }
    sha1_transform(ctx.state, ctx.buffer);

    for (int i = 0; i < 5; i++) {
        out[i * 4]     = (uint8_t)(ctx.state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(ctx.state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(ctx.state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(ctx.state[i]);
    }
}

static void base64_encode(const uint8_t *in, size_t len, char *out, size_t out_size) {
    static const char k_b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t oi = 0;
    for (size_t i = 0; i < len && oi + 4 < out_size; i += 3) {
        uint32_t v = ((uint32_t)in[i]) << 16;
        if (i + 1 < len) v |= ((uint32_t)in[i + 1]) << 8;
        if (i + 2 < len) v |= ((uint32_t)in[i + 2]);

        out[oi++] = k_b64[(v >> 18) & 0x3Fu];
        out[oi++] = k_b64[(v >> 12) & 0x3Fu];
        out[oi++] = (i + 1 < len) ? k_b64[(v >> 6) & 0x3Fu] : '=';
        out[oi++] = (i + 2 < len) ? k_b64[v & 0x3Fu] : '=';
    }
    if (out_size > 0) out[oi] = '\0';
}

/* =========================================================================
 * Server Struct & Connection Tracking
 * ========================================================================= */
struct web_server {
    db_t *db;
    playden_paths_t paths;
    playden_config_t *cfg;
    watcher_t *watcher;
    capture_ctx_t *capture;

    uint16_t requested_port;
    uint16_t bound_port;
    int listen_fd;

    pthread_t accept_thread;
    volatile int running;
    bool started;

    pthread_mutex_t conn_lock;
    int active_conns;

    pthread_mutex_t ws_lock;
    int ws_fds[WEB_MAX_WS_CLIENTS];

    pthread_mutex_t backup_lock;
};

typedef struct {
    web_server_t *srv;
    int client_fd;
} client_task_t;

/* =========================================================================
 * Socket & HTTP Low-Level Helpers
 * ========================================================================= */
static int send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static void send_simple_response(int fd, int status, const char *reason,
                                 const char *content_type,
                                 const void *body, size_t body_len,
                                 bool head_only) {
    char hdr[512];
    int hlen = snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: close\r\n"
        "\r\n",
        status, reason, content_type, body_len);
    if (hlen <= 0 || (size_t)hlen >= sizeof(hdr)) return;
    if (send_all(fd, hdr, (size_t)hlen) != 0) return;
    if (!head_only && body && body_len > 0) {
        (void)send_all(fd, body, body_len);
    }
}

static void send_json_obj(int fd, int status, const char *reason, cJSON *obj, bool head_only) {
    char *txt = cJSON_PrintUnformatted(obj);
    if (!txt) {
        const char *oom = "{\"error\":\"oom\"}";
        send_simple_response(fd, 500, "Internal Server Error",
                             "application/json; charset=utf-8", oom, strlen(oom), head_only);
        return;
    }
    send_simple_response(fd, status, reason, "application/json; charset=utf-8",
                         txt, strlen(txt), head_only);
    free(txt);
}

static void send_json_error(int fd, int status, const char *reason, const char *msg) {
    cJSON *o = cJSON_CreateObject();
    if (!o) {
        const char *fallback = "{\"ok\":false}";
        send_simple_response(fd, status, reason, "application/json; charset=utf-8",
                             fallback, strlen(fallback), false);
        return;
    }
    cJSON_AddBoolToObject(o, "ok", false);
    cJSON_AddStringToObject(o, "error", msg ? msg : reason);
    send_json_obj(fd, status, reason, o, false);
    cJSON_Delete(o);
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Safe URL decoder: rejects %00 / raw NUL / control bytes / malformed escapes */
static bool url_decode_strict(const char *src, char *dst, size_t dst_size) {
    if (!src || !dst || dst_size == 0) return false;
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0'; i++) {
        if (j + 1 >= dst_size) return false;
        unsigned char c = (unsigned char)src[i];
        if (c == '%') {
            int hi = hex_val(src[i + 1]);
            int lo = (hi >= 0) ? hex_val(src[i + 2]) : -1;
            if (hi < 0 || lo < 0) return false;
            unsigned char decoded = (unsigned char)((hi << 4) | lo);
            if (decoded == 0 || decoded < 0x20u) return false;
            dst[j++] = (char)decoded;
            i += 2;
        } else if (c == '+') {
            dst[j++] = ' ';
        } else if (c < 0x20u) {
            return false;
        } else {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
    return true;
}

static bool extract_query_param(const char *query, const char *key,
                                char *out, size_t out_size) {
    if (!query || !key || !out || out_size == 0) return false;
    out[0] = '\0';
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        if (seg_len > klen + 1 && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            char raw[512];
            size_t vlen = seg_len - (klen + 1);
            if (vlen >= sizeof(raw)) return false;
            memcpy(raw, p + klen + 1, vlen);
            raw[vlen] = '\0';
            return url_decode_strict(raw, out, out_size);
        }
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}

static const char *find_header_value(const char *headers, const char *name,
                                     char *out, size_t out_size) {
    if (!headers || !name || !out || out_size == 0) return NULL;
    out[0] = '\0';
    size_t nlen = strlen(name);
    const char *line = headers;
    while (*line) {
        const char *eol = strstr(line, "\r\n");
        size_t llen = eol ? (size_t)(eol - line) : strlen(line);
        if (llen == 0) break;
        if (llen > nlen + 1 && strncasecmp(line, name, nlen) == 0 && line[nlen] == ':') {
            const char *val = line + nlen + 1;
            size_t vlen = llen - (nlen + 1);
            while (vlen > 0 && (*val == ' ' || *val == '\t')) {
                val++;
                vlen--;
            }
            while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) {
                vlen--;
            }
            if (vlen >= out_size) vlen = out_size - 1;
            memcpy(out, val, vlen);
            out[vlen] = '\0';
            return out;
        }
        if (!eol) break;
        line = eol + 2;
    }
    return NULL;
}

/* =========================================================================
 * LAN IP & Storage Detection (for GET /api/info & Startup Notification)
 * ========================================================================= */
void web_server_detect_lan_ip(char *out_ip, size_t out_size) {
    if (!out_ip || out_size == 0) return;
    snprintf(out_ip, out_size, "127.0.0.1");

    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) != 0 || !ifaddr) {
        return;
    }

    char fallback_ip[64] = "";
    for (struct ifaddrs *ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (!(ifa->ifa_flags & IFF_UP)) continue;
        if (ifa->ifa_flags & IFF_LOOPBACK) continue;

        const struct sockaddr_in *sin = (const struct sockaddr_in *)ifa->ifa_addr;
        char ip[INET_ADDRSTRLEN];
        if (!inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip))) continue;
        if (strcmp(ip, "127.0.0.1") == 0 || strcmp(ip, "0.0.0.0") == 0) continue;

        /* Prefer private LAN IP over link-local 169.254.x.x */
        if (strncmp(ip, "169.254.", 8) == 0) {
            if (fallback_ip[0] == '\0') {
                snprintf(fallback_ip, sizeof(fallback_ip), "%s", ip);
            }
            continue;
        }

        snprintf(out_ip, out_size, "%s", ip);
        freeifaddrs(ifaddr);
        return;
    }

    if (fallback_ip[0] != '\0') {
        snprintf(out_ip, out_size, "%s", fallback_ip);
    }
    freeifaddrs(ifaddr);
}

static void query_storage_space(const char *path, uint64_t *out_free, uint64_t *out_total) {
    if (out_free) *out_free = 0;
    if (out_total) *out_total = 0;
    struct statvfs st;
    if (path && statvfs(path, &st) == 0) {
        uint64_t frsize = (st.f_frsize > 0) ? (uint64_t)st.f_frsize : (uint64_t)st.f_bsize;
        if (out_free) *out_free = (uint64_t)st.f_bavail * frsize;
        if (out_total) *out_total = (uint64_t)st.f_blocks * frsize;
    }
}

/* =========================================================================
 * Strict Media Path Validation & HTTP Range 206 Streaming
 * ========================================================================= */
static bool is_safe_token(const char *s) {
    if (!s || s[0] == '\0') return false;
    if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0) return false;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.')) return false;
    }
    return true;
}

static const char *media_mime_type(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    if (strcasecmp(dot, ".mp4") == 0)  return "video/mp4";
    if (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0) return "image/jpeg";
    if (strcasecmp(dot, ".png") == 0)  return "image/png";
    if (strcasecmp(dot, ".webp") == 0) return "image/webp";
    if (strcasecmp(dot, ".json") == 0) return "application/json; charset=utf-8";
    if (strcasecmp(dot, ".wav") == 0)  return "audio/wav";
    return "application/octet-stream";
}

/* Strictly resolve /api/media/<app_id>/<subpath> inside <games_dir> only.
 * Rejects "..", "\", NUL, symlinks, and any path escaping games/<app_id>/. */
static bool resolve_media_path(const playden_paths_t *paths, const char *raw_uri_tail,
                               char *out_full, size_t out_size) {
    if (!paths || !raw_uri_tail || !out_full || out_size == 0) return false;

    /* Reject raw traversal encodings before decode */
    if (strstr(raw_uri_tail, "..") != NULL ||
        strchr(raw_uri_tail, '\\') != NULL ||
        strcasestr(raw_uri_tail, "%2e") != NULL ||
        strcasestr(raw_uri_tail, "%5c") != NULL ||
        strcasestr(raw_uri_tail, "%00") != NULL) {
        return false;
    }

    char decoded[512];
    if (!url_decode_strict(raw_uri_tail, decoded, sizeof(decoded))) return false;
    if (strstr(decoded, "..") != NULL || strchr(decoded, '\\') != NULL || decoded[0] == '/') {
        return false;
    }

    /* Split <app_id>/<rest> */
    char *slash = strchr(decoded, '/');
    if (!slash) return false;
    *slash = '\0';
    const char *app_id = decoded;
    const char *sub = slash + 1;

    if (!is_safe_token(app_id) || strchr(app_id, '.') != NULL) return false;
    if (sub[0] == '\0') return false;

    /* Whitelist allowed subpaths inside games/<app_id>/ */
    const char *slash2 = strchr(sub, '/');
    if (!slash2) {
        /* Root-level game file: cover.png, cover.jpg, schema.json */
        if (!is_safe_token(sub)) return false;
        if (strcmp(sub, "cover.png") != 0 && strcmp(sub, "cover.jpg") != 0 &&
            strcmp(sub, "schema.json") != 0) {
            return false;
        }
    } else {
        /* Exactly one subdirectory level: icons/<file> or captures/<file> */
        size_t dir_len = (size_t)(slash2 - sub);
        const char *fname = slash2 + 1;
        if (strchr(fname, '/') != NULL || !is_safe_token(fname)) return false;
        if (!((dir_len == 5 && strncmp(sub, "icons", 5) == 0) ||
              (dir_len == 8 && strncmp(sub, "captures", 8) == 0))) {
            return false;
        }
    }

    int n = snprintf(out_full, out_size, "%s/%s/%s", paths->games_dir, app_id, sub);
    if (n <= 0 || (size_t)n >= out_size) return false;

    /* Confirm prefix stays inside games_dir and file is regular (no symlink) */
    size_t base_len = strlen(paths->games_dir);
    if (strncmp(out_full, paths->games_dir, base_len) != 0 || out_full[base_len] != '/') {
        return false;
    }

    struct stat st;
    if (lstat(out_full, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
        return false;
    }
    return true;
}

typedef enum {
    RANGE_NONE = 0,
    RANGE_VALID,
    RANGE_INVALID
} range_parse_t;

/* Parses RFC 9110 single-range header:
 *   bytes=start-end | bytes=start- | bytes=-suffix */
static range_parse_t parse_http_range(const char *hdr, int64_t file_size,
                                      int64_t *out_start, int64_t *out_end) {
    if (!hdr || hdr[0] == '\0') return RANGE_NONE;
    if (strncasecmp(hdr, "bytes=", 6) != 0) return RANGE_INVALID;
    if (file_size <= 0) return RANGE_INVALID;

    const char *spec = hdr + 6;
    while (*spec == ' ') spec++;
    /* Reject multi-range comma specs cleanly */
    if (strchr(spec, ',') != NULL) return RANGE_INVALID;

    const char *dash = strchr(spec, '-');
    if (!dash) return RANGE_INVALID;

    if (dash == spec) {
        /* Suffix range: bytes=-<suffix> */
        if (dash[1] == '\0' || !isdigit((unsigned char)dash[1])) return RANGE_INVALID;
        char *endp = NULL;
        long long suffix = strtoll(dash + 1, &endp, 10);
        if (!endp || *endp != '\0' || suffix <= 0) return RANGE_INVALID;
        int64_t start = (suffix >= file_size) ? 0 : (file_size - (int64_t)suffix);
        *out_start = start;
        *out_end = file_size - 1;
        return RANGE_VALID;
    }

    /* Prefix / bounded range: bytes=<start>- or bytes=<start>-<end> */
    if (!isdigit((unsigned char)spec[0])) return RANGE_INVALID;
    char *endp = NULL;
    long long start = strtoll(spec, &endp, 10);
    if (endp != dash || start < 0) return RANGE_INVALID;

    int64_t end = file_size - 1;
    if (dash[1] != '\0') {
        if (!isdigit((unsigned char)dash[1])) return RANGE_INVALID;
        long long parsed_end = strtoll(dash + 1, &endp, 10);
        if (!endp || *endp != '\0' || parsed_end < 0) return RANGE_INVALID;
        end = (int64_t)parsed_end;
        if (end >= file_size) end = file_size - 1;
    }

    if (start >= file_size || start > end) return RANGE_INVALID;
    *out_start = (int64_t)start;
    *out_end = end;
    return RANGE_VALID;
}

static void serve_file_with_range(int fd, const char *full_path,
                                  const char *range_hdr, bool head_only,
                                  const char *download_filename) {
    struct stat st;
    if (lstat(full_path, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
        send_json_error(fd, 404, "Not Found", "File not found");
        return;
    }

    int64_t file_size = (int64_t)st.st_size;
    const char *mime = download_filename ? "application/zip" : media_mime_type(full_path);

    int64_t start = 0;
    int64_t end = (file_size > 0) ? (file_size - 1) : 0;
    range_parse_t rstate = parse_http_range(range_hdr, file_size, &start, &end);

    if (rstate == RANGE_INVALID) {
        char hdr[256];
        int n = snprintf(hdr, sizeof(hdr),
                         "HTTP/1.1 416 Range Not Satisfiable\r\n"
                         "Content-Range: bytes */%lld\r\n"
                         "Accept-Ranges: bytes\r\n"
                         "Content-Length: 0\r\n"
                         "Connection: close\r\n\r\n",
                         (long long)file_size);
        if (n > 0 && (size_t)n < sizeof(hdr)) {
            (void)send_all(fd, hdr, (size_t)n);
        }
        return;
    }

    int64_t send_len = (file_size == 0) ? 0 : (end - start + 1);
    char hdr[768];
    int hlen = 0;

    if (rstate == RANGE_VALID) {
        hlen = snprintf(
            hdr, sizeof(hdr),
            "HTTP/1.1 206 Partial Content\r\n"
            "Content-Type: %s\r\n"
            "Accept-Ranges: bytes\r\n"
            "Content-Range: bytes %lld-%lld/%lld\r\n"
            "Content-Length: %lld\r\n"
            "Cache-Control: public, max-age=300\r\n"
            "Connection: close\r\n\r\n",
            mime, (long long)start, (long long)end, (long long)file_size,
            (long long)send_len);
    } else if (download_filename) {
        hlen = snprintf(
            hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: %s\r\n"
            "Content-Disposition: attachment; filename=\"%s\"\r\n"
            "Accept-Ranges: bytes\r\n"
            "Content-Length: %lld\r\n"
            "Cache-Control: no-store\r\n"
            "Connection: close\r\n\r\n",
            mime, download_filename, (long long)send_len);
    } else {
        hlen = snprintf(
            hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: %s\r\n"
            "Accept-Ranges: bytes\r\n"
            "Content-Length: %lld\r\n"
            "Cache-Control: public, max-age=300\r\n"
            "Connection: close\r\n\r\n",
            mime, (long long)send_len);
    }

    if (hlen <= 0 || (size_t)hlen >= sizeof(hdr)) return;
    if (send_all(fd, hdr, (size_t)hlen) != 0) return;
    if (head_only || send_len == 0) return;

    FILE *fp = fopen(full_path, "rb");
    if (!fp) return;
    if (start > 0 && fseeko(fp, (off_t)start, SEEK_SET) != 0) {
        fclose(fp);
        return;
    }

    uint8_t *chunk = malloc(WEB_STREAM_CHUNK_BYTES);
    if (!chunk) {
        fclose(fp);
        return;
    }

    int64_t remaining = send_len;
    while (remaining > 0) {
        size_t want = (remaining > (int64_t)WEB_STREAM_CHUNK_BYTES)
                          ? WEB_STREAM_CHUNK_BYTES
                          : (size_t)remaining;
        size_t got = fread(chunk, 1, want, fp);
        if (got == 0) break;
        if (send_all(fd, chunk, got) != 0) break;
        remaining -= (int64_t)got;
    }

    free(chunk);
    fclose(fp);
}

/* =========================================================================
 * Zero-OOM Disk-Streamed ZIP Backup & Restore (miniz File API Only)
 * ========================================================================= */
static bool is_mp4_filename(const char *name) {
    const char *dot = strrchr(name, '.');
    return dot && (strcasecmp(dot, ".mp4") == 0);
}

static int add_dir_to_zip_recursive(mz_zip_archive *zip,
                                    const char *disk_dir,
                                    const char *zip_prefix,
                                    bool include_videos) {
    DIR *d = opendir(disk_dir);
    if (!d) return 0;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;

        char full[PLAYDEN_PATH_MAX];
        char zpath[PLAYDEN_PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", disk_dir, ent->d_name) >= (int)sizeof(full) ||
            snprintf(zpath, sizeof(zpath), "%s/%s", zip_prefix, ent->d_name) >= (int)sizeof(zpath)) {
            continue;
        }

        struct stat st;
        if (lstat(full, &st) != 0 || S_ISLNK(st.st_mode)) continue;

        if (S_ISDIR(st.st_mode)) {
            if (add_dir_to_zip_recursive(zip, full, zpath, include_videos) != 0) {
                closedir(d);
                return -1;
            }
        } else if (S_ISREG(st.st_mode)) {
            bool is_vid = is_mp4_filename(ent->d_name);
            if (is_vid && !include_videos) continue;

            /* Store MP4/JPG/PNG uncompressed (already compressed -> saves PS5 CPU!) */
            const char *dot = strrchr(ent->d_name, '.');
            mz_uint level = (dot && (strcasecmp(dot, ".mp4") == 0 ||
                                     strcasecmp(dot, ".jpg") == 0 ||
                                     strcasecmp(dot, ".jpeg") == 0 ||
                                     strcasecmp(dot, ".png") == 0))
                                ? MZ_NO_COMPRESSION
                                : MZ_DEFAULT_COMPRESSION;

            if (!mz_zip_writer_add_file(zip, zpath, full, NULL, 0, level)) {
                LOG_ERROR("BACKUP", "mz_zip_writer_add_file failed for %s", zpath);
                closedir(d);
                return -1;
            }
        }
    }

    closedir(d);
    return 0;
}

static int rm_rf_safe(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return unlink(path);

    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[PLAYDEN_PATH_MAX];
        if (snprintf(child, sizeof(child), "%s/%s", path, ent->d_name) < (int)sizeof(child)) {
            (void)rm_rf_safe(child);
        }
    }
    closedir(d);
    return rmdir(path);
}

int web_server_create_backup_zip(web_server_t *srv, bool include_videos,
                                 const char *dst_zip_path) {
    if (!srv || !srv->db || !dst_zip_path || dst_zip_path[0] == '\0') return -1;

    char snap_db[PLAYDEN_PATH_MAX];
    if (snprintf(snap_db, sizeof(snap_db), "%s/tmp_trophies_snap.db",
                 srv->paths.data_dir) >= (int)sizeof(snap_db)) {
        return -1;
    }

    /* 1. Consistent SQLite snapshot via sqlite3_backup API */
    if (db_backup_to_file(srv->db, snap_db) != 0) {
        LOG_ERROR("BACKUP", "Failed creating consistent SQLite backup snapshot");
        return -1;
    }

    (void)remove(dst_zip_path);

    /* 2. Build ZIP directly on disk (ZERO heap-buffered ZIP -> Zero-OOM) */
    mz_zip_archive zip;
    memset(&zip, 0, sizeof(zip));
    if (!mz_zip_writer_init_file(&zip, dst_zip_path, 0)) {
        (void)remove(snap_db);
        LOG_ERROR("BACKUP", "mz_zip_writer_init_file failed: %s", dst_zip_path);
        return -1;
    }

    bool ok = true;
    if (!mz_zip_writer_add_file(&zip, "trophies.db", snap_db, NULL, 0, MZ_DEFAULT_COMPRESSION)) {
        ok = false;
    }

    struct stat st;
    if (ok && lstat(srv->paths.config_path, &st) == 0 && S_ISREG(st.st_mode)) {
        if (!mz_zip_writer_add_file(&zip, "config.json", srv->paths.config_path,
                                    NULL, 0, MZ_DEFAULT_COMPRESSION)) {
            ok = false;
        }
    }

    if (ok && lstat(srv->paths.sound_path, &st) == 0 && S_ISREG(st.st_mode)) {
        if (!mz_zip_writer_add_file(&zip, "sounds/trophy.wav", srv->paths.sound_path,
                                    NULL, 0, MZ_DEFAULT_COMPRESSION)) {
            ok = false;
        }
    }

    if (ok && lstat(srv->paths.games_dir, &st) == 0 && S_ISDIR(st.st_mode)) {
        if (add_dir_to_zip_recursive(&zip, srv->paths.games_dir, "games", include_videos) != 0) {
            ok = false;
        }
    }

    if (ok && !mz_zip_writer_finalize_archive(&zip)) {
        ok = false;
    }
    (void)mz_zip_writer_end(&zip);
    (void)remove(snap_db);

    if (!ok) {
        (void)remove(dst_zip_path);
        return -1;
    }

    LOG_INFO("BACKUP", "Created %s backup archive -> %s",
             include_videos ? "full" : "lite", dst_zip_path);
    return 0;
}

/* Strict Zip Slip protection: rejects "..", leading '/', '\', ':', control chars,
 * and anything outside the permitted Playden Trophies archive hierarchy. */
static bool is_safe_zip_entry_name(const char *name) {
    if (!name || name[0] == '\0') return false;
    if (name[0] == '/' || name[0] == '\\') return false;
    if (strchr(name, '\\') != NULL || strchr(name, ':') != NULL) return false;

    for (const char *p = name; *p; p++) {
        if ((unsigned char)*p < 0x20u) return false;
    }

    /* Check every path component for "." or ".." */
    const char *p = name;
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if ((len == 1 && p[0] == '.') || (len == 2 && p[0] == '.' && p[1] == '.')) {
            return false;
        }
        if (!slash) break;
        p = slash + 1;
    }

    /* Whitelist top-level targets inside /data/playden-trophies/ */
    if (strcmp(name, "trophies.db") == 0 ||
        strcmp(name, "config.json") == 0 ||
        strcmp(name, "sounds/") == 0 ||
        strncmp(name, "sounds/", 7) == 0 ||
        strcmp(name, "games/") == 0 ||
        strncmp(name, "games/", 6) == 0) {
        return true;
    }
    return false;
}

int web_server_restore_backup_zip(web_server_t *srv, const char *src_zip_path,
                                  char *err_buf, size_t err_size) {
    if (!srv || !srv->db || !src_zip_path) {
        if (err_buf) snprintf(err_buf, err_size, "طلب استعادة غير صالح");
        return -1;
    }

    mz_zip_archive zip;
    memset(&zip, 0, sizeof(zip));
    if (!mz_zip_reader_init_file(&zip, src_zip_path, 0)) {
        if (err_buf) snprintf(err_buf, err_size, "ملف النسخة الاحتياطية ليس أرشيف ZIP صالحاً");
        return -1;
    }

    mz_uint num_files = mz_zip_reader_get_num_files(&zip);
    if (num_files == 0 || num_files > 20000u) {
        mz_zip_reader_end(&zip);
        if (err_buf) snprintf(err_buf, err_size, "ملف ZIP فارغ أو يتجاوز الحد المسموح");
        return -1;
    }

    /* Pass 1: Strict Zip Slip audit across ALL entries before extracting anything */
    bool has_db = false;
    for (mz_uint i = 0; i < num_files; i++) {
        mz_zip_archive_file_stat fstat;
        if (!mz_zip_reader_file_stat(&zip, i, &fstat)) {
            mz_zip_reader_end(&zip);
            if (err_buf) snprintf(err_buf, err_size, "تعذّر قراءة فهرس ملف ZIP");
            return -1;
        }
        if (!is_safe_zip_entry_name(fstat.m_filename)) {
            LOG_WARN("RESTORE", "Rejected unsafe ZIP entry (Zip Slip): %s", fstat.m_filename);
            mz_zip_reader_end(&zip);
            if (err_buf) snprintf(err_buf, err_size, "تم رفض ملف ZIP لمسار غير آمن (Zip Slip)");
            return -1;
        }
        if (strcmp(fstat.m_filename, "trophies.db") == 0 && !fstat.m_is_directory) {
            has_db = true;
        }
    }

    if (!has_db) {
        mz_zip_reader_end(&zip);
        if (err_buf) snprintf(err_buf, err_size, "ملف ZIP لا يحتوي على قاعدة البيانات trophies.db");
        return -1;
    }

    /* Pass 2: Extract directly to staging directory on disk (Zero-OOM) */
    char stage_dir[PLAYDEN_PATH_MAX];
    char bak_dir[PLAYDEN_PATH_MAX];
    if (snprintf(stage_dir, sizeof(stage_dir), "%s/restore_stage",
                 srv->paths.data_dir) >= (int)sizeof(stage_dir) ||
        snprintf(bak_dir, sizeof(bak_dir), "%s/restore_bak",
                 srv->paths.data_dir) >= (int)sizeof(bak_dir)) {
        mz_zip_reader_end(&zip);
        return -1;
    }

    (void)rm_rf_safe(stage_dir);
    if (playden_mkdir_p(stage_dir, 0755) != 0) {
        mz_zip_reader_end(&zip);
        if (err_buf) snprintf(err_buf, err_size, "تعذّر إنشاء مجلد الاستعادة المؤقت");
        return -1;
    }

    for (mz_uint i = 0; i < num_files; i++) {
        mz_zip_archive_file_stat fstat;
        if (!mz_zip_reader_file_stat(&zip, i, &fstat)) {
            mz_zip_reader_end(&zip);
            (void)rm_rf_safe(stage_dir);
            return -1;
        }

        char dst[PLAYDEN_PATH_MAX];
        if (snprintf(dst, sizeof(dst), "%s/%s", stage_dir, fstat.m_filename) >= (int)sizeof(dst)) {
            mz_zip_reader_end(&zip);
            (void)rm_rf_safe(stage_dir);
            return -1;
        }

        if (fstat.m_is_directory) {
            (void)playden_mkdir_p(dst, 0755);
            continue;
        }

        /* Ensure parent directory exists before extracting */
        char parent[PLAYDEN_PATH_MAX];
        snprintf(parent, sizeof(parent), "%s", dst);
        char *slash = strrchr(parent, '/');
        if (slash && slash != parent) {
            *slash = '\0';
            if (playden_mkdir_p(parent, 0755) != 0) {
                mz_zip_reader_end(&zip);
                (void)rm_rf_safe(stage_dir);
                return -1;
            }
        }

        if (!mz_zip_reader_extract_to_file(&zip, i, dst, 0)) {
            LOG_ERROR("RESTORE", "Failed extracting %s", fstat.m_filename);
            mz_zip_reader_end(&zip);
            (void)rm_rf_safe(stage_dir);
            if (err_buf) snprintf(err_buf, err_size, "فشل استخراج ملفات النسخة الاحتياطية");
            return -1;
        }
    }
    mz_zip_reader_end(&zip);

    /* Pass 3: Validate staged trophies.db BEFORE touching live data! */
    char staged_db[PLAYDEN_PATH_MAX];
    snprintf(staged_db, sizeof(staged_db), "%s/trophies.db", stage_dir);
    if (db_validate_file(staged_db) != 0) {
        LOG_WARN("RESTORE", "Staged trophies.db failed SQLite header/schema validation");
        (void)rm_rf_safe(stage_dir);
        if (err_buf) snprintf(err_buf, err_size, "قاعدة البيانات داخل النسخة تالفة أو غير صالحة");
        return -1;
    }

    /* Pass 4: Pause watcher & capture, perform atomic swap with rollback safety */
    bool watcher_was_running = (srv->watcher && srv->watcher->running);
    bool capture_was_running = false;
    if (srv->capture) {
        capture_status_t cs;
        capture_get_status(srv->capture, &cs);
        capture_was_running = (cs.code != CAPTURE_STATUS_DISABLED);
    }

    if (srv->watcher) watcher_stop(srv->watcher);
    if (srv->capture) capture_stop(srv->capture);

    db_close(srv->db);

    (void)rm_rf_safe(bak_dir);
    (void)playden_mkdir_p(bak_dir, 0755);

    char bak_db[PLAYDEN_PATH_MAX];
    char bak_games[PLAYDEN_PATH_MAX];
    char staged_games[PLAYDEN_PATH_MAX];
    char staged_cfg[PLAYDEN_PATH_MAX];
    char staged_wav[PLAYDEN_PATH_MAX];

    snprintf(bak_db, sizeof(bak_db), "%s/trophies.db", bak_dir);
    snprintf(bak_games, sizeof(bak_games), "%s/games", bak_dir);
    snprintf(staged_games, sizeof(staged_games), "%s/games", stage_dir);
    snprintf(staged_cfg, sizeof(staged_cfg), "%s/config.json", stage_dir);
    snprintf(staged_wav, sizeof(staged_wav), "%s/sounds/trophy.wav", stage_dir);

    /* Move current live DB and games aside for instant rollback */
    struct stat st;
    bool moved_old_db = (rename(srv->paths.db_path, bak_db) == 0);
    bool moved_old_games = false;
    if (lstat(staged_games, &st) == 0 && S_ISDIR(st.st_mode)) {
        moved_old_games = (rename(srv->paths.games_dir, bak_games) == 0);
    }

    bool swap_ok = (rename(staged_db, srv->paths.db_path) == 0);
    if (swap_ok && lstat(staged_games, &st) == 0 && S_ISDIR(st.st_mode)) {
        if (rename(staged_games, srv->paths.games_dir) != 0) {
            swap_ok = false;
        }
    }
    if (swap_ok && lstat(staged_cfg, &st) == 0 && S_ISREG(st.st_mode)) {
        (void)rename(staged_cfg, srv->paths.config_path);
    }
    if (swap_ok && lstat(staged_wav, &st) == 0 && S_ISREG(st.st_mode)) {
        (void)rename(staged_wav, srv->paths.sound_path);
    }

    if (!swap_ok || db_open(srv->db, srv->paths.db_path) != 0) {
        LOG_ERROR("RESTORE", "Restore swap/reopen failed; rolling back to safety backup!");
        (void)rm_rf_safe(srv->paths.db_path);
        if (moved_old_db) (void)rename(bak_db, srv->paths.db_path);
        if (moved_old_games) {
            (void)rm_rf_safe(srv->paths.games_dir);
            (void)rename(bak_games, srv->paths.games_dir);
        }
        (void)db_open(srv->db, srv->paths.db_path);
        (void)rm_rf_safe(stage_dir);
        (void)rm_rf_safe(bak_dir);
        if (srv->capture && capture_was_running) (void)capture_start(srv->capture);
        if (srv->watcher && watcher_was_running) (void)watcher_start(srv->watcher);
        if (err_buf) snprintf(err_buf, err_size, "فشل تبديل البيانات؛ تم استرجاع النسخة السابقة بأمان");
        return -1;
    }

    /* Reload config & clean temp directories */
    if (srv->cfg) {
        (void)config_load(srv->paths.config_path, srv->cfg);
        if (srv->capture) capture_apply_config(srv->capture, srv->cfg);
    }
    (void)playden_mkdir_p(srv->paths.games_dir, 0755);
    (void)rm_rf_safe(stage_dir);
    (void)rm_rf_safe(bak_dir);

    if (srv->capture && capture_was_running) (void)capture_start(srv->capture);
    if (srv->watcher && watcher_was_running) (void)watcher_start(srv->watcher);

    LOG_INFO("RESTORE", "Backup vault restored successfully");
    return 0;
}

/* =========================================================================
 * RFC 6455 WebSocket Support (/ws)
 * ========================================================================= */
static void ws_register_client(web_server_t *srv, int fd) {
    pthread_mutex_lock(&srv->ws_lock);
    for (int i = 0; i < WEB_MAX_WS_CLIENTS; i++) {
        if (srv->ws_fds[i] < 0) {
            srv->ws_fds[i] = fd;
            break;
        }
    }
    pthread_mutex_unlock(&srv->ws_lock);
}

static void ws_unregister_client(web_server_t *srv, int fd) {
    pthread_mutex_lock(&srv->ws_lock);
    for (int i = 0; i < WEB_MAX_WS_CLIENTS; i++) {
        if (srv->ws_fds[i] == fd) {
            srv->ws_fds[i] = -1;
            break;
        }
    }
    pthread_mutex_unlock(&srv->ws_lock);
}

static int ws_send_frame(int fd, uint8_t opcode, const void *payload, size_t len) {
    uint8_t hdr[10];
    size_t hlen = 0;
    hdr[0] = (uint8_t)(0x80u | (opcode & 0x0Fu));
    if (len < 126u) {
        hdr[1] = (uint8_t)len;
        hlen = 2u;
    } else if (len <= 65535u) {
        hdr[1] = 126u;
        hdr[2] = (uint8_t)(len >> 8);
        hdr[3] = (uint8_t)(len & 0xFFu);
        hlen = 4u;
    } else {
        hdr[1] = 127u;
        uint64_t l64 = (uint64_t)len;
        for (int i = 0; i < 8; i++) {
            hdr[2 + i] = (uint8_t)(l64 >> (56 - i * 8));
        }
        hlen = 10u;
    }
    if (send_all(fd, hdr, hlen) != 0) return -1;
    if (len > 0 && payload && send_all(fd, payload, len) != 0) return -1;
    return 0;
}

void web_server_broadcast_json(web_server_t *srv, const char *json_text) {
    if (!srv || !json_text) return;
    size_t len = strlen(json_text);
    pthread_mutex_lock(&srv->ws_lock);
    for (int i = 0; i < WEB_MAX_WS_CLIENTS; i++) {
        int fd = srv->ws_fds[i];
        if (fd >= 0) {
            if (ws_send_frame(fd, 0x01u, json_text, len) != 0) {
                srv->ws_fds[i] = -1;
            }
        }
    }
    pthread_mutex_unlock(&srv->ws_lock);
}

static void handle_websocket(web_server_t *srv, int fd, const char *headers) {
    char ws_key[128];
    if (!find_header_value(headers, "Sec-WebSocket-Key", ws_key, sizeof(ws_key))) {
        send_json_error(fd, 400, "Bad Request", "Missing Sec-WebSocket-Key");
        return;
    }

    char concat[256];
    snprintf(concat, sizeof(concat), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", ws_key);
    uint8_t digest[20];
    sha1_compute((const uint8_t *)concat, strlen(concat), digest);

    char accept_val[64];
    base64_encode(digest, sizeof(digest), accept_val, sizeof(accept_val));

    char resp[320];
    int n = snprintf(resp, sizeof(resp),
                     "HTTP/1.1 101 Switching Protocols\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Accept: %s\r\n\r\n",
                     accept_val);
    if (n <= 0 || (size_t)n >= sizeof(resp) || send_all(fd, resp, (size_t)n) != 0) {
        return;
    }

    /* Short recv timeout so server shutdown wakes promptly */
    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    ws_register_client(srv, fd);
    const char *hello = "{\"type\":\"connected\"}";
    (void)ws_send_frame(fd, 0x01u, hello, strlen(hello));

    uint8_t buf[256];
    while (srv->running) {
        ssize_t r = recv(fd, buf, sizeof(buf), 0);
        if (r < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                continue;
            }
            break;
        }
        if (r == 0) break;

        uint8_t opcode = buf[0] & 0x0Fu;
        if (opcode == 0x08u) {
            /* Close frame */
            (void)ws_send_frame(fd, 0x08u, NULL, 0);
            break;
        }
        if (opcode == 0x09u) {
            /* Ping -> Pong */
            (void)ws_send_frame(fd, 0x0Au, NULL, 0);
        }
    }

    ws_unregister_client(srv, fd);
}

/* =========================================================================
 * REST API Handlers
 * ========================================================================= */
static bool file_exists_regular(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0 && !S_ISLNK(st.st_mode) && S_ISREG(st.st_mode) && st.st_size > 0;
}

static void handle_api_info(web_server_t *srv, int fd, bool head_only) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return;

    char lan_ip[64];
    web_server_detect_lan_ip(lan_ip, sizeof(lan_ip));
    char url[128];
    snprintf(url, sizeof(url), "http://%s:%u/", lan_ip, (unsigned)srv->bound_port);

    cJSON_AddStringToObject(root, "version", PLAYDEN_TROPHIES_VERSION);
    cJSON_AddStringToObject(root, "lan_ip", lan_ip);
    cJSON_AddNumberToObject(root, "port", (double)srv->bound_port);
    cJSON_AddStringToObject(root, "url", url);

    uint64_t free_b = 0, total_b = 0;
    query_storage_space(srv->paths.data_dir, &free_b, &total_b);
    cJSON *st = cJSON_AddObjectToObject(root, "storage");
    cJSON_AddNumberToObject(st, "free_bytes", (double)free_b);
    cJSON_AddNumberToObject(st, "total_bytes", (double)total_b);

    cJSON *cap = cJSON_AddObjectToObject(root, "capture");
    if (srv->capture) {
        capture_status_t cs;
        capture_get_status(srv->capture, &cs);
        cJSON_AddStringToObject(cap, "code", cs.code_name);
        cJSON_AddStringToObject(cap, "reason", cs.reason);
        cJSON_AddBoolToObject(cap, "is_120hz", cs.is_120hz_output);
        cJSON_AddNumberToObject(cap, "video_out_mode", (double)cs.video_out_mode);
        cJSON_AddNumberToObject(cap, "fw_version", (double)cs.fw_version);
        cJSON_AddNumberToObject(cap, "ring_bytes_used", (double)cs.ring_bytes_used);
        cJSON_AddNumberToObject(cap, "ring_frame_count", (double)cs.ring_frame_count);
        cJSON_AddNumberToObject(cap, "ring_duration_sec", cs.ring_duration_sec);
        cJSON_AddNumberToObject(cap, "total_frames", (double)cs.total_frames_captured);
        cJSON_AddNumberToObject(cap, "total_clips", (double)cs.total_clips_saved);
        cJSON_AddNumberToObject(cap, "backoff_sec", cs.backoff_sec);
        cJSON_AddNumberToObject(cap, "pending_jobs", cs.pending_jobs);
    } else {
        cJSON_AddStringToObject(cap, "code", "DISABLED");
        cJSON_AddStringToObject(cap, "reason", "محرك التصوير غير مفعّل");
        cJSON_AddBoolToObject(cap, "is_120hz", false);
    }

    send_json_obj(fd, 200, "OK", root, head_only);
    cJSON_Delete(root);
}

static void handle_api_profile(web_server_t *srv, int fd, bool head_only) {
    db_profile_summary_t s;
    if (db_get_profile_summary(srv->db, &s) != 0) {
        send_json_error(fd, 500, "Internal Server Error", "Failed querying profile");
        return;
    }

    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "level", s.level);
    cJSON_AddNumberToObject(o, "progress_pct", s.progress_pct);
    cJSON_AddNumberToObject(o, "total_points", s.total_points);
    cJSON_AddNumberToObject(o, "points_in_level", s.points_in_level);
    cJSON_AddNumberToObject(o, "points_for_next", s.points_for_next);
    cJSON_AddNumberToObject(o, "bronze", s.bronze_count);
    cJSON_AddNumberToObject(o, "silver", s.silver_count);
    cJSON_AddNumberToObject(o, "gold", s.gold_count);
    cJSON_AddNumberToObject(o, "platinum", s.platinum_count);
    cJSON_AddNumberToObject(o, "total_trophies", s.total_trophies);
    cJSON_AddNumberToObject(o, "total_games", s.total_games);
    cJSON_AddNumberToObject(o, "installed_games", s.installed_games);
    cJSON_AddNumberToObject(o, "archived_games", s.archived_games);

    send_json_obj(fd, 200, "OK", o, head_only);
    cJSON_Delete(o);
}

static cJSON *game_to_json(const playden_paths_t *paths, const db_game_t *g,
                           bool schema_ready, const char *steam_settings_dir) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "app_id", g->app_id);
    cJSON_AddStringToObject(o, "title", g->title);
    cJSON_AddStringToObject(o, "status", g->status);
    cJSON_AddBoolToObject(o, "schema_ready", schema_ready);
    cJSON_AddStringToObject(o, "steam_settings_dir", steam_settings_dir ? steam_settings_dir : "");
    cJSON_AddNumberToObject(o, "total_count", g->total_count);
    cJSON_AddNumberToObject(o, "unlocked_count", g->unlocked_count);
    int pct = (g->total_count > 0) ? ((g->unlocked_count * 100) / g->total_count) : 0;
    cJSON_AddNumberToObject(o, "progress_pct", pct);
    cJSON_AddBoolToObject(o, "platinum_unlocked", g->platinum_unlocked != 0);
    cJSON_AddNumberToObject(o, "platinum_at", (double)g->platinum_at);
    cJSON_AddNumberToObject(o, "last_updated_at", (double)g->last_updated_at);
    cJSON_AddNumberToObject(o, "bronze", g->bronze_unlocked);
    cJSON_AddNumberToObject(o, "silver", g->silver_unlocked);
    cJSON_AddNumberToObject(o, "gold", g->gold_unlocked);

    if (g->cover_file[0] != '\0') {
        char url[384];
        snprintf(url, sizeof(url), "/api/media/%s/%s", g->app_id, g->cover_file);
        cJSON_AddStringToObject(o, "cover_url", url);
    } else {
        cJSON_AddStringToObject(o, "cover_url", "");
    }

    /* Check if Platinum clip / thumbnail exist on disk */
    char pclip[PLAYDEN_PATH_MAX], pthumb[PLAYDEN_PATH_MAX];
    snprintf(pclip, sizeof(pclip), "%s/%s/captures/__platinum__.mp4", paths->games_dir, g->app_id);
    snprintf(pthumb, sizeof(pthumb), "%s/%s/captures/__platinum__.jpg", paths->games_dir, g->app_id);
    if (file_exists_regular(pclip)) {
        char url[384];
        snprintf(url, sizeof(url), "/api/media/%s/captures/__platinum__.mp4", g->app_id);
        cJSON_AddStringToObject(o, "platinum_clip_url", url);
    } else {
        cJSON_AddStringToObject(o, "platinum_clip_url", "");
    }
    if (file_exists_regular(pthumb)) {
        char url[384];
        snprintf(url, sizeof(url), "/api/media/%s/captures/__platinum__.jpg", g->app_id);
        cJSON_AddStringToObject(o, "platinum_thumb_url", url);
    } else {
        cJSON_AddStringToObject(o, "platinum_thumb_url", "");
    }

    return o;
}

static void handle_api_games_list(web_server_t *srv, int fd, bool head_only) {
    db_game_t *games = NULL;
    size_t count = 0;
    if (db_list_games(srv->db, &games, &count) != 0) {
        send_json_error(fd, 500, "Internal Server Error", "Failed listing games");
        return;
    }

    /* Run a single scan snapshot to report accurate live schema_ready status */
    scanner_result_t live;
    memset(&live, 0, sizeof(live));
    bool have_live = (scanner_scan_all(srv->cfg, &live) == 0);

    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(root, "games");
    for (size_t i = 0; i < count; i++) {
        bool ready = (strcmp(games[i].status, "archived") == 0 && games[i].total_count > 0);
        const char *sdir = "";
        if (have_live) {
            for (size_t j = 0; j < live.count; j++) {
                if (strcmp(live.games[j].app_id, games[i].app_id) == 0) {
                    sdir = live.games[j].steam_settings_dir;
                    if (live.games[j].has_schema && games[i].total_count > 0) {
                        ready = true;
                    }
                    break;
                }
            }
        }
        cJSON_AddItemToArray(arr, game_to_json(&srv->paths, &games[i], ready, sdir));
    }
    if (have_live) scanner_result_free(&live);
    free(games);

    send_json_obj(fd, 200, "OK", root, head_only);
    cJSON_Delete(root);
}

static void handle_api_game_detail(web_server_t *srv, int fd, const char *app_id, bool head_only) {
    if (!is_safe_token(app_id) || strchr(app_id, '.') != NULL) {
        send_json_error(fd, 400, "Bad Request", "Invalid app_id");
        return;
    }

    db_game_t g;
    if (db_get_game(srv->db, app_id, &g) != 0) {
        send_json_error(fd, 404, "Not Found", "Game not found");
        return;
    }

    db_trophy_t *list = NULL;
    size_t count = 0;
    if (db_list_trophies(srv->db, app_id, &list, &count) != 0) {
        send_json_error(fd, 500, "Internal Server Error", "Failed listing trophies");
        return;
    }

    char sdir[PLAYDEN_PATH_MAX] = "";
    bool live_ready = steam_schema_check_live_ready(srv->cfg, app_id, sdir, sizeof(sdir));
    bool schema_ready = live_ready || (strcmp(g.status, "archived") == 0 && g.total_count > 0);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "game", game_to_json(&srv->paths, &g, schema_ready, sdir));
    cJSON *arr = cJSON_AddArrayToObject(root, "trophies");

    for (size_t i = 0; i < count; i++) {
        const db_trophy_t *t = &list[i];
        cJSON *to = cJSON_CreateObject();
        cJSON_AddStringToObject(to, "api_name", t->api_name);
        cJSON_AddStringToObject(to, "name", t->name);
        cJSON_AddStringToObject(to, "description", t->description);
        cJSON_AddBoolToObject(to, "hidden", t->hidden != 0);
        cJSON_AddNumberToObject(to, "rarity_pct", t->rarity_pct);
        cJSON_AddStringToObject(to, "grade", db_grade_to_str(t->grade));
        cJSON_AddBoolToObject(to, "unlocked", t->unlocked != 0);
        cJSON_AddNumberToObject(to, "unlocked_at", (double)t->unlocked_at);

        char url[512];
        if (t->icon_unlocked[0] != '\0') {
            snprintf(url, sizeof(url), "/api/media/%s/icons/%s", app_id, t->icon_unlocked);
            cJSON_AddStringToObject(to, "icon_unlocked_url", url);
        } else {
            cJSON_AddStringToObject(to, "icon_unlocked_url", "");
        }
        if (t->icon_locked[0] != '\0') {
            snprintf(url, sizeof(url), "/api/media/%s/icons/%s", app_id, t->icon_locked);
            cJSON_AddStringToObject(to, "icon_locked_url", url);
        } else {
            cJSON_AddStringToObject(to, "icon_locked_url", "");
        }
        if (t->clip_file[0] != '\0') {
            snprintf(url, sizeof(url), "/api/media/%s/captures/%s", app_id, t->clip_file);
            cJSON_AddStringToObject(to, "clip_url", url);
        } else {
            cJSON_AddStringToObject(to, "clip_url", "");
        }
        if (t->thumb_file[0] != '\0') {
            snprintf(url, sizeof(url), "/api/media/%s/captures/%s", app_id, t->thumb_file);
            cJSON_AddStringToObject(to, "thumb_url", url);
        } else {
            cJSON_AddStringToObject(to, "thumb_url", "");
        }

        cJSON_AddItemToArray(arr, to);
    }

    free(list);
    send_json_obj(fd, 200, "OK", root, head_only);
    cJSON_Delete(root);
}

static void mask_steam_key(const char *key, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!key || key[0] == '\0') return;
    size_t len = strlen(key);
    if (len <= 8) {
        snprintf(out, out_size, "****");
    } else {
        snprintf(out, out_size, "%.4s...%s", key, key + len - 4);
    }
}

static void handle_api_config_get(web_server_t *srv, int fd, bool head_only) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "capture_mode", capture_mode_to_str(srv->cfg->capture_mode));
    cJSON_AddNumberToObject(o, "clip_duration_sec", srv->cfg->clip_duration_sec);
    cJSON_AddBoolToObject(o, "capture_enabled", srv->cfg->capture_enabled);
    cJSON_AddBoolToObject(o, "auto_install_tile", srv->cfg->auto_install_tile);
    cJSON_AddNumberToObject(o, "watcher_interval_ms", srv->cfg->watcher_interval_ms);
    cJSON_AddBoolToObject(o, "has_steam_api_key", srv->cfg->steam_api_key[0] != '\0');
    char masked[32] = "";
    mask_steam_key(srv->cfg->steam_api_key, masked, sizeof(masked));
    cJSON_AddStringToObject(o, "steam_api_key_masked", masked);
    cJSON *arr = cJSON_AddArrayToObject(o, "scan_paths");
    for (size_t i = 0; i < srv->cfg->scan_path_count; i++) {
        cJSON_AddItemToArray(arr, cJSON_CreateString(srv->cfg->scan_paths[i]));
    }
    send_json_obj(fd, 200, "OK", o, head_only);
    cJSON_Delete(o);
}

static void handle_api_config_post(web_server_t *srv, int fd, const char *body, size_t body_len) {
    if (!body || body_len == 0) {
        send_json_error(fd, 400, "Bad Request", "Empty config payload");
        return;
    }

    cJSON *root = cJSON_ParseWithLength(body, body_len);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        send_json_error(fd, 400, "Bad Request", "Invalid JSON");
        return;
    }

    bool paths_changed = false;
    const cJSON *mode = cJSON_GetObjectItemCaseSensitive(root, "capture_mode");
    if (cJSON_IsString(mode) && mode->valuestring) {
        srv->cfg->capture_mode = capture_mode_from_str(mode->valuestring);
        if (srv->cfg->capture_mode == CAPTURE_MODE_VIDEO_10S) {
            srv->cfg->clip_duration_sec = 10;
        } else if (srv->cfg->capture_mode == CAPTURE_MODE_VIDEO_15S) {
            srv->cfg->clip_duration_sec = 15;
        }
        srv->cfg->capture_enabled = (srv->cfg->capture_mode != CAPTURE_MODE_OFF);
    }

    const cJSON *en = cJSON_GetObjectItemCaseSensitive(root, "capture_enabled");
    if (cJSON_IsBool(en)) {
        srv->cfg->capture_enabled = cJSON_IsTrue(en);
    }

    const cJSON *skey = cJSON_GetObjectItemCaseSensitive(root, "steam_api_key");
    if (cJSON_IsString(skey) && skey->valuestring) {
        char cleaned[128];
        snprintf(cleaned, sizeof(cleaned), "%s", skey->valuestring);
        /* Trim whitespace */
        char *s = cleaned;
        while (*s && isspace((unsigned char)*s)) s++;
        size_t slen = strlen(s);
        while (slen > 0 && isspace((unsigned char)s[slen - 1])) s[--slen] = '\0';
        snprintf(srv->cfg->steam_api_key, sizeof(srv->cfg->steam_api_key), "%s", s);
    }

    const cJSON *paths = cJSON_GetObjectItemCaseSensitive(root, "scan_paths");
    if (cJSON_IsArray(paths)) {
        size_t n = 0;
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, paths) {
            if (n >= PLAYDEN_MAX_SCAN_PATHS) break;
            if (cJSON_IsString(it) && it->valuestring && it->valuestring[0] == '/') {
                snprintf(srv->cfg->scan_paths[n], PLAYDEN_PATH_MAX, "%s", it->valuestring);
                n++;
            }
        }
        if (n > 0) {
            srv->cfg->scan_path_count = n;
            paths_changed = true;
        }
    }

    cJSON_Delete(root);

    if (config_save(srv->paths.config_path, srv->cfg) != 0) {
        send_json_error(fd, 500, "Internal Server Error", "Failed saving config.json");
        return;
    }

    if (srv->capture) capture_apply_config(srv->capture, srv->cfg);
    if (paths_changed && srv->watcher) (void)watcher_rescan(srv->watcher);

    handle_api_config_get(srv, fd, false);
}

static void handle_api_capture_thumb(web_server_t *srv, int fd, const char *query,
                                     const uint8_t *body, size_t body_len) {
    char app_id[64] = "";
    char api_name[256] = "";
    if (!extract_query_param(query, "app_id", app_id, sizeof(app_id)) ||
        !extract_query_param(query, "api_name", api_name, sizeof(api_name))) {
        send_json_error(fd, 400, "Bad Request", "Missing app_id or api_name");
        return;
    }
    if (!is_safe_token(app_id) || strchr(app_id, '.') != NULL) {
        send_json_error(fd, 400, "Bad Request", "Invalid app_id");
        return;
    }
    if (!body || body_len < 16 || body_len > 2u * 1024u * 1024u) {
        send_json_error(fd, 400, "Bad Request", "Invalid thumbnail size");
        return;
    }
    /* Verify JPEG SOI magic (FF D8) */
    if (body[0] != 0xFFu || body[1] != 0xD8u) {
        send_json_error(fd, 400, "Bad Request", "Thumbnail must be JPEG");
        return;
    }

    /* Sanitize api_name into safe filename */
    char safe_api[256];
    size_t j = 0;
    for (const char *p = api_name; *p && j + 1 < sizeof(safe_api); p++) {
        unsigned char c = (unsigned char)*p;
        safe_api[j++] = (isalnum(c) || c == '_' || c == '-') ? (char)c : '_';
    }
    safe_api[j] = '\0';
    if (safe_api[0] == '\0') {
        send_json_error(fd, 400, "Bad Request", "Invalid api_name");
        return;
    }

    char cap_dir[PLAYDEN_PATH_MAX];
    char thumb_file[280];
    char dst[PLAYDEN_PATH_MAX];
    char tmp[PLAYDEN_PATH_MAX + 8];
    snprintf(cap_dir, sizeof(cap_dir), "%s/%s/captures", srv->paths.games_dir, app_id);
    snprintf(thumb_file, sizeof(thumb_file), "%s.jpg", safe_api);
    snprintf(dst, sizeof(dst), "%s/%s", cap_dir, thumb_file);
    snprintf(tmp, sizeof(tmp), "%s.tmp", dst);

    if (playden_mkdir_p(cap_dir, 0755) != 0) {
        send_json_error(fd, 500, "Internal Server Error", "Failed creating captures dir");
        return;
    }

    FILE *fp = fopen(tmp, "wb");
    if (!fp) {
        send_json_error(fd, 500, "Internal Server Error", "Failed creating thumb file");
        return;
    }
    bool ok = (fwrite(body, 1, body_len, fp) == body_len) && (fflush(fp) == 0);
    if (fclose(fp) != 0) ok = false;
    if (!ok || rename(tmp, dst) != 0) {
        (void)remove(tmp);
        send_json_error(fd, 500, "Internal Server Error", "Failed saving thumb file");
        return;
    }

    if (strcmp(api_name, "__platinum__") != 0) {
        (void)db_set_trophy_capture(srv->db, app_id, api_name, NULL, thumb_file);
    }

    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", true);
    char url[512];
    snprintf(url, sizeof(url), "/api/media/%s/captures/%s", app_id, thumb_file);
    cJSON_AddStringToObject(res, "thumb_url", url);
    send_json_obj(fd, 200, "OK", res, false);
    cJSON_Delete(res);
}

static void handle_api_health(web_server_t *srv, int fd, bool head_only) {
    scanner_health_t health;
    scanner_result_t games;
    if (scanner_check_health(srv->cfg, &health, &games) != 0) {
        send_json_error(fd, 500, "Internal Server Error", "Health check failed");
        return;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "total_games_found", health.total_games_found);
    cJSON_AddNumberToObject(root, "games_with_schema", health.games_with_schema);
    cJSON_AddNumberToObject(root, "games_with_saves", health.games_with_saves);

    cJSON *roots = cJSON_AddArrayToObject(root, "roots");
    for (size_t i = 0; i < health.root_count; i++) {
        cJSON *ro = cJSON_CreateObject();
        cJSON_AddStringToObject(ro, "path", health.roots[i].root_path);
        cJSON_AddBoolToObject(ro, "exists", health.roots[i].exists);
        cJSON_AddNumberToObject(ro, "games_found", health.roots[i].games_found);
        cJSON_AddItemToArray(roots, ro);
    }

    cJSON *garr = cJSON_AddArrayToObject(root, "detected_games");
    for (size_t i = 0; i < games.count; i++) {
        cJSON *go = cJSON_CreateObject();
        cJSON_AddStringToObject(go, "app_id", games.games[i].app_id);
        cJSON_AddStringToObject(go, "title", games.games[i].title);
        cJSON_AddBoolToObject(go, "has_schema", games.games[i].has_schema);
        cJSON_AddBoolToObject(go, "has_save", games.games[i].has_save_file);
        cJSON_AddStringToObject(go, "steam_settings", games.games[i].steam_settings_dir);
        cJSON_AddStringToObject(go, "save_file", games.games[i].save_file_path);
        cJSON_AddItemToArray(garr, go);
    }

    scanner_result_free(&games);
    send_json_obj(fd, 200, "OK", root, head_only);
    cJSON_Delete(root);
}

static void handle_api_logs(int fd, bool head_only) {
    char *buf = malloc(65536u);
    if (!buf) {
        send_json_error(fd, 500, "Internal Server Error", "oom");
        return;
    }
    int n = logger_read_tail(buf, 65536u);
    if (n < 0) n = 0;
    send_simple_response(fd, 200, "OK", "text/plain; charset=utf-8", buf, (size_t)n, head_only);
    free(buf);
}

static void handle_api_install_sound(web_server_t *srv, int fd) {
    int updated = 0, backups = 0;
    if (notify_install_gbe_sound(&srv->paths, srv->cfg, &updated, &backups) != 0) {
        send_json_error(fd, 500, "Internal Server Error", "فشل نسخ صوت التروفي");
        return;
    }
    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", true);
    cJSON_AddNumberToObject(res, "updated_games", updated);
    cJSON_AddNumberToObject(res, "backups_created", backups);
    send_json_obj(fd, 200, "OK", res, false);
    cJSON_Delete(res);
}

static void handle_api_rescan(web_server_t *srv, int fd) {
    if (srv->watcher) {
        (void)watcher_rescan(srv->watcher);
        if (srv->capture) {
            capture_set_games_present(srv->capture,
                                      watcher_installed_games_count(srv->watcher) > 0);
        }
    }
    web_server_broadcast_json(srv, "{\"type\":\"refresh\"}");
    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", true);
    send_json_obj(fd, 200, "OK", res, false);
    cJSON_Delete(res);
}

static void handle_api_backup(web_server_t *srv, int fd, const char *query, bool head_only) {
    char mode[32] = "lite";
    (void)extract_query_param(query, "mode", mode, sizeof(mode));
    bool include_videos = (strcasecmp(mode, "full") == 0);

    pthread_mutex_lock(&srv->backup_lock);

    char tmp_zip[PLAYDEN_PATH_MAX];
    snprintf(tmp_zip, sizeof(tmp_zip), "%s/tmp_backup.zip", srv->paths.data_dir);

    if (web_server_create_backup_zip(srv, include_videos, tmp_zip) != 0) {
        pthread_mutex_unlock(&srv->backup_lock);
        send_json_error(fd, 500, "Internal Server Error", "فشل إنشاء ملف النسخة الاحتياطية");
        return;
    }

    const char *dl_name = include_videos
                              ? "playden-trophies-full.zip"
                              : "playden-trophies-lite.zip";
    serve_file_with_range(fd, tmp_zip, NULL, head_only, dl_name);
    (void)remove(tmp_zip);

    pthread_mutex_unlock(&srv->backup_lock);
}

/* Zero-OOM streaming receiver for POST /api/restore -> tmp_restore.zip on disk */
static void handle_api_restore_stream(web_server_t *srv, int fd,
                                      const uint8_t *initial_body, size_t initial_len,
                                      int64_t content_length) {
    if (content_length <= 0 || content_length > (int64_t)(4ULL * 1024ULL * 1024ULL * 1024ULL)) {
        send_json_error(fd, 400, "Bad Request", "حجم ملف النسخة الاحتياطية غير صالح");
        return;
    }

    /* Extend receive timeout for large full-video backup uploads */
    struct timeval tv;
    tv.tv_sec = 60;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    pthread_mutex_lock(&srv->backup_lock);

    char tmp_zip[PLAYDEN_PATH_MAX];
    snprintf(tmp_zip, sizeof(tmp_zip), "%s/tmp_restore.zip", srv->paths.data_dir);
    (void)remove(tmp_zip);

    FILE *fp = fopen(tmp_zip, "wb");
    if (!fp) {
        pthread_mutex_unlock(&srv->backup_lock);
        send_json_error(fd, 500, "Internal Server Error", "تعذّر فتح ملف الاستعادة المؤقت");
        return;
    }

    int64_t received = 0;
    bool io_ok = true;
    if (initial_len > 0) {
        size_t take = ((int64_t)initial_len > content_length)
                          ? (size_t)content_length
                          : initial_len;
        if (fwrite(initial_body, 1, take, fp) != take) io_ok = false;
        received += (int64_t)take;
    }

    uint8_t *buf = malloc(WEB_STREAM_CHUNK_BYTES);
    if (!buf) io_ok = false;

    while (io_ok && received < content_length) {
        size_t want = ((content_length - received) > (int64_t)WEB_STREAM_CHUNK_BYTES)
                          ? WEB_STREAM_CHUNK_BYTES
                          : (size_t)(content_length - received);
        ssize_t n = recv(fd, buf, want, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            io_ok = false;
            break;
        }
        if (n == 0) {
            io_ok = false;
            break;
        }
        if (fwrite(buf, 1, (size_t)n, fp) != (size_t)n) {
            io_ok = false;
            break;
        }
        received += (int64_t)n;
    }

    free(buf);
    if (fflush(fp) != 0) io_ok = false;
    if (fclose(fp) != 0) io_ok = false;

    if (!io_ok || received != content_length) {
        (void)remove(tmp_zip);
        pthread_mutex_unlock(&srv->backup_lock);
        send_json_error(fd, 400, "Bad Request", "انقطع رفع ملف النسخة الاحتياطية");
        return;
    }

    char err_msg[256] = "";
    int rc = web_server_restore_backup_zip(srv, tmp_zip, err_msg, sizeof(err_msg));
    (void)remove(tmp_zip);
    pthread_mutex_unlock(&srv->backup_lock);

    if (rc != 0) {
        send_json_error(fd, 400, "Bad Request", err_msg[0] ? err_msg : "فشلت الاستعادة");
        return;
    }

    web_server_broadcast_json(srv, "{\"type\":\"refresh\"}");
    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", true);
    send_json_obj(fd, 200, "OK", res, false);
    cJSON_Delete(res);
}

/* Parse /api/games/<app_id>/<action> into app_id & action */
static bool parse_game_action_route(const char *target, const char *expected_action,
                                    char *out_appid, size_t out_size) {
    if (!target || strncmp(target, "/api/games/", 11) != 0) return false;
    const char *p = target + 11;
    const char *slash = strchr(p, '/');
    if (!slash || strcmp(slash + 1, expected_action) != 0) return false;
    size_t alen = (size_t)(slash - p);
    if (alen == 0 || alen >= out_size) return false;
    memcpy(out_appid, p, alen);
    out_appid[alen] = '\0';
    return is_safe_token(out_appid) && strchr(out_appid, '.') == NULL;
}

static void send_schema_result_json(web_server_t *srv, int fd, const steam_schema_result_t *sr) {
    if (!sr->ok) {
        send_json_error(fd, 400, "Bad Request",
                        sr->error_msg[0] ? sr->error_msg : "تعذّر تفعيل وجلب التروفيز");
        return;
    }

    if (srv->watcher) {
        (void)watcher_rescan(srv->watcher);
        (void)watcher_poll_once(srv->watcher);
    }
    web_server_broadcast_json(srv, "{\"type\":\"refresh\"}");

    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", true);
    cJSON_AddStringToObject(res, "app_id", sr->app_id);
    cJSON_AddStringToObject(res, "title", sr->title);
    cJSON_AddNumberToObject(res, "trophies_count", sr->trophies_count);
    cJSON_AddNumberToObject(res, "icons_saved", sr->icons_saved);
    cJSON_AddBoolToObject(res, "written_to_game", sr->written_to_game);
    cJSON_AddBoolToObject(res, "schema_ready", sr->schema_ready);
    cJSON_AddStringToObject(res, "steam_settings_dir", sr->target_settings_dir);
    send_json_obj(fd, 200, "OK", res, false);
    cJSON_Delete(res);
}

/* Method A: POST /api/games/<app_id>/fetch-schema */
static void handle_api_game_fetch_schema(web_server_t *srv, int fd, const char *app_id,
                                         const char *body, size_t body_len) {
    char api_key_override[128] = "";
    bool save_key = false;
    if (body && body_len > 0) {
        cJSON *root = cJSON_ParseWithLength(body, body_len);
        if (root && cJSON_IsObject(root)) {
            const cJSON *k = cJSON_GetObjectItemCaseSensitive(root, "api_key");
            if (cJSON_IsString(k) && k->valuestring) {
                char tmp[128];
                snprintf(tmp, sizeof(tmp), "%s", k->valuestring);
                char *s = tmp;
                while (*s && isspace((unsigned char)*s)) s++;
                size_t slen = strlen(s);
                while (slen > 0 && isspace((unsigned char)s[slen - 1])) s[--slen] = '\0';
                snprintf(api_key_override, sizeof(api_key_override), "%s", s);
            }
            const cJSON *sk = cJSON_GetObjectItemCaseSensitive(root, "save_key");
            if (cJSON_IsBool(sk) && cJSON_IsTrue(sk)) {
                save_key = true;
            }
        }
        if (root) cJSON_Delete(root);
    }

    if (save_key && api_key_override[0] != '\0') {
        snprintf(srv->cfg->steam_api_key, sizeof(srv->cfg->steam_api_key), "%s", api_key_override);
        (void)config_save(srv->paths.config_path, srv->cfg);
    }

    /* Allow extra time while fetching schema + downloading trophy icons */
    struct timeval tv;
    tv.tv_sec = 90;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    pthread_mutex_lock(&srv->backup_lock);
    steam_schema_result_t sr;
    (void)steam_schema_fetch_from_steam(srv->db, &srv->paths, srv->cfg, app_id,
                                        api_key_override[0] ? api_key_override : NULL, &sr);
    pthread_mutex_unlock(&srv->backup_lock);

    send_schema_result_json(srv, fd, &sr);
}

/* Method B: Zero-OOM streaming POST /api/games/<app_id>/import-schema (.json or .zip) */
static void handle_api_game_import_schema_stream(web_server_t *srv, int fd, const char *app_id,
                                                 const uint8_t *initial_body, size_t initial_len,
                                                 int64_t content_length) {
    if (content_length <= 0 || content_length > (int64_t)(64ULL * 1024ULL * 1024ULL)) {
        send_json_error(fd, 400, "Bad Request", "حجم الملف المرفوع غير صالح (الحد الأقصى 64 ميجابايت)");
        return;
    }

    struct timeval tv;
    tv.tv_sec = 60;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    pthread_mutex_lock(&srv->backup_lock);

    char tmp_path[PLAYDEN_PATH_MAX];
    snprintf(tmp_path, sizeof(tmp_path), "%s/tmp_schema_import.bin", srv->paths.data_dir);
    (void)remove(tmp_path);

    FILE *fp = fopen(tmp_path, "wb");
    if (!fp) {
        pthread_mutex_unlock(&srv->backup_lock);
        send_json_error(fd, 500, "Internal Server Error", "تعذّر إنشاء ملف الاستيراد المؤقت");
        return;
    }

    int64_t received = 0;
    bool io_ok = true;
    if (initial_len > 0) {
        size_t take = ((int64_t)initial_len > content_length)
                          ? (size_t)content_length
                          : initial_len;
        if (fwrite(initial_body, 1, take, fp) != take) io_ok = false;
        received += (int64_t)take;
    }

    uint8_t *buf = malloc(WEB_STREAM_CHUNK_BYTES);
    if (!buf) io_ok = false;

    while (io_ok && received < content_length) {
        size_t want = ((content_length - received) > (int64_t)WEB_STREAM_CHUNK_BYTES)
                          ? WEB_STREAM_CHUNK_BYTES
                          : (size_t)(content_length - received);
        ssize_t n = recv(fd, buf, want, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            io_ok = false;
            break;
        }
        if (n == 0) {
            io_ok = false;
            break;
        }
        if (fwrite(buf, 1, (size_t)n, fp) != (size_t)n) {
            io_ok = false;
            break;
        }
        received += (int64_t)n;
    }

    free(buf);
    if (fflush(fp) != 0) io_ok = false;
    if (fclose(fp) != 0) io_ok = false;

    if (!io_ok || received != content_length) {
        (void)remove(tmp_path);
        pthread_mutex_unlock(&srv->backup_lock);
        send_json_error(fd, 400, "Bad Request", "انقطع رفع ملف التروفيز");
        return;
    }

    steam_schema_result_t sr;
    (void)steam_schema_import_file(srv->db, &srv->paths, srv->cfg, app_id, tmp_path, &sr);
    (void)remove(tmp_path);
    pthread_mutex_unlock(&srv->backup_lock);

    send_schema_result_json(srv, fd, &sr);
}

/* =========================================================================
 * Per-Connection HTTP Request Dispatcher (Detached Thread)
 * ========================================================================= */
static void handle_client_connection(web_server_t *srv, int fd) {
    struct timeval tv;
    tv.tv_sec = 15;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    /* Read HTTP request header (up to 16 KiB) */
    char req_buf[16384];
    size_t req_used = 0;
    char *hdr_end = NULL;

    while (req_used + 1 < sizeof(req_buf)) {
        ssize_t n = recv(fd, req_buf + req_used, sizeof(req_buf) - 1 - req_used, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (n == 0) return;
        req_used += (size_t)n;
        req_buf[req_used] = '\0';
        hdr_end = strstr(req_buf, "\r\n\r\n");
        if (hdr_end) break;
    }

    if (!hdr_end) {
        send_json_error(fd, 413, "Payload Too Large", "HTTP headers too large");
        return;
    }

    size_t hdr_bytes = (size_t)(hdr_end - req_buf) + 4u;
    size_t initial_body_len = req_used - hdr_bytes;
    const uint8_t *initial_body = (const uint8_t *)(req_buf + hdr_bytes);

    /* Parse request line: METHOD SP TARGET SP HTTP/1.x */
    char method[16] = "";
    char target[1024] = "";
    if (sscanf(req_buf, "%15s %1023s", method, target) != 2) {
        send_json_error(fd, 400, "Bad Request", "Malformed HTTP request line");
        return;
    }

    char *qmark = strchr(target, '?');
    const char *query = "";
    if (qmark) {
        *qmark = '\0';
        query = qmark + 1;
    }

    const char *headers = strstr(req_buf, "\r\n");
    headers = headers ? (headers + 2) : "";

    /* Check WebSocket upgrade on /ws */
    char upgrade_hdr[64] = "";
    if (strcmp(target, "/ws") == 0 &&
        find_header_value(headers, "Upgrade", upgrade_hdr, sizeof(upgrade_hdr)) &&
        strcasecmp(upgrade_hdr, "websocket") == 0) {
        handle_websocket(srv, fd, headers);
        return;
    }

    bool is_get = (strcmp(method, "GET") == 0);
    bool is_head = (strcmp(method, "HEAD") == 0);
    bool is_post = (strcmp(method, "POST") == 0);

    if (!is_get && !is_head && !is_post) {
        send_json_error(fd, 405, "Method Not Allowed", "Method not allowed");
        return;
    }

    char cl_hdr[64] = "";
    int64_t content_length = 0;
    if (find_header_value(headers, "Content-Length", cl_hdr, sizeof(cl_hdr))) {
        content_length = (int64_t)strtoll(cl_hdr, NULL, 10);
    }

    /* Streaming Zero-OOM endpoints handled directly before any body malloc */
    if (is_post && strcmp(target, "/api/restore") == 0) {
        handle_api_restore_stream(srv, fd, initial_body, initial_body_len, content_length);
        return;
    }
    char action_appid[64] = "";
    if (is_post && parse_game_action_route(target, "import-schema",
                                           action_appid, sizeof(action_appid))) {
        handle_api_game_import_schema_stream(srv, fd, action_appid,
                                             initial_body, initial_body_len, content_length);
        return;
    }

    /* For small POST bodies (config JSON, thumbnail JPEG <= 2 MiB), read into bounded buffer */
    uint8_t *body = NULL;
    size_t body_len = 0;
    if (is_post && content_length > 0) {
        if (content_length > 2 * 1024 * 1024) {
            send_json_error(fd, 413, "Payload Too Large", "Request body exceeds 2 MiB limit");
            return;
        }
        body = malloc((size_t)content_length + 1u);
        if (!body) {
            send_json_error(fd, 500, "Internal Server Error", "oom");
            return;
        }
        size_t take = (initial_body_len > (size_t)content_length)
                          ? (size_t)content_length
                          : initial_body_len;
        if (take > 0) memcpy(body, initial_body, take);
        body_len = take;
        while (body_len < (size_t)content_length) {
            ssize_t n = recv(fd, body + body_len, (size_t)content_length - body_len, 0);
            if (n < 0) {
                if (errno == EINTR) continue;
                free(body);
                return;
            }
            if (n == 0) break;
            body_len += (size_t)n;
        }
        body[body_len] = '\0';
    }

    /* Route API & static requests */
    if ((is_get || is_head) && strcmp(target, "/api/info") == 0) {
        handle_api_info(srv, fd, is_head);
    } else if ((is_get || is_head) && strcmp(target, "/api/profile") == 0) {
        handle_api_profile(srv, fd, is_head);
    } else if ((is_get || is_head) && strcmp(target, "/api/games") == 0) {
        handle_api_games_list(srv, fd, is_head);
    } else if (is_post && parse_game_action_route(target, "fetch-schema",
                                                  action_appid, sizeof(action_appid))) {
        handle_api_game_fetch_schema(srv, fd, action_appid, (const char *)body, body_len);
    } else if ((is_get || is_head) && strncmp(target, "/api/games/", 11) == 0) {
        handle_api_game_detail(srv, fd, target + 11, is_head);
    } else if ((is_get || is_head) && strncmp(target, "/api/media/", 11) == 0) {
        char full_path[PLAYDEN_PATH_MAX];
        if (!resolve_media_path(&srv->paths, target + 11, full_path, sizeof(full_path))) {
            send_json_error(fd, 403, "Forbidden", "Invalid or forbidden media path");
        } else {
            char range_hdr[128] = "";
            (void)find_header_value(headers, "Range", range_hdr, sizeof(range_hdr));
            serve_file_with_range(fd, full_path, range_hdr[0] ? range_hdr : NULL, is_head, NULL);
        }
    } else if ((is_get || is_head) && strcmp(target, "/api/config") == 0) {
        handle_api_config_get(srv, fd, is_head);
    } else if (is_post && strcmp(target, "/api/config") == 0) {
        handle_api_config_post(srv, fd, (const char *)body, body_len);
    } else if (is_post && strcmp(target, "/api/capture-thumb") == 0) {
        handle_api_capture_thumb(srv, fd, query, body, body_len);
    } else if ((is_get || is_head) && strcmp(target, "/api/health") == 0) {
        handle_api_health(srv, fd, is_head);
    } else if ((is_get || is_head) && strcmp(target, "/api/logs") == 0) {
        handle_api_logs(fd, is_head);
    } else if ((is_get || is_head) && strcmp(target, "/api/backup") == 0) {
        handle_api_backup(srv, fd, query, is_head);
    } else if (is_post && strcmp(target, "/api/install-sound") == 0) {
        handle_api_install_sound(srv, fd);
    } else if (is_post && strcmp(target, "/api/rescan") == 0) {
        handle_api_rescan(srv, fd);
    } else if (is_get || is_head) {
        /* Embedded SPA UI static assets */
        const embedded_asset_t *asset = embedded_asset_find(target);
        if (!asset && strchr(target + 1, '.') == NULL) {
            asset = embedded_asset_find("/index.html");
        }
        if (asset) {
            send_simple_response(fd, 200, "OK", asset->mime_type,
                                 asset->data, asset->size, is_head);
        } else {
            send_json_error(fd, 404, "Not Found", "Resource not found");
        }
    } else {
        send_json_error(fd, 404, "Not Found", "Endpoint not found");
    }

    free(body);
}

static void *client_worker_main(void *arg) {
    client_task_t *task = (client_task_t *)arg;
    web_server_t *srv = task->srv;
    int fd = task->client_fd;
    free(task);

    handle_client_connection(srv, fd);
    (void)shutdown(fd, SHUT_RDWR);
    close(fd);

    pthread_mutex_lock(&srv->conn_lock);
    if (srv->active_conns > 0) srv->active_conns--;
    pthread_mutex_unlock(&srv->conn_lock);
    return NULL;
}

static void *accept_loop_main(void *arg) {
    web_server_t *srv = (web_server_t *)arg;
    LOG_INFO("WEB", "HTTP/WebSocket server listening on port %u", (unsigned)srv->bound_port);

    while (srv->running) {
        struct sockaddr_in caddr;
        socklen_t clen = sizeof(caddr);
        int cfd = accept(srv->listen_fd, (struct sockaddr *)&caddr, &clen);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            if (!srv->running) break;
            usleep(20000u);
            continue;
        }

        pthread_mutex_lock(&srv->conn_lock);
        if (srv->active_conns >= WEB_MAX_CONCURRENT_CONNS) {
            pthread_mutex_unlock(&srv->conn_lock);
            send_json_error(cfd, 503, "Service Unavailable", "Too many concurrent connections");
            close(cfd);
            continue;
        }
        srv->active_conns++;
        pthread_mutex_unlock(&srv->conn_lock);

        client_task_t *task = malloc(sizeof(*task));
        if (!task) {
            close(cfd);
            pthread_mutex_lock(&srv->conn_lock);
            srv->active_conns--;
            pthread_mutex_unlock(&srv->conn_lock);
            continue;
        }
        task->srv = srv;
        task->client_fd = cfd;

        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        (void)pthread_attr_setstacksize(&attr, 512u * 1024u);

        pthread_t tid;
        if (pthread_create(&tid, &attr, client_worker_main, task) != 0) {
            free(task);
            close(cfd);
            pthread_mutex_lock(&srv->conn_lock);
            srv->active_conns--;
            pthread_mutex_unlock(&srv->conn_lock);
        }
        pthread_attr_destroy(&attr);
    }

    LOG_INFO("WEB", "HTTP accept loop stopped");
    return NULL;
}

/* =========================================================================
 * Public Lifecycle
 * ========================================================================= */
web_server_t *web_server_create(const web_server_opts_t *opts) {
    if (!opts || !opts->db || !opts->paths || !opts->cfg) return NULL;

    web_server_t *srv = calloc(1, sizeof(*srv));
    if (!srv) return NULL;

    srv->db = opts->db;
    srv->paths = *opts->paths;
    srv->cfg = opts->cfg;
    srv->watcher = opts->watcher;
    srv->capture = opts->capture;
    srv->requested_port = opts->port;
    srv->listen_fd = -1;

    for (int i = 0; i < WEB_MAX_WS_CLIENTS; i++) {
        srv->ws_fds[i] = -1;
    }

    if (pthread_mutex_init(&srv->conn_lock, NULL) != 0 ||
        pthread_mutex_init(&srv->ws_lock, NULL) != 0 ||
        pthread_mutex_init(&srv->backup_lock, NULL) != 0) {
        free(srv);
        return NULL;
    }

    return srv;
}

int web_server_start(web_server_t *srv) {
    if (!srv) return -1;
    if (srv->started) return 0;

    /* Ignore SIGPIPE so dropped browser sockets never kill the PS5 payload */
    signal(SIGPIPE, SIG_IGN);

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        LOG_ERROR("WEB", "socket() failed (errno=%d)", errno);
        return -1;
    }

    int opt = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(srv->requested_port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        LOG_ERROR("WEB", "bind(port=%u) failed (errno=%d)",
                  (unsigned)srv->requested_port, errno);
        close(fd);
        return -1;
    }

    if (listen(fd, 16) != 0) {
        LOG_ERROR("WEB", "listen() failed (errno=%d)", errno);
        close(fd);
        return -1;
    }

    struct sockaddr_in bound;
    socklen_t blen = sizeof(bound);
    if (getsockname(fd, (struct sockaddr *)&bound, &blen) == 0) {
        srv->bound_port = ntohs(bound.sin_port);
    } else {
        srv->bound_port = srv->requested_port;
    }

    srv->listen_fd = fd;
    srv->running = 1;

    if (pthread_create(&srv->accept_thread, NULL, accept_loop_main, srv) != 0) {
        srv->running = 0;
        close(fd);
        srv->listen_fd = -1;
        return -1;
    }

    srv->started = true;
    return 0;
}

void web_server_stop(web_server_t *srv) {
    if (!srv || !srv->started) return;

    srv->running = 0;
    if (srv->listen_fd >= 0) {
        (void)shutdown(srv->listen_fd, SHUT_RDWR);
        close(srv->listen_fd);
        srv->listen_fd = -1;
    }

    /* Wake and close active WebSocket clients */
    pthread_mutex_lock(&srv->ws_lock);
    for (int i = 0; i < WEB_MAX_WS_CLIENTS; i++) {
        if (srv->ws_fds[i] >= 0) {
            (void)shutdown(srv->ws_fds[i], SHUT_RDWR);
        }
    }
    pthread_mutex_unlock(&srv->ws_lock);

    (void)pthread_join(srv->accept_thread, NULL);

    /* Wait briefly for detached request workers to finish cleanly */
    for (int i = 0; i < 40; i++) {
        pthread_mutex_lock(&srv->conn_lock);
        int active = srv->active_conns;
        pthread_mutex_unlock(&srv->conn_lock);
        if (active == 0) break;
        usleep(50000u);
    }

    srv->started = false;
}

void web_server_destroy(web_server_t *srv) {
    if (!srv) return;
    web_server_stop(srv);
    pthread_mutex_destroy(&srv->backup_lock);
    pthread_mutex_destroy(&srv->ws_lock);
    pthread_mutex_destroy(&srv->conn_lock);
    free(srv);
}

uint16_t web_server_port(const web_server_t *srv) {
    return srv ? srv->bound_port : 0;
}
