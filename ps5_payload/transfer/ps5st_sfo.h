#ifndef PS5ST_SFO_H
#define PS5ST_SFO_H

#include "ps5st_json.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char title_id[32];
    char savedata_directory[256];
    char account_id_canonical[17]; /* 16-hex lowercase */
} ps5st_sfo_info_t;

int ps5st_is_valid_ppsa(const char *tid);
int ps5st_is_valid_hex8(const char *s);
int ps5st_is_valid_hex16(const char *s);

/* Normalize 16-hex, 0x-prefixed hex, or unsigned decimal uint64 string into 16-hex lowercase.
 * If allow_empty != 0 and trimmed input is empty, writes "" and returns 0. */
int ps5st_normalize_account_hex(const char *input, int allow_empty, char out_hex17[17],
                                char *err, size_t err_sz);

/* Convert 16-hex canonical account ID to decimal string, or 8-byte little-endian SFO bytes, or reversed 16-hex. */
int ps5st_hex16_to_u64(const char *hex16, uint64_t *out);
void ps5st_reverse_hex16(const char *hex16, char out17[17]);

/* Parse param.sfo bytes in memory. Returns 0 on success, -1 on invalid format. */
int ps5st_sfo_parse(const uint8_t *buf, size_t len, ps5st_sfo_info_t *out,
                    char *err, size_t err_sz);

/* Patch TITLE_ID entry + all ASCII occurrences of from_tid -> to_tid in-place in buf. */
int ps5st_sfo_patch_title_id(uint8_t *buf, size_t len,
                             const char *from_tid, const char *to_tid,
                             int *out_hits, char *err, size_t err_sz);

/* Recursively find every param.sfo under dir_path and patch from_tid -> to_tid. */
int ps5st_reregion_dir(const char *dir_path, const char *from_tid, const char *to_tid,
                       int *out_sfo_count, int *out_hits, char *err, size_t err_sz);

/* Scan a param.sfo file or PS4 USB folder up to depth 3 and append JSON object {"accounts":[...]} to sb. */
int ps5st_detect_accounts_json(const char *path, ps5st_sb_t *out_sb,
                               char *err, size_t err_sz);

/* Read entire file into heap buffer (caller frees). */
int ps5st_read_file_alloc(const char *path, uint8_t **out_buf, size_t *out_len, size_t max_bytes);
int ps5st_write_file_atomic(const char *path, const uint8_t *buf, size_t len);
int ps5st_mkdir_p(const char *path);
int ps5st_copy_file(const char *src, const char *dst);
int ps5st_rm_rf(const char *path);

#ifdef __cplusplus
}
#endif

#endif
