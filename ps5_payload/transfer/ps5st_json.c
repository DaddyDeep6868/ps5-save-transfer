#include "ps5st_json.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void ps5st_sb_init(ps5st_sb_t *sb, size_t initial_cap) {
    memset(sb, 0, sizeof(*sb));
    if (initial_cap < 256) initial_cap = 256;
    sb->data = malloc(initial_cap);
    if (sb->data) {
        sb->cap = initial_cap;
        sb->data[0] = '\0';
    }
}

void ps5st_sb_free(ps5st_sb_t *sb) {
    if (!sb) return;
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

static int sb_ensure(ps5st_sb_t *sb, size_t extra) {
    if (!sb->data) ps5st_sb_init(sb, 512);
    if (!sb->data) return -1;
    if (sb->len + extra + 1 <= sb->cap) return 0;
    size_t new_cap = sb->cap ? sb->cap : 512;
    while (new_cap < sb->len + extra + 1) {
        if (new_cap > (size_t)256 * 1024 * 1024) return -1;
        new_cap *= 2;
    }
    char *p = realloc(sb->data, new_cap);
    if (!p) return -1;
    sb->data = p;
    sb->cap = new_cap;
    return 0;
}

int ps5st_sb_append_n(ps5st_sb_t *sb, const char *s, size_t n) {
    if (sb_ensure(sb, n) < 0) return -1;
    if (n > 0 && s) memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
    return 0;
}

int ps5st_sb_append(ps5st_sb_t *sb, const char *s) {
    if (!s) return 0;
    return ps5st_sb_append_n(sb, s, strlen(s));
}

int ps5st_sb_appendf(ps5st_sb_t *sb, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int needed = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (needed < 0) {
        va_end(ap2);
        return -1;
    }
    if (sb_ensure(sb, (size_t)needed) < 0) {
        va_end(ap2);
        return -1;
    }
    vsnprintf(sb->data + sb->len, (size_t)needed + 1, fmt, ap2);
    va_end(ap2);
    sb->len += (size_t)needed;
    return 0;
}

int ps5st_sb_append_json_str(ps5st_sb_t *sb, const char *s) {
    static const char hex[] = "0123456789abcdef";
    if (ps5st_sb_append_n(sb, "\"", 1) < 0) return -1;
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            unsigned char c = *p;
            if (c == '"' || c == '\\') {
                char tmp[2] = {'\\', (char)c};
                if (ps5st_sb_append_n(sb, tmp, 2) < 0) return -1;
            } else if (c == '\b') {
                if (ps5st_sb_append_n(sb, "\\b", 2) < 0) return -1;
            } else if (c == '\f') {
                if (ps5st_sb_append_n(sb, "\\f", 2) < 0) return -1;
            } else if (c == '\n') {
                if (ps5st_sb_append_n(sb, "\\n", 2) < 0) return -1;
            } else if (c == '\r') {
                if (ps5st_sb_append_n(sb, "\\r", 2) < 0) return -1;
            } else if (c == '\t') {
                if (ps5st_sb_append_n(sb, "\\t", 2) < 0) return -1;
            } else if (c < 0x20) {
                char tmp[7] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15], 0};
                if (ps5st_sb_append_n(sb, tmp, 6) < 0) return -1;
            } else {
                if (ps5st_sb_append_n(sb, (const char *)p, 1) < 0) return -1;
            }
        }
    }
    return ps5st_sb_append_n(sb, "\"", 1);
}

int ps5st_sb_append_hex(ps5st_sb_t *sb, const uint8_t *data, size_t n) {
    static const char hex[] = "0123456789abcdef";
    if (sb_ensure(sb, n * 2) < 0) return -1;
    for (size_t i = 0; i < n; i++) {
        sb->data[sb->len++] = hex[data[i] >> 4];
        sb->data[sb->len++] = hex[data[i] & 0xF];
    }
    sb->data[sb->len] = '\0';
    return 0;
}

static const char *skip_ws(const char *p) {
    while (p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

static const char *skip_string(const char *p) {
    if (!p || *p != '"') return NULL;
    p++;
    while (*p) {
        if (*p == '\\') {
            p++;
            if (!*p) return NULL;
            p++;
        } else if (*p == '"') {
            return p + 1;
        } else {
            p++;
        }
    }
    return NULL;
}

static const char *skip_value(const char *p) {
    p = skip_ws(p);
    if (!p || !*p) return NULL;
    if (*p == '"') return skip_string(p);
    if (*p == '{' || *p == '[') {
        char open = *p;
        char close = (open == '{') ? '}' : ']';
        int depth = 1;
        p++;
        while (*p && depth > 0) {
            if (*p == '"') {
                p = skip_string(p);
                if (!p) return NULL;
                continue;
            }
            if (*p == open) depth++;
            else if (*p == close) depth--;
            p++;
        }
        return depth == 0 ? p : NULL;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' &&
           !isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

static int decode_json_string(const char *start, const char *end, char *out, size_t cap) {
    if (!start || !end || end < start + 2 || *start != '"') return -1;
    size_t pos = 0;
    const char *p = start + 1;
    const char *lim = end - 1;
    while (p < lim) {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\' && p < lim) {
            char esc = *p++;
            if (esc == '"' || esc == '\\' || esc == '/') c = (unsigned char)esc;
            else if (esc == 'b') c = '\b';
            else if (esc == 'f') c = '\f';
            else if (esc == 'n') c = '\n';
            else if (esc == 'r') c = '\r';
            else if (esc == 't') c = '\t';
            else if (esc == 'u' && p + 4 <= lim) {
                unsigned code = 0;
                int ok = 1;
                for (int i = 0; i < 4; i++) {
                    char h = p[i];
                    code <<= 4;
                    if (h >= '0' && h <= '9') code |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') code |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') code |= (unsigned)(h - 'A' + 10);
                    else { ok = 0; break; }
                }
                if (ok) {
                    p += 4;
                    if (code < 0x80) {
                        c = (unsigned char)code;
                    } else if (code < 0x800) {
                        if (pos + 2 < cap) {
                            out[pos++] = (char)(0xC0 | (code >> 6));
                            out[pos++] = (char)(0x80 | (code & 0x3F));
                        }
                        continue;
                    } else {
                        if (pos + 3 < cap) {
                            out[pos++] = (char)(0xE0 | (code >> 12));
                            out[pos++] = (char)(0x80 | ((code >> 6) & 0x3F));
                            out[pos++] = (char)(0x80 | (code & 0x3F));
                        }
                        continue;
                    }
                } else {
                    c = (unsigned char)esc;
                }
            } else {
                c = (unsigned char)esc;
            }
        }
        if (pos + 1 < cap) out[pos++] = (char)c;
    }
    if (cap > 0) out[pos < cap ? pos : cap - 1] = '\0';
    return 0;
}

static int find_top_value(const char *json, const char *key,
                          const char **val_start, const char **val_end) {
    if (!json || !key) return -1;
    const char *p = skip_ws(json);
    if (!p || *p != '{') return -1;
    p++;
    size_t klen = strlen(key);
    while (*p) {
        p = skip_ws(p);
        if (*p == '}') return -1;
        if (*p == ',') { p++; continue; }
        if (*p != '"') return -1;
        const char *k_end = skip_string(p);
        if (!k_end) return -1;
        char decoded_key[256];
        decode_json_string(p, k_end, decoded_key, sizeof(decoded_key));
        int match = (strlen(decoded_key) == klen && strcmp(decoded_key, key) == 0);
        p = skip_ws(k_end);
        if (*p != ':') return -1;
        p = skip_ws(p + 1);
        const char *v_end = skip_value(p);
        if (!v_end) return -1;
        if (match) {
            *val_start = p;
            *val_end = v_end;
            return 0;
        }
        p = v_end;
    }
    return -1;
}

int ps5st_jget_str(const char *json, const char *key, char *out, size_t cap) {
    const char *vs = NULL, *ve = NULL;
    if (find_top_value(json, key, &vs, &ve) < 0) return -1;
    if (*vs == 'n') { /* null -> empty string? treat as missing */
        return -1;
    }
    if (*vs != '"') return -1;
    return decode_json_string(vs, ve, out, cap);
}

int ps5st_jget_i64(const char *json, const char *key, int64_t *out) {
    const char *vs = NULL, *ve = NULL;
    if (find_top_value(json, key, &vs, &ve) < 0) return -1;
    if (*vs != '-' && !isdigit((unsigned char)*vs)) return -1;
    char buf[64];
    size_t n = (size_t)(ve - vs);
    if (n == 0 || n >= sizeof(buf)) return -1;
    memcpy(buf, vs, n);
    buf[n] = '\0';
    char *endp = NULL;
    long long v = strtoll(buf, &endp, 10);
    if (!endp || *endp != '\0') return -1;
    *out = (int64_t)v;
    return 0;
}

int ps5st_jget_bool(const char *json, const char *key, int *out) {
    const char *vs = NULL, *ve = NULL;
    if (find_top_value(json, key, &vs, &ve) < 0) return -1;
    size_t n = (size_t)(ve - vs);
    if (n == 4 && memcmp(vs, "true", 4) == 0) {
        *out = 1;
        return 0;
    }
    if (n == 5 && memcmp(vs, "false", 5) == 0) {
        *out = 0;
        return 0;
    }
    return -1;
}

int ps5st_jget_obj(const char *json, const char *key, char *out, size_t cap) {
    const char *vs = NULL, *ve = NULL;
    if (find_top_value(json, key, &vs, &ve) < 0) return -1;
    if (*vs != '{') return -1;
    size_t n = (size_t)(ve - vs);
    if (n + 1 > cap) return -1;
    memcpy(out, vs, n);
    out[n] = '\0';
    return 0;
}

int ps5st_jget_arr(const char *json, const char *key, char *out, size_t cap) {
    const char *vs = NULL, *ve = NULL;
    if (find_top_value(json, key, &vs, &ve) < 0) return -1;
    if (*vs != '[') return -1;
    size_t n = (size_t)(ve - vs);
    if (n + 1 > cap) return -1;
    memcpy(out, vs, n);
    out[n] = '\0';
    return 0;
}

char *ps5st_jget_raw_alloc(const char *json, const char *key) {
    const char *vs = NULL, *ve = NULL;
    if (find_top_value(json, key, &vs, &ve) < 0) return NULL;
    size_t n = (size_t)(ve - vs);
    char *buf = malloc(n + 1);
    if (!buf) return NULL;
    memcpy(buf, vs, n);
    buf[n] = '\0';
    return buf;
}

int ps5st_jarr_next(const char *arr_json, const char **cursor, char **elem_out) {
    *elem_out = NULL;
    if (!arr_json || !cursor) return -1;
    const char *p = *cursor;
    if (!p) {
        p = skip_ws(arr_json);
        if (!p || *p != '[') return -1;
        p++;
    }
    p = skip_ws(p);
    if (*p == ',') p = skip_ws(p + 1);
    if (*p == ']') {
        *cursor = p;
        return 0;
    }
    if (!*p) return -1;
    const char *end = skip_value(p);
    if (!end || end <= p) return -1;
    size_t n = (size_t)(end - p);
    char *buf = malloc(n + 1);
    if (!buf) return -1;
    memcpy(buf, p, n);
    buf[n] = '\0';
    *elem_out = buf;
    *cursor = end;
    return 1;
}
