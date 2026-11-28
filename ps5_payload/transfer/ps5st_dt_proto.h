#ifndef PS5ST_DT_PROTO_H
#define PS5ST_DT_PROTO_H

#include "ps5st_dt_meta.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char host[64];
    char name[128];
    char type[32];
    char host_id[32];
    char firmware[32];
    char request_port[16];
} ps5st_discovered_console_t;

typedef void (*ps5st_dt_event_cb)(const char *kind, const char *prompt_kind,
                                  const char *message, void *ctx);

/* Return 0 with chosen_entry_id set (>0), or -1 to cancel/finish without downloading. */
typedef int (*ps5st_dt_select_cb)(const ps5st_stock_inv_t *inv, uint32_t *out_entry_id,
                                  void *ctx);

typedef struct {
    char stock_ip[64];
    char stock_profile_dir[512];
    char account_id_hex[17];
    char target_title_id[16];
    char target_user_id_hex[16];
    int hardware_id;
    char host_id[32];
    char system_version[16];
    int disc_port;  /* default 1006 */
    int cmd_port;   /* default 1004 */
    int data_port;  /* default 1005 */
    int metadata_only;
    ps5st_dt_select_cb select_cb;
    ps5st_dt_event_cb event_cb;
    void *cb_ctx;
    volatile int *cancel_flag;
} ps5st_dt_dl_opts_t;

typedef struct {
    int found;
    int rebooting;
    char user_id_hex[16];
    char firmware[16];
    char resolved_account_id_hex[17];
    char downloaded_files[32][1024];
    int downloaded_count;
} ps5st_dt_dl_result_t;

typedef struct {
    char stock_ip[64];
    char host_id[32];
    char system_version[16];
    char prefix_path[512];
    int disc_port; /* default 1006 */
    int cmd_port;  /* default 1004 */
    int duration_sec;
    ps5st_dt_event_cb event_cb;
    void *cb_ctx;
    volatile int *cancel_flag;
} ps5st_dt_pair_opts_t;

typedef struct {
    char metadata_db_path[512];
    const ps5st_upload_entry_t *entry;
    char display_name[36];
    char system_version[16];
    int disc_port; /* default 1006 */
    int cmd_port;  /* default 1004 */
    int data_port; /* default 1005 */
    int timeout_sec;
    int auto_power_delay_ms; /* default 1000 */
    ps5st_dt_event_cb event_cb;
    void *cb_ctx;
    volatile int *cancel_flag;
} ps5st_dt_upload_opts_t;

int ps5st_dt_discover(int timeout_ms, int disc_port,
                      ps5st_discovered_console_t *out, int max_out);

/* out_state gets "awake", "standby", or "offline". Returns 1 if awake, 0 otherwise. */
int ps5st_dt_probe(const char *stock_ip, int timeout_ms, int disc_port,
                   char *out_state, size_t state_cap);

int ps5st_dt_download(const ps5st_dt_dl_opts_t *opts, ps5st_dt_dl_result_t *res,
                      char *err, size_t err_sz);

int ps5st_dt_pair(const ps5st_dt_pair_opts_t *opts, char *err, size_t err_sz);

int ps5st_dt_upload(const ps5st_dt_upload_opts_t *opts, char *err, size_t err_sz);

#ifdef __cplusplus
}
#endif

#endif
