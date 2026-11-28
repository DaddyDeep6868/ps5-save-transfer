#ifndef PS5ST_STORE_H
#define PS5ST_STORE_H

#include "ps5st_json.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PS5ST_MAX_PAIRS 32
#define PS5ST_MAX_BACKUP_FILES 64

typedef struct {
    char ip[64];
    char host_id[32];
    char name[64];
    char firmware[16];
    char account_id_hex[17];
    char user_id_hex[16];
    int hardware_id;
} ps5st_stock_cfg_t;

typedef struct {
    char ip[64];
    int savemgr_port;
    int loader_port;
    int ppr_port;
    int save_port;
    char account_id_hex[17];
    char user_id_hex[16];
} ps5st_modded_cfg_t;

typedef struct {
    char id[32];
    char label[96];
    char stock_title_id[16];
    char modded_title_id[16];
} ps5st_game_pair_t;

typedef struct {
    ps5st_stock_cfg_t stock;
    ps5st_modded_cfg_t modded;
    ps5st_game_pair_t pairs[PS5ST_MAX_PAIRS];
    int pair_count;
    int keep_last_confirmed;
    char upload_display_name[36];
} ps5st_config_t;

typedef struct {
    char name[256];
    uint64_t size;
    char sha256[65];
} ps5st_backup_file_t;

typedef struct {
    char id[128];
    char direction[32]; /* stock_to_modded | modded_to_stock */
    char created_at[40];
    char confirmed_at[40];
    int has_confirmed_at;
    char src_title_id[16];
    char dst_title_id[16];
    char src_account_hex[17];
    char dst_account_hex[17];
    char target_console[16]; /* stock | modded */
    int target_existed;
    char status[32]; /* in_progress | pending_confirmation | confirmed | failed | reverted */
    char error[512];
    int has_error;
    ps5st_backup_file_t source_files[PS5ST_MAX_BACKUP_FILES];
    int source_file_count;
    ps5st_backup_file_t target_files[PS5ST_MAX_BACKUP_FILES];
    int target_file_count;
    uint64_t size_bytes;
} ps5st_backup_manifest_t;

typedef struct {
    char title_id[32];
    char name[256];
    char platform[16];
    char region[32];
    int64_t concept_id;
    int has_concept_id;
} ps5st_title_info_t;

/* Config store */
void ps5st_config_defaults(ps5st_config_t *cfg);
int ps5st_config_load(const char *path, ps5st_config_t *cfg);
int ps5st_config_save(const char *path, const ps5st_config_t *cfg);
int ps5st_config_from_json(const char *json, ps5st_config_t *cfg, char *err, size_t err_sz);
void ps5st_config_to_json(const ps5st_config_t *cfg, ps5st_sb_t *sb);
int ps5st_config_add_pair(const char *path, const char *req_json, ps5st_game_pair_t *out,
                          char *err, size_t err_sz);
int ps5st_config_delete_pair(const char *path, const char *pair_id);
void ps5st_pair_to_json(const ps5st_game_pair_t *p, ps5st_sb_t *sb);

/* Backup manager */
int ps5st_backup_cleanup_interrupted(const char *backups_root, const char *staging_root);
int ps5st_backup_create(const char *backups_root, const char *direction,
                        const char *src_tid, const char *dst_tid,
                        const char *src_aid, const char *dst_aid,
                        const char *target_console, ps5st_backup_manifest_t *out);
int ps5st_backup_load(const char *backups_root, const char *bundle_id, ps5st_backup_manifest_t *out);
int ps5st_backup_record_dir(const char *backups_root, const char *bundle_id,
                            const char *bucket, const char *dir_path);
int ps5st_backup_mark_pending(const char *backups_root, const char *bundle_id);
int ps5st_backup_mark_failed(const char *backups_root, const char *bundle_id, const char *err_msg);
int ps5st_backup_mark_reverted(const char *backups_root, const char *bundle_id);
int ps5st_backup_confirm(const char *backups_root, const char *bundle_id,
                         int keep_last_confirmed, ps5st_sb_t *out_json,
                         char *err, size_t err_sz);
int ps5st_backup_delete(const char *backups_root, const char *bundle_id);
int ps5st_backup_list_json(const char *backups_root, ps5st_sb_t *out_sb);
int ps5st_backup_pending_json(const char *backups_root, ps5st_sb_t *out_sb);

/* Titles DB */
int ps5st_titles_ensure_db(const char *db_path, char *err, size_t err_sz);
int ps5st_titles_lookup(const char *db_path, const char *title_id, ps5st_title_info_t *out);
int ps5st_titles_siblings(const char *db_path, const char *title_id,
                          ps5st_title_info_t *out, int max_out);
int ps5st_titles_siblings_json(const char *db_path, const char *title_id, ps5st_sb_t *out_sb);
int ps5st_titles_search_json(const char *db_path, const char *query, int limit, ps5st_sb_t *out_sb);

#ifdef __cplusplus
}
#endif

#endif
