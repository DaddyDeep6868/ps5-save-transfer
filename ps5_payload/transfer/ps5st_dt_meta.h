#ifndef PS5ST_DT_META_H
#define PS5ST_DT_META_H

#include "ps5st_json.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char id[16];
    char name[64];
    char account_id_hex[17];
    int target_owner;
} ps5st_stock_user_t;

typedef struct {
    uint32_t id;
    char title_id[16];
    char owner[16];
    uint64_t size;
    char path[512];
} ps5st_stock_save_entry_t;

typedef struct {
    int synced;
    ps5st_stock_user_t users[16];
    int user_count;
    ps5st_stock_save_entry_t *saves;
    int save_count;
} ps5st_stock_inv_t;

void ps5st_stock_inv_free(ps5st_stock_inv_t *inv);

/* Read Stock profile inventory from <stock_profile_dir>/Transfer-Metadata/metadata.db */
int ps5st_stock_read_inventory(const char *stock_profile_dir, ps5st_stock_inv_t *out);
void ps5st_stock_inv_to_json(const ps5st_stock_inv_t *inv, ps5st_sb_t *sb);

/* Resolve Stock 8-hex user ID matching account_id_hex (or single target_owner / single user). */
int ps5st_stock_resolve_user_for_account(const char *stock_profile_dir,
                                         const char *account_id_hex,
                                         char out_uid[16]);

/* Build generated-metadata.db + staged GFP5 assets + upload manifest JSON for Modded -> Stock. */
typedef struct {
    char file_name[256];
    char remote_path[1024];
    uint64_t size;
    uint8_t header[1304];
    char staged_path[1024];
} ps5st_upload_file_t;

typedef struct {
    uint32_t entry_id;
    ps5st_upload_file_t *files;
    int file_count;
    uint8_t final_header[1304];
} ps5st_upload_entry_t;

void ps5st_upload_entry_free(ps5st_upload_entry_t *entry);

int ps5st_dt_stage_external_upload(const char *staging_dir,
                                   const char *stock_profile_dir,
                                   const char *user_id_hex,
                                   const char *title_id,
                                   const char *containers_dir,
                                   char *out_db_path, size_t db_cap,
                                   ps5st_upload_entry_t *out_entry,
                                   char *err, size_t err_sz);

/* Extract (title_id, owner_uid) from "/user/home/<uid>/savedata_prospero/<tid>/..." */
int ps5st_parse_save_identity(const char *path, char out_tid[16], char out_uid[16]);

/* Compute SHA-256 power-request 32-byte prefix from account_id_hex or pairing.prefix or metadata.db */
int ps5st_dt_power_prefix(const char *account_id_hex, const char *stock_profile_dir,
                          uint8_t out_prefix[32], char *out_source, size_t src_cap,
                          char *err, size_t err_sz);

#ifdef __cplusplus
}
#endif

#endif
