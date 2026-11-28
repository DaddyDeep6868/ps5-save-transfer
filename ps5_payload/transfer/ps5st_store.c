#include "ps5st_store.h"
#include "ps5st_assets.h"
#include "ps5st_crypto.h"
#include "ps5st_platform.h"
#include "ps5st_sfo.h"
#include "miniz_tinfl.h"
#include "sqlite3.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t g_cfg_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_bkp_mtx = PTHREAD_MUTEX_INITIALIZER;

static void iso_now_utc(char *out, size_t cap) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    gmtime_r(&ts.tv_sec, &tm);
    snprintf(out, cap, "%04d-%02d-%02dT%02d:%02d:%02d.%06ld+00:00",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000L);
}

static void stamp_now_utc(char *out, size_t cap) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    gmtime_r(&ts.tv_sec, &tm);
    snprintf(out, cap, "%04d%02d%02d-%02d%02d%02d-%03ld",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000L);
}

void ps5st_config_defaults(ps5st_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    snprintf(cfg->modded.ip, sizeof(cfg->modded.ip), "127.0.0.1");
    cfg->modded.savemgr_port = 8082;
    cfg->modded.loader_port = 9021;
    cfg->modded.ppr_port = 9022;
    cfg->modded.save_port = 9023;
    cfg->keep_last_confirmed = 1;
    snprintf(cfg->upload_display_name, sizeof(cfg->upload_display_name), "PS5SaveTransfer");

    cfg->pair_count = 1;
    snprintf(cfg->pairs[0].id, sizeof(cfg->pairs[0].id), "default-1");
    snprintf(cfg->pairs[0].label, sizeof(cfg->pairs[0].label), "PPSA01547 <-> PPSA38500");
    snprintf(cfg->pairs[0].stock_title_id, sizeof(cfg->pairs[0].stock_title_id), "PPSA01547");
    snprintf(cfg->pairs[0].modded_title_id, sizeof(cfg->pairs[0].modded_title_id), "PPSA38500");
}

void ps5st_pair_to_json(const ps5st_game_pair_t *p, ps5st_sb_t *sb) {
    ps5st_sb_append(sb, "{\"id\":");
    ps5st_sb_append_json_str(sb, p->id);
    ps5st_sb_append(sb, ",\"label\":");
    ps5st_sb_append_json_str(sb, p->label);
    ps5st_sb_append(sb, ",\"stock_title_id\":");
    ps5st_sb_append_json_str(sb, p->stock_title_id);
    ps5st_sb_append(sb, ",\"modded_title_id\":");
    ps5st_sb_append_json_str(sb, p->modded_title_id);
    ps5st_sb_append(sb, "}");
}

void ps5st_config_to_json(const ps5st_config_t *cfg, ps5st_sb_t *sb) {
    ps5st_sb_append(sb, "{\"stock\":{\"ip\":");
    ps5st_sb_append_json_str(sb, cfg->stock.ip);
    ps5st_sb_append(sb, ",\"host_id\":");
    ps5st_sb_append_json_str(sb, cfg->stock.host_id);
    ps5st_sb_append(sb, ",\"name\":");
    ps5st_sb_append_json_str(sb, cfg->stock.name);
    ps5st_sb_append(sb, ",\"firmware\":");
    ps5st_sb_append_json_str(sb, cfg->stock.firmware);
    ps5st_sb_append(sb, ",\"account_id_hex\":");
    ps5st_sb_append_json_str(sb, cfg->stock.account_id_hex);
    ps5st_sb_append(sb, ",\"user_id_hex\":");
    ps5st_sb_append_json_str(sb, cfg->stock.user_id_hex);
    ps5st_sb_appendf(sb, ",\"hardware_id\":%d},\"modded\":{\"ip\":", cfg->stock.hardware_id);
    ps5st_sb_append_json_str(sb, cfg->modded.ip);
    ps5st_sb_appendf(sb, ",\"savemgr_port\":%d,\"loader_port\":%d,\"ppr_port\":%d,\"save_port\":%d,\"account_id_hex\":",
                     cfg->modded.savemgr_port, cfg->modded.loader_port,
                     cfg->modded.ppr_port, cfg->modded.save_port);
    ps5st_sb_append_json_str(sb, cfg->modded.account_id_hex);
    ps5st_sb_append(sb, ",\"user_id_hex\":");
    ps5st_sb_append_json_str(sb, cfg->modded.user_id_hex);
    ps5st_sb_append(sb, "},\"game_pairs\":[");
    for (int i = 0; i < cfg->pair_count; i++) {
        if (i > 0) ps5st_sb_append(sb, ",");
        ps5st_pair_to_json(&cfg->pairs[i], sb);
    }
    ps5st_sb_appendf(sb, "],\"keep_last_confirmed\":%d,\"upload_display_name\":",
                     cfg->keep_last_confirmed);
    ps5st_sb_append_json_str(sb, cfg->upload_display_name);
    ps5st_sb_append(sb, "}");
}

static void str_upper(char *s) {
    for (; *s; s++) *s = (char)toupper((unsigned char)*s);
}

static void str_lower(char *s) {
    for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}

int ps5st_config_from_json(const char *json, ps5st_config_t *cfg, char *err, size_t err_sz) {
    ps5st_config_t next;
    ps5st_config_defaults(&next);

    char *stock_raw = ps5st_jget_raw_alloc(json, "stock");
    if (stock_raw) {
        ps5st_jget_str(stock_raw, "ip", next.stock.ip, sizeof(next.stock.ip));
        ps5st_jget_str(stock_raw, "host_id", next.stock.host_id, sizeof(next.stock.host_id));
        ps5st_jget_str(stock_raw, "name", next.stock.name, sizeof(next.stock.name));
        ps5st_jget_str(stock_raw, "firmware", next.stock.firmware, sizeof(next.stock.firmware));
        char aid_in[64] = {0};
        if (ps5st_jget_str(stock_raw, "account_id_hex", aid_in, sizeof(aid_in)) == 0) {
            if (ps5st_normalize_account_hex(aid_in, 1, next.stock.account_id_hex, err, err_sz) < 0) {
                free(stock_raw);
                return -1;
            }
        }
        char uid_in[32] = {0};
        if (ps5st_jget_str(stock_raw, "user_id_hex", uid_in, sizeof(uid_in)) == 0 && uid_in[0]) {
            str_lower(uid_in);
            if (!ps5st_is_valid_hex8(uid_in)) {
                free(stock_raw);
                if (err && err_sz) snprintf(err, err_sz, "Stock user_id_hex must be empty or 8 hex chars");
                return -1;
            }
            snprintf(next.stock.user_id_hex, sizeof(next.stock.user_id_hex), "%s", uid_in);
        }
        int64_t hw = 0;
        if (ps5st_jget_i64(stock_raw, "hardware_id", &hw) == 0) {
            if (hw < 0 || hw > 3) {
                free(stock_raw);
                if (err && err_sz) snprintf(err, err_sz, "hardware_id must be 0..3");
                return -1;
            }
            next.stock.hardware_id = (int)hw;
        }
        free(stock_raw);
    }

    char *modded_raw = ps5st_jget_raw_alloc(json, "modded");
    if (modded_raw) {
        ps5st_jget_str(modded_raw, "ip", next.modded.ip, sizeof(next.modded.ip));
        if (!next.modded.ip[0]) snprintf(next.modded.ip, sizeof(next.modded.ip), "127.0.0.1");
        int64_t v = 0;
        if (ps5st_jget_i64(modded_raw, "savemgr_port", &v) == 0 && v >= 1 && v <= 65535)
            next.modded.savemgr_port = (int)v;
        if (ps5st_jget_i64(modded_raw, "loader_port", &v) == 0 && v >= 1 && v <= 65535)
            next.modded.loader_port = (int)v;
        if (ps5st_jget_i64(modded_raw, "ppr_port", &v) == 0 && v >= 1 && v <= 65535)
            next.modded.ppr_port = (int)v;
        if (ps5st_jget_i64(modded_raw, "save_port", &v) == 0 && v >= 1 && v <= 65535)
            next.modded.save_port = (int)v;

        char aid_in[64] = {0};
        if (ps5st_jget_str(modded_raw, "account_id_hex", aid_in, sizeof(aid_in)) == 0) {
            if (ps5st_normalize_account_hex(aid_in, 1, next.modded.account_id_hex, err, err_sz) < 0) {
                free(modded_raw);
                return -1;
            }
        }
        char uid_in[32] = {0};
        if (ps5st_jget_str(modded_raw, "user_id_hex", uid_in, sizeof(uid_in)) == 0 && uid_in[0]) {
            str_lower(uid_in);
            if (!ps5st_is_valid_hex8(uid_in)) {
                free(modded_raw);
                if (err && err_sz) snprintf(err, err_sz, "Modded user_id_hex must be empty or 8 hex chars");
                return -1;
            }
            snprintf(next.modded.user_id_hex, sizeof(next.modded.user_id_hex), "%s", uid_in);
        }
        free(modded_raw);
    }

    char *pairs_raw = ps5st_jget_raw_alloc(json, "game_pairs");
    if (pairs_raw) {
        next.pair_count = 0;
        const char *cur = NULL;
        char *elem = NULL;
        int irc;
        while ((irc = ps5st_jarr_next(pairs_raw, &cur, &elem)) > 0) {
            if (next.pair_count < PS5ST_MAX_PAIRS) {
                ps5st_game_pair_t gp;
                memset(&gp, 0, sizeof(gp));
                ps5st_jget_str(elem, "id", gp.id, sizeof(gp.id));
                ps5st_jget_str(elem, "label", gp.label, sizeof(gp.label));
                ps5st_jget_str(elem, "stock_title_id", gp.stock_title_id, sizeof(gp.stock_title_id));
                ps5st_jget_str(elem, "modded_title_id", gp.modded_title_id, sizeof(gp.modded_title_id));
                str_upper(gp.stock_title_id);
                str_upper(gp.modded_title_id);
                if (ps5st_is_valid_ppsa(gp.stock_title_id) && ps5st_is_valid_ppsa(gp.modded_title_id)) {
                    if (!gp.id[0]) snprintf(gp.id, sizeof(gp.id), "pair-%d", next.pair_count + 1);
                    next.pairs[next.pair_count++] = gp;
                }
            }
            free(elem);
        }
        free(pairs_raw);
    }

    int64_t keep = 1;
    if (ps5st_jget_i64(json, "keep_last_confirmed", &keep) == 0) {
        if (keep < 0 || keep > 10) {
            if (err && err_sz) snprintf(err, err_sz, "keep_last_confirmed must be between 0 and 10");
            return -1;
        }
        next.keep_last_confirmed = (int)keep;
    }

    char dname[64] = {0};
    if (ps5st_jget_str(json, "upload_display_name", dname, sizeof(dname)) == 0) {
        size_t dlen = strlen(dname);
        if (dlen == 0 || dlen > 32) {
            if (err && err_sz) snprintf(err, err_sz, "Upload display name must be 1-32 printable ASCII characters");
            return -1;
        }
        for (size_t i = 0; i < dlen; i++) {
            unsigned char c = (unsigned char)dname[i];
            if (c < 0x20 || c >= 0x7f) {
                if (err && err_sz) snprintf(err, err_sz, "Upload display name must contain printable ASCII");
                return -1;
            }
        }
        snprintf(next.upload_display_name, sizeof(next.upload_display_name), "%s", dname);
    }

    *cfg = next;
    return 0;
}

static int save_config_unlocked(const char *path, const ps5st_config_t *cfg) {
    char *slash = strrchr(path, '/');
    if (slash) {
        size_t dlen = (size_t)(slash - path);
        char *dir = malloc(dlen + 1);
        if (dir) {
            memcpy(dir, path, dlen);
            dir[dlen] = '\0';
            ps5st_mkdir_p(dir);
            free(dir);
        }
    }
    ps5st_sb_t sb;
    ps5st_sb_init(&sb, 1024);
    ps5st_config_to_json(cfg, &sb);
    ps5st_sb_append(&sb, "\n");
    int rc = ps5st_write_file_atomic(path, (const uint8_t *)sb.data, sb.len);
    ps5st_sb_free(&sb);
    return rc;
}

int ps5st_config_load(const char *path, ps5st_config_t *cfg) {
    pthread_mutex_lock(&g_cfg_mtx);
    uint8_t *raw = NULL;
    size_t len = 0;
    if (ps5st_read_file_alloc(path, &raw, &len, 512 * 1024) == 0) {
        char *txt = malloc(len + 1);
        if (txt) {
            memcpy(txt, raw, len);
            txt[len] = '\0';
            int rc = ps5st_config_from_json(txt, cfg, NULL, 0);
            free(txt);
            free(raw);
            if (rc == 0) {
                pthread_mutex_unlock(&g_cfg_mtx);
                return 0;
            }
        } else {
            free(raw);
        }
    }
    ps5st_config_defaults(cfg);
    save_config_unlocked(path, cfg);
    pthread_mutex_unlock(&g_cfg_mtx);
    return 0;
}

int ps5st_config_save(const char *path, const ps5st_config_t *cfg) {
    pthread_mutex_lock(&g_cfg_mtx);
    int rc = save_config_unlocked(path, cfg);
    pthread_mutex_unlock(&g_cfg_mtx);
    return rc;
}

int ps5st_config_add_pair(const char *path, const char *req_json, ps5st_game_pair_t *out,
                          char *err, size_t err_sz) {
    char label[96] = {0}, stid[16] = {0}, mtid[16] = {0};
    if (ps5st_jget_str(req_json, "label", label, sizeof(label)) < 0 || !label[0]) {
        if (err && err_sz) snprintf(err, err_sz, "label is required");
        return -1;
    }
    if (ps5st_jget_str(req_json, "stock_title_id", stid, sizeof(stid)) < 0 ||
        ps5st_jget_str(req_json, "modded_title_id", mtid, sizeof(mtid)) < 0) {
        if (err && err_sz) snprintf(err, err_sz, "stock_title_id and modded_title_id are required");
        return -1;
    }
    str_upper(stid);
    str_upper(mtid);
    if (!ps5st_is_valid_ppsa(stid) || !ps5st_is_valid_ppsa(mtid)) {
        if (err && err_sz) snprintf(err, err_sz, "Title ID must match PPSA#####");
        return -1;
    }

    ps5st_config_t cfg;
    ps5st_config_load(path, &cfg);
    if (cfg.pair_count >= PS5ST_MAX_PAIRS) {
        if (err && err_sz) snprintf(err, err_sz, "Maximum game pairs reached");
        return -1;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ps5st_game_pair_t gp;
    memset(&gp, 0, sizeof(gp));
    snprintf(gp.id, sizeof(gp.id), "pair-%08x", (unsigned)(ts.tv_nsec ^ ts.tv_sec));
    snprintf(gp.label, sizeof(gp.label), "%s", label);
    snprintf(gp.stock_title_id, sizeof(gp.stock_title_id), "%s", stid);
    snprintf(gp.modded_title_id, sizeof(gp.modded_title_id), "%s", mtid);
    cfg.pairs[cfg.pair_count++] = gp;
    if (ps5st_config_save(path, &cfg) < 0) return -1;
    if (out) *out = gp;
    return 0;
}

int ps5st_config_delete_pair(const char *path, const char *pair_id) {
    ps5st_config_t cfg;
    ps5st_config_load(path, &cfg);
    int found = 0;
    int j = 0;
    for (int i = 0; i < cfg.pair_count; i++) {
        if (strcmp(cfg.pairs[i].id, pair_id) == 0) {
            found = 1;
            continue;
        }
        cfg.pairs[j++] = cfg.pairs[i];
    }
    cfg.pair_count = j;
    if (!found) return -1;
    return ps5st_config_save(path, &cfg);
}

/* ── Backup Manager ────────────────────────────────────────────── */
static int valid_bundle_id(const char *bundle_id) {
    if (!bundle_id || !*bundle_id) return 0;
    if (strstr(bundle_id, "/") || strstr(bundle_id, "\\") || strstr(bundle_id, "..")) return 0;
    return 1;
}

static uint64_t calc_dir_size(const char *path) {
    struct stat st;
    if (lstat(path, &st) < 0) return 0;
    if (S_ISREG(st.st_mode)) return (uint64_t)st.st_size;
    if (!S_ISDIR(st.st_mode)) return 0;
    DIR *d = opendir(path);
    if (!d) return 0;
    uint64_t total = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        size_t plen = strlen(path) + 1 + strlen(ent->d_name) + 1;
        char *child = malloc(plen);
        if (!child) break;
        snprintf(child, plen, "%s/%s", path, ent->d_name);
        total += calc_dir_size(child);
        free(child);
    }
    closedir(d);
    return total;
}

static void append_file_entries(ps5st_sb_t *sb, const ps5st_backup_file_t *files, int count) {
    ps5st_sb_append(sb, "[");
    for (int i = 0; i < count; i++) {
        if (i > 0) ps5st_sb_append(sb, ",");
        ps5st_sb_append(sb, "{\"name\":");
        ps5st_sb_append_json_str(sb, files[i].name);
        ps5st_sb_appendf(sb, ",\"size\":%llu,\"sha256\":", (unsigned long long)files[i].size);
        ps5st_sb_append_json_str(sb, files[i].sha256);
        ps5st_sb_append(sb, "}");
    }
    ps5st_sb_append(sb, "]");
}

static void manifest_to_json(const ps5st_backup_manifest_t *m, int include_size, ps5st_sb_t *sb) {
    ps5st_sb_append(sb, "{\"id\":");
    ps5st_sb_append_json_str(sb, m->id);
    ps5st_sb_append(sb, ",\"direction\":");
    ps5st_sb_append_json_str(sb, m->direction);
    ps5st_sb_append(sb, ",\"created_at\":");
    ps5st_sb_append_json_str(sb, m->created_at);
    ps5st_sb_append(sb, ",\"confirmed_at\":");
    if (m->has_confirmed_at) ps5st_sb_append_json_str(sb, m->confirmed_at);
    else ps5st_sb_append(sb, "null");
    ps5st_sb_append(sb, ",\"src_title_id\":");
    ps5st_sb_append_json_str(sb, m->src_title_id);
    ps5st_sb_append(sb, ",\"dst_title_id\":");
    ps5st_sb_append_json_str(sb, m->dst_title_id);
    ps5st_sb_append(sb, ",\"src_account_hex\":");
    ps5st_sb_append_json_str(sb, m->src_account_hex);
    ps5st_sb_append(sb, ",\"dst_account_hex\":");
    ps5st_sb_append_json_str(sb, m->dst_account_hex);
    ps5st_sb_append(sb, ",\"target_console\":");
    ps5st_sb_append_json_str(sb, m->target_console);
    ps5st_sb_appendf(sb, ",\"target_existed\":%s,\"status\":", m->target_existed ? "true" : "false");
    ps5st_sb_append_json_str(sb, m->status);
    ps5st_sb_append(sb, ",\"error\":");
    if (m->has_error) ps5st_sb_append_json_str(sb, m->error);
    else ps5st_sb_append(sb, "null");
    ps5st_sb_append(sb, ",\"source_files\":");
    append_file_entries(sb, m->source_files, m->source_file_count);
    ps5st_sb_append(sb, ",\"target_files\":");
    append_file_entries(sb, m->target_files, m->target_file_count);
    if (include_size) ps5st_sb_appendf(sb, ",\"size_bytes\":%llu", (unsigned long long)m->size_bytes);
    ps5st_sb_append(sb, "}");
}

static int write_manifest(const char *backups_root, const ps5st_backup_manifest_t *m) {
    char mpath[1024];
    snprintf(mpath, sizeof(mpath), "%s/%s/manifest.json", backups_root, m->id);
    ps5st_sb_t sb;
    ps5st_sb_init(&sb, 1024);
    manifest_to_json(m, 0, &sb);
    ps5st_sb_append(&sb, "\n");
    int rc = ps5st_write_file_atomic(mpath, (const uint8_t *)sb.data, sb.len);
    ps5st_sb_free(&sb);
    return rc;
}

static void parse_file_entries(const char *arr_json, ps5st_backup_file_t *out, int *cnt) {
    *cnt = 0;
    const char *cur = NULL;
    char *elem = NULL;
    while (ps5st_jarr_next(arr_json, &cur, &elem) > 0) {
        if (*cnt < PS5ST_MAX_BACKUP_FILES) {
            ps5st_backup_file_t *f = &out[*cnt];
            memset(f, 0, sizeof(*f));
            ps5st_jget_str(elem, "name", f->name, sizeof(f->name));
            int64_t sz = 0;
            if (ps5st_jget_i64(elem, "size", &sz) == 0 && sz >= 0) f->size = (uint64_t)sz;
            ps5st_jget_str(elem, "sha256", f->sha256, sizeof(f->sha256));
            if (f->name[0]) (*cnt)++;
        }
        free(elem);
    }
}

static int load_manifest_unlocked(const char *backups_root, const char *bundle_id,
                                  ps5st_backup_manifest_t *out) {
    if (!valid_bundle_id(bundle_id)) return -1;
    char mpath[1024], bdir[1024];
    snprintf(bdir, sizeof(bdir), "%s/%s", backups_root, bundle_id);
    snprintf(mpath, sizeof(mpath), "%s/manifest.json", bdir);
    uint8_t *raw = NULL;
    size_t len = 0;
    if (ps5st_read_file_alloc(mpath, &raw, &len, 1024 * 1024) < 0) return -1;
    char *txt = malloc(len + 1);
    if (!txt) { free(raw); return -1; }
    memcpy(txt, raw, len);
    txt[len] = '\0';
    free(raw);

    memset(out, 0, sizeof(*out));
    ps5st_jget_str(txt, "id", out->id, sizeof(out->id));
    ps5st_jget_str(txt, "direction", out->direction, sizeof(out->direction));
    ps5st_jget_str(txt, "created_at", out->created_at, sizeof(out->created_at));
    if (ps5st_jget_str(txt, "confirmed_at", out->confirmed_at, sizeof(out->confirmed_at)) == 0)
        out->has_confirmed_at = 1;
    ps5st_jget_str(txt, "src_title_id", out->src_title_id, sizeof(out->src_title_id));
    ps5st_jget_str(txt, "dst_title_id", out->dst_title_id, sizeof(out->dst_title_id));
    ps5st_jget_str(txt, "src_account_hex", out->src_account_hex, sizeof(out->src_account_hex));
    ps5st_jget_str(txt, "dst_account_hex", out->dst_account_hex, sizeof(out->dst_account_hex));
    ps5st_jget_str(txt, "target_console", out->target_console, sizeof(out->target_console));
    ps5st_jget_bool(txt, "target_existed", &out->target_existed);
    ps5st_jget_str(txt, "status", out->status, sizeof(out->status));
    if (ps5st_jget_str(txt, "error", out->error, sizeof(out->error)) == 0)
        out->has_error = 1;

    char *src_arr = ps5st_jget_raw_alloc(txt, "source_files");
    if (src_arr) {
        parse_file_entries(src_arr, out->source_files, &out->source_file_count);
        free(src_arr);
    }
    char *tgt_arr = ps5st_jget_raw_alloc(txt, "target_files");
    if (tgt_arr) {
        parse_file_entries(tgt_arr, out->target_files, &out->target_file_count);
        free(tgt_arr);
    }
    free(txt);
    if (!out->id[0]) snprintf(out->id, sizeof(out->id), "%s", bundle_id);
    out->size_bytes = calc_dir_size(bdir);
    return 0;
}

int ps5st_backup_load(const char *backups_root, const char *bundle_id, ps5st_backup_manifest_t *out) {
    pthread_mutex_lock(&g_bkp_mtx);
    int rc = load_manifest_unlocked(backups_root, bundle_id, out);
    pthread_mutex_unlock(&g_bkp_mtx);
    return rc;
}

static int cmp_manifest_desc(const void *a, const void *b) {
    const ps5st_backup_manifest_t *ma = (const ps5st_backup_manifest_t *)a;
    const ps5st_backup_manifest_t *mb = (const ps5st_backup_manifest_t *)b;
    return strcmp(mb->created_at, ma->created_at);
}

static int list_manifests_unlocked(const char *backups_root, ps5st_backup_manifest_t **out_arr, int *out_cnt) {
    *out_arr = NULL;
    *out_cnt = 0;
    DIR *d = opendir(backups_root);
    if (!d) return 0;
    int cap = 16, cnt = 0;
    ps5st_backup_manifest_t *arr = calloc((size_t)cap, sizeof(ps5st_backup_manifest_t));
    if (!arr) { closedir(d); return -1; }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        ps5st_backup_manifest_t m;
        if (load_manifest_unlocked(backups_root, ent->d_name, &m) == 0) {
            if (cnt >= cap) {
                cap *= 2;
                ps5st_backup_manifest_t *np = realloc(arr, (size_t)cap * sizeof(*arr));
                if (!np) break;
                arr = np;
            }
            arr[cnt++] = m;
        }
    }
    closedir(d);
    if (cnt > 1) qsort(arr, (size_t)cnt, sizeof(*arr), cmp_manifest_desc);
    *out_arr = arr;
    *out_cnt = cnt;
    return 0;
}

int ps5st_backup_cleanup_interrupted(const char *backups_root, const char *staging_root) {
    ps5st_mkdir_p(backups_root);
    if (staging_root && *staging_root) {
        ps5st_rm_rf(staging_root);
        ps5st_mkdir_p(staging_root);
    }
    pthread_mutex_lock(&g_bkp_mtx);
    ps5st_backup_manifest_t *arr = NULL;
    int cnt = 0;
    list_manifests_unlocked(backups_root, &arr, &cnt);
    for (int i = 0; i < cnt; i++) {
        if (strcmp(arr[i].status, "in_progress") == 0) {
            char cdir[1024];
            snprintf(cdir, sizeof(cdir), "%s/%s/converted", backups_root, arr[i].id);
            ps5st_rm_rf(cdir);
            snprintf(arr[i].status, sizeof(arr[i].status), "failed");
            arr[i].has_error = 1;
            snprintf(arr[i].error, sizeof(arr[i].error), "Interrupted before completion — safe to delete");
            write_manifest(backups_root, &arr[i]);
        }
    }
    free(arr);
    pthread_mutex_unlock(&g_bkp_mtx);
    return 0;
}

int ps5st_backup_create(const char *backups_root, const char *direction,
                        const char *src_tid, const char *dst_tid,
                        const char *src_aid, const char *dst_aid,
                        const char *target_console, ps5st_backup_manifest_t *out) {
    pthread_mutex_lock(&g_bkp_mtx);
    ps5st_backup_manifest_t m;
    memset(&m, 0, sizeof(m));
    char stamp[32];
    stamp_now_utc(stamp, sizeof(stamp));
    snprintf(m.id, sizeof(m.id), "%s_%s_%s_to_%s", stamp, direction, src_tid, dst_tid);
    snprintf(m.direction, sizeof(m.direction), "%s", direction);
    iso_now_utc(m.created_at, sizeof(m.created_at));
    snprintf(m.src_title_id, sizeof(m.src_title_id), "%s", src_tid);
    snprintf(m.dst_title_id, sizeof(m.dst_title_id), "%s", dst_tid);
    snprintf(m.src_account_hex, sizeof(m.src_account_hex), "%s", src_aid ? src_aid : "");
    snprintf(m.dst_account_hex, sizeof(m.dst_account_hex), "%s", dst_aid ? dst_aid : "");
    snprintf(m.target_console, sizeof(m.target_console), "%s", target_console);
    snprintf(m.status, sizeof(m.status), "in_progress");

    char sub[1024];
    snprintf(sub, sizeof(sub), "%s/%s/source", backups_root, m.id);
    ps5st_mkdir_p(sub);
    snprintf(sub, sizeof(sub), "%s/%s/target", backups_root, m.id);
    ps5st_mkdir_p(sub);
    snprintf(sub, sizeof(sub), "%s/%s/converted", backups_root, m.id);
    ps5st_mkdir_p(sub);

    int rc = write_manifest(backups_root, &m);
    if (out) *out = m;
    pthread_mutex_unlock(&g_bkp_mtx);
    return rc;
}

static int cmp_file_entry(const void *a, const void *b) {
    const ps5st_backup_file_t *fa = (const ps5st_backup_file_t *)a;
    const ps5st_backup_file_t *fb = (const ps5st_backup_file_t *)b;
    return strcmp(fa->name, fb->name);
}

int ps5st_backup_record_dir(const char *backups_root, const char *bundle_id,
                            const char *bucket, const char *dir_path) {
    pthread_mutex_lock(&g_bkp_mtx);
    ps5st_backup_manifest_t m;
    if (load_manifest_unlocked(backups_root, bundle_id, &m) < 0) {
        pthread_mutex_unlock(&g_bkp_mtx);
        return -1;
    }
    ps5st_backup_file_t *target = (strcmp(bucket, "source") == 0) ? m.source_files : m.target_files;
    int *cnt = (strcmp(bucket, "source") == 0) ? &m.source_file_count : &m.target_file_count;
    *cnt = 0;

    DIR *d = opendir(dir_path);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL && *cnt < PS5ST_MAX_BACKUP_FILES) {
            if (ent->d_name[0] == '.') continue;
            char fpath[1024];
            snprintf(fpath, sizeof(fpath), "%s/%s", dir_path, ent->d_name);
            struct stat st;
            if (stat(fpath, &st) == 0 && S_ISREG(st.st_mode)) {
                ps5st_backup_file_t *fe = &target[*cnt];
                memset(fe, 0, sizeof(*fe));
                snprintf(fe->name, sizeof(fe->name), "%s", ent->d_name);
                fe->size = (uint64_t)st.st_size;
                ps5st_sha256_file(fpath, fe->sha256);
                (*cnt)++;
            }
        }
        closedir(d);
    }
    if (*cnt > 1) qsort(target, (size_t)*cnt, sizeof(*target), cmp_file_entry);
    if (strcmp(bucket, "target") == 0) m.target_existed = (*cnt > 0);
    int rc = write_manifest(backups_root, &m);
    pthread_mutex_unlock(&g_bkp_mtx);
    return rc;
}

static int update_status(const char *backups_root, const char *bundle_id,
                         const char *status, const char *err_msg) {
    pthread_mutex_lock(&g_bkp_mtx);
    ps5st_backup_manifest_t m;
    if (load_manifest_unlocked(backups_root, bundle_id, &m) < 0) {
        pthread_mutex_unlock(&g_bkp_mtx);
        return -1;
    }
    char cdir[1024];
    snprintf(cdir, sizeof(cdir), "%s/%s/converted", backups_root, bundle_id);
    ps5st_rm_rf(cdir);
    snprintf(m.status, sizeof(m.status), "%s", status);
    if (err_msg) {
        m.has_error = 1;
        snprintf(m.error, sizeof(m.error), "%s", err_msg);
    } else {
        m.has_error = 0;
        m.error[0] = '\0';
    }
    int rc = write_manifest(backups_root, &m);
    pthread_mutex_unlock(&g_bkp_mtx);
    return rc;
}

int ps5st_backup_mark_pending(const char *backups_root, const char *bundle_id) {
    return update_status(backups_root, bundle_id, "pending_confirmation", NULL);
}

int ps5st_backup_mark_failed(const char *backups_root, const char *bundle_id, const char *err_msg) {
    return update_status(backups_root, bundle_id, "failed", err_msg ? err_msg : "Unknown error");
}

int ps5st_backup_mark_reverted(const char *backups_root, const char *bundle_id) {
    return update_status(backups_root, bundle_id, "reverted", NULL);
}

int ps5st_backup_confirm(const char *backups_root, const char *bundle_id,
                         int keep_last_confirmed, ps5st_sb_t *out_json,
                         char *err, size_t err_sz) {
    if (keep_last_confirmed < 0 || keep_last_confirmed > 10) {
        if (err && err_sz) snprintf(err, err_sz, "keep_last_confirmed must be between 0 and 10");
        return -2;
    }
    pthread_mutex_lock(&g_bkp_mtx);
    ps5st_backup_manifest_t m;
    if (load_manifest_unlocked(backups_root, bundle_id, &m) < 0) {
        pthread_mutex_unlock(&g_bkp_mtx);
        if (err && err_sz) snprintf(err, err_sz, "Backup bundle not found: %s", bundle_id);
        return -1;
    }
    if (strcmp(m.status, "pending_confirmation") != 0) {
        pthread_mutex_unlock(&g_bkp_mtx);
        if (err && err_sz) snprintf(err, err_sz, "Only pending_confirmation backups can be confirmed");
        return -2;
    }
    char sdir[1024], cdir[1024];
    snprintf(sdir, sizeof(sdir), "%s/%s/source", backups_root, bundle_id);
    snprintf(cdir, sizeof(cdir), "%s/%s/converted", backups_root, bundle_id);
    ps5st_rm_rf(sdir);
    ps5st_rm_rf(cdir);
    snprintf(m.status, sizeof(m.status), "confirmed");
    m.has_confirmed_at = 1;
    iso_now_utc(m.confirmed_at, sizeof(m.confirmed_at));
    write_manifest(backups_root, &m);

    /* Prune older confirmed bundles for same (direction, dst_title_id) */
    ps5st_backup_manifest_t *all = NULL;
    int cnt = 0;
    list_manifests_unlocked(backups_root, &all, &cnt);
    int matched = 0;
    ps5st_sb_append(out_json, "{\"confirmed\":");
    ps5st_sb_append_json_str(out_json, bundle_id);
    ps5st_sb_append(out_json, ",\"pruned\":[");
    int first_pruned = 1;
    for (int i = 0; i < cnt; i++) {
        if (strcmp(all[i].status, "confirmed") == 0 &&
            strcmp(all[i].direction, m.direction) == 0 &&
            strcmp(all[i].dst_title_id, m.dst_title_id) == 0) {
            if (matched >= keep_last_confirmed) {
                char bdir[1024];
                snprintf(bdir, sizeof(bdir), "%s/%s", backups_root, all[i].id);
                ps5st_rm_rf(bdir);
                if (!first_pruned) ps5st_sb_append(out_json, ",");
                ps5st_sb_append_json_str(out_json, all[i].id);
                first_pruned = 0;
            }
            matched++;
        }
    }
    ps5st_sb_append(out_json, "]}");
    free(all);
    pthread_mutex_unlock(&g_bkp_mtx);
    return 0;
}

int ps5st_backup_delete(const char *backups_root, const char *bundle_id) {
    if (!valid_bundle_id(bundle_id)) return -1;
    pthread_mutex_lock(&g_bkp_mtx);
    char bdir[1024];
    snprintf(bdir, sizeof(bdir), "%s/%s", backups_root, bundle_id);
    struct stat st;
    if (stat(bdir, &st) < 0) {
        pthread_mutex_unlock(&g_bkp_mtx);
        return -1;
    }
    int rc = ps5st_rm_rf(bdir);
    pthread_mutex_unlock(&g_bkp_mtx);
    return rc;
}

int ps5st_backup_list_json(const char *backups_root, ps5st_sb_t *out_sb) {
    pthread_mutex_lock(&g_bkp_mtx);
    ps5st_backup_manifest_t *arr = NULL;
    int cnt = 0;
    list_manifests_unlocked(backups_root, &arr, &cnt);
    uint64_t total = 0;
    ps5st_sb_append(out_sb, "{\"bundles\":[");
    for (int i = 0; i < cnt; i++) {
        if (i > 0) ps5st_sb_append(out_sb, ",");
        manifest_to_json(&arr[i], 1, out_sb);
        total += arr[i].size_bytes;
    }
    ps5st_sb_appendf(out_sb, "],\"total_size_bytes\":%llu}", (unsigned long long)total);
    free(arr);
    pthread_mutex_unlock(&g_bkp_mtx);
    return 0;
}

int ps5st_backup_pending_json(const char *backups_root, ps5st_sb_t *out_sb) {
    pthread_mutex_lock(&g_bkp_mtx);
    ps5st_backup_manifest_t *arr = NULL;
    int cnt = 0;
    list_manifests_unlocked(backups_root, &arr, &cnt);
    int first = 1;
    ps5st_sb_append(out_sb, "[");
    for (int i = 0; i < cnt; i++) {
        if (strcmp(arr[i].status, "pending_confirmation") == 0) {
            if (!first) ps5st_sb_append(out_sb, ",");
            manifest_to_json(&arr[i], 0, out_sb);
            first = 0;
        }
    }
    ps5st_sb_append(out_sb, "]");
    free(arr);
    pthread_mutex_unlock(&g_bkp_mtx);
    return 0;
}

/* ── Titles DB ─────────────────────────────────────────────────── */
int ps5st_titles_ensure_db(const char *db_path, char *err, size_t err_sz) {
    struct stat st;
    if (stat(db_path, &st) == 0 &&
        (uint64_t)st.st_size == (uint64_t)ps5st_asset_titles_db_uncompressed_len) {
        return 0;
    }
    size_t out_cap = ps5st_asset_titles_db_uncompressed_len;
    uint8_t *out_buf = malloc(out_cap);
    if (!out_buf) {
        if (err && err_sz) snprintf(err, err_sz, "Out of memory unpacking titles.db");
        return -1;
    }
    size_t actual = tinfl_decompress_mem_to_mem(out_buf, out_cap,
                                                ps5st_asset_titles_db_deflate,
                                                ps5st_asset_titles_db_deflate_len,
                                                0);
    if (actual == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED || actual != out_cap) {
        free(out_buf);
        if (err && err_sz) snprintf(err, err_sz, "Failed decompressing embedded titles.db");
        return -1;
    }
    int rc = ps5st_write_file_atomic(db_path, out_buf, actual);
    free(out_buf);
    if (rc < 0 && err && err_sz) snprintf(err, err_sz, "Failed writing %s", db_path);
    return rc;
}

static void fill_title_stmt(sqlite3_stmt *stmt, ps5st_title_info_t *out) {
    memset(out, 0, sizeof(*out));
    const char *tid = (const char *)sqlite3_column_text(stmt, 0);
    const char *name = (const char *)sqlite3_column_text(stmt, 1);
    const char *plat = (const char *)sqlite3_column_text(stmt, 2);
    const char *reg = (const char *)sqlite3_column_text(stmt, 3);
    if (tid) snprintf(out->title_id, sizeof(out->title_id), "%s", tid);
    if (name) snprintf(out->name, sizeof(out->name), "%s", name);
    if (plat) snprintf(out->platform, sizeof(out->platform), "%s", plat);
    if (reg) snprintf(out->region, sizeof(out->region), "%s", reg);
    if (sqlite3_column_type(stmt, 4) != SQLITE_NULL) {
        out->has_concept_id = 1;
        out->concept_id = sqlite3_column_int64(stmt, 4);
    }
}

static void append_title_json(ps5st_sb_t *sb, const ps5st_title_info_t *t) {
    ps5st_sb_append(sb, "{\"title_id\":");
    ps5st_sb_append_json_str(sb, t->title_id);
    ps5st_sb_append(sb, ",\"name\":");
    ps5st_sb_append_json_str(sb, t->name);
    ps5st_sb_append(sb, ",\"platform\":");
    ps5st_sb_append_json_str(sb, t->platform);
    ps5st_sb_append(sb, ",\"region\":");
    ps5st_sb_append_json_str(sb, t->region);
    if (t->has_concept_id) ps5st_sb_appendf(sb, ",\"concept_id\":%lld", (long long)t->concept_id);
    else ps5st_sb_append(sb, ",\"concept_id\":null");
    ps5st_sb_append(sb, "}");
}

int ps5st_titles_lookup(const char *db_path, const char *title_id, ps5st_title_info_t *out) {
    if (!db_path || !title_id || !*title_id) return -1;
    char tid[32];
    snprintf(tid, sizeof(tid), "%s", title_id);
    str_upper(tid);
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return -1;
    }
    sqlite3_stmt *stmt = NULL;
    int rc = -1;
    if (sqlite3_prepare_v2(db,
            "SELECT title_id, name, platform, region, concept_id FROM titles WHERE title_id = ? LIMIT 1",
            -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, tid, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            fill_title_stmt(stmt, out);
            rc = 0;
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return rc;
}

int ps5st_titles_siblings(const char *db_path, const char *title_id,
                          ps5st_title_info_t *out, int max_out) {
    ps5st_title_info_t cur;
    if (ps5st_titles_lookup(db_path, title_id, &cur) < 0) return 0;
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return 0;
    }
    sqlite3_stmt *stmt = NULL;
    int cnt = 0;
    const char *sql = cur.has_concept_id
        ? "SELECT title_id, name, platform, region, concept_id FROM titles "
          "WHERE concept_id = ? AND title_id != ? ORDER BY region, title_id"
        : "SELECT title_id, name, platform, region, concept_id FROM titles "
          "WHERE name = ? AND title_id != ? ORDER BY region, title_id LIMIT 50";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        if (cur.has_concept_id) sqlite3_bind_int64(stmt, 1, cur.concept_id);
        else sqlite3_bind_text(stmt, 1, cur.name, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, cur.title_id, -1, SQLITE_TRANSIENT);
        while (cnt < max_out && sqlite3_step(stmt) == SQLITE_ROW) {
            ps5st_title_info_t item;
            fill_title_stmt(stmt, &item);
            if (strncasecmp(item.title_id, cur.title_id, 4) == 0) {
                out[cnt++] = item;
            }
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return cnt;
}

int ps5st_titles_siblings_json(const char *db_path, const char *title_id, ps5st_sb_t *out_sb) {
    ps5st_title_info_t cur;
    int has_cur = (ps5st_titles_lookup(db_path, title_id, &cur) == 0);
    ps5st_sb_append(out_sb, "{\"current\":");
    if (has_cur) append_title_json(out_sb, &cur);
    else ps5st_sb_append(out_sb, "null");
    ps5st_sb_append(out_sb, ",\"siblings\":[");
    if (has_cur) {
        ps5st_title_info_t *sibs = calloc(32, sizeof(ps5st_title_info_t));
        if (sibs) {
            int n = ps5st_titles_siblings(db_path, title_id, sibs, 32);
            for (int i = 0; i < n; i++) {
                if (i > 0) ps5st_sb_append(out_sb, ",");
                append_title_json(out_sb, &sibs[i]);
            }
            free(sibs);
        }
    }
    ps5st_sb_append(out_sb, "]}");
    return 0;
}

int ps5st_titles_search_json(const char *db_path, const char *query, int limit, ps5st_sb_t *out_sb) {
    ps5st_sb_append(out_sb, "{\"results\":[");
    if (!query || !*query) {
        ps5st_sb_append(out_sb, "]}");
        return 0;
    }
    if (limit < 1) limit = 1;
    if (limit > 100) limit = 100;
    char q_up[128], pat[140];
    snprintf(q_up, sizeof(q_up), "%s", query);
    str_upper(q_up);
    snprintf(pat, sizeof(pat), "%%%s%%", query);

    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(db,
                "SELECT title_id, name, platform, region, concept_id FROM titles "
                "WHERE title_id LIKE 'PPSA%' AND (title_id LIKE ? OR name LIKE ?) "
                "ORDER BY CASE WHEN title_id = ? THEN 0 ELSE 1 END, name, region, title_id LIMIT ?",
                -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, pat, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, pat, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 3, q_up, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 4, limit);
            int first = 1;
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                ps5st_title_info_t item;
                fill_title_stmt(stmt, &item);
                if (!first) ps5st_sb_append(out_sb, ",");
                append_title_json(out_sb, &item);
                first = 0;
            }
            sqlite3_finalize(stmt);
        }
        sqlite3_close(db);
    }
    ps5st_sb_append(out_sb, "]}");
    return 0;
}
