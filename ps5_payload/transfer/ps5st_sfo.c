#include "ps5st_sfo.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static uint16_t get_u16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

int ps5st_is_valid_ppsa(const char *tid) {
    if (!tid || strlen(tid) != 9) return 0;
    if (memcmp(tid, "PPSA", 4) != 0) return 0;
    for (int i = 4; i < 9; i++) {
        if (!isdigit((unsigned char)tid[i])) return 0;
    }
    return 1;
}

int ps5st_is_valid_hex8(const char *s) {
    if (!s || strlen(s) != 8) return 0;
    for (int i = 0; i < 8; i++) {
        if (!isxdigit((unsigned char)s[i])) return 0;
    }
    return 1;
}

int ps5st_is_valid_hex16(const char *s) {
    if (!s || strlen(s) != 16) return 0;
    for (int i = 0; i < 16; i++) {
        if (!isxdigit((unsigned char)s[i])) return 0;
    }
    return 1;
}

int ps5st_normalize_account_hex(const char *input, int allow_empty, char out_hex17[17],
                                char *err, size_t err_sz) {
    if (!input) input = "";
    while (*input && isspace((unsigned char)*input)) input++;
    size_t len = strlen(input);
    while (len > 0 && isspace((unsigned char)input[len - 1])) len--;

    if (len == 0) {
        if (allow_empty) {
            out_hex17[0] = '\0';
            return 0;
        }
        if (err && err_sz) snprintf(err, err_sz, "Account ID is required");
        return -1;
    }

    char tmp[64];
    if (len >= sizeof(tmp)) {
        if (err && err_sz) snprintf(err, err_sz, "Account ID is too long");
        return -1;
    }
    for (size_t i = 0; i < len; i++) tmp[i] = (char)tolower((unsigned char)input[i]);
    tmp[len] = '\0';

    const char *p = tmp;
    if (p[0] == '0' && p[1] == 'x') p += 2;
    if (ps5st_is_valid_hex16(p)) {
        memcpy(out_hex17, p, 17);
        return 0;
    }

    int all_digits = (*p != '\0');
    for (size_t i = 0; p[i]; i++) {
        if (!isdigit((unsigned char)p[i])) {
            all_digits = 0;
            break;
        }
    }
    if (all_digits && strlen(p) != 16) {
        errno = 0;
        char *endp = NULL;
        unsigned long long v = strtoull(p, &endp, 10);
        if (errno == 0 && endp && *endp == '\0') {
            snprintf(out_hex17, 17, "%016llx", v);
            return 0;
        }
    }

    if (err && err_sz) {
        snprintf(err, err_sz,
                 "Account ID must be 16 hexadecimal characters or a decimal PSN Account ID");
    }
    return -1;
}

int ps5st_hex16_to_u64(const char *hex16, uint64_t *out) {
    if (!ps5st_is_valid_hex16(hex16)) return -1;
    char *endp = NULL;
    errno = 0;
    unsigned long long v = strtoull(hex16, &endp, 16);
    if (errno != 0 || !endp || *endp != '\0') return -1;
    *out = (uint64_t)v;
    return 0;
}

void ps5st_reverse_hex16(const char *hex16, char out17[17]) {
    for (int i = 0; i < 8; i++) {
        out17[i * 2] = (char)tolower((unsigned char)hex16[(7 - i) * 2]);
        out17[i * 2 + 1] = (char)tolower((unsigned char)hex16[(7 - i) * 2 + 1]);
    }
    out17[16] = '\0';
}

int ps5st_sfo_parse(const uint8_t *buf, size_t len, ps5st_sfo_info_t *out,
                    char *err, size_t err_sz) {
    memset(out, 0, sizeof(*out));
    if (!buf || len < 20 || memcmp(buf, "\x00PSF", 4) != 0) {
        if (err && err_sz) snprintf(err, err_sz, "Invalid param.sfo (bad magic)");
        return -1;
    }
    uint32_t key_off = get_u32_le(buf + 8);
    uint32_t data_off = get_u32_le(buf + 12);
    uint32_t count = get_u32_le(buf + 16);
    if (count > (len - 20) / 16 || key_off < 20 + count * 16 ||
        key_off >= data_off || data_off > len) {
        if (err && err_sz) snprintf(err, err_sz, "Invalid param.sfo header offsets");
        return -1;
    }

    for (uint32_t i = 0; i < count; i++) {
        size_t base = 20 + (size_t)i * 16;
        uint16_t k_off = get_u16_le(buf + base);
        uint16_t fmt = get_u16_le(buf + base + 2);
        uint32_t used_len = get_u32_le(buf + base + 4);
        uint32_t max_len = get_u32_le(buf + base + 8);
        uint32_t d_off = get_u32_le(buf + base + 12);

        size_t ks = (size_t)key_off + k_off;
        if (ks >= data_off) {
            if (err && err_sz) snprintf(err, err_sz, "Invalid param.sfo key offset");
            return -1;
        }
        const uint8_t *nul = memchr(buf + ks, 0, data_off - ks);
        if (!nul) {
            if (err && err_sz) snprintf(err, err_sz, "Unterminated param.sfo key");
            return -1;
        }
        size_t klen = (size_t)(nul - (buf + ks));
        size_t vs = (size_t)data_off + d_off;
        if (used_len > max_len || vs > len || max_len > len - vs) {
            if (err && err_sz) snprintf(err, err_sz, "Invalid param.sfo data bounds");
            return -1;
        }

        if (fmt == 0x0204 && klen == 8 && memcmp(buf + ks, "TITLE_ID", 8) == 0) {
            size_t copy = used_len < sizeof(out->title_id) - 1 ? used_len : sizeof(out->title_id) - 1;
            memcpy(out->title_id, buf + vs, copy);
            out->title_id[copy] = '\0';
        } else if (fmt == 0x0204 && klen == 18 && memcmp(buf + ks, "SAVEDATA_DIRECTORY", 18) == 0) {
            size_t copy = used_len < sizeof(out->savedata_directory) - 1
                              ? used_len
                              : sizeof(out->savedata_directory) - 1;
            memcpy(out->savedata_directory, buf + vs, copy);
            out->savedata_directory[copy] = '\0';
        } else if (klen == 10 && memcmp(buf + ks, "ACCOUNT_ID", 10) == 0 && used_len >= 8) {
            uint64_t aid = 0;
            for (int b = 7; b >= 0; b--) aid = (aid << 8) | buf[vs + b];
            snprintf(out->account_id_canonical, sizeof(out->account_id_canonical),
                     "%016llx", (unsigned long long)aid);
        }
    }
    return 0;
}

int ps5st_sfo_patch_title_id(uint8_t *buf, size_t len,
                             const char *from_tid, const char *to_tid,
                             int *out_hits, char *err, size_t err_sz) {
    char from_up[16], to_up[16];
    if (!from_tid || !to_tid || strlen(from_tid) != 9 || strlen(to_tid) != 9) {
        if (err && err_sz) snprintf(err, err_sz, "Both source and target Title IDs must match PPSA#####");
        return -1;
    }
    for (int i = 0; i < 9; i++) {
        from_up[i] = (char)toupper((unsigned char)from_tid[i]);
        to_up[i] = (char)toupper((unsigned char)to_tid[i]);
    }
    from_up[9] = '\0';
    to_up[9] = '\0';
    if (!ps5st_is_valid_ppsa(from_up) || !ps5st_is_valid_ppsa(to_up)) {
        if (err && err_sz) snprintf(err, err_sz, "Both source and target Title IDs must match PPSA#####");
        return -1;
    }

    ps5st_sfo_info_t info;
    if (ps5st_sfo_parse(buf, len, &info, err, err_sz) < 0) return -1;
    if (!info.title_id[0]) {
        if (err && err_sz) snprintf(err, err_sz, "param.sfo has no TITLE_ID field");
        return -1;
    }
    char cur_up[32];
    size_t tlen = strlen(info.title_id);
    if (tlen != 9) {
        if (err && err_sz) snprintf(err, err_sz, "param.sfo TITLE_ID is %s, expected %s", info.title_id, from_up);
        return -1;
    }
    for (size_t i = 0; i < 9; i++) cur_up[i] = (char)toupper((unsigned char)info.title_id[i]);
    cur_up[9] = '\0';
    if (strcmp(cur_up, from_up) != 0) {
        if (err && err_sz) snprintf(err, err_sz, "param.sfo TITLE_ID is %s, expected %s", info.title_id, from_up);
        return -1;
    }

    /* Update TITLE_ID entry explicitly first to validate max_len and set used_len = 10 */
    uint32_t key_off = get_u32_le(buf + 8);
    uint32_t data_off = get_u32_le(buf + 12);
    uint32_t count = get_u32_le(buf + 16);
    int found_entry = 0;
    size_t title_index_base = 0, title_val_start = 0;
    uint32_t title_max_len = 0;
    for (uint32_t i = 0; i < count; i++) {
        size_t base = 20 + (size_t)i * 16;
        uint16_t k_off = get_u16_le(buf + base);
        size_t ks = (size_t)key_off + k_off;
        if (ks + 9 <= data_off && memcmp(buf + ks, "TITLE_ID", 9) == 0) {
            title_index_base = base;
            title_max_len = get_u32_le(buf + base + 8);
            title_val_start = (size_t)data_off + get_u32_le(buf + base + 12);
            found_entry = 1;
            break;
        }
    }
    if (!found_entry || title_max_len < 10) {
        if (err && err_sz) snprintf(err, err_sz, "param.sfo TITLE_ID max_len too small");
        return -1;
    }

    /* Replace all exact ASCII occurrences of original TITLE_ID string anywhere in SFO */
    int hits = 0;
    for (size_t i = 0; i + 9 <= len; ) {
        if (memcmp(buf + i, info.title_id, 9) == 0) {
            memcpy(buf + i, to_up, 9);
            hits++;
            i += 9;
        } else {
            i++;
        }
    }

    put_u32_le(buf + title_index_base + 4, 10);
    memset(buf + title_val_start, 0, title_max_len);
    memcpy(buf + title_val_start, to_up, 9);
    if (out_hits) *out_hits = hits;
    return 0;
}

static int reregion_walk(const char *dir_path, const char *from_tid, const char *to_tid,
                         int *sfo_count, int *total_hits, char *err, size_t err_sz) {
    DIR *d = opendir(dir_path);
    if (!d) {
        if (err && err_sz) snprintf(err, err_sz, "Cannot open dir %s: %s", dir_path, strerror(errno));
        return -1;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        size_t plen = strlen(dir_path) + 1 + strlen(ent->d_name) + 1;
        char *child = malloc(plen);
        if (!child) { closedir(d); return -1; }
        snprintf(child, plen, "%s/%s", dir_path, ent->d_name);

        struct stat st;
        if (lstat(child, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                if (reregion_walk(child, from_tid, to_tid, sfo_count, total_hits, err, err_sz) < 0) {
                    free(child);
                    closedir(d);
                    return -1;
                }
            } else if (S_ISREG(st.st_mode) && strcasecmp(ent->d_name, "param.sfo") == 0) {
                uint8_t *buf = NULL;
                size_t len = 0;
                if (ps5st_read_file_alloc(child, &buf, &len, 4 * 1024 * 1024) < 0) {
                    if (err && err_sz) snprintf(err, err_sz, "Failed reading %s", child);
                    free(child);
                    closedir(d);
                    return -1;
                }
                int hits = 0;
                if (ps5st_sfo_patch_title_id(buf, len, from_tid, to_tid, &hits, err, err_sz) < 0 ||
                    ps5st_write_file_atomic(child, buf, len) < 0) {
                    free(buf);
                    free(child);
                    closedir(d);
                    return -1;
                }
                free(buf);
                (*sfo_count)++;
                (*total_hits) += hits;
            }
        }
        free(child);
    }
    closedir(d);
    return 0;
}

int ps5st_reregion_dir(const char *dir_path, const char *from_tid, const char *to_tid,
                       int *out_sfo_count, int *out_hits, char *err, size_t err_sz) {
    int sfo_count = 0, hits = 0;
    if (reregion_walk(dir_path, from_tid, to_tid, &sfo_count, &hits, err, err_sz) < 0) return -1;
    if (sfo_count == 0) {
        if (err && err_sz) snprintf(err, err_sz, "No param.sfo found in decrypted save");
        return -1;
    }
    if (out_sfo_count) *out_sfo_count = sfo_count;
    if (out_hits) *out_hits = hits;
    return 0;
}

typedef struct {
    char hex[17];
    char title_id[32];
    char source[512];
} detected_acct_t;

static void add_detected(detected_acct_t *arr, int *cnt, int max,
                         const char *hex16, const char *source, const char *tid) {
    char norm[17];
    for (int i = 0; i < 16; i++) norm[i] = (char)tolower((unsigned char)hex16[i]);
    norm[16] = '\0';
    if (strcmp(norm, "0000000000000000") == 0) return;
    for (int i = 0; i < *cnt; i++) {
        if (strcmp(arr[i].hex, norm) == 0) return;
    }
    if (*cnt >= max) return;
    memcpy(arr[*cnt].hex, norm, 17);
    snprintf(arr[*cnt].title_id, sizeof(arr[*cnt].title_id), "%s", tid ? tid : "");
    snprintf(arr[*cnt].source, sizeof(arr[*cnt].source), "%s", source ? source : "");
    (*cnt)++;
}

static void scan_usb_dir(const char *dir_path, int depth,
                         detected_acct_t *arr, int *cnt, int max) {
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        size_t plen = strlen(dir_path) + 1 + strlen(ent->d_name) + 1;
        char *child = malloc(plen);
        if (!child) break;
        snprintf(child, plen, "%s/%s", dir_path, ent->d_name);
        struct stat st;
        if (stat(child, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                if (ps5st_is_valid_hex16(ent->d_name)) {
                    add_detected(arr, cnt, max, ent->d_name, child, "");
                }
                if (depth < 3) scan_usb_dir(child, depth + 1, arr, cnt, max);
            } else if (S_ISREG(st.st_mode) && strcasecmp(ent->d_name, "param.sfo") == 0) {
                uint8_t *buf = NULL;
                size_t len = 0;
                if (ps5st_read_file_alloc(child, &buf, &len, 1024 * 1024) == 0) {
                    ps5st_sfo_info_t info;
                    if (ps5st_sfo_parse(buf, len, &info, NULL, 0) == 0 && info.account_id_canonical[0]) {
                        add_detected(arr, cnt, max, info.account_id_canonical, child, info.title_id);
                    }
                    free(buf);
                }
            }
        }
        free(child);
    }
    closedir(d);
}

int ps5st_detect_accounts_json(const char *path, ps5st_sb_t *out_sb,
                               char *err, size_t err_sz) {
    struct stat st;
    if (!path || stat(path, &st) < 0) {
        if (err && err_sz) snprintf(err, err_sz, "Path not found: %s", path ? path : "");
        return -1;
    }

    detected_acct_t *found = calloc(64, sizeof(detected_acct_t));
    if (!found) return -1;
    int cnt = 0;

    if (S_ISREG(st.st_mode)) {
        uint8_t *buf = NULL;
        size_t len = 0;
        if (ps5st_read_file_alloc(path, &buf, &len, 2 * 1024 * 1024) < 0) {
            free(found);
            if (err && err_sz) snprintf(err, err_sz, "Cannot read file: %s", path);
            return -1;
        }
        ps5st_sfo_info_t info;
        if (ps5st_sfo_parse(buf, len, &info, err, err_sz) < 0) {
            free(buf);
            free(found);
            return -1;
        }
        free(buf);
        if (info.account_id_canonical[0]) {
            add_detected(found, &cnt, 64, info.account_id_canonical, path, info.title_id);
        }
    } else if (S_ISDIR(st.st_mode)) {
        const char *base = strrchr(path, '/');
        base = base ? base + 1 : path;
        if (ps5st_is_valid_hex16(base)) add_detected(found, &cnt, 64, base, path, "");
        char sub1[1024], sub2[1024];
        snprintf(sub1, sizeof(sub1), "%s/PS4/SAVEDATA", path);
        snprintf(sub2, sizeof(sub2), "%s/SAVEDATA", path);
        scan_usb_dir(sub1, 0, found, &cnt, 64);
        scan_usb_dir(sub2, 0, found, &cnt, 64);
        scan_usb_dir(path, 0, found, &cnt, 64);
    }

    ps5st_sb_append(out_sb, "{\"accounts\":[");
    for (int i = 0; i < cnt; i++) {
        uint64_t dec = 0;
        ps5st_hex16_to_u64(found[i].hex, &dec);
        if (i > 0) ps5st_sb_append(out_sb, ",");
        ps5st_sb_append(out_sb, "{\"account_id_hex\":");
        ps5st_sb_append_json_str(out_sb, found[i].hex);
        ps5st_sb_appendf(out_sb, ",\"decimal\":\"%llu\",\"title_id\":", (unsigned long long)dec);
        ps5st_sb_append_json_str(out_sb, found[i].title_id);
        ps5st_sb_append(out_sb, ",\"source\":");
        ps5st_sb_append_json_str(out_sb, found[i].source);
        ps5st_sb_append(out_sb, "}");
    }
    ps5st_sb_append(out_sb, "]}");
    free(found);
    return 0;
}

int ps5st_read_file_alloc(const char *path, uint8_t **out_buf, size_t *out_len, size_t max_bytes) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size < 0 || (size_t)st.st_size > max_bytes) {
        close(fd);
        return -1;
    }
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = malloc(sz ? sz : 1);
    if (!buf) {
        close(fd);
        return -1;
    }
    size_t done = 0;
    while (done < sz) {
        ssize_t n = read(fd, buf + done, sz - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            free(buf);
            close(fd);
            return -1;
        }
        done += (size_t)n;
    }
    close(fd);
    *out_buf = buf;
    *out_len = sz;
    return 0;
}

int ps5st_write_file_atomic(const char *path, const uint8_t *buf, size_t len) {
    size_t tlen = strlen(path) + 32;
    char *tmp = malloc(tlen);
    if (!tmp) return -1;
    snprintf(tmp, tlen, "%s.%d.tmp", path, (int)getpid());
    int fd = open(tmp, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) {
        free(tmp);
        return -1;
    }
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, buf + done, len - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            close(fd);
            unlink(tmp);
            free(tmp);
            return -1;
        }
        done += (size_t)n;
    }
    fsync(fd);
    close(fd);
    if (rename(tmp, path) < 0) {
        unlink(tmp);
        free(tmp);
        return -1;
    }
    free(tmp);
    return 0;
}

int ps5st_mkdir_p(const char *path) {
    if (!path || !*path) return -1;
    size_t len = strlen(path);
    char *copy = malloc(len + 1);
    if (!copy) return -1;
    memcpy(copy, path, len + 1);
    for (size_t i = 1; i < len; i++) {
        if (copy[i] == '/') {
            copy[i] = '\0';
            if (mkdir(copy, 0777) < 0 && errno != EEXIST) {
                free(copy);
                return -1;
            }
            copy[i] = '/';
        }
    }
    if (mkdir(copy, 0777) < 0 && errno != EEXIST) {
        free(copy);
        return -1;
    }
    free(copy);
    return 0;
}

int ps5st_copy_file(const char *src, const char *dst) {
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    size_t tlen = strlen(dst) + 32;
    char *tmp = malloc(tlen);
    if (!tmp) { close(in); return -1; }
    snprintf(tmp, tlen, "%s.%d.tmp", dst, (int)getpid());
    int out = open(tmp, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (out < 0) {
        free(tmp);
        close(in);
        return -1;
    }
    uint8_t *buf = malloc(128 * 1024);
    if (!buf) {
        close(out);
        unlink(tmp);
        free(tmp);
        close(in);
        return -1;
    }
    int err_flag = 0;
    ssize_t r;
    while ((r = read(in, buf, 128 * 1024)) > 0) {
        size_t off = 0;
        while (off < (size_t)r) {
            ssize_t w = write(out, buf + off, (size_t)r - off);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { err_flag = 1; break; }
            off += (size_t)w;
        }
        if (err_flag) break;
    }
    if (r < 0) err_flag = 1;
    free(buf);
    if (!err_flag) fsync(out);
    close(out);
    close(in);
    if (err_flag || rename(tmp, dst) < 0) {
        unlink(tmp);
        free(tmp);
        return -1;
    }
    free(tmp);
    return 0;
}

int ps5st_rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) < 0) return (errno == ENOENT) ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path);
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *ent;
    int rc = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        size_t plen = strlen(path) + 1 + strlen(ent->d_name) + 1;
        char *child = malloc(plen);
        if (!child) { rc = -1; break; }
        snprintf(child, plen, "%s/%s", path, ent->d_name);
        if (ps5st_rm_rf(child) < 0) rc = -1;
        free(child);
    }
    closedir(d);
    if (rmdir(path) < 0) rc = -1;
    return rc;
}
