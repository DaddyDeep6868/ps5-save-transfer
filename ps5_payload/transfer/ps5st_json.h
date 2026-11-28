#ifndef PS5ST_JSON_H
#define PS5ST_JSON_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} ps5st_sb_t;

void ps5st_sb_init(ps5st_sb_t *sb, size_t initial_cap);
void ps5st_sb_free(ps5st_sb_t *sb);
int ps5st_sb_append_n(ps5st_sb_t *sb, const char *s, size_t n);
int ps5st_sb_append(ps5st_sb_t *sb, const char *s);
int ps5st_sb_appendf(ps5st_sb_t *sb, const char *fmt, ...);
int ps5st_sb_append_json_str(ps5st_sb_t *sb, const char *s);
int ps5st_sb_append_hex(ps5st_sb_t *sb, const uint8_t *data, size_t n);

/* Minimal read-only JSON field extraction helpers (returns 0 on success, -1 if missing/wrong type). */
int ps5st_jget_str(const char *json, const char *key, char *out, size_t cap);
int ps5st_jget_i64(const char *json, const char *key, int64_t *out);
int ps5st_jget_bool(const char *json, const char *key, int *out);
int ps5st_jget_obj(const char *json, const char *key, char *out, size_t cap);
int ps5st_jget_arr(const char *json, const char *key, char *out, size_t cap);

/* Dynamic allocation variants for large values/arrays */
char *ps5st_jget_raw_alloc(const char *json, const char *key);

/* Iterate top-level elements of a JSON array "[...]" starting at *cursor.
 * Initialize *cursor = NULL before first call. Caller frees *elem_out.
 * Returns 1 if element yielded, 0 when finished, -1 on syntax error. */
int ps5st_jarr_next(const char *arr_json, const char **cursor, char **elem_out);

#ifdef __cplusplus
}
#endif

#endif
