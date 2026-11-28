#ifndef PS5ST_JOBS_H
#define PS5ST_JOBS_H

#include "ps5st_json.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize persistent data root (/data/ps5-save-transfer or test dir), unpack titles.db,
 * clean interrupted backup bundles & leftover staging dirs. Must be called once at startup. */
int ps5st_app_init(const char *data_root, char *err, size_t err_sz);
const char *ps5st_app_data_root(void);
const char *ps5st_app_config_path(void);
const char *ps5st_app_backups_dir(void);
const char *ps5st_app_stock_dir(void);
const char *ps5st_app_titles_db_path(void);

/* Build JSON responses matching FastAPI endpoints */
void ps5st_api_health_json(ps5st_sb_t *out);
void ps5st_api_modded_users_json(ps5st_sb_t *out);
void ps5st_api_modded_saves_json(ps5st_sb_t *out);
void ps5st_api_games_json(ps5st_sb_t *out);
void ps5st_api_active_job_json(ps5st_sb_t *out);

/* Job control (returns 0 on success, -1 invalid/not found, -2 conflict) */
int ps5st_job_start_sync_stock(char out_job_id[32], char *err, size_t err_sz);
int ps5st_job_start_pair_stock(const char *req_json, char out_job_id[32], char *err, size_t err_sz);
int ps5st_job_start_stock_browse_transfer(char out_job_id[32], char *err, size_t err_sz);
int ps5st_job_start_transfer(const char *req_json, char out_job_id[32], char *err, size_t err_sz);
int ps5st_job_start_revert(const char *req_json, char out_job_id[32], char *err, size_t err_sz);

int ps5st_job_select_entry(const char *job_id, const char *req_json, char *err, size_t err_sz);
int ps5st_job_cancel(const char *job_id);
int ps5st_job_retry(const char *job_id);

/* Stream SSE events for job_id directly onto client_fd until done/error or disconnect. */
void ps5st_job_stream_sse(int client_fd, const char *job_id);

#ifdef __cplusplus
}
#endif

#endif
