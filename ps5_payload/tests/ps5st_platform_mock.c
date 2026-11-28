#include "ps5st_platform.h"
#include "ps5st_crypto.h"
#include "ps5st_sfo.h"

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_mock_saves_root[512] = "/tmp/ps5st_mock_saves";
static char g_mock_uid[16] = "19acb988";
static char g_mock_aid[17] = "2ce94b4d2e264c29";
static char g_mock_log[8192] = {0};

void ps5st_mock_set_root(const char *root) {
    snprintf(g_mock_saves_root, sizeof(g_mock_saves_root), "%s", root);
    ps5st_mkdir_p(g_mock_saves_root);
}

int ps5st_plat_is_standalone(void) { return 1; }

int ps5st_plat_list_users(ps5st_plat_user_t *out, int max_users) {
    if (max_users < 1) return 0;
    memset(&out[0], 0, sizeof(out[0]));
    snprintf(out[0].id, sizeof(out[0].id), "%s", g_mock_uid);
    snprintf(out[0].name, sizeof(out[0].name), "ModdedUser");
    snprintf(out[0].account_id, sizeof(out[0].account_id), "%s", g_mock_aid);
    return 1;
}

int ps5st_plat_list_saves(ps5st_plat_save_t *out, int max_saves) {
    int cnt = 0;
    char udir[1024];
    snprintf(udir, sizeof(udir), "%s/%s/savedata_prospero", g_mock_saves_root, g_mock_uid);
    DIR *d = opendir(udir);
    if (!d) return 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && cnt < max_saves) {
        if (ent->d_name[0] == '.') continue;
        char tdir[1024];
        snprintf(tdir, sizeof(tdir), "%s/%s", udir, ent->d_name);
        DIR *td = opendir(tdir);
        if (!td) continue;
        struct dirent *fent;
        while ((fent = readdir(td)) != NULL && cnt < max_saves) {
            if (fent->d_name[0] == '.') continue;
            ps5st_plat_save_t *s = &out[cnt++];
            memset(s, 0, sizeof(*s));
            snprintf(s->title_id, sizeof(s->title_id), "%s", ent->d_name);
            snprintf(s->save_name, sizeof(s->save_name), "%s", fent->d_name);
            snprintf(s->path, sizeof(s->path), "%s/%s", tdir, fent->d_name);
            snprintf(s->dir_name, sizeof(s->dir_name), "%s",
                     strncmp(fent->d_name, "sdimg_", 6) == 0 ? fent->d_name + 6 : fent->d_name);
            snprintf(s->uid, sizeof(s->uid), "%s", g_mock_uid);
        }
        closedir(td);
    }
    closedir(d);
    return cnt;
}

int ps5st_plat_ppr_derive(const uint8_t in32[32], uint8_t out40[40]) {
    uint8_t d1[32], d2[32];
    uint8_t b1[33], b2[33];
    memcpy(b1, in32, 32); b1[32] = 1;
    memcpy(b2, in32, 32); b2[32] = 2;
    ps5st_sha256(b1, 33, d1);
    ps5st_sha256(b2, 33, d2);
    memcpy(out40 + 0, d1, 16);
    memcpy(out40 + 16, d1 + 16, 16);
    memcpy(out40 + 32, d2, 8);
    return 0;
}

/* Mock container format: just the raw param.sfo bytes prefixed with "MOCK" */
int ps5st_plat_decrypt_file(const char *src_container, const char *out_dir,
                            int include_sce_sys, char *err, size_t err_sz) {
    (void)include_sce_sys;
    uint8_t *buf = NULL;
    size_t len = 0;
    if (ps5st_read_file_alloc(src_container, &buf, &len, 4 * 1024 * 1024) < 0 || len < 4) {
        free(buf);
        if (err && err_sz) snprintf(err, err_sz, "Invalid mock container");
        return -1;
    }
    const uint8_t *sfo = (memcmp(buf, "MOCK", 4) == 0) ? (buf + 4) : buf;
    size_t slen = (memcmp(buf, "MOCK", 4) == 0) ? (len - 4) : len;
    char sysdir[1024], sfopath[1024];
    snprintf(sysdir, sizeof(sysdir), "%s/sce_sys", out_dir);
    ps5st_mkdir_p(sysdir);
    snprintf(sfopath, sizeof(sfopath), "%s/param.sfo", sysdir);
    int rc = ps5st_write_file_atomic(sfopath, sfo, slen);
    free(buf);
    return rc;
}

static void patch_sfo_aid_in_mem(uint8_t *buf, size_t len, const char *aid_hex) {
    uint64_t val = 0;
    if (ps5st_hex16_to_u64(aid_hex, &val) < 0 || len < 20) return;
    uint32_t key_off = (uint32_t)buf[8] | ((uint32_t)buf[9]<<8) | ((uint32_t)buf[10]<<16) | ((uint32_t)buf[11]<<24);
    uint32_t data_off = (uint32_t)buf[12] | ((uint32_t)buf[13]<<8) | ((uint32_t)buf[14]<<16) | ((uint32_t)buf[15]<<24);
    uint32_t cnt = (uint32_t)buf[16] | ((uint32_t)buf[17]<<8) | ((uint32_t)buf[18]<<16) | ((uint32_t)buf[19]<<24);
    for (uint32_t i = 0; i < cnt; i++) {
        size_t base = 20 + i * 16;
        uint16_t ko = (uint16_t)buf[base] | ((uint16_t)buf[base+1]<<8);
        uint32_t d_off = (uint32_t)buf[base+12] | ((uint32_t)buf[base+13]<<8) | ((uint32_t)buf[base+14]<<16) | ((uint32_t)buf[base+15]<<24);
        size_t ks = key_off + ko;
        if (ks + 11 <= data_off && memcmp(buf + ks, "ACCOUNT_ID", 11) == 0) {
            for (int b = 0; b < 8; b++) buf[data_off + d_off + b] = (uint8_t)(val >> (b * 8));
        }
    }
}

int ps5st_plat_encrypt_dir(const char *files_dir, const char *savename,
                           const char *account_id_hex, const char *out_container,
                           char *err, size_t err_sz) {
    (void)savename;
    char sfopath[1024];
    snprintf(sfopath, sizeof(sfopath), "%s/sce_sys/param.sfo", files_dir);
    uint8_t *sfo = NULL;
    size_t slen = 0;
    if (ps5st_read_file_alloc(sfopath, &sfo, &slen, 1024 * 1024) < 0) {
        if (err && err_sz) snprintf(err, err_sz, "Missing sce_sys/param.sfo");
        return -1;
    }
    patch_sfo_aid_in_mem(sfo, slen, account_id_hex);
    uint8_t *out = malloc(slen + 4);
    memcpy(out, "MOCK", 4);
    memcpy(out + 4, sfo, slen);
    int rc = ps5st_write_file_atomic(out_container, out, slen + 4);
    free(out);
    free(sfo);
    return rc;
}

int ps5st_plat_resign_file(const char *src_container, const char *account_id_hex,
                           const char *out_container, char *err, size_t err_sz) {
    uint8_t *buf = NULL;
    size_t len = 0;
    if (ps5st_read_file_alloc(src_container, &buf, &len, 1024 * 1024) < 0 || len < 24) {
        free(buf);
        if (err && err_sz) snprintf(err, err_sz, "Invalid mock container");
        return -1;
    }
    size_t off = (memcmp(buf, "MOCK", 4) == 0) ? 4 : 0;
    patch_sfo_aid_in_mem(buf + off, len - off, account_id_hex);
    int rc = ps5st_write_file_atomic(out_container, buf, len);
    free(buf);
    return rc;
}

int ps5st_plat_install_save(const char *src_container, const char *uid_hex,
                            char *out_title_id, size_t tid_sz,
                            char *out_dir_name, size_t dir_sz,
                            char *err, size_t err_sz) {
    uint8_t *buf = NULL;
    size_t len = 0;
    if (ps5st_read_file_alloc(src_container, &buf, &len, 1024 * 1024) < 0 || len < 24) {
        free(buf);
        if (err && err_sz) snprintf(err, err_sz, "Invalid container");
        return -1;
    }
    size_t off = (memcmp(buf, "MOCK", 4) == 0) ? 4 : 0;
    ps5st_sfo_info_t info;
    if (ps5st_sfo_parse(buf + off, len - off, &info, err, err_sz) < 0) {
        free(buf);
        return -1;
    }
    free(buf);
    char tdir[1024], dst[1024];
    snprintf(tdir, sizeof(tdir), "%s/%s/savedata_prospero/%s",
             g_mock_saves_root, uid_hex, info.title_id);
    ps5st_mkdir_p(tdir);
    snprintf(dst, sizeof(dst), "%s/sdimg_%s", tdir, info.savedata_directory[0] ? info.savedata_directory : "SAVEDATA00");
    if (ps5st_copy_file(src_container, dst) < 0) return -1;
    if (out_title_id && tid_sz) snprintf(out_title_id, tid_sz, "%s", info.title_id);
    if (out_dir_name && dir_sz) snprintf(out_dir_name, dir_sz, "%s", info.savedata_directory);
    return 0;
}

int ps5st_plat_delete_user_saves(const char *uid_hex, const char *title_id,
                                 const char **keep_names, int keep_count,
                                 char *err, size_t err_sz) {
    (void)err; (void)err_sz;
    char tdir[1024];
    snprintf(tdir, sizeof(tdir), "%s/%s/savedata_prospero/%s", g_mock_saves_root, uid_hex, title_id);
    DIR *d = opendir(tdir);
    if (!d) return 0;
    int del = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        int keep = 0;
        for (int i = 0; i < keep_count; i++) {
            if (strcmp(ent->d_name, keep_names[i]) == 0 ||
                (strncmp(ent->d_name, "sdimg_", 6) == 0 && strcmp(ent->d_name + 6, keep_names[i]) == 0)) {
                keep = 1;
                break;
            }
        }
        if (!keep) {
            char fp[1024];
            snprintf(fp, sizeof(fp), "%s/%s", tdir, ent->d_name);
            unlink(fp);
            del++;
        }
    }
    closedir(d);
    return del;
}

void ps5st_plat_notify(const char *fmt, ...) { (void)fmt; }

void ps5st_plat_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    size_t cur = strlen(g_mock_log);
    if (cur < sizeof(g_mock_log) - 1) {
        vsnprintf(g_mock_log + cur, sizeof(g_mock_log) - cur, fmt, ap);
    }
    va_end(ap);
}

size_t ps5st_plat_get_log(char *buf, size_t cap) {
    size_t n = strlen(g_mock_log);
    if (n >= cap) n = cap - 1;
    memcpy(buf, g_mock_log, n);
    buf[n] = '\0';
    return n;
}
