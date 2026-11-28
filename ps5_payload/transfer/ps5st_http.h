#ifndef PS5ST_HTTP_H
#define PS5ST_HTTP_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Handle one accepted TCP HTTP/1.1 connection on port 8082. */
void ps5st_http_handle(int sock);
void ps5st_http_handle_preloaded(int sock, const char *initial, size_t initial_len);

#ifdef __cplusplus
}
#endif

#endif
