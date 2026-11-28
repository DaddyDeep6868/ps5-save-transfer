#include "ps5st_dt_meta.h"
#include "ps5st_assets.h"
#include "ps5st_crypto.h"
#include "ps5st_sfo.h"
#include "sqlite3.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static void put_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put_u64_le(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}

void ps5st_stock_inv_free(ps5st_stock_inv_t *inv) {
    if (!inv) return;
    free(inv->saves);
    memset(inv, 0, sizeof(*inv));
}

int ps5st_parse_save_identity(const char *path, char out_tid[16], char out_uid[16]) {
    if (!path) return -1;
    char copy[1024];
    snprintf(copy, sizeof(copy), "%s", path);
    char *parts[16];
    int n = 0;
    char *p = copy;
    while (*p && n < 16) {
        while (*p == '/') p++;
        if (!*p) break;
        parts[n++] = p;
        while (*p && *p != '/') p++;
        if (*p == '/') *p++ = '\0';
    }
    for (int i = 0; i + 1 < n; i++) {
        if (strcmp(parts[i], "savedata_prospero") == 0 || strcmp(parts[i], "savedata") == 0) {
            if (n < 3) return -1;
            const char *tid = parts[i + 1];
            if (strlen(tid) != 9) return -1;
            for (int k = 0; k < 9; k++) {
                if (!isalnum((unsigned char)tid[k])) return -1;
                out_tid[k] = (char)toupper((unsigned char)tid[k]);
            }
            out_tid[9] = '\0';
            snprintf(out_uid, 16, "%s", parts[2]);
            for (int k = 0; out_uid[k]; k++) out_uid[k] = (char)tolower((unsigned char)out_uid[k]);
            return 0;
        }
    }
    return -1;
}

int ps5st_stock_read_inventory(const char *stock_profile_dir, ps5st_stock_inv_t *out) {
    memset(out, 0, sizeof(*out));
    char meta_path[1024];
    snprintf(meta_path, sizeof(meta_path), "%s/Transfer-Metadata/metadata.db", stock_profile_dir);
    struct stat st;
    if (stat(meta_path, &st) < 0 || st.st_size <= 0) return 0;

    sqlite3 *db = NULL;
    if (sqlite3_open_v2(meta_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return 0;
    }

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT user_id, user_name, account_id, login_id, online_id, target_owner, uuid "
            "FROM user_info_tbl ORDER BY user_name",
            -1, &stmt, NULL) == SQLITE_OK) {
        while (out->user_count < 16 && sqlite3_step(stmt) == SQLITE_ROW) {
            ps5st_stock_user_t *u = &out->users[out->user_count];
            memset(u, 0, sizeof(*u));
            uint32_t uid = (uint32_t)sqlite3_column_int64(stmt, 0);
            snprintf(u->id, sizeof(u->id), "%08x", uid);
            const char *uname = (const char *)sqlite3_column_text(stmt, 1);
            const char *login = (const char *)sqlite3_column_text(stmt, 3);
            const char *online = (const char *)sqlite3_column_text(stmt, 4);
            const char *uuid = (const char *)sqlite3_column_text(stmt, 6);
            const char *pick = (uname && *uname) ? uname
                             : (login && *login) ? login
                             : (online && *online) ? online : u->id;
            snprintf(u->name, sizeof(u->name), "%s", pick);
            if (sqlite3_column_type(stmt, 2) != SQLITE_NULL) {
                uint64_t acct = (uint64_t)sqlite3_column_int64(stmt, 2);
                snprintf(u->account_id_hex, sizeof(u->account_id_hex),
                         "%016llx", (unsigned long long)acct);
            } else if (uuid && ps5st_is_valid_hex16(uuid)) {
                snprintf(u->account_id_hex, sizeof(u->account_id_hex), "%s", uuid);
                for (int k = 0; u->account_id_hex[k]; k++)
                    u->account_id_hex[k] = (char)tolower((unsigned char)u->account_id_hex[k]);
            }
            u->target_owner = sqlite3_column_int(stmt, 5) ? 1 : 0;
            out->user_count++;
        }
        sqlite3_finalize(stmt);
    }

    int cap = 32;
    out->saves = calloc((size_t)cap, sizeof(ps5st_stock_save_entry_t));
    if (out->saves &&
        sqlite3_prepare_v2(db,
            "SELECT id, path, actual_size FROM dir_entry_info_tbl WHERE target_type = 3 ORDER BY id",
            -1, &stmt, NULL) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *spath = (const char *)sqlite3_column_text(stmt, 1);
            if (!spath) continue;
            char tid[16], owner[16];
            if (ps5st_parse_save_identity(spath, tid, owner) < 0) continue;
            if (out->save_count >= cap) {
                cap *= 2;
                ps5st_stock_save_entry_t *np = realloc(out->saves, (size_t)cap * sizeof(*np));
                if (!np) break;
                out->saves = np;
            }
            ps5st_stock_save_entry_t *e = &out->saves[out->save_count++];
            memset(e, 0, sizeof(*e));
            e->id = (uint32_t)sqlite3_column_int64(stmt, 0);
            snprintf(e->title_id, sizeof(e->title_id), "%s", tid);
            snprintf(e->owner, sizeof(e->owner), "%s", owner);
            e->size = (uint64_t)sqlite3_column_int64(stmt, 2);
            snprintf(e->path, sizeof(e->path), "%s", spath);
        }
        sqlite3_finalize(stmt);
    }

    sqlite3_close(db);
    out->synced = 1;
    return 0;
}

void ps5st_stock_inv_to_json(const ps5st_stock_inv_t *inv, ps5st_sb_t *sb) {
    ps5st_sb_appendf(sb, "{\"synced\":%s,\"users\":[", inv->synced ? "true" : "false");
    for (int i = 0; i < inv->user_count; i++) {
        if (i > 0) ps5st_sb_append(sb, ",");
        const ps5st_stock_user_t *u = &inv->users[i];
        ps5st_sb_append(sb, "{\"id\":");
        ps5st_sb_append_json_str(sb, u->id);
        ps5st_sb_append(sb, ",\"name\":");
        ps5st_sb_append_json_str(sb, u->name);
        ps5st_sb_append(sb, ",\"account_id_hex\":");
        ps5st_sb_append_json_str(sb, u->account_id_hex);
        ps5st_sb_appendf(sb, ",\"target_owner\":%s}", u->target_owner ? "true" : "false");
    }
    ps5st_sb_append(sb, "],\"saves\":[");
    for (int i = 0; i < inv->save_count; i++) {
        if (i > 0) ps5st_sb_append(sb, ",");
        const ps5st_stock_save_entry_t *s = &inv->saves[i];
        ps5st_sb_appendf(sb, "{\"id\":%u,\"title_id\":", s->id);
        ps5st_sb_append_json_str(sb, s->title_id);
        ps5st_sb_append(sb, ",\"owner\":");
        ps5st_sb_append_json_str(sb, s->owner);
        ps5st_sb_appendf(sb, ",\"size\":%llu,\"path\":", (unsigned long long)s->size);
        ps5st_sb_append_json_str(sb, s->path);
        ps5st_sb_append(sb, "}");
    }
    ps5st_sb_append(sb, "]}");
}

int ps5st_stock_resolve_user_for_account(const char *stock_profile_dir,
                                         const char *account_id_hex,
                                         char out_uid[16]) {
    out_uid[0] = '\0';
    ps5st_stock_inv_t inv;
    ps5st_stock_read_inventory(stock_profile_dir, &inv);
    int rc = -1;
    if (account_id_hex && *account_id_hex) {
        for (int i = 0; i < inv.user_count; i++) {
            if (strcasecmp(inv.users[i].account_id_hex, account_id_hex) == 0) {
                snprintf(out_uid, 16, "%s", inv.users[i].id);
                rc = 0;
                break;
            }
        }
    }
    if (rc < 0) {
        int owner_idx = -1, owners = 0;
        for (int i = 0; i < inv.user_count; i++) {
            if (inv.users[i].target_owner) {
                owner_idx = i;
                owners++;
            }
        }
        if (owners == 1) {
            snprintf(out_uid, 16, "%s", inv.users[owner_idx].id);
            rc = 0;
        } else if (inv.user_count == 1) {
            snprintf(out_uid, 16, "%s", inv.users[0].id);
            rc = 0;
        }
    }
    ps5st_stock_inv_free(&inv);
    return rc;
}

void ps5st_upload_entry_free(ps5st_upload_entry_t *entry) {
    if (!entry) return;
    free(entry->files);
    memset(entry, 0, sizeof(*entry));
}

static int cmp_str_ptr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

int ps5st_dt_stage_external_upload(const char *staging_dir,
                                   const char *stock_profile_dir,
                                   const char *user_id_hex,
                                   const char *title_id,
                                   const char *containers_dir,
                                   char *out_db_path, size_t db_cap,
                                   ps5st_upload_entry_t *out_entry,
                                   char *err, size_t err_sz) {
    memset(out_entry, 0, sizeof(*out_entry));
    char uid_low[16], tid_up[16];
    if (!ps5st_is_valid_hex8(user_id_hex)) {
        if (err && err_sz) snprintf(err, err_sz, "Invalid Stock user ID for upload");
        return -1;
    }
    snprintf(uid_low, sizeof(uid_low), "%s", user_id_hex);
    for (int i = 0; uid_low[i]; i++) uid_low[i] = (char)tolower((unsigned char)uid_low[i]);

    snprintf(tid_up, sizeof(tid_up), "%s", title_id);
    for (int i = 0; tid_up[i]; i++) tid_up[i] = (char)toupper((unsigned char)tid_up[i]);
    if (!ps5st_is_valid_ppsa(tid_up)) {
        if (err && err_sz) snprintf(err, err_sz, "Invalid target Title ID %s", tid_up);
        return -1;
    }

    char src_meta[1024];
    snprintf(src_meta, sizeof(src_meta), "%s/Transfer-Metadata/metadata.db", stock_profile_dir);
    struct stat meta_st;
    if (stat(src_meta, &meta_st) < 0 || meta_st.st_size <= 0) {
        if (err && err_sz) snprintf(err, err_sz, "Stock PS5 metadata.db not found; run 'Sync Stock Profile' first.");
        return -1;
    }

    ps5st_mkdir_p(staging_dir);
    uint32_t entry_id = 0x10000U;
    char entry_dir[1024];
    snprintf(entry_dir, sizeof(entry_dir), "%s/assets/%u", staging_dir, entry_id);
    ps5st_mkdir_p(entry_dir);

    DIR *d = opendir(containers_dir);
    if (!d) {
        if (err && err_sz) snprintf(err, err_sz, "Cannot open converted containers dir: %s", containers_dir);
        return -1;
    }
    char *names[128];
    int name_cnt = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && name_cnt < 128) {
        if (ent->d_name[0] == '.') continue;
        if (strcasecmp(ent->d_name, "manifest.json") == 0) continue;
        char fpath[1024];
        snprintf(fpath, sizeof(fpath), "%s/%s", containers_dir, ent->d_name);
        struct stat st;
        if (stat(fpath, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            names[name_cnt++] = strdup(ent->d_name);
        }
    }
    closedir(d);

    if (name_cnt == 0) {
        if (err && err_sz) snprintf(err, err_sz, "No encrypted save files staged for upload");
        return -1;
    }
    if (name_cnt > 1) qsort(names, (size_t)name_cnt, sizeof(char *), cmp_str_ptr);

    out_entry->entry_id = entry_id;
    out_entry->files = calloc((size_t)name_cnt, sizeof(ps5st_upload_file_t));
    if (!out_entry->files) {
        for (int i = 0; i < name_cnt; i++) free(names[i]);
        return -1;
    }

    uint64_t total_size = 0, bu_size = 0;
    for (int i = 0; i < name_cnt; i++) {
        char src_file[1024], dst_file[1024];
        snprintf(src_file, sizeof(src_file), "%s/%s", containers_dir, names[i]);
        snprintf(dst_file, sizeof(dst_file), "%s/%s", entry_dir, names[i]);
        if (ps5st_copy_file(src_file, dst_file) < 0) {
            for (int k = i; k < name_cnt; k++) free(names[k]);
            ps5st_upload_entry_free(out_entry);
            if (err && err_sz) snprintf(err, err_sz, "Failed staging %s", src_file);
            return -1;
        }
        struct stat st;
        stat(dst_file, &st);
        uint64_t fsz = (uint64_t)st.st_size;
        total_size += fsz;
        if (strncmp(names[i], "sdimg_sce_bu_", 13) == 0) bu_size += fsz;

        ps5st_upload_file_t *uf = &out_entry->files[out_entry->file_count++];
        memset(uf, 0, sizeof(*uf));
        snprintf(uf->file_name, sizeof(uf->file_name), "%s", names[i]);
        snprintf(uf->remote_path, sizeof(uf->remote_path),
                 "/user/home/%s/savedata_prospero/%s/%s", uid_low, tid_up, names[i]);
        snprintf(uf->staged_path, sizeof(uf->staged_path), "%s", dst_file);
        uf->size = fsz;

        put_u32_le(uf->header + 0, 0x35504647U); /* GFP5 */
        put_u32_le(uf->header + 4, entry_id);
        put_u64_le(uf->header + 0x20, fsz);
        put_u64_le(uf->header + 0xF0, fsz);
        put_u16_le(uf->header + 0x110, 0x8180U);
        size_t rlen = strlen(uf->remote_path);
        if (rlen >= 1024) rlen = 1023;
        memcpy(uf->header + 276, uf->remote_path, rlen);

        free(names[i]);
    }

    memset(out_entry->final_header, 0, sizeof(out_entry->final_header));
    put_u32_le(out_entry->final_header + 0, 0x35504647U);
    put_u32_le(out_entry->final_header + 4, entry_id);
    out_entry->final_header[274] = 1;

    snprintf(out_db_path, db_cap, "%s/generated-metadata.db", staging_dir);
    if (ps5st_copy_file(src_meta, out_db_path) < 0) {
        ps5st_upload_entry_free(out_entry);
        if (err && err_sz) snprintf(err, err_sz, "Failed copying Stock metadata.db");
        return -1;
    }

    sqlite3 *db = NULL;
    if (sqlite3_open(out_db_path, &db) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        ps5st_upload_entry_free(out_entry);
        if (err && err_sz) snprintf(err, err_sz, "Failed opening generated-metadata.db");
        return -1;
    }

    uint32_t uid_num = (uint32_t)strtoul(uid_low, NULL, 16);
    /* Preserve real user row if present in source metadata */
    int has_user = 0;
    sqlite3_stmt *sel = NULL;
    uint32_t u_id_col = uid_num;
    char u_name[128] = "user", u_login[128] = "user", u_online[128] = "user", u_dir[128] = "";
    char u_pass[128] = "", u_uuid[32] = "0000000000000000";
    int64_t u_type = 0, u_aid = 0, u_target_owner = 1;
    if (sqlite3_prepare_v2(db,
            "SELECT user_id, user_name, user_type, account_id, login_id, online_id, passcode, "
            "np_env, online_user, registered, target_owner, uuid, autologin, auto_signin "
            "FROM user_info_tbl WHERE user_id = ?",
            -1, &sel, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(sel, 1, (sqlite3_int64)uid_num);
        if (sqlite3_step(sel) == SQLITE_ROW) {
            has_user = 1;
            u_id_col = (uint32_t)sqlite3_column_int64(sel, 0);
            const char *s1 = (const char *)sqlite3_column_text(sel, 1);
            u_type = sqlite3_column_int64(sel, 2);
            u_aid = sqlite3_column_int64(sel, 3);
            const char *s4 = (const char *)sqlite3_column_text(sel, 4);
            const char *s5 = (const char *)sqlite3_column_text(sel, 5);
            const char *s6 = (const char *)sqlite3_column_text(sel, 6);
            u_target_owner = sqlite3_column_int64(sel, 10);
            const char *s11 = (const char *)sqlite3_column_text(sel, 11);
            if (s1) snprintf(u_name, sizeof(u_name), "%s", s1);
            if (s4) snprintf(u_login, sizeof(u_login), "%s", s4);
            if (s5) snprintf(u_online, sizeof(u_online), "%s", s5);
            if (s6) snprintf(u_pass, sizeof(u_pass), "%s", s6);
            if (s11) snprintf(u_uuid, sizeof(u_uuid), "%s", s11);
        }
        sqlite3_finalize(sel);
    }
    (void)u_dir;

    sqlite3_exec(db, "DELETE FROM user_info_tbl;", NULL, NULL, NULL);
    sqlite3_exec(db, "DELETE FROM users_savedata_tbl;", NULL, NULL, NULL);
    sqlite3_exec(db, "DELETE FROM dir_entry_info_tbl;", NULL, NULL, NULL);
    sqlite3_exec(db, "DELETE FROM app_info_tbl;", NULL, NULL, NULL);
    sqlite3_exec(db, "DELETE FROM app_service_ac_tbl;", NULL, NULL, NULL);
    sqlite3_exec(db, "DELETE FROM app_service_fgc_tbl;", NULL, NULL, NULL);
    sqlite3_exec(db, "DELETE FROM capture_info_tbl;", NULL, NULL, NULL);

    sqlite3_stmt *ins_u = NULL;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO user_info_tbl VALUES (?, ?, ?, ?, ?, ?, ?, 'np', 1, 1, 0, ?, 1, 1)",
            -1, &ins_u, NULL) == SQLITE_OK) {
        (void)u_target_owner;
        sqlite3_bind_int64(ins_u, 1, (sqlite3_int64)u_id_col);
        sqlite3_bind_text(ins_u, 2, u_name, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(ins_u, 3, has_user ? u_type : 0);
        sqlite3_bind_int64(ins_u, 4, has_user ? u_aid : 0);
        sqlite3_bind_text(ins_u, 5, u_login, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(ins_u, 6, u_online, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(ins_u, 7, u_pass, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(ins_u, 8, u_uuid, -1, SQLITE_TRANSIENT);
        sqlite3_step(ins_u);
        sqlite3_finalize(ins_u);
    }

    sqlite3_stmt *ins_sd = NULL;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO users_savedata_tbl VALUES (?, ?, ?, ?, ?, 1, 1, 0, ?)",
            -1, &ins_sd, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(ins_sd, 1, (sqlite3_int64)uid_num);
        sqlite3_bind_text(ins_sd, 2, tid_up, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(ins_sd, 3, tid_up, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(ins_sd, 4, (sqlite3_int64)total_size);
        sqlite3_bind_int64(ins_sd, 5, (sqlite3_int64)bu_size);
        sqlite3_bind_int64(ins_sd, 6, (sqlite3_int64)time(NULL));
        sqlite3_step(ins_sd);
        sqlite3_finalize(ins_sd);
    }

    char save_dir_path[256];
    snprintf(save_dir_path, sizeof(save_dir_path),
             "/user/home/%s/savedata_prospero/%s/", uid_low, tid_up);
    sqlite3_stmt *ins_de = NULL;
    if (sqlite3_prepare_v2(db,
            "INSERT INTO dir_entry_info_tbl VALUES (?, ?, 1, 3, 0, '', '', ?, ?, ?, 0)",
            -1, &ins_de, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(ins_de, 1, (sqlite3_int64)entry_id);
        sqlite3_bind_text(ins_de, 2, save_dir_path, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(ins_de, 3, (sqlite3_int64)total_size);
        sqlite3_bind_int64(ins_de, 4, (sqlite3_int64)total_size);
        sqlite3_bind_int64(ins_de, 5, (sqlite3_int64)total_size);
        sqlite3_step(ins_de);
        sqlite3_finalize(ins_de);
    }

    sqlite3_close(db);
    return 0;
}

int ps5st_dt_power_prefix(const char *account_id_hex, const char *stock_profile_dir,
                          uint8_t out_prefix[32], char *out_source, size_t src_cap,
                          char *err, size_t err_sz) {
    if (account_id_hex && *account_id_hex) {
        uint64_t val = 0;
        if (ps5st_hex16_to_u64(account_id_hex, &val) < 0) {
            if (err && err_sz) snprintf(err, err_sz, "Invalid PSN account ID");
            return -1;
        }
        uint8_t raw8[8];
        for (int i = 0; i < 8; i++) raw8[7 - i] = (uint8_t)(val >> (8 * i));
        ps5st_sha256(raw8, 8, out_prefix);
        if (out_source && src_cap) snprintf(out_source, src_cap, "PSN account ID");
        return 0;
    }

    char pp_path[1024];
    snprintf(pp_path, sizeof(pp_path), "%s/Transfer-Metadata/pairing.prefix", stock_profile_dir);
    uint8_t *buf = NULL;
    size_t len = 0;
    if (ps5st_read_file_alloc(pp_path, &buf, &len, 64) == 0 && len == 32) {
        memcpy(out_prefix, buf, 32);
        free(buf);
        if (out_source && src_cap) snprintf(out_source, src_cap, "paired console");
        return 0;
    }
    free(buf);

    /* Fallback: single online target_owner UUID from prior metadata.db */
    char meta_path[1024];
    snprintf(meta_path, sizeof(meta_path), "%s/Transfer-Metadata/metadata.db", stock_profile_dir);
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(meta_path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
        sqlite3_stmt *stmt = NULL;
        char uuid_hex[32] = {0};
        int count = 0;
        if (sqlite3_prepare_v2(db,
                "SELECT DISTINCT uuid FROM user_info_tbl WHERE target_owner = 1 AND online_user = 1",
                -1, &stmt, NULL) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char *u = (const char *)sqlite3_column_text(stmt, 0);
                if (u && ps5st_is_valid_hex16(u)) {
                    snprintf(uuid_hex, sizeof(uuid_hex), "%s", u);
                    count++;
                }
            }
            sqlite3_finalize(stmt);
        }
        sqlite3_close(db);
        if (count == 1) {
            uint64_t val = 0;
            ps5st_hex16_to_u64(uuid_hex, &val);
            uint8_t raw8[8];
            for (int i = 0; i < 8; i++) raw8[7 - i] = (uint8_t)(val >> (8 * i));
            ps5st_sha256(raw8, 8, out_prefix);
            if (out_source && src_cap) snprintf(out_source, src_cap, "prior metadata");
            return 0;
        }
    } else if (db) {
        sqlite3_close(db);
    }

    if (err && err_sz) {
        snprintf(err, err_sz,
                 "Stock PS5 needs PSN Account ID or pairing first (Settings -> Pair Stock PS5 or enter Account ID)");
    }
    return -1;
}
