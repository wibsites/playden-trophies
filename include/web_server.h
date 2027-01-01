#ifndef PLAYDEN_WEB_SERVER_H
#define PLAYDEN_WEB_SERVER_H

#include "capture_avcap.h"
#include "config.h"
#include "db.h"
#include "playden_trophies.h"
#include "watcher.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WEB_MAX_CONCURRENT_CONNS 16
#define WEB_MAX_WS_CLIENTS       8
#define WEB_STREAM_CHUNK_BYTES   65536u /* 64 KiB Zero-OOM streaming chunks */

typedef struct web_server web_server_t;

typedef struct {
    db_t *db;
    const playden_paths_t *paths;
    playden_config_t *cfg;
    watcher_t *watcher;     /* optional (may be NULL in isolated tests) */
    capture_ctx_t *capture; /* optional (may be NULL in isolated tests) */
    uint16_t port;          /* 8190 in production; 0 = ephemeral OS port for tests */
} web_server_opts_t;

/* Create, start, stop, and destroy the embedded HTTP/1.1 + Range + WebSocket server */
web_server_t *web_server_create(const web_server_opts_t *opts);
int web_server_start(web_server_t *srv);
void web_server_stop(web_server_t *srv);
void web_server_destroy(web_server_t *srv);

/* Returns the actual bound TCP port (useful when port=0 in unit tests) */
uint16_t web_server_port(const web_server_t *srv);

/* Broadcast a UTF-8 JSON text message to all connected RFC 6455 WebSocket clients */
void web_server_broadcast_json(web_server_t *srv, const char *json_text);

/* Detect real local LAN IPv4 via getifaddrs() (skips 127.0.0.1; falls back to 127.0.0.1) */
void web_server_detect_lan_ip(char *out_ip, size_t out_size);

/* Direct disk-streamed Backup & Restore helpers (also exposed for unit tests) */
int web_server_create_backup_zip(web_server_t *srv, bool include_videos,
                                 const char *dst_zip_path);
int web_server_restore_backup_zip(web_server_t *srv, const char *src_zip_path,
                                  char *err_buf, size_t err_size);

#ifdef __cplusplus
}
#endif

#endif /* PLAYDEN_WEB_SERVER_H */
