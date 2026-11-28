#include "ps5st_http.h"
#include "ps5st_assets.h"
#include "ps5st_dt_meta.h"
#include "ps5st_dt_proto.h"
#include "ps5st_jobs.h"
#include "ps5st_json.h"
#include "ps5st_platform.h"
#include "ps5st_sfo.h"
#include "ps5st_store.h"

#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void send_http_bytes(int sock, const char *status, const char *ctype,
                            const char *body, size_t len) {
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 %s\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Cache-Control: no-store\r\n"
                        "Connection: close\r\n\r\n",
                        status, ctype, len);
    size_t sent = 0;
    while (sent < (size_t)hlen) {
        ssize_t w = send(sock, hdr + sent, (size_t)hlen - sent, 0);
        if (w <= 0) return;
        sent += (size_t)w;
    }
    sent = 0;
    while (sent < len) {
        ssize_t w = send(sock, body + sent, len - sent, 0);
        if (w <= 0) return;
        sent += (size_t)w;
    }
}

static void send_json_ok(int sock, const char *json) {
    send_http_bytes(sock, "200 OK", "application/json; charset=utf-8", json, strlen(json));
}

static void send_json_err(int sock, int code, const char *msg) {
    const char *st = (code == 404) ? "404 Not Found"
                   : (code == 409) ? "409 Conflict"
                   : "400 Bad Request";
    ps5st_sb_t sb;
    ps5st_sb_init(&sb, 256);
    ps5st_sb_append(&sb, "{\"detail\":");
    ps5st_sb_append_json_str(&sb, msg);
    ps5st_sb_append(&sb, "}");
    send_http_bytes(sock, st, "application/json; charset=utf-8", sb.data, sb.len);
    ps5st_sb_free(&sb);
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, char *dst, size_t cap) {
    size_t i = 0;
    while (*src && i + 1 < cap) {
        if (*src == '%' && isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2])) {
            dst[i++] = (char)((hex_val(src[1]) << 4) | hex_val(src[2]));
            src += 3;
        } else if (*src == '+') {
            dst[i++] = ' ';
            src++;
        } else {
            dst[i++] = *src++;
        }
    }
    dst[i] = '\0';
}

static int query_param(const char *query, const char *key, char *out, size_t cap) {
    out[0] = '\0';
    if (!query || !*query) return -1;
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t plen = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', plen);
        if (eq && (size_t)(eq - p) == klen && strncmp(p, key, klen) == 0) {
            size_t vlen = (size_t)(p + plen - (eq + 1));
            char *tmp = malloc(vlen + 1);
            if (!tmp) return -1;
            memcpy(tmp, eq + 1, vlen);
            tmp[vlen] = '\0';
            url_decode(tmp, out, cap);
            free(tmp);
            return 0;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return -1;
}

static int read_http_request(int sock, const char *initial, size_t initial_len,
                             char *method, size_t mcap,
                             char *path, size_t pcap, char *query, size_t qcap,
                             uint8_t **body_out, size_t *body_len) {
    *body_out = NULL;
    *body_len = 0;
    size_t hcap = 16384, hlen = 0;
    char *buf = malloc(hcap);
    if (!buf) return -1;

    if (initial && initial_len > 0) {
        size_t copy = initial_len < hcap - 1 ? initial_len : hcap - 1;
        memcpy(buf, initial, copy);
        hlen = copy;
        buf[hlen] = '\0';
    }

    char *hdr_end = strstr(buf, "\r\n\r\n");
    while (!hdr_end && hlen < hcap - 1) {
        ssize_t n = recv(sock, buf + hlen, hcap - 1 - hlen, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { free(buf); return -1; }
        hlen += (size_t)n;
        buf[hlen] = '\0';
        hdr_end = strstr(buf, "\r\n\r\n");
    }
    if (!hdr_end) { free(buf); return -1; }

    char *sp1 = strchr(buf, ' ');
    char *sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
    if (!sp1 || !sp2 || sp1 > hdr_end || sp2 > hdr_end) { free(buf); return -1; }

    size_t ml = (size_t)(sp1 - buf);
    if (ml >= mcap) ml = mcap - 1;
    memcpy(method, buf, ml);
    method[ml] = '\0';

    size_t ul = (size_t)(sp2 - (sp1 + 1));
    char *raw_url = malloc(ul + 1);
    if (!raw_url) { free(buf); return -1; }
    memcpy(raw_url, sp1 + 1, ul);
    raw_url[ul] = '\0';

    char *qmark = strchr(raw_url, '?');
    if (qmark) {
        *qmark = '\0';
        snprintf(query, qcap, "%s", qmark + 1);
    } else {
        query[0] = '\0';
    }
    snprintf(path, pcap, "%s", raw_url);
    free(raw_url);

    size_t clen = 0;
    *hdr_end = '\0';
    for (const char *p = buf; *p; p++) {
        if (strncasecmp(p, "Content-Length:", 15) == 0) {
            clen = (size_t)strtoull(p + 15, NULL, 10);
            break;
        }
        p = strchr(p, '\n');
        if (!p) break;
    }
    if (clen > 4 * 1024 * 1024) { free(buf); return -1; }

    if (clen > 0) {
        uint8_t *body = malloc(clen + 1);
        if (!body) { free(buf); return -1; }
        char *bstart = hdr_end + 4;
        size_t have = hlen - (size_t)(bstart - buf);
        if (have > clen) have = clen;
        if (have > 0) memcpy(body, bstart, have);
        while (have < clen) {
            ssize_t n = recv(sock, body + have, clen - have, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { free(body); free(buf); return -1; }
            have += (size_t)n;
        }
        body[clen] = '\0';
        *body_out = body;
        *body_len = clen;
    }
    free(buf);
    return 0;
}

void ps5st_http_handle_preloaded(int sock, const char *initial, size_t initial_len) {
    char method[16], path[512], query[512];
    uint8_t *body = NULL;
    size_t blen = 0;
    if (read_http_request(sock, initial, initial_len, method, sizeof(method), path, sizeof(path),
                          query, sizeof(query), &body, &blen) < 0) {
        free(body);
        return;
    }
    const char *body_str = body ? (const char *)body : "";
    char err[512] = {0};

    /* Static UI assets */
    if (strcmp(method, "GET") == 0 && (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)) {
        send_http_bytes(sock, "200 OK", "text/html; charset=utf-8",
                        (const char *)ps5st_asset_index_html, ps5st_asset_index_html_len);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/static/app.js") == 0) {
        send_http_bytes(sock, "200 OK", "application/javascript; charset=utf-8",
                        (const char *)ps5st_asset_app_js, ps5st_asset_app_js_len);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/static/style.css") == 0) {
        send_http_bytes(sock, "200 OK", "text/css; charset=utf-8",
                        (const char *)ps5st_asset_style_css, ps5st_asset_style_css_len);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/health") == 0) {
        ps5st_sb_t sb;
        ps5st_sb_init(&sb, 1024);
        ps5st_api_health_json(&sb);
        send_json_ok(sock, sb.data);
        ps5st_sb_free(&sb);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/config") == 0) {
        ps5st_config_t cfg;
        ps5st_config_load(ps5st_app_config_path(), &cfg);
        ps5st_sb_t sb;
        ps5st_sb_init(&sb, 1024);
        ps5st_config_to_json(&cfg, &sb);
        send_json_ok(sock, sb.data);
        ps5st_sb_free(&sb);
    } else if (strcmp(method, "PUT") == 0 && strcmp(path, "/api/config") == 0) {
        ps5st_config_t cfg;
        if (ps5st_config_from_json(body_str, &cfg, err, sizeof(err)) < 0 ||
            ps5st_config_save(ps5st_app_config_path(), &cfg) < 0) {
            send_json_err(sock, 400, err[0] ? err : "Invalid config");
        } else {
            ps5st_sb_t sb;
            ps5st_sb_init(&sb, 1024);
            ps5st_config_to_json(&cfg, &sb);
            send_json_ok(sock, sb.data);
            ps5st_sb_free(&sb);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/game-pairs") == 0) {
        ps5st_game_pair_t gp;
        if (ps5st_config_add_pair(ps5st_app_config_path(), body_str, &gp, err, sizeof(err)) < 0) {
            send_json_err(sock, 400, err);
        } else {
            ps5st_sb_t sb;
            ps5st_sb_init(&sb, 256);
            ps5st_pair_to_json(&gp, &sb);
            send_json_ok(sock, sb.data);
            ps5st_sb_free(&sb);
        }
    } else if (strcmp(method, "DELETE") == 0 && strncmp(path, "/api/game-pairs/", 16) == 0) {
        const char *pid = path + 16;
        if (ps5st_config_delete_pair(ps5st_app_config_path(), pid) < 0) {
            send_json_err(sock, 404, "Game pair not found");
        } else {
            ps5st_sb_t sb;
            ps5st_sb_init(&sb, 128);
            ps5st_sb_append(&sb, "{\"deleted\":");
            ps5st_sb_append_json_str(&sb, pid);
            ps5st_sb_append(&sb, "}");
            send_json_ok(sock, sb.data);
            ps5st_sb_free(&sb);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/discover") == 0) {
        ps5st_discovered_console_t list[16];
        int n = ps5st_dt_discover(2500, 1006, list, 16);
        ps5st_sb_t sb;
        ps5st_sb_init(&sb, 512);
        ps5st_sb_append(&sb, "{\"consoles\":[");
        for (int i = 0; i < n; i++) {
            if (i > 0) ps5st_sb_append(&sb, ",");
            ps5st_sb_append(&sb, "{\"host\":");
            ps5st_sb_append_json_str(&sb, list[i].host);
            ps5st_sb_append(&sb, ",\"name\":");
            ps5st_sb_append_json_str(&sb, list[i].name);
            ps5st_sb_append(&sb, ",\"type\":");
            ps5st_sb_append_json_str(&sb, list[i].type);
            ps5st_sb_append(&sb, ",\"host_id\":");
            ps5st_sb_append_json_str(&sb, list[i].host_id);
            ps5st_sb_append(&sb, ",\"firmware\":");
            ps5st_sb_append_json_str(&sb, list[i].firmware);
            ps5st_sb_append(&sb, ",\"request_port\":");
            ps5st_sb_append_json_str(&sb, list[i].request_port);
            ps5st_sb_append(&sb, "}");
        }
        ps5st_sb_append(&sb, "]}");
        send_json_ok(sock, sb.data);
        ps5st_sb_free(&sb);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/modded/users") == 0) {
        ps5st_sb_t sb;
        ps5st_sb_init(&sb, 1024);
        ps5st_api_modded_users_json(&sb);
        send_json_ok(sock, sb.data);
        ps5st_sb_free(&sb);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/modded/saves") == 0) {
        ps5st_sb_t sb;
        ps5st_sb_init(&sb, 1024);
        ps5st_api_modded_saves_json(&sb);
        send_json_ok(sock, sb.data);
        ps5st_sb_free(&sb);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/stock/saves") == 0) {
        ps5st_stock_inv_t inv;
        ps5st_stock_read_inventory(ps5st_app_stock_dir(), &inv);
        ps5st_sb_t sb;
        ps5st_sb_init(&sb, 1024);
        ps5st_stock_inv_to_json(&inv, &sb);
        ps5st_stock_inv_free(&inv);
        send_json_ok(sock, sb.data);
        ps5st_sb_free(&sb);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/games") == 0) {
        ps5st_sb_t sb;
        ps5st_sb_init(&sb, 2048);
        ps5st_api_games_json(&sb);
        send_json_ok(sock, sb.data);
        ps5st_sb_free(&sb);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/detect-account-id/sfo") == 0) {
        if (!body || blen == 0) {
            send_json_err(sock, 400, "Empty param.sfo upload");
        } else {
            ps5st_sfo_info_t info;
            if (ps5st_sfo_parse(body, blen, &info, err, sizeof(err)) < 0) {
                send_json_err(sock, 400, err);
            } else {
                ps5st_sb_t sb;
                ps5st_sb_init(&sb, 256);
                ps5st_sb_append(&sb, "{\"accounts\":[");
                if (info.account_id_canonical[0] &&
                    strcmp(info.account_id_canonical, "0000000000000000") != 0) {
                    uint64_t dec = 0;
                    ps5st_hex16_to_u64(info.account_id_canonical, &dec);
                    ps5st_sb_append(&sb, "{\"account_id_hex\":");
                    ps5st_sb_append_json_str(&sb, info.account_id_canonical);
                    ps5st_sb_appendf(&sb, ",\"decimal\":\"%llu\",\"title_id\":", (unsigned long long)dec);
                    ps5st_sb_append_json_str(&sb, info.title_id);
                    ps5st_sb_append(&sb, ",\"source\":\"uploaded param.sfo\"}");
                }
                ps5st_sb_append(&sb, "]}");
                send_json_ok(sock, sb.data);
                ps5st_sb_free(&sb);
            }
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/detect-account-id/path") == 0) {
        char scan_path[1024] = {0};
        if (ps5st_jget_str(body_str, "path", scan_path, sizeof(scan_path)) < 0 || !scan_path[0]) {
            send_json_err(sock, 400, "path is required");
        } else {
            ps5st_sb_t sb;
            ps5st_sb_init(&sb, 512);
            if (ps5st_detect_accounts_json(scan_path, &sb, err, sizeof(err)) < 0) {
                send_json_err(sock, 404, err);
            } else {
                send_json_ok(sock, sb.data);
            }
            ps5st_sb_free(&sb);
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/titles/search") == 0) {
        char q[256] = {0}, lstr[16] = {0};
        query_param(query, "q", q, sizeof(q));
        int lim = 25;
        if (query_param(query, "limit", lstr, sizeof(lstr)) == 0 && atoi(lstr) > 0) lim = atoi(lstr);
        ps5st_sb_t sb;
        ps5st_sb_init(&sb, 1024);
        ps5st_titles_search_json(ps5st_app_titles_db_path(), q, lim, &sb);
        send_json_ok(sock, sb.data);
        ps5st_sb_free(&sb);
    } else if (strcmp(method, "GET") == 0 && strncmp(path, "/api/titles/", 12) == 0 &&
               strlen(path) > 21 && strcmp(path + strlen(path) - 9, "/siblings") == 0) {
        char tid[32] = {0};
        size_t tlen = strlen(path) - 12 - 9;
        if (tlen >= sizeof(tid)) tlen = sizeof(tid) - 1;
        memcpy(tid, path + 12, tlen);
        ps5st_sb_t sb;
        ps5st_sb_init(&sb, 1024);
        ps5st_titles_siblings_json(ps5st_app_titles_db_path(), tid, &sb);
        send_json_ok(sock, sb.data);
        ps5st_sb_free(&sb);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/jobs/sync-stock") == 0) {
        char jid[32];
        int rc = ps5st_job_start_sync_stock(jid, err, sizeof(err));
        if (rc == -2) send_json_err(sock, 409, err);
        else if (rc < 0) send_json_err(sock, 400, err);
        else {
            char resp[64];
            snprintf(resp, sizeof(resp), "{\"job_id\":\"%s\"}", jid);
            send_json_ok(sock, resp);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/jobs/pair-stock") == 0) {
        char jid[32];
        int rc = ps5st_job_start_pair_stock(body_str, jid, err, sizeof(err));
        if (rc == -2) send_json_err(sock, 409, err);
        else if (rc < 0) send_json_err(sock, 400, err);
        else {
            char resp[64];
            snprintf(resp, sizeof(resp), "{\"job_id\":\"%s\"}", jid);
            send_json_ok(sock, resp);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/jobs/stock-browse-transfer") == 0) {
        char jid[32];
        int rc = ps5st_job_start_stock_browse_transfer(jid, err, sizeof(err));
        if (rc == -2) send_json_err(sock, 409, err);
        else if (rc < 0) send_json_err(sock, 400, err);
        else {
            char resp[64];
            snprintf(resp, sizeof(resp), "{\"job_id\":\"%s\"}", jid);
            send_json_ok(sock, resp);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/jobs/transfer") == 0) {
        char jid[32];
        int rc = ps5st_job_start_transfer(body_str, jid, err, sizeof(err));
        if (rc == -2) send_json_err(sock, 409, err);
        else if (rc < 0) send_json_err(sock, 400, err);
        else {
            char resp[64];
            snprintf(resp, sizeof(resp), "{\"job_id\":\"%s\"}", jid);
            send_json_ok(sock, resp);
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/jobs/revert") == 0) {
        char jid[32];
        int rc = ps5st_job_start_revert(body_str, jid, err, sizeof(err));
        if (rc == -2) send_json_err(sock, 409, err);
        else if (rc < 0) send_json_err(sock, 404, err);
        else {
            char resp[64];
            snprintf(resp, sizeof(resp), "{\"job_id\":\"%s\"}", jid);
            send_json_ok(sock, resp);
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/jobs/active") == 0) {
        ps5st_sb_t sb;
        ps5st_sb_init(&sb, 256);
        ps5st_api_active_job_json(&sb);
        send_json_ok(sock, sb.data);
        ps5st_sb_free(&sb);
    } else if (strncmp(path, "/api/jobs/", 10) == 0) {
        const char *rest = path + 10;
        const char *slash = strchr(rest, '/');
        if (!slash) {
            send_json_err(sock, 404, "Not found");
        } else {
            char jid[64] = {0};
            size_t jl = (size_t)(slash - rest);
            if (jl >= sizeof(jid)) jl = sizeof(jid) - 1;
            memcpy(jid, rest, jl);
            if (strcmp(method, "GET") == 0 && strcmp(slash, "/events") == 0) {
                int nodelay = 1;
                setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
                ps5st_job_stream_sse(sock, jid);
            } else if (strcmp(method, "POST") == 0 && strcmp(slash, "/select") == 0) {
                if (ps5st_job_select_entry(jid, body_str, err, sizeof(err)) < 0) {
                    send_json_err(sock, 404, err[0] ? err : "Active waiting job not found");
                } else {
                    int64_t eid = 0;
                    ps5st_jget_i64(body_str, "entry_id", &eid);
                    char resp[64];
                    snprintf(resp, sizeof(resp), "{\"selected\":%lld}", (long long)eid);
                    send_json_ok(sock, resp);
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(slash, "/cancel") == 0) {
                if (ps5st_job_cancel(jid) < 0) send_json_err(sock, 404, "Active job not found");
                else {
                    char resp[96];
                    snprintf(resp, sizeof(resp), "{\"canceled\":\"%s\"}", jid);
                    send_json_ok(sock, resp);
                }
            } else if (strcmp(method, "POST") == 0 && strcmp(slash, "/retry") == 0) {
                if (ps5st_job_retry(jid) < 0) send_json_err(sock, 404, "Active job not found");
                else {
                    char resp[96];
                    snprintf(resp, sizeof(resp), "{\"retried\":\"%s\"}", jid);
                    send_json_ok(sock, resp);
                }
            } else {
                send_json_err(sock, 404, "Not found");
            }
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/backups") == 0) {
        ps5st_sb_t sb;
        ps5st_sb_init(&sb, 1024);
        ps5st_backup_list_json(ps5st_app_backups_dir(), &sb);
        send_json_ok(sock, sb.data);
        ps5st_sb_free(&sb);
    } else if (strcmp(method, "POST") == 0 && strncmp(path, "/api/backups/", 13) == 0 &&
               strlen(path) > 21 && strcmp(path + strlen(path) - 8, "/confirm") == 0) {
        char bid[128] = {0};
        size_t bl = strlen(path) - 13 - 8;
        if (bl >= sizeof(bid)) bl = sizeof(bid) - 1;
        memcpy(bid, path + 13, bl);
        ps5st_config_t cfg;
        ps5st_config_load(ps5st_app_config_path(), &cfg);
        ps5st_sb_t sb;
        ps5st_sb_init(&sb, 256);
        int rc = ps5st_backup_confirm(ps5st_app_backups_dir(), bid, cfg.keep_last_confirmed,
                                      &sb, err, sizeof(err));
        if (rc == -1) send_json_err(sock, 404, err);
        else if (rc < 0) send_json_err(sock, 400, err);
        else send_json_ok(sock, sb.data);
        ps5st_sb_free(&sb);
    } else if (strcmp(method, "DELETE") == 0 && strncmp(path, "/api/backups/", 13) == 0) {
        const char *bid = path + 13;
        if (ps5st_backup_delete(ps5st_app_backups_dir(), bid) < 0) {
            send_json_err(sock, 404, "Backup bundle not found");
        } else {
            ps5st_sb_t sb;
            ps5st_sb_init(&sb, 128);
            ps5st_sb_append(&sb, "{\"deleted\":");
            ps5st_sb_append_json_str(&sb, bid);
            ps5st_sb_append(&sb, "}");
            send_json_ok(sock, sb.data);
            ps5st_sb_free(&sb);
        }
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/log") == 0) {
        char *lbuf = malloc(32768);
        if (lbuf) {
            size_t llen = ps5st_plat_get_log(lbuf, 32768);
            send_http_bytes(sock, "200 OK", "text/plain; charset=utf-8", lbuf, llen);
            free(lbuf);
        } else {
            send_json_err(sock, 500, "Out of memory");
        }
    } else {
        send_json_err(sock, 404, "Endpoint not found");
    }

    free(body);
}

void ps5st_http_handle(int sock) {
    ps5st_http_handle_preloaded(sock, NULL, 0);
}
