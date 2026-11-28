#ifndef PS5ST_PLATFORM_H
#define PS5ST_PLATFORM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char id[16];
    char name[64];
    char account_id[32]; /* 16-hex lowercase or empty */
} ps5st_plat_user_t;

typedef struct {
    char title_id[32];
    char save_name[256];
    char path[1024];
    char dir_name[256];
    char title_name[256];
    char uid[16];
    int is_ps4;
    int is_backup;
    int is_usb;
} ps5st_plat_save_t;

int ps5st_plat_is_standalone(void);

/* Enumerate local PS5 users. Returns count >= 0, or -1 on error. */
int ps5st_plat_list_users(ps5st_plat_user_t *out, int max_users);

/* Enumerate saves on the local PS5 (caller frees nothing; writes into out[0..max-1]). */
int ps5st_plat_list_saves(ps5st_plat_save_t *out, int max_saves);

/* Derive 40-byte PPR session key material from 32-byte client||server seed via /dev/ncdt. */
int ps5st_plat_ppr_derive(const uint8_t in32[32], uint8_t out40[40]);

/* Decrypt one encrypted PS5 save container into out_dir (containing sce_sys/param.sfo & chives.json). */
int ps5st_plat_decrypt_file(const char *src_container, const char *out_dir,
                            int include_sce_sys, char *err, size_t err_sz);

/* Encrypt decrypted save files from files_dir into out_container with target account_id (16-hex). */
int ps5st_plat_encrypt_dir(const char *files_dir, const char *savename,
                           const char *account_id_hex, const char *out_container,
                           char *err, size_t err_sz);

/* Fast same-region resign of encrypted container to target account_id (16-hex). */
int ps5st_plat_resign_file(const char *src_container, const char *account_id_hex,
                           const char *out_container, char *err, size_t err_sz);

/* Install an encrypted PS5 save container for user uid_hex and update savedata.db. */
int ps5st_plat_install_save(const char *src_container, const char *uid_hex,
                            char *out_title_id, size_t tid_sz,
                            char *out_dir_name, size_t dir_sz,
                            char *err, size_t err_sz);

/* Delete a single save at disk path / DB entry on local PS5. */
int ps5st_plat_delete_user_saves(const char *uid_hex, const char *title_id,
                                 const char **keep_names, int keep_count,
                                 char *err, size_t err_sz);

/* Send a console notification banner (no-op on host tests). */
void ps5st_plat_notify(const char *fmt, ...);

/* Append or read platform debug log. */
void ps5st_plat_log(const char *fmt, ...);
size_t ps5st_plat_get_log(char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
