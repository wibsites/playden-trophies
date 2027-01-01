#include "test_framework.h"

#include "archiver.h"
#include "capture_avcap.h"
#include "config.h"
#include "db.h"
#include "logger.h"
#include "scanner.h"
#include "steam_schema.h"
#include "watcher.h"
#include "web_server.h"

#include "cJSON.h"
#include "miniz.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    int status_code;
    char headers[4096];
    uint8_t *body;
    size_t body_len;
} http_resp_t;

static void http_resp_free(http_resp_t *r) {
    if (!r) return;
    free(r->body);
    memset(r, 0, sizeof(*r));
}

static int http_request(uint16_t port, const char *method, const char *path,
                        const char *extra_headers,
                        const uint8_t *req_body, size_t req_body_len,
                        http_resp_t *out) {
    memset(out, 0, sizeof(*out));
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }

    char req_hdr[2048];
    int hlen = snprintf(
        req_hdr, sizeof(req_hdr),
        "%s %s HTTP/1.1\r\n"
        "Host: 127.0.0.1:%u\r\n"
        "Content-Length: %zu\r\n"
        "%s"
        "Connection: close\r\n\r\n",
        method, path, (unsigned)port, req_body_len,
        extra_headers ? extra_headers : "");

    if (send(fd, req_hdr, (size_t)hlen, 0) != hlen) {
        close(fd);
        return -1;
    }
    if (req_body && req_body_len > 0) {
        size_t sent = 0;
        while (sent < req_body_len) {
            ssize_t n = send(fd, req_body + sent, req_body_len - sent, 0);
            if (n <= 0) {
                close(fd);
                return -1;
            }
            sent += (size_t)n;
        }
    }

    size_t cap = 65536u;
    size_t total = 0;
    uint8_t *raw = malloc(cap);
    if (!raw) {
        close(fd);
        return -1;
    }

    for (;;) {
        if (total + 8192u > cap) {
            cap *= 2u;
            uint8_t *grown = realloc(raw, cap);
            if (!grown) {
                free(raw);
                close(fd);
                return -1;
            }
            raw = grown;
        }
        ssize_t n = recv(fd, raw + total, cap - total - 1u, 0);
        if (n <= 0) break;
        total += (size_t)n;
    }
    close(fd);
    raw[total] = '\0';

    /* Find header/body separator */
    const char *sep = NULL;
    for (size_t i = 0; i + 3 < total; i++) {
        if (raw[i] == '\r' && raw[i + 1] == '\n' &&
            raw[i + 2] == '\r' && raw[i + 3] == '\n') {
            sep = (const char *)(raw + i);
            break;
        }
    }
    if (!sep) {
        free(raw);
        return -1;
    }

    size_t hdr_len = (size_t)(sep - (const char *)raw);
    size_t copy_hdr = (hdr_len >= sizeof(out->headers)) ? (sizeof(out->headers) - 1u) : hdr_len;
    memcpy(out->headers, raw, copy_hdr);
    out->headers[copy_hdr] = '\0';

    (void)sscanf(out->headers, "HTTP/1.%*d %d", &out->status_code);

    size_t body_off = hdr_len + 4u;
    out->body_len = total - body_off;
    out->body = malloc(out->body_len + 1u);
    if (!out->body) {
        free(raw);
        return -1;
    }
    if (out->body_len > 0) {
        memcpy(out->body, raw + body_off, out->body_len);
    }
    out->body[out->body_len] = '\0';
    free(raw);
    return 0;
}

static int rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return unlink(path);
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[PLAYDEN_PATH_MAX];
        snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        (void)rm_rf(child);
    }
    closedir(d);
    return rmdir(path);
}

static void make_sandbox(char *out, size_t out_size) {
    snprintf(out, out_size, "/tmp/playden_web_test_XXXXXX");
    if (!mkdtemp(out)) {
        snprintf(out, out_size, "./tests/tmp_g4_XXXXXX");
        (void)playden_mkdir_p("./tests", 0755);
        if (!mkdtemp(out)) exit(2);
    }
}

static int write_bytes(const char *path, const void *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    if (len > 0 && fwrite(data, 1, len, f) != len) {
        fclose(f);
        return -1;
    }
    return fclose(f);
}

/* =========================================================================
 * Test 1: HTTP Range 206 (Start, Middle, Open-End, Suffix), 416, HEAD,
 *         and Strict Path Traversal Blocking
 * ========================================================================= */
static void test_http_range_and_path_security(void) {
    char root[PLAYDEN_PATH_MAX];
    make_sandbox(root, sizeof(root));

    playden_paths_t paths;
    TEST_ASSERT_EQ_INT(0, playden_paths_init(&paths, root));
    TEST_ASSERT_EQ_INT(0, logger_init(paths.log_path, PLAYDEN_LOG_MAX_BYTES));

    playden_config_t cfg;
    config_set_defaults(&cfg);

    db_t db;
    TEST_ASSERT_EQ_INT(0, db_open(&db, paths.db_path));

    /* Create a 1024-byte deterministic MP4 payload at games/1001/captures/ACH_1.mp4 */
    char cap_dir[PLAYDEN_PATH_MAX];
    char mp4_path[PLAYDEN_PATH_MAX];
    snprintf(cap_dir, sizeof(cap_dir), "%s/1001/captures", paths.games_dir);
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(cap_dir, 0755));
    snprintf(mp4_path, sizeof(mp4_path), "%s/ACH_1.mp4", cap_dir);

    uint8_t payload[1024];
    for (int i = 0; i < 1024; i++) payload[i] = (uint8_t)((i * 7 + 13) & 0xFF);
    TEST_ASSERT_EQ_INT(0, write_bytes(mp4_path, payload, sizeof(payload)));

    web_server_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.db = &db;
    opts.paths = &paths;
    opts.cfg = &cfg;
    opts.port = 0; /* ephemeral port */

    web_server_t *srv = web_server_create(&opts);
    TEST_ASSERT(srv != NULL);
    TEST_ASSERT_EQ_INT(0, web_server_start(srv));
    uint16_t port = web_server_port(srv);
    TEST_ASSERT(port > 0);

    http_resp_t r;

    /* 1. HEAD request -> 200 OK, Accept-Ranges: bytes, Content-Length: 1024, empty body */
    TEST_ASSERT_EQ_INT(0, http_request(port, "HEAD", "/api/media/1001/captures/ACH_1.mp4",
                                       NULL, NULL, 0, &r));
    TEST_ASSERT_EQ_INT(200, r.status_code);
    TEST_ASSERT(strstr(r.headers, "Accept-Ranges: bytes") != NULL);
    TEST_ASSERT(strstr(r.headers, "Content-Length: 1024") != NULL);
    TEST_ASSERT_EQ_INT(0, (int)r.body_len);
    http_resp_free(&r);

    /* 2. Start Range: bytes=0-15 -> 206 Partial Content */
    TEST_ASSERT_EQ_INT(0, http_request(port, "GET", "/api/media/1001/captures/ACH_1.mp4",
                                       "Range: bytes=0-15\r\n", NULL, 0, &r));
    TEST_ASSERT_EQ_INT(206, r.status_code);
    TEST_ASSERT(strstr(r.headers, "Content-Range: bytes 0-15/1024") != NULL);
    TEST_ASSERT_EQ_INT(16, (int)r.body_len);
    TEST_ASSERT(memcmp(r.body, payload, 16) == 0);
    http_resp_free(&r);

    /* 3. Middle Range: bytes=100-199 -> 206 Partial Content */
    TEST_ASSERT_EQ_INT(0, http_request(port, "GET", "/api/media/1001/captures/ACH_1.mp4",
                                       "Range: bytes=100-199\r\n", NULL, 0, &r));
    TEST_ASSERT_EQ_INT(206, r.status_code);
    TEST_ASSERT(strstr(r.headers, "Content-Range: bytes 100-199/1024") != NULL);
    TEST_ASSERT_EQ_INT(100, (int)r.body_len);
    TEST_ASSERT(memcmp(r.body, payload + 100, 100) == 0);
    http_resp_free(&r);

    /* 4. Open-end Range: bytes=900- -> 206 Partial Content (bytes 900..1023 = 124 bytes) */
    TEST_ASSERT_EQ_INT(0, http_request(port, "GET", "/api/media/1001/captures/ACH_1.mp4",
                                       "Range: bytes=900-\r\n", NULL, 0, &r));
    TEST_ASSERT_EQ_INT(206, r.status_code);
    TEST_ASSERT(strstr(r.headers, "Content-Range: bytes 900-1023/1024") != NULL);
    TEST_ASSERT_EQ_INT(124, (int)r.body_len);
    TEST_ASSERT(memcmp(r.body, payload + 900, 124) == 0);
    http_resp_free(&r);

    /* 5. Suffix Range: bytes=-64 -> 206 Partial Content (last 64 bytes) */
    TEST_ASSERT_EQ_INT(0, http_request(port, "GET", "/api/media/1001/captures/ACH_1.mp4",
                                       "Range: bytes=-64\r\n", NULL, 0, &r));
    TEST_ASSERT_EQ_INT(206, r.status_code);
    TEST_ASSERT(strstr(r.headers, "Content-Range: bytes 960-1023/1024") != NULL);
    TEST_ASSERT_EQ_INT(64, (int)r.body_len);
    TEST_ASSERT(memcmp(r.body, payload + 960, 64) == 0);
    http_resp_free(&r);

    /* 6. Out-of-bounds Range: bytes=5000-6000 -> 416 Range Not Satisfiable */
    TEST_ASSERT_EQ_INT(0, http_request(port, "GET", "/api/media/1001/captures/ACH_1.mp4",
                                       "Range: bytes=5000-6000\r\n", NULL, 0, &r));
    TEST_ASSERT_EQ_INT(416, r.status_code);
    TEST_ASSERT(strstr(r.headers, "Content-Range: bytes */1024") != NULL);
    http_resp_free(&r);

    /* 7. Strict Path Traversal rejection (../, encoded %2e%2e, backslash) -> 403 */
    TEST_ASSERT_EQ_INT(0, http_request(port, "GET", "/api/media/1001/../../trophies.db",
                                       NULL, NULL, 0, &r));
    TEST_ASSERT_EQ_INT(403, r.status_code);
    http_resp_free(&r);

    TEST_ASSERT_EQ_INT(0, http_request(port, "GET", "/api/media/1001/%2e%2e/trophies.db",
                                       NULL, NULL, 0, &r));
    TEST_ASSERT_EQ_INT(403, r.status_code);
    http_resp_free(&r);

    TEST_ASSERT_EQ_INT(0, http_request(port, "GET", "/api/media/1001/captures\\ACH_1.mp4",
                                       NULL, NULL, 0, &r));
    TEST_ASSERT_EQ_INT(403, r.status_code);
    http_resp_free(&r);

    /* 8. GET /api/info & GET / (embedded SPA index.html) */
    TEST_ASSERT_EQ_INT(0, http_request(port, "GET", "/api/info", NULL, NULL, 0, &r));
    TEST_ASSERT_EQ_INT(200, r.status_code);
    cJSON *info = cJSON_Parse((const char *)r.body);
    TEST_ASSERT(info != NULL);
    TEST_ASSERT(cJSON_GetObjectItemCaseSensitive(info, "lan_ip") != NULL);
    TEST_ASSERT(cJSON_GetObjectItemCaseSensitive(info, "storage") != NULL);
    TEST_ASSERT(cJSON_GetObjectItemCaseSensitive(info, "capture") != NULL);
    cJSON_Delete(info);
    http_resp_free(&r);

    TEST_ASSERT_EQ_INT(0, http_request(port, "GET", "/", NULL, NULL, 0, &r));
    TEST_ASSERT_EQ_INT(200, r.status_code);
    TEST_ASSERT(strstr((const char *)r.body, "Playden Trophies") != NULL);
    http_resp_free(&r);

    web_server_destroy(srv);
    db_close(&db);
    logger_shutdown();
    (void)rm_rf(root);
}

/* =========================================================================
 * Test 2: Zero-OOM Backup (Lite & Full) -> Wipe Vault -> HTTP POST /api/restore
 *         + Zip Slip Rejection & Thumbnail Upload
 * ========================================================================= */
static void test_backup_restore_roundtrip_and_zip_slip_block(void) {
    char root[PLAYDEN_PATH_MAX];
    make_sandbox(root, sizeof(root));

    playden_paths_t paths;
    TEST_ASSERT_EQ_INT(0, playden_paths_init(&paths, root));
    TEST_ASSERT_EQ_INT(0, logger_init(paths.log_path, PLAYDEN_LOG_MAX_BYTES));

    playden_config_t cfg;
    config_set_defaults(&cfg);
    TEST_ASSERT_EQ_INT(0, config_save(paths.config_path, &cfg));
    TEST_ASSERT_EQ_INT(0, config_ensure_default_sound(&paths));

    db_t db;
    TEST_ASSERT_EQ_INT(0, db_open(&db, paths.db_path));

    /* Populate game, trophy, icon, cover, clip MP4 */
    TEST_ASSERT_EQ_INT(0, db_upsert_game(&db, "20260", "Desert Legends", "cover.png", "archived"));
    db_trophy_schema_t sch;
    memset(&sch, 0, sizeof(sch));
    snprintf(sch.api_name, sizeof(sch.api_name), "ACH_CROWN");
    snprintf(sch.name, sizeof(sch.name), "تاج الأسطورة");
    snprintf(sch.description, sizeof(sch.description), "أنهِ القصة كاملة");
    snprintf(sch.icon_unlocked, sizeof(sch.icon_unlocked), "crown.jpg");
    sch.rarity_pct = 9.5;
    TEST_ASSERT_EQ_INT(0, db_upsert_trophy_schema(&db, "20260", &sch, 1));
    TEST_ASSERT_EQ_INT(0, db_apply_unlock(&db, "20260", "ACH_CROWN", 1700005555, true, NULL));
    TEST_ASSERT_EQ_INT(0, db_set_trophy_capture(&db, "20260", "ACH_CROWN", "ACH_CROWN.mp4", NULL));

    char icons_dir[PLAYDEN_PATH_MAX], caps_dir[PLAYDEN_PATH_MAX], fpath[PLAYDEN_PATH_MAX];
    snprintf(icons_dir, sizeof(icons_dir), "%s/20260/icons", paths.games_dir);
    snprintf(caps_dir, sizeof(caps_dir), "%s/20260/captures", paths.games_dir);
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(icons_dir, 0755));
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(caps_dir, 0755));

    snprintf(fpath, sizeof(fpath), "%s/20260/cover.png", paths.games_dir);
    TEST_ASSERT_EQ_INT(0, write_bytes(fpath, "PNGCOVER20260", 13));
    snprintf(fpath, sizeof(fpath), "%s/crown.jpg", icons_dir);
    TEST_ASSERT_EQ_INT(0, write_bytes(fpath, "ICONCROWN", 9));
    snprintf(fpath, sizeof(fpath), "%s/ACH_CROWN.mp4", caps_dir);
    TEST_ASSERT_EQ_INT(0, write_bytes(fpath, "MP4VIDEOBYTES_FULL", 18));

    web_server_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.db = &db;
    opts.paths = &paths;
    opts.cfg = &cfg;
    opts.port = 0;

    web_server_t *srv = web_server_create(&opts);
    TEST_ASSERT(srv != NULL);
    TEST_ASSERT_EQ_INT(0, web_server_start(srv));
    uint16_t port = web_server_port(srv);

    /* Upload valid JPEG thumbnail via POST /api/capture-thumb */
    uint8_t fake_jpg[24] = { 0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F',
                             0, 1, 1, 0, 0, 1, 0, 1, 0, 0, 0xFF, 0xD9, 0, 0 };
    http_resp_t r;
    TEST_ASSERT_EQ_INT(0, http_request(port, "POST",
                                       "/api/capture-thumb?app_id=20260&api_name=ACH_CROWN",
                                       "Content-Type: image/jpeg\r\n",
                                       fake_jpg, sizeof(fake_jpg), &r));
    TEST_ASSERT_EQ_INT(200, r.status_code);
    http_resp_free(&r);

    /* 1. Download LITE backup (must include DB, cover, icon, JPG thumb, EXCLUDE .mp4!) */
    TEST_ASSERT_EQ_INT(0, http_request(port, "GET", "/api/backup?mode=lite", NULL, NULL, 0, &r));
    TEST_ASSERT_EQ_INT(200, r.status_code);
    TEST_ASSERT(r.body_len > 100);

    char lite_zip[PLAYDEN_PATH_MAX];
    snprintf(lite_zip, sizeof(lite_zip), "%s/downloaded_lite.zip", root);
    TEST_ASSERT_EQ_INT(0, write_bytes(lite_zip, r.body, r.body_len));
    http_resp_free(&r);

    mz_zip_archive zr;
    memset(&zr, 0, sizeof(zr));
    TEST_ASSERT(mz_zip_reader_init_file(&zr, lite_zip, 0));
    TEST_ASSERT(mz_zip_reader_locate_file(&zr, "trophies.db", NULL, 0) >= 0);
    TEST_ASSERT(mz_zip_reader_locate_file(&zr, "games/20260/icons/crown.jpg", NULL, 0) >= 0);
    TEST_ASSERT(mz_zip_reader_locate_file(&zr, "games/20260/captures/ACH_CROWN.jpg", NULL, 0) >= 0);
    TEST_ASSERT(mz_zip_reader_locate_file(&zr, "games/20260/captures/ACH_CROWN.mp4", NULL, 0) < 0);
    mz_zip_reader_end(&zr);

    /* 2. Download FULL backup (must include .mp4 video clip too!) */
    TEST_ASSERT_EQ_INT(0, http_request(port, "GET", "/api/backup?mode=full", NULL, NULL, 0, &r));
    TEST_ASSERT_EQ_INT(200, r.status_code);
    uint8_t *full_zip_bytes = malloc(r.body_len);
    size_t full_zip_len = r.body_len;
    TEST_ASSERT(full_zip_bytes != NULL);
    memcpy(full_zip_bytes, r.body, full_zip_len);
    http_resp_free(&r);

    char full_zip[PLAYDEN_PATH_MAX];
    snprintf(full_zip, sizeof(full_zip), "%s/downloaded_full.zip", root);
    TEST_ASSERT_EQ_INT(0, write_bytes(full_zip, full_zip_bytes, full_zip_len));

    memset(&zr, 0, sizeof(zr));
    TEST_ASSERT(mz_zip_reader_init_file(&zr, full_zip, 0));
    TEST_ASSERT(mz_zip_reader_locate_file(&zr, "games/20260/captures/ACH_CROWN.mp4", NULL, 0) >= 0);
    mz_zip_reader_end(&zr);

    /* 3. Wipe the vault completely (simulate fresh PS5 or deleted data) */
    db_close(&db);
    (void)remove(paths.db_path);
    (void)rm_rf(paths.games_dir);
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(paths.games_dir, 0755));
    TEST_ASSERT_EQ_INT(0, db_open(&db, paths.db_path));

    /* Confirm vault is currently empty */
    db_game_t check_g;
    TEST_ASSERT(db_get_game(&db, "20260", &check_g) != 0);

    /* 4. Restore FULL backup via streaming POST /api/restore */
    TEST_ASSERT_EQ_INT(0, http_request(port, "POST", "/api/restore",
                                       "Content-Type: application/zip\r\n",
                                       full_zip_bytes, full_zip_len, &r));
    TEST_ASSERT_EQ_INT(200, r.status_code);
    http_resp_free(&r);
    free(full_zip_bytes);

    /* Verify DB, Arabic trophy name, Platinum, icon, cover, JPG thumb, AND MP4 clip are all back! */
    TEST_ASSERT_EQ_INT(0, db_get_game(&db, "20260", &check_g));
    TEST_ASSERT_EQ_STR("Desert Legends", check_g.title);
    TEST_ASSERT_EQ_STR("archived", check_g.status);
    TEST_ASSERT_EQ_INT(1, check_g.platinum_unlocked);

    db_trophy_t check_t;
    TEST_ASSERT_EQ_INT(0, db_get_trophy(&db, "20260", "ACH_CROWN", &check_t));
    TEST_ASSERT_EQ_STR("تاج الأسطورة", check_t.name);
    TEST_ASSERT_EQ_STR("ACH_CROWN.mp4", check_t.clip_file);
    TEST_ASSERT_EQ_STR("ACH_CROWN.jpg", check_t.thumb_file);

    struct stat st;
    snprintf(fpath, sizeof(fpath), "%s/20260/icons/crown.jpg", paths.games_dir);
    TEST_ASSERT_EQ_INT(0, stat(fpath, &st));
    snprintf(fpath, sizeof(fpath), "%s/20260/captures/ACH_CROWN.mp4", paths.games_dir);
    TEST_ASSERT_EQ_INT(0, stat(fpath, &st));
    TEST_ASSERT_EQ_INT(18, (int)st.st_size);

    /* 5. Craft a malicious Zip Slip archive ("../evil.txt") and confirm HTTP 400 rejection! */
    char evil_zip[PLAYDEN_PATH_MAX];
    snprintf(evil_zip, sizeof(evil_zip), "%s/evil_zipslip.zip", root);
    mz_zip_archive zw;
    memset(&zw, 0, sizeof(zw));
    TEST_ASSERT(mz_zip_writer_init_file(&zw, evil_zip, 0));
    TEST_ASSERT(mz_zip_writer_add_mem(&zw, "../evil.txt", "pwned", 5, MZ_NO_COMPRESSION));
    TEST_ASSERT(mz_zip_writer_add_mem(&zw, "trophies.db", "not-sqlite", 10, MZ_NO_COMPRESSION));
    TEST_ASSERT(mz_zip_writer_finalize_archive(&zw));
    mz_zip_writer_end(&zw);

    FILE *ef = fopen(evil_zip, "rb");
    TEST_ASSERT(ef != NULL);
    fseek(ef, 0, SEEK_END);
    long elen = ftell(ef);
    fseek(ef, 0, SEEK_SET);
    uint8_t *ebytes = malloc((size_t)elen);
    TEST_ASSERT_EQ_INT((int)elen, (int)fread(ebytes, 1, (size_t)elen, ef));
    fclose(ef);

    TEST_ASSERT_EQ_INT(0, http_request(port, "POST", "/api/restore",
                                       "Content-Type: application/zip\r\n",
                                       ebytes, (size_t)elen, &r));
    TEST_ASSERT_EQ_INT(400, r.status_code);
    http_resp_free(&r);
    free(ebytes);

    /* Confirm live DB was NOT touched and ../evil.txt was NOT created */
    TEST_ASSERT_EQ_INT(0, db_get_game(&db, "20260", &check_g));
    snprintf(fpath, sizeof(fpath), "%s/../evil.txt", root);
    TEST_ASSERT(stat(fpath, &st) != 0);

    web_server_destroy(srv);
    db_close(&db);
    logger_shutdown();
    (void)rm_rf(root);
}

/* =========================================================================
 * Mock Steam Web API transport for offline deterministic CI testing
 * ========================================================================= */
static int mock_steam_http_get(const char *url,
                               uint8_t **out_body,
                               size_t *out_len,
                               int *out_http_status,
                               void *user_data) {
    (void)user_data;
    const char *resp = NULL;
    size_t rlen = 0;
    static const uint8_t k_fake_jpg[40] = {
        0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F',
        0, 1, 1, 0, 0, 1, 0, 1, 0, 0, 'P', 'T', 'V', 'I', 'C', 'O', 'N',
        1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0xFF, 0xD9
    };

    if (strstr(url, "GetSchemaForGame") && strstr(url, "l=arabic")) {
        /* Arabic response with one missing description to verify English fallback merge */
        resp =
            "{"
            "  \"game\": {"
            "    \"gameName\": \"Sons Of The Forest\","
            "    \"availableGameStats\": {"
            "      \"achievements\": ["
            "        {\"name\":\"ACH_GOLD\",\"displayName\":\"ناجي الجزيرة\",\"description\":\"أكمل القصة\",\"hidden\":0,"
            "         \"icon\":\"https://cdn.example/gold.jpg\",\"icongray\":\"https://cdn.example/gold_gray.jpg\"},"
            "        {\"name\":\"ACH_SILVER\",\"displayName\":\"باني الحصن\",\"description\":\"\",\"hidden\":0,"
            "         \"icon\":\"https://cdn.example/silver.jpg\",\"icongray\":\"https://cdn.example/silver_gray.jpg\"},"
            "        {\"name\":\"ACH_BRONZE\",\"displayName\":\"\",\"description\":\"\",\"hidden\":1,"
            "         \"icon\":\"https://cdn.example/bronze.jpg\",\"icongray\":\"https://cdn.example/bronze_gray.jpg\"}"
            "      ]"
            "    }"
            "  }"
            "}";
        rlen = strlen(resp);
    } else if (strstr(url, "GetSchemaForGame") && strstr(url, "l=english")) {
        resp =
            "{"
            "  \"game\": {"
            "    \"gameName\": \"Sons Of The Forest\","
            "    \"availableGameStats\": {"
            "      \"achievements\": ["
            "        {\"name\":\"ACH_GOLD\",\"displayName\":\"Island Survivor\",\"description\":\"Finish the story\",\"hidden\":0,"
            "         \"icon\":\"https://cdn.example/gold.jpg\",\"icongray\":\"https://cdn.example/gold_gray.jpg\"},"
            "        {\"name\":\"ACH_SILVER\",\"displayName\":\"Fort Builder\",\"description\":\"Build 100 walls\",\"hidden\":0,"
            "         \"icon\":\"https://cdn.example/silver.jpg\",\"icongray\":\"https://cdn.example/silver_gray.jpg\"},"
            "        {\"name\":\"ACH_BRONZE\",\"displayName\":\"First Campfire\",\"description\":\"Light a fire\",\"hidden\":1,"
            "         \"icon\":\"https://cdn.example/bronze.jpg\",\"icongray\":\"https://cdn.example/bronze_gray.jpg\"}"
            "      ]"
            "    }"
            "  }"
            "}";
        rlen = strlen(resp);
    } else if (strstr(url, "GetGlobalAchievementPercentagesForApp")) {
        resp =
            "{"
            "  \"achievementpercentages\": {"
            "    \"achievements\": ["
            "      {\"name\":\"ACH_GOLD\",\"percent\":\"8.4\"},"
            "      {\"name\":\"ACH_SILVER\",\"percent\":28.5},"
            "      {\"name\":\"ACH_BRONZE\",\"percent\":74.2}"
            "    ]"
            "  }"
            "}";
        rlen = strlen(resp);
    } else if (strstr(url, "https://cdn.example/")) {
        uint8_t *b = malloc(sizeof(k_fake_jpg));
        if (!b) return -1;
        memcpy(b, k_fake_jpg, sizeof(k_fake_jpg));
        *out_body = b;
        *out_len = sizeof(k_fake_jpg);
        *out_http_status = 200;
        return 0;
    } else {
        *out_http_status = 404;
        return 0;
    }

    uint8_t *b = malloc(rlen + 1u);
    if (!b) return -1;
    memcpy(b, resp, rlen + 1u);
    *out_body = b;
    *out_len = rlen;
    *out_http_status = 200;
    return 0;
}

/* =========================================================================
 * Test 3: Method A (Steam Fetch) + Method B (JSON & ZIP Import) +
 *         Playden Ownership/0644/.ptv-backup Safety + 0/0 -> Real Count
 * ========================================================================= */
static void test_schema_import_json_zip_steam_fetch_and_playden_safety(void) {
    char root[PLAYDEN_PATH_MAX];
    make_sandbox(root, sizeof(root));

    char data_dir[PLAYDEN_PATH_MAX];
    char games_root[PLAYDEN_PATH_MAX];
    char p[PLAYDEN_PATH_MAX];
    snprintf(data_dir, sizeof(data_dir), "%s/vault", root);
    snprintf(games_root, sizeof(games_root), "%s/playden-games", root);

    /* Two Playden games starting with NO achievements.json (0/0 trophies) */
    snprintf(p, sizeof(p), "%s/1326470/steam_settings", games_root);
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(p, 0755));
    snprintf(p, sizeof(p), "%s/1326470/steam_api64.dll", games_root);
    TEST_ASSERT_EQ_INT(0, write_bytes(p, (const uint8_t *)"dll", 3));
    snprintf(p, sizeof(p), "%s/1326470/steam_settings/steam_appid.txt", games_root);
    TEST_ASSERT_EQ_INT(0, write_bytes(p, (const uint8_t *)"1326470\n", 8));
    /* Put a pre-existing broken placeholder achievements.json to verify .ptv-backup/ */
    snprintf(p, sizeof(p), "%s/1326470/steam_settings/achievements.json", games_root);
    TEST_ASSERT_EQ_INT(0, write_bytes(p, (const uint8_t *)"[]", 2));

    snprintf(p, sizeof(p), "%s/620/steam_settings", games_root);
    TEST_ASSERT_EQ_INT(0, playden_mkdir_p(p, 0755));
    snprintf(p, sizeof(p), "%s/620/steam_api.dll", games_root);
    TEST_ASSERT_EQ_INT(0, write_bytes(p, (const uint8_t *)"dll", 3));
    snprintf(p, sizeof(p), "%s/620/steam_settings/steam_appid.txt", games_root);
    TEST_ASSERT_EQ_INT(0, write_bytes(p, (const uint8_t *)"620\n", 4));

    playden_paths_t paths;
    TEST_ASSERT_EQ_INT(0, playden_paths_init(&paths, data_dir));
    TEST_ASSERT_EQ_INT(0, logger_init(paths.log_path, PLAYDEN_LOG_MAX_BYTES));

    playden_config_t cfg;
    config_set_defaults(&cfg);
    cfg.scan_path_count = 1;
    snprintf(cfg.scan_paths[0], sizeof(cfg.scan_paths[0]), "%s", games_root);

    db_t db;
    TEST_ASSERT_EQ_INT(0, db_open(&db, paths.db_path));

    watcher_t watcher;
    TEST_ASSERT_EQ_INT(0, watcher_init(&watcher, &db, &paths, &cfg, NULL, NULL));
    TEST_ASSERT_EQ_INT(0, watcher_rescan(&watcher));

    web_server_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.db = &db;
    opts.paths = &paths;
    opts.cfg = &cfg;
    opts.watcher = &watcher;
    opts.port = 0;

    web_server_t *srv = web_server_create(&opts);
    TEST_ASSERT(srv != NULL);
    TEST_ASSERT_EQ_INT(0, web_server_start(srv));
    uint16_t port = web_server_port(srv);

    /* Confirm both games start at 0/0 with schema_ready=false */
    http_resp_t r;
    TEST_ASSERT_EQ_INT(0, http_request(port, "GET", "/api/games/1326470", NULL, NULL, 0, &r));
    TEST_ASSERT_EQ_INT(200, r.status_code);
    cJSON *j = cJSON_ParseWithLength((const char *)r.body, r.body_len);
    TEST_ASSERT(j != NULL);
    cJSON *jg = cJSON_GetObjectItemCaseSensitive(j, "game");
    TEST_ASSERT_EQ_INT(0, cJSON_GetObjectItemCaseSensitive(jg, "total_count")->valueint);
    TEST_ASSERT(!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(jg, "schema_ready")));
    cJSON_Delete(j);
    http_resp_free(&r);

    /* 1. Method B (JSON import): POST /api/games/1326470/import-schema */
    const char *manual_json =
        "["
        "  {\"name\":\"A1\",\"displayName\":{\"arabic\":\"البداية\",\"english\":\"Start\"},\"description\":\"ابدأ اللعب\",\"hidden\":0,\"unlock_percentage\":55.0},"
        "  {\"name\":\"A2\",\"displayName\":\"Master\",\"description\":\"Win\",\"hidden\":1,\"unlock_percentage\":5.0}"
        "]";
    TEST_ASSERT_EQ_INT(0, http_request(port, "POST", "/api/games/1326470/import-schema",
                                       "Content-Type: application/json\r\n",
                                       (const uint8_t *)manual_json, strlen(manual_json), &r));
    TEST_ASSERT_EQ_INT(200, r.status_code);
    j = cJSON_ParseWithLength((const char *)r.body, r.body_len);
    TEST_ASSERT(j != NULL);
    TEST_ASSERT_EQ_INT(2, cJSON_GetObjectItemCaseSensitive(j, "trophies_count")->valueint);
    TEST_ASSERT(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "written_to_game")));
    TEST_ASSERT(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "schema_ready")));
    cJSON_Delete(j);
    http_resp_free(&r);

    /* Verify Playden permission safety (0644, NOT 0777) AND .ptv-backup/achievements.json exists! */
    struct stat st;
    snprintf(p, sizeof(p), "%s/1326470/steam_settings/achievements.json", games_root);
    TEST_ASSERT_EQ_INT(0, lstat(p, &st));
    TEST_ASSERT_EQ_INT(0644, (int)(st.st_mode & 0777));
    snprintf(p, sizeof(p), "%s/1326470/steam_settings/.ptv-backup/achievements.json", games_root);
    TEST_ASSERT_EQ_INT(0, lstat(p, &st));
    TEST_ASSERT_EQ_INT(2, (int)st.st_size); /* Original "[]" backed up safely */

    /* 2. Method B (ZIP import with images/): POST /api/games/620/import-schema */
    char pack_zip[PLAYDEN_PATH_MAX];
    snprintf(pack_zip, sizeof(pack_zip), "%s/portal2_pack.zip", root);
    const char *p2_json =
        "["
        "  {\"name\":\"P2_WAKE\",\"displayName\":\"Wake Up Call\",\"description\":\"Survive manual override\","
        "   \"hidden\":0,\"icon\":\"images/wake.jpg\",\"icongray\":\"images/wake_gray.jpg\",\"unlock_percentage\":80.0},"
        "  {\"name\":\"P2_CAKE\",\"displayName\":\"Portal Master\",\"description\":\"Finish co-op\","
        "   \"hidden\":0,\"icon\":\"images/wake.jpg\",\"icongray\":\"images/wake_gray.jpg\",\"unlock_percentage\":11.2}"
        "]";
    mz_zip_archive zw;
    memset(&zw, 0, sizeof(zw));
    TEST_ASSERT(mz_zip_writer_init_file(&zw, pack_zip, 0));
    TEST_ASSERT(mz_zip_writer_add_mem(&zw, "steam_settings/achievements.json",
                                      p2_json, strlen(p2_json), MZ_NO_COMPRESSION));
    TEST_ASSERT(mz_zip_writer_add_mem(&zw, "steam_settings/images/wake.jpg",
                                      "JPGDATA1234567890", 17, MZ_NO_COMPRESSION));
    TEST_ASSERT(mz_zip_writer_add_mem(&zw, "steam_settings/images/wake_gray.jpg",
                                      "GRAYDATA123456789", 17, MZ_NO_COMPRESSION));
    TEST_ASSERT(mz_zip_writer_finalize_archive(&zw));
    mz_zip_writer_end(&zw);

    FILE *zf = fopen(pack_zip, "rb");
    TEST_ASSERT(zf != NULL);
    fseek(zf, 0, SEEK_END);
    long zlen = ftell(zf);
    fseek(zf, 0, SEEK_SET);
    uint8_t *zbytes = malloc((size_t)zlen);
    TEST_ASSERT_EQ_INT((int)zlen, (int)fread(zbytes, 1, (size_t)zlen, zf));
    fclose(zf);

    TEST_ASSERT_EQ_INT(0, http_request(port, "POST", "/api/games/620/import-schema",
                                       "Content-Type: application/zip\r\n",
                                       zbytes, (size_t)zlen, &r));
    free(zbytes);
    TEST_ASSERT_EQ_INT(200, r.status_code);
    j = cJSON_ParseWithLength((const char *)r.body, r.body_len);
    TEST_ASSERT(j != NULL);
    TEST_ASSERT_EQ_INT(2, cJSON_GetObjectItemCaseSensitive(j, "trophies_count")->valueint);
    TEST_ASSERT_EQ_INT(2, cJSON_GetObjectItemCaseSensitive(j, "icons_saved")->valueint);
    TEST_ASSERT(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "schema_ready")));
    cJSON_Delete(j);
    http_resp_free(&r);

    /* Confirm 620 counter updated from 0/0 to 0/2 and icons exist in BOTH vault and game dir (0644) */
    db_game_t g620;
    TEST_ASSERT_EQ_INT(0, db_get_game(&db, "620", &g620));
    TEST_ASSERT_EQ_INT(2, g620.total_count);
    snprintf(p, sizeof(p), "%s/620/icons/wake.jpg", paths.games_dir);
    TEST_ASSERT_EQ_INT(0, lstat(p, &st));
    snprintf(p, sizeof(p), "%s/620/steam_settings/images/wake.jpg", games_root);
    TEST_ASSERT_EQ_INT(0, lstat(p, &st));
    TEST_ASSERT_EQ_INT(0644, (int)(st.st_mode & 0777));

    /* Verify Zip Slip rejection on import-schema too */
    char bad_zip[PLAYDEN_PATH_MAX];
    snprintf(bad_zip, sizeof(bad_zip), "%s/bad_schema.zip", root);
    memset(&zw, 0, sizeof(zw));
    TEST_ASSERT(mz_zip_writer_init_file(&zw, bad_zip, 0));
    TEST_ASSERT(mz_zip_writer_add_mem(&zw, "../escape.json", p2_json, strlen(p2_json), MZ_NO_COMPRESSION));
    TEST_ASSERT(mz_zip_writer_finalize_archive(&zw));
    mz_zip_writer_end(&zw);
    zf = fopen(bad_zip, "rb");
    fseek(zf, 0, SEEK_END);
    zlen = ftell(zf);
    fseek(zf, 0, SEEK_SET);
    zbytes = malloc((size_t)zlen);
    TEST_ASSERT_EQ_INT((int)zlen, (int)fread(zbytes, 1, (size_t)zlen, zf));
    fclose(zf);
    TEST_ASSERT_EQ_INT(0, http_request(port, "POST", "/api/games/620/import-schema",
                                       "Content-Type: application/zip\r\n",
                                       zbytes, (size_t)zlen, &r));
    free(zbytes);
    TEST_ASSERT_EQ_INT(400, r.status_code);
    http_resp_free(&r);

    /* 3. Method A (Steam Web API fetch with mock hook): POST /api/games/1326470/fetch-schema */
    steam_schema_set_http_hook(mock_steam_http_get, NULL);
    const char *fetch_body = "{\"api_key\":\"TESTKEY123456789\",\"save_key\":true}";
    TEST_ASSERT_EQ_INT(0, http_request(port, "POST", "/api/games/1326470/fetch-schema",
                                       "Content-Type: application/json\r\n",
                                       (const uint8_t *)fetch_body, strlen(fetch_body), &r));
    steam_schema_set_http_hook(NULL, NULL);
    TEST_ASSERT_EQ_INT(200, r.status_code);
    j = cJSON_ParseWithLength((const char *)r.body, r.body_len);
    TEST_ASSERT(j != NULL);
    TEST_ASSERT_EQ_INT(3, cJSON_GetObjectItemCaseSensitive(j, "trophies_count")->valueint);
    TEST_ASSERT_EQ_INT(6, cJSON_GetObjectItemCaseSensitive(j, "icons_saved")->valueint);
    TEST_ASSERT_EQ_STR("Sons Of The Forest", cJSON_GetObjectItemCaseSensitive(j, "title")->valuestring);
    cJSON_Delete(j);
    http_resp_free(&r);

    /* Verify Arabic + English fallback merge, Gold/Silver/Bronze grades, and persisted key */
    db_trophy_t tg, ts, tb;
    TEST_ASSERT_EQ_INT(0, db_get_trophy(&db, "1326470", "ACH_GOLD", &tg));
    TEST_ASSERT_EQ_STR("ناجي الجزيرة", tg.name);
    TEST_ASSERT_EQ_INT(TROPHY_GRADE_GOLD, tg.grade);
    TEST_ASSERT_EQ_STR("gold.jpg", tg.icon_unlocked);

    TEST_ASSERT_EQ_INT(0, db_get_trophy(&db, "1326470", "ACH_SILVER", &ts));
    TEST_ASSERT_EQ_STR("باني الحصن", ts.name);
    TEST_ASSERT_EQ_STR("Build 100 walls", ts.description); /* Filled from English fallback! */
    TEST_ASSERT_EQ_INT(TROPHY_GRADE_SILVER, ts.grade);

    TEST_ASSERT_EQ_INT(0, db_get_trophy(&db, "1326470", "ACH_BRONZE", &tb));
    TEST_ASSERT_EQ_STR("First Campfire", tb.name); /* Filled from English fallback! */
    TEST_ASSERT_EQ_INT(TROPHY_GRADE_BRONZE, tb.grade);
    TEST_ASSERT_EQ_INT(1, tb.hidden);

    TEST_ASSERT_EQ_INT(0, http_request(port, "GET", "/api/config", NULL, NULL, 0, &r));
    TEST_ASSERT_EQ_INT(200, r.status_code);
    j = cJSON_ParseWithLength((const char *)r.body, r.body_len);
    TEST_ASSERT(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "has_steam_api_key")));
    cJSON_Delete(j);
    http_resp_free(&r);

    web_server_destroy(srv);
    watcher_destroy(&watcher);
    db_close(&db);
    logger_shutdown();
    (void)rm_rf(root);
}

int main(void) {
    RUN_TEST(test_http_range_and_path_security);
    RUN_TEST(test_backup_restore_roundtrip_and_zip_slip_block);
    RUN_TEST(test_schema_import_json_zip_steam_fetch_and_playden_safety);
    TEST_SUMMARY();
}
