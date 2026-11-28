#include "ps5st_jobs.h"
#include "ps5st_dt_meta.h"
#include "ps5st_dt_proto.h"
#include "ps5st_platform.h"
#include "ps5st_sfo.h"
#include "ps5st_store.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_JOB_EVENTS 512

static char g_data_root[512] = "/data/ps5-save-transfer";
static char g_config_path[512] = "/data/ps5-save-transfer/config.json";
static char g_backups_dir[512] = "/data/ps5-save-transfer/backups";
static char g_stock_dir[512] = "/data/ps5-save-transfer/stock_profile";
static char g_staging_dir[512] = "/data/ps5-save-transfer/staging";
static char g_titles_db[512] = "/data/ps5-save-transfer/titles.db";

typedef struct {
    char type[32];
    char *json_payload;
} job_event_t;

typedef struct {
    char id[32];
    char kind[32];
    char summary[256];
    char status[32]; /* running | completed | failed */
    char current_step[64];
    char message[512];
    char *prompt_json;
    char bundle_id[128];
    volatile int cancel_flag;
    volatile int retry_flag;
    int waiting_selection;
    int selection_submitted;
    uint32_t selected_entry_id;
    char selected_stock_tid[16];
    char selected_modded_tid[16];
    job_event_t events[MAX_JOB_EVENTS];
    int event_count;
} job_record_t;

static pthread_mutex_t g_job_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_job_cond = PTHREAD_COND_INITIALIZER;
static job_record_t g_jobs[4];
static int g_job_cnt = 0;
static int g_active_idx = -1;

const char *ps5st_app_data_root(void) { return g_data_root; }
const char *ps5st_app_config_path(void) { return g_config_path; }
const char *ps5st_app_backups_dir(void) { return g_backups_dir; }
const char *ps5st_app_stock_dir(void) { return g_stock_dir; }
const char *ps5st_app_titles_db_path(void) { return g_titles_db; }

int ps5st_app_init(const char *data_root, char *err, size_t err_sz) {
    if (data_root && *data_root) {
        snprintf(g_data_root, sizeof(g_data_root), "%s", data_root);
    }
    snprintf(g_config_path, sizeof(g_config_path), "%s/config.json", g_data_root);
    snprintf(g_backups_dir, sizeof(g_backups_dir), "%s/backups", g_data_root);
    snprintf(g_stock_dir, sizeof(g_stock_dir), "%s/stock_profile", g_data_root);
    snprintf(g_staging_dir, sizeof(g_staging_dir), "%s/staging", g_data_root);
    snprintf(g_titles_db, sizeof(g_titles_db), "%s/titles.db", g_data_root);

    ps5st_mkdir_p(g_data_root);
    ps5st_mkdir_p(g_stock_dir);
    ps5st_backup_cleanup_interrupted(g_backups_dir, g_staging_dir);
    if (ps5st_titles_ensure_db(g_titles_db, err, err_sz) < 0) return -1;

    ps5st_config_t cfg;
    ps5st_config_load(g_config_path, &cfg);
    return 0;
}

static void title_label_info(const char *tid, char *name_out, size_t name_cap,
                             char *region_out, size_t reg_cap) {
    ps5st_title_info_t info;
    if (ps5st_titles_lookup(g_titles_db, tid, &info) == 0 && info.name[0]) {
        snprintf(name_out, name_cap, "%s", info.name);
        snprintf(region_out, reg_cap, "%s", info.region);
    } else {
        snprintf(name_out, name_cap, "%s", tid);
        region_out[0] = '\0';
    }
}

static void resolve_modded_uid(const ps5st_config_t *cfg, char out_uid[16],
                               char out_aid[17], char *err, size_t err_sz) {
    out_uid[0] = '\0';
    out_aid[0] = '\0';
    ps5st_plat_user_t *users = calloc(16, sizeof(ps5st_plat_user_t));
    if (!users) { snprintf(err, err_sz, "Out of memory"); return; }
    int cnt = ps5st_plat_list_users(users, 16);
    if (cnt <= 0) {
        free(users);
        snprintf(err, err_sz, "No users found on modded PS5");
        return;
    }
    if (cfg->modded.user_id_hex[0]) {
        for (int i = 0; i < cnt; i++) {
            if (strcasecmp(users[i].id, cfg->modded.user_id_hex) == 0) {
                snprintf(out_uid, 16, "%s", users[i].id);
                snprintf(out_aid, 17, "%s",
                         cfg->modded.account_id_hex[0] ? cfg->modded.account_id_hex : users[i].account_id);
                free(users);
                return;
            }
        }
        snprintf(err, err_sz, "Configured modded user ID %s not found on modded PS5", cfg->modded.user_id_hex);
        free(users);
        return;
    }
    if (cnt == 1) {
        snprintf(out_uid, 16, "%s", users[0].id);
        snprintf(out_aid, 17, "%s",
                 cfg->modded.account_id_hex[0] ? cfg->modded.account_id_hex : users[0].account_id);
        ps5st_config_t updated = *cfg;
        snprintf(updated.modded.user_id_hex, sizeof(updated.modded.user_id_hex), "%s", out_uid);
        if (!updated.modded.account_id_hex[0] && out_aid[0]) {
            snprintf(updated.modded.account_id_hex, sizeof(updated.modded.account_id_hex), "%s", out_aid);
        }
        ps5st_config_save(g_config_path, &updated);
        free(users);
        return;
    }
    free(users);
    snprintf(err, err_sz, "Multiple users found on modded PS5; select your profile in Settings first.");
}

static void job_to_json_unlocked(const job_record_t *j, ps5st_sb_t *sb) {
    ps5st_sb_append(sb, "{\"id\":");
    ps5st_sb_append_json_str(sb, j->id);
    ps5st_sb_append(sb, ",\"kind\":");
    ps5st_sb_append_json_str(sb, j->kind);
    ps5st_sb_append(sb, ",\"summary\":");
    ps5st_sb_append_json_str(sb, j->summary);
    ps5st_sb_append(sb, ",\"status\":");
    ps5st_sb_append_json_str(sb, j->status);
    ps5st_sb_append(sb, ",\"current_step\":");
    ps5st_sb_append_json_str(sb, j->current_step);
    ps5st_sb_append(sb, ",\"message\":");
    ps5st_sb_append_json_str(sb, j->message);
    ps5st_sb_append(sb, ",\"prompt\":");
    if (j->prompt_json) ps5st_sb_append(sb, j->prompt_json);
    else ps5st_sb_append(sb, "null");
    ps5st_sb_append(sb, ",\"bundle_id\":");
    if (j->bundle_id[0]) ps5st_sb_append_json_str(sb, j->bundle_id);
    else ps5st_sb_append(sb, "null");
    ps5st_sb_append(sb, "}");
}

void ps5st_api_active_job_json(ps5st_sb_t *out) {
    pthread_mutex_lock(&g_job_mtx);
    ps5st_sb_append(out, "{\"job\":");
    if (g_active_idx >= 0) job_to_json_unlocked(&g_jobs[g_active_idx], out);
    else ps5st_sb_append(out, "null");
    ps5st_sb_append(out, "}");
    pthread_mutex_unlock(&g_job_mtx);
}

void ps5st_api_health_json(ps5st_sb_t *out) {
    ps5st_config_t cfg;
    ps5st_config_load(g_config_path, &cfg);

    ps5st_plat_user_t *musers = calloc(16, sizeof(ps5st_plat_user_t));
    int mcnt = musers ? ps5st_plat_list_users(musers, 16) : 0;

    ps5st_stock_inv_t sinv;
    ps5st_stock_read_inventory(g_stock_dir, &sinv);
    char pp_path[1024];
    snprintf(pp_path, sizeof(pp_path), "%s/Transfer-Metadata/pairing.prefix", g_stock_dir);
    struct stat pp_st;
    int paired = (stat(pp_path, &pp_st) == 0 && pp_st.st_size == 32);

    ps5st_sb_t pending_sb;
    ps5st_sb_init(&pending_sb, 512);
    ps5st_backup_pending_json(g_backups_dir, &pending_sb);

    ps5st_sb_appendf(out, "{\"standalone\":%s,\"modded\":{\"ip\":",
                     ps5st_plat_is_standalone() ? "true" : "false");
    ps5st_sb_append_json_str(out, cfg.modded.ip);
    ps5st_sb_append(out, ",\"savemgr_reachable\":true,\"users\":[");
    for (int i = 0; i < mcnt; i++) {
        if (i > 0) ps5st_sb_append(out, ",");
        ps5st_sb_append(out, "{\"id\":");
        ps5st_sb_append_json_str(out, musers[i].id);
        ps5st_sb_append(out, ",\"name\":");
        ps5st_sb_append_json_str(out, musers[i].name);
        if (musers[i].account_id[0]) {
            ps5st_sb_append(out, ",\"account_id\":");
            ps5st_sb_append_json_str(out, musers[i].account_id);
        }
        ps5st_sb_append(out, "}");
    }
    ps5st_sb_append(out,
                    "],\"worker_ppr_ready\":true,\"worker_save_ready\":true,"
                    "\"unified_ready\":true,\"payload_available\":true},\"stock\":{\"ip\":");
    ps5st_sb_append_json_str(out, cfg.stock.ip);
    ps5st_sb_appendf(out, ",\"profile_synced\":%s,\"pairing_prefix_saved\":%s,\"user_id_hex\":",
                     sinv.synced ? "true" : "false", paired ? "true" : "false");
    ps5st_sb_append_json_str(out, cfg.stock.user_id_hex);
    ps5st_sb_append(out, ",\"users\":[");
    for (int i = 0; i < sinv.user_count; i++) {
        if (i > 0) ps5st_sb_append(out, ",");
        ps5st_sb_append(out, "{\"id\":");
        ps5st_sb_append_json_str(out, sinv.users[i].id);
        ps5st_sb_append(out, ",\"name\":");
        ps5st_sb_append_json_str(out, sinv.users[i].name);
        ps5st_sb_append(out, ",\"account_id_hex\":");
        ps5st_sb_append_json_str(out, sinv.users[i].account_id_hex);
        ps5st_sb_appendf(out, ",\"target_owner\":%s}", sinv.users[i].target_owner ? "true" : "false");
    }
    ps5st_sb_appendf(out, "],\"save_count\":%d},\"active_job\":", sinv.save_count);

    pthread_mutex_lock(&g_job_mtx);
    if (g_active_idx >= 0) job_to_json_unlocked(&g_jobs[g_active_idx], out);
    else ps5st_sb_append(out, "null");
    pthread_mutex_unlock(&g_job_mtx);

    ps5st_sb_append(out, ",\"pending_confirmations\":");
    ps5st_sb_append(out, pending_sb.data ? pending_sb.data : "[]");
    ps5st_sb_append(out, "}");

    ps5st_sb_free(&pending_sb);
    ps5st_stock_inv_free(&sinv);
    free(musers);
}

void ps5st_api_modded_users_json(ps5st_sb_t *out) {
    ps5st_plat_user_t *users = calloc(16, sizeof(ps5st_plat_user_t));
    ps5st_plat_save_t *saves = calloc(512, sizeof(ps5st_plat_save_t));
    if (!users || !saves) {
        free(users); free(saves);
        ps5st_sb_append(out, "{\"reachable\":false,\"error\":\"Out of memory\",\"users\":[]}");
        return;
    }
    int ucnt = ps5st_plat_list_users(users, 16);
    int scnt = ps5st_plat_list_saves(saves, 512);

    ps5st_sb_append(out, "{\"reachable\":true,\"users\":[");
    for (int i = 0; i < ucnt; i++) {
        if (i > 0) ps5st_sb_append(out, ",");
        int ps5_count = 0;
        char seen_tids[128][16];
        int tid_cnt = 0;
        for (int j = 0; j < scnt; j++) {
            if (saves[j].is_ps4 || saves[j].is_backup || saves[j].is_usb) continue;
            if (strcasecmp(saves[j].uid, users[i].id) != 0) continue;
            ps5_count++;
            int dup = 0;
            for (int k = 0; k < tid_cnt; k++) {
                if (strcasecmp(seen_tids[k], saves[j].title_id) == 0) { dup = 1; break; }
            }
            if (!dup && tid_cnt < 128) snprintf(seen_tids[tid_cnt++], 16, "%s", saves[j].title_id);
        }
        ps5st_sb_append(out, "{\"id\":");
        ps5st_sb_append_json_str(out, users[i].id);
        ps5st_sb_append(out, ",\"name\":");
        ps5st_sb_append_json_str(out, users[i].name);
        ps5st_sb_appendf(out, ",\"ps5_save_count\":%d,\"title_ids\":[", ps5_count);
        for (int k = 0; k < tid_cnt; k++) {
            if (k > 0) ps5st_sb_append(out, ",");
            ps5st_sb_append_json_str(out, seen_tids[k]);
        }
        ps5st_sb_append(out, "]");
        if (users[i].account_id[0]) {
            ps5st_sb_append(out, ",\"account_id\":");
            ps5st_sb_append_json_str(out, users[i].account_id);
        }
        ps5st_sb_append(out, "}");
    }
    ps5st_sb_append(out, "]}");
    free(users);
    free(saves);
}

void ps5st_api_modded_saves_json(ps5st_sb_t *out) {
    ps5st_config_t cfg;
    ps5st_config_load(g_config_path, &cfg);
    ps5st_plat_user_t *users = calloc(16, sizeof(ps5st_plat_user_t));
    ps5st_plat_save_t *saves = calloc(512, sizeof(ps5st_plat_save_t));
    if (!users || !saves) {
        free(users); free(saves);
        ps5st_sb_append(out, "{\"reachable\":false,\"users\":[],\"saves\":[]}");
        return;
    }
    int ucnt = ps5st_plat_list_users(users, 16);
    int scnt = ps5st_plat_list_saves(saves, 512);
    char uid[16] = {0};
    snprintf(uid, sizeof(uid), "%s", cfg.modded.user_id_hex);
    if (!uid[0] && ucnt == 1) snprintf(uid, sizeof(uid), "%s", users[0].id);

    ps5st_sb_append(out, "{\"reachable\":true,\"users\":[");
    for (int i = 0; i < ucnt; i++) {
        if (i > 0) ps5st_sb_append(out, ",");
        ps5st_sb_append(out, "{\"id\":");
        ps5st_sb_append_json_str(out, users[i].id);
        ps5st_sb_append(out, ",\"name\":");
        ps5st_sb_append_json_str(out, users[i].name);
        ps5st_sb_append(out, "}");
    }
    ps5st_sb_append(out, "],\"uid\":");
    ps5st_sb_append_json_str(out, uid);
    ps5st_sb_append(out, ",\"saves\":[");
    int first = 1;
    for (int i = 0; i < scnt; i++) {
        if (saves[i].is_ps4 || saves[i].is_backup || saves[i].is_usb) continue;
        if (uid[0] && strcasecmp(saves[i].uid, uid) != 0) continue;
        if (!first) ps5st_sb_append(out, ",");
        first = 0;
        ps5st_sb_append(out, "{\"title_id\":");
        ps5st_sb_append_json_str(out, saves[i].title_id);
        ps5st_sb_append(out, ",\"save_name\":");
        ps5st_sb_append_json_str(out, saves[i].save_name);
        ps5st_sb_append(out, ",\"title_name\":");
        ps5st_sb_append_json_str(out, saves[i].title_name);
        ps5st_sb_append(out, ",\"uid\":");
        ps5st_sb_append_json_str(out, saves[i].uid);
        ps5st_sb_append(out, "}");
    }
    ps5st_sb_append(out, "]}");
    free(users);
    free(saves);
}

typedef struct {
    char title_id[16];
    char name[256];
    char region[32];
    int save_count;
} mg_bucket_t;

void ps5st_api_games_json(ps5st_sb_t *out) {
    ps5st_config_t cfg;
    ps5st_config_load(g_config_path, &cfg);

    ps5st_stock_inv_t sinv;
    ps5st_stock_read_inventory(g_stock_dir, &sinv);
    char stock_uid[16] = {0};
    snprintf(stock_uid, sizeof(stock_uid), "%s", cfg.stock.user_id_hex);
    if (!stock_uid[0] && cfg.stock.account_id_hex[0]) {
        ps5st_stock_resolve_user_for_account(g_stock_dir, cfg.stock.account_id_hex, stock_uid);
    }

    const ps5st_stock_user_t *suser = NULL;
    for (int i = 0; i < sinv.user_count; i++) {
        if (stock_uid[0] && strcasecmp(sinv.users[i].id, stock_uid) == 0) {
            suser = &sinv.users[i];
            break;
        }
    }

    ps5st_plat_user_t *musers = calloc(16, sizeof(ps5st_plat_user_t));
    ps5st_plat_save_t *msaves = calloc(512, sizeof(ps5st_plat_save_t));
    mg_bucket_t *mbuckets = calloc(128, sizeof(mg_bucket_t));
    int ucnt = musers ? ps5st_plat_list_users(musers, 16) : 0;
    int scnt = msaves ? ps5st_plat_list_saves(msaves, 512) : 0;
    int mcnt = 0;

    char modded_uid[16] = {0};
    snprintf(modded_uid, sizeof(modded_uid), "%s", cfg.modded.user_id_hex);
    if (!modded_uid[0] && ucnt == 1) snprintf(modded_uid, sizeof(modded_uid), "%s", musers[0].id);
    const ps5st_plat_user_t *muser = NULL;
    for (int i = 0; i < ucnt; i++) {
        if (strcasecmp(musers[i].id, modded_uid) == 0) { muser = &musers[i]; break; }
    }
    for (int i = 0; i < scnt; i++) {
        if (msaves[i].is_ps4 || msaves[i].is_backup || msaves[i].is_usb) continue;
        if (modded_uid[0] && strcasecmp(msaves[i].uid, modded_uid) != 0) continue;
        if (!msaves[i].title_id[0]) continue;
        int idx = -1;
        for (int k = 0; k < mcnt; k++) {
            if (strcasecmp(mbuckets[k].title_id, msaves[i].title_id) == 0) { idx = k; break; }
        }
        if (idx < 0 && mcnt < 128) {
            idx = mcnt++;
            snprintf(mbuckets[idx].title_id, 16, "%s", msaves[i].title_id);
            char tname[256], reg[32];
            title_label_info(msaves[i].title_id, tname, sizeof(tname), reg, sizeof(reg));
            snprintf(mbuckets[idx].name, 256, "%s", msaves[i].title_name[0] ? msaves[i].title_name : tname);
            snprintf(mbuckets[idx].region, 32, "%s", reg);
            mbuckets[idx].save_count = 0;
        }
        if (idx >= 0) mbuckets[idx].save_count++;
    }

    ps5st_sb_appendf(out, "{\"stock_synced\":%s,\"stock_user\":", sinv.synced ? "true" : "false");
    if (suser) {
        ps5st_sb_append(out, "{\"id\":");
        ps5st_sb_append_json_str(out, suser->id);
        ps5st_sb_append(out, ",\"name\":");
        ps5st_sb_append_json_str(out, suser->name);
        ps5st_sb_append(out, "}");
    } else {
        ps5st_sb_append(out, "null");
    }

    ps5st_sb_append(out, ",\"stock_games\":[");
    int first = 1;
    typedef struct { char tid[16]; char name[256]; } sg_ref_t;
    sg_ref_t *sg_refs = calloc((size_t)(sinv.save_count ? sinv.save_count : 1), sizeof(sg_ref_t));
    int sg_cnt = 0;
    for (int i = 0; i < sinv.save_count; i++) {
        if (stock_uid[0] && strcasecmp(sinv.saves[i].owner, stock_uid) != 0) continue;
        char tname[256], reg[32];
        title_label_info(sinv.saves[i].title_id, tname, sizeof(tname), reg, sizeof(reg));
        if (!first) ps5st_sb_append(out, ",");
        first = 0;
        ps5st_sb_append(out, "{\"title_id\":");
        ps5st_sb_append_json_str(out, sinv.saves[i].title_id);
        ps5st_sb_append(out, ",\"name\":");
        ps5st_sb_append_json_str(out, tname);
        ps5st_sb_append(out, ",\"region\":");
        ps5st_sb_append_json_str(out, reg);
        ps5st_sb_appendf(out, ",\"size\":%llu,\"owner\":", (unsigned long long)sinv.saves[i].size);
        ps5st_sb_append_json_str(out, sinv.saves[i].owner);
        ps5st_sb_appendf(out, ",\"entry_id\":%u}", sinv.saves[i].id);
        if (sg_refs) {
            snprintf(sg_refs[sg_cnt].tid, 16, "%s", sinv.saves[i].title_id);
            snprintf(sg_refs[sg_cnt].name, 256, "%s", tname);
            sg_cnt++;
        }
    }
    ps5st_sb_append(out, "],\"modded_reachable\":true,\"modded_user\":");
    if (muser) {
        ps5st_sb_append(out, "{\"id\":");
        ps5st_sb_append_json_str(out, muser->id);
        ps5st_sb_append(out, ",\"name\":");
        ps5st_sb_append_json_str(out, muser->name);
        ps5st_sb_append(out, "}");
    } else {
        ps5st_sb_append(out, "null");
    }

    ps5st_sb_append(out, ",\"modded_games\":[");
    for (int i = 0; i < mcnt; i++) {
        if (i > 0) ps5st_sb_append(out, ",");
        ps5st_sb_append(out, "{\"title_id\":");
        ps5st_sb_append_json_str(out, mbuckets[i].title_id);
        ps5st_sb_append(out, ",\"name\":");
        ps5st_sb_append_json_str(out, mbuckets[i].name);
        ps5st_sb_append(out, ",\"region\":");
        ps5st_sb_append_json_str(out, mbuckets[i].region);
        ps5st_sb_appendf(out, ",\"save_count\":%d}", mbuckets[i].save_count);
    }
    ps5st_sb_append(out, "],\"auto_matches\":[");
    int first_am = 1;
    ps5st_title_info_t *sibs = calloc(32, sizeof(ps5st_title_info_t));
    for (int i = 0; i < sg_cnt; i++) {
        const char *stid = sg_refs[i].tid;
        for (int k = 0; k < mcnt; k++) {
            if (strcasecmp(mbuckets[k].title_id, stid) == 0) {
                if (!first_am) ps5st_sb_append(out, ",");
                first_am = 0;
                ps5st_sb_append(out, "{\"stock_title_id\":");
                ps5st_sb_append_json_str(out, stid);
                ps5st_sb_append(out, ",\"modded_title_id\":");
                ps5st_sb_append_json_str(out, stid);
                ps5st_sb_append(out, ",\"name\":");
                ps5st_sb_append_json_str(out, sg_refs[i].name);
                ps5st_sb_append(out, ",\"match_type\":\"same_region\"}");
            }
        }
        if (sibs) {
            int n_sib = ps5st_titles_siblings(g_titles_db, stid, sibs, 32);
            for (int s = 0; s < n_sib; s++) {
                for (int k = 0; k < mcnt; k++) {
                    if (strcasecmp(mbuckets[k].title_id, sibs[s].title_id) == 0) {
                        if (!first_am) ps5st_sb_append(out, ",");
                        first_am = 0;
                        ps5st_sb_append(out, "{\"stock_title_id\":");
                        ps5st_sb_append_json_str(out, stid);
                        ps5st_sb_append(out, ",\"modded_title_id\":");
                        ps5st_sb_append_json_str(out, sibs[s].title_id);
                        ps5st_sb_append(out, ",\"name\":");
                        ps5st_sb_append_json_str(out, sg_refs[i].name);
                        ps5st_sb_append(out, ",\"match_type\":\"cross_region\"}");
                    }
                }
            }
        }
    }
    free(sibs);
    free(sg_refs);
    ps5st_sb_append(out, "],\"game_pairs\":[");
    for (int i = 0; i < cfg.pair_count; i++) {
        if (i > 0) ps5st_sb_append(out, ",");
        ps5st_pair_to_json(&cfg.pairs[i], out);
    }
    ps5st_sb_append(out, "]}");

    ps5st_stock_inv_free(&sinv);
    free(musers);
    free(msaves);
    free(mbuckets);
}

/* ── Job Management & Execution ────────────────────────────────── */
static int find_job_idx_unlocked(const char *job_id) {
    for (int i = 0; i < g_job_cnt; i++) {
        if (strcmp(g_jobs[i].id, job_id) == 0) return i;
    }
    return -1;
}

static void emit_raw_unlocked(int idx, const char *type, const char *json_str) {
    job_record_t *j = &g_jobs[idx];
    if (j->event_count < MAX_JOB_EVENTS) {
        job_event_t *ev = &j->events[j->event_count++];
        snprintf(ev->type, sizeof(ev->type), "%s", type);
        ev->json_payload = strdup(json_str);
    }
    pthread_cond_broadcast(&g_job_cond);
}

static void emit_event(int idx, const char *type, const char *json_str) {
    pthread_mutex_lock(&g_job_mtx);
    job_record_t *j = &g_jobs[idx];
    if (strcmp(type, "step") == 0) {
        ps5st_jget_str(json_str, "step", j->current_step, sizeof(j->current_step));
        ps5st_jget_str(json_str, "message", j->message, sizeof(j->message));
    } else if (strcmp(type, "prompt") == 0 || strcmp(type, "stock_select") == 0) {
        free(j->prompt_json);
        j->prompt_json = strdup(json_str);
    } else if (strcmp(type, "prompt_clear") == 0) {
        free(j->prompt_json);
        j->prompt_json = NULL;
    } else if (strcmp(type, "done") == 0 || strcmp(type, "error") == 0) {
        snprintf(j->status, sizeof(j->status), "%s", strcmp(type, "done") == 0 ? "completed" : "failed");
        free(j->prompt_json);
        j->prompt_json = NULL;
    }
    emit_raw_unlocked(idx, type, json_str);
    pthread_mutex_unlock(&g_job_mtx);
}

static void emit_step(int idx, const char *step, const char *msg) {
    ps5st_sb_t sb;
    ps5st_sb_init(&sb, 256);
    ps5st_sb_append(sb.data ? &sb : &sb, "{\"type\":\"step\",\"step\":");
    ps5st_sb_append_json_str(&sb, step);
    ps5st_sb_append(&sb, ",\"message\":");
    ps5st_sb_append_json_str(&sb, msg);
    ps5st_sb_append(&sb, "}");
    emit_event(idx, "step", sb.data);
    ps5st_sb_free(&sb);
}

static void emit_log(int idx, const char *msg) {
    ps5st_sb_t sb;
    ps5st_sb_init(&sb, 256);
    ps5st_sb_append(&sb, "{\"type\":\"log\",\"message\":");
    ps5st_sb_append_json_str(&sb, msg);
    ps5st_sb_append(&sb, "}");
    emit_event(idx, "log", sb.data);
    ps5st_sb_free(&sb);
}

static void emit_done_or_err(int idx, const char *type, const char *bundle_id, const char *msg) {
    ps5st_sb_t sb;
    ps5st_sb_init(&sb, 256);
    ps5st_sb_appendf(&sb, "{\"type\":");
    ps5st_sb_append_json_str(&sb, type);
    ps5st_sb_append(&sb, ",\"bundle_id\":");
    if (bundle_id && *bundle_id) ps5st_sb_append_json_str(&sb, bundle_id);
    else ps5st_sb_append(&sb, "null");
    ps5st_sb_append(&sb, ",\"message\":");
    ps5st_sb_append_json_str(&sb, msg);
    ps5st_sb_append(&sb, "}");
    emit_event(idx, type, sb.data);
    ps5st_sb_free(&sb);
}

static void dt_event_bridge(const char *kind, const char *prompt_kind,
                            const char *message, void *ctx) {
    int idx = *(int *)ctx;
    if (strcmp(kind, "prompt_clear") == 0) {
        emit_event(idx, "prompt_clear", "{\"type\":\"prompt_clear\"}");
    } else if (strcmp(kind, "prompt") == 0) {
        ps5st_sb_t sb;
        ps5st_sb_init(&sb, 256);
        ps5st_sb_append(&sb, "{\"type\":\"prompt\",\"kind\":");
        ps5st_sb_append_json_str(&sb, prompt_kind);
        ps5st_sb_append(&sb, ",\"message\":");
        ps5st_sb_append_json_str(&sb, message);
        ps5st_sb_append(&sb, "}");
        emit_event(idx, "prompt", sb.data);
        ps5st_sb_free(&sb);
    } else {
        emit_log(idx, message);
    }
}

static int begin_job_unlocked(const char *kind, const char *summary, char *err, size_t err_sz) {
    if (g_active_idx >= 0 && strcmp(g_jobs[g_active_idx].status, "running") == 0) {
        if (err && err_sz) {
            snprintf(err, err_sz, "Another job is already running: %s", g_jobs[g_active_idx].summary);
        }
        return -2;
    }
    int slot = g_job_cnt < 4 ? g_job_cnt++ : 0;
    if (slot == 0 && g_job_cnt == 4) {
        /* rotate oldest slot 0 */
        job_record_t *old = &g_jobs[0];
        free(old->prompt_json);
        for (int i = 0; i < old->event_count; i++) free(old->events[i].json_payload);
        memmove(&g_jobs[0], &g_jobs[1], 3 * sizeof(job_record_t));
        slot = 3;
    }
    job_record_t *j = &g_jobs[slot];
    memset(j, 0, sizeof(*j));
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    snprintf(j->id, sizeof(j->id), "job-%08x%02x",
             (unsigned)(ts.tv_nsec ^ ts.tv_sec), (unsigned)(getpid() & 0xff));
    snprintf(j->kind, sizeof(j->kind), "%s", kind);
    snprintf(j->summary, sizeof(j->summary), "%s", summary);
    snprintf(j->status, sizeof(j->status), "running");
    snprintf(j->message, sizeof(j->message), "Starting...");
    g_active_idx = slot;
    return slot;
}

static int wait_stock_online(int job_idx, const char *stock_ip, char *err, size_t err_sz) {
    char state[32];
    if (ps5st_dt_probe(stock_ip, 2000, 1006, state, sizeof(state))) return 0;

    char last_state[32] = {0};
    while (!g_jobs[job_idx].cancel_flag) {
        if (strcmp(state, last_state) != 0) {
            snprintf(last_state, sizeof(last_state), "%s", state);
            ps5st_sb_t sb;
            ps5st_sb_init(&sb, 512);
            const char *detail = (strcmp(state, "standby") == 0)
                ? "appears to be in Rest Mode. "
                : "is not reachable (powered off or asleep). ";
            char msg[512];
            snprintf(msg, sizeof(msg),
                     "Stock PS5 (%s) %sTurn on your Stock PS5 and leave it on the home screen — "
                     "this transfer will resume automatically once it's online (or click Check Now / Cancel).",
                     stock_ip, detail);
            ps5st_sb_append(&sb, "{\"type\":\"prompt\",\"kind\":\"stock_power_on\",\"state\":");
            ps5st_sb_append_json_str(&sb, state);
            ps5st_sb_append(&sb, ",\"message\":");
            ps5st_sb_append_json_str(&sb, msg);
            ps5st_sb_append(&sb, "}");
            emit_event(job_idx, "prompt", sb.data);
            ps5st_sb_free(&sb);
        }

        pthread_mutex_lock(&g_job_mtx);
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 2;
        if (!g_jobs[job_idx].cancel_flag && !g_jobs[job_idx].retry_flag) {
            pthread_cond_timedwait(&g_job_cond, &g_job_mtx, &ts);
        }
        g_jobs[job_idx].retry_flag = 0;
        int canceled = g_jobs[job_idx].cancel_flag;
        pthread_mutex_unlock(&g_job_mtx);

        if (canceled) break;
        if (ps5st_dt_probe(stock_ip, 2000, 1006, state, sizeof(state))) {
            emit_event(job_idx, "prompt_clear", "{\"type\":\"prompt_clear\"}");
            emit_log(job_idx, "Stock PS5 is online — continuing...");
            return 0;
        }
    }
    snprintf(err, err_sz, "Canceled while waiting for Stock PS5 to power on");
    return -1;
}

static int backup_modded_user_title(const char *uid, const char *title_id, const char *dest_dir,
                                    char out_files[32][1024], int *out_cnt, char *err, size_t err_sz) {
    *out_cnt = 0;
    ps5st_mkdir_p(dest_dir);
    ps5st_plat_save_t *saves = calloc(512, sizeof(ps5st_plat_save_t));
    if (!saves) { snprintf(err, err_sz, "Out of memory"); return -1; }
    int scnt = ps5st_plat_list_saves(saves, 512);
    for (int i = 0; i < scnt; i++) {
        if (saves[i].is_ps4 || saves[i].is_backup || saves[i].is_usb) continue;
        if (strcasecmp(saves[i].uid, uid) != 0) continue;
        if (strcasecmp(saves[i].title_id, title_id) != 0) continue;
        if (*out_cnt >= 32) break;
        char dst[1024];
        const char *fname = strrchr(saves[i].path, '/');
        fname = fname ? fname + 1 : saves[i].save_name;
        snprintf(dst, sizeof(dst), "%s/%s", dest_dir, fname);
        if (ps5st_copy_file(saves[i].path, dst) < 0) {
            free(saves);
            snprintf(err, err_sz, "Failed backing up %s", saves[i].path);
            return -1;
        }
        snprintf(out_files[*out_cnt], 1024, "%s", dst);
        (*out_cnt)++;
    }
    free(saves);
    return 0;
}

static int find_first_sfo(const char *dir, char out_path[1024]) {
    DIR *d = opendir(dir);
    if (!d) return -1;
    struct dirent *ent;
    int rc = -1;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[1024];
        snprintf(child, sizeof(child), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (lstat(child, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (find_first_sfo(child, out_path) == 0) { rc = 0; break; }
        } else if (S_ISREG(st.st_mode) && strcasecmp(ent->d_name, "param.sfo") == 0) {
            snprintf(out_path, 1024, "%s", child);
            rc = 0;
            break;
        }
    }
    closedir(d);
    return rc;
}

static int transform_and_verify(int job_idx, char containers[32][1024], int count,
                                const char *out_dir, const char *src_tid, const char *dst_tid,
                                const char *dst_aid, char converted_files[32][1024],
                                int *converted_cnt, char *err, size_t err_sz) {
    *converted_cnt = 0;
    ps5st_mkdir_p(out_dir);
    int same_region = (strcasecmp(src_tid, dst_tid) == 0);
    char tmp_work[512];
    snprintf(tmp_work, sizeof(tmp_work), "%s/t-%s", g_staging_dir, g_jobs[job_idx].id);
    ps5st_mkdir_p(tmp_work);

    for (int i = 0; i < count; i++) {
        if (g_jobs[job_idx].cancel_flag) {
            ps5st_rm_rf(tmp_work);
            snprintf(err, err_sz, "Transfer canceled");
            return -1;
        }
        const char *src_file = containers[i];
        const char *bname = strrchr(src_file, '/');
        bname = bname ? bname + 1 : src_file;
        char dst_file[1024];
        snprintf(dst_file, sizeof(dst_file), "%s/%s", out_dir, bname);

        char lmsg[512];
        snprintf(lmsg, sizeof(lmsg), "Transforming %s (%d/%d)...", bname, i + 1, count);
        emit_log(job_idx, lmsg);

        if (same_region) {
            if (ps5st_plat_resign_file(src_file, dst_aid, dst_file, err, err_sz) < 0) {
                ps5st_rm_rf(tmp_work);
                return -1;
            }
        } else {
            char dec_dir[512];
            snprintf(dec_dir, sizeof(dec_dir), "%s/dec_%d", tmp_work, i);
            ps5st_rm_rf(dec_dir);
            ps5st_mkdir_p(dec_dir);
            if (ps5st_plat_decrypt_file(src_file, dec_dir, 1, err, err_sz) < 0) {
                ps5st_rm_rf(tmp_work);
                return -1;
            }
            int sfo_cnt = 0, hits = 0;
            if (ps5st_reregion_dir(dec_dir, src_tid, dst_tid, &sfo_cnt, &hits, err, err_sz) < 0) {
                ps5st_rm_rf(tmp_work);
                return -1;
            }
            const char *sname = (strncmp(bname, "sdimg_", 6) == 0) ? (bname + 6) : bname;
            if (ps5st_plat_encrypt_dir(dec_dir, sname, dst_aid, dst_file, err, err_sz) < 0) {
                ps5st_rm_rf(tmp_work);
                return -1;
            }
        }

        /* Verify-before-touch */
        char ver_dir[512];
        snprintf(ver_dir, sizeof(ver_dir), "%s/ver_%d", tmp_work, i);
        ps5st_rm_rf(ver_dir);
        ps5st_mkdir_p(ver_dir);
        if (ps5st_plat_decrypt_file(dst_file, ver_dir, 1, err, err_sz) < 0) {
            ps5st_rm_rf(tmp_work);
            return -1;
        }
        char sfo_path[1024];
        if (find_first_sfo(ver_dir, sfo_path) < 0) {
            ps5st_rm_rf(tmp_work);
            snprintf(err, err_sz, "Verification failed: no param.sfo inside converted %s", bname);
            return -1;
        }
        uint8_t *sbuf = NULL;
        size_t slen = 0;
        ps5st_sfo_info_t info;
        if (ps5st_read_file_alloc(sfo_path, &sbuf, &slen, 1024 * 1024) < 0 ||
            ps5st_sfo_parse(sbuf, slen, &info, err, err_sz) < 0) {
            free(sbuf);
            ps5st_rm_rf(tmp_work);
            return -1;
        }
        free(sbuf);
        if (strcasecmp(info.title_id, dst_tid) != 0) {
            ps5st_rm_rf(tmp_work);
            snprintf(err, err_sz, "Verification failed for %s: TITLE_ID is %s, expected %s",
                     bname, info.title_id, dst_tid);
            return -1;
        }
        if (strcasecmp(info.account_id_canonical, dst_aid) != 0) {
            ps5st_rm_rf(tmp_work);
            snprintf(err, err_sz, "Verification failed for %s: ACCOUNT_ID is %s, expected %s",
                     bname, info.account_id_canonical, dst_aid);
            return -1;
        }

        snprintf(converted_files[*converted_cnt], 1024, "%s", dst_file);
        (*converted_cnt)++;
    }

    ps5st_rm_rf(tmp_work);
    return 0;
}

static int import_converted_to_modded(int job_idx, const char *modded_uid, const char *modded_tid,
                                      char converted[32][1024], int conv_cnt,
                                      const char *bundle_id, char *err, size_t err_sz) {
    const char *keep_names[32];
    int keep_cnt = 0;
    for (int i = 0; i < conv_cnt; i++) {
        char otid[32] = {0}, odir[256] = {0};
        if (ps5st_plat_install_save(converted[i], modded_uid, otid, sizeof(otid),
                                    odir, sizeof(odir), err, err_sz) < 0) {
            /* Roll back cleanly */
            emit_log(job_idx, "Import failed; rolling back Modded PS5 save...");
            ps5st_plat_delete_user_saves(modded_uid, modded_tid, NULL, 0, NULL, 0);
            char tdir[1024];
            snprintf(tdir, sizeof(tdir), "%s/%s/target", g_backups_dir, bundle_id);
            DIR *d = opendir(tdir);
            if (d) {
                struct dirent *ent;
                while ((ent = readdir(d)) != NULL) {
                    if (ent->d_name[0] == '.') continue;
                    char fp[1024];
                    snprintf(fp, sizeof(fp), "%s/%s", tdir, ent->d_name);
                    ps5st_plat_install_save(fp, modded_uid, NULL, 0, NULL, 0, NULL, 0);
                }
                closedir(d);
            }
            return -1;
        }
        const char *bname = strrchr(converted[i], '/');
        bname = bname ? bname + 1 : converted[i];
        keep_names[keep_cnt++] = (strncmp(bname, "sdimg_", 6) == 0) ? (bname + 6) : bname;
    }
    ps5st_plat_delete_user_saves(modded_uid, modded_tid, keep_names, keep_cnt, NULL, 0);
    return 0;
}

static void build_upload_steps_prompt(ps5st_sb_t *out, const char *title_id,
                                      const char *display_name, int target_existed, int is_revert) {
    char step1[512];
    if (target_existed) {
        snprintf(step1, sizeof(step1),
                 "%s for %s first: on your Stock PS5 (signed in as your target user), go to "
                 "Settings -> Saved Data and Game/App Settings -> Saved Data (PS5) -> "
                 "Upload or Delete from Console Storage -> Delete -> select this game -> Delete -> OK.",
                 is_revert ? "Delete the test save" : "Delete the existing save (already backed up locally)",
                 title_id);
    } else {
        snprintf(step1, sizeof(step1),
                 "No existing save on Stock PS5 for %s — nothing to delete.", title_id);
    }
    char step2[512];
    snprintf(step2, sizeof(step2),
             "Open Data Transfer: Settings -> System -> System Software -> Data Transfer -> "
             "Continue -> select '%s'. On the Select Data screen, check ONLY "
             "User Data (your saved data), UNCHECK Console Settings, then select Next -> Start Transfer.",
             display_name);
    const char *step3 =
        "Do NOT press the Stock PS5 power button if asked to press the source console's "
        "power button — it is approved automatically after 1 second.";

    ps5st_sb_append(out, "{\"type\":\"prompt\",\"kind\":\"stock_upload\",\"target_existed\":");
    ps5st_sb_appendf(out, "%s,\"display_name\":", target_existed ? "true" : "false");
    ps5st_sb_append_json_str(out, display_name);
    ps5st_sb_append(out, ",\"steps\":[");
    ps5st_sb_append_json_str(out, step1);
    ps5st_sb_append(out, ",");
    ps5st_sb_append_json_str(out, step2);
    ps5st_sb_append(out, ",");
    ps5st_sb_append_json_str(out, step3);
    ps5st_sb_append(out, "],\"message\":");
    char combined[1200];
    snprintf(combined, sizeof(combined), "%s %s %s", step1, step2, step3);
    ps5st_sb_append_json_str(out, combined);
    ps5st_sb_append(out, "}");
}

/* ── Worker Threads ────────────────────────────────────────────── */
static void *sync_stock_thread(void *arg) {
    int idx = *(int *)arg;
    free(arg);
    char err[512] = {0};
    ps5st_config_t cfg;
    ps5st_config_load(g_config_path, &cfg);
    if (!cfg.stock.ip[0]) {
        emit_done_or_err(idx, "error", NULL, "Configure Stock PS5 IP in Settings first.");
        return NULL;
    }

    emit_step(idx, "browse", "Browsing Stock PS5 metadata...");
    if (wait_stock_online(idx, cfg.stock.ip, err, sizeof(err)) < 0) {
        emit_done_or_err(idx, "error", NULL, err);
        return NULL;
    }

    ps5st_dt_dl_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    snprintf(opts.stock_ip, sizeof(opts.stock_ip), "%s", cfg.stock.ip);
    snprintf(opts.stock_profile_dir, sizeof(opts.stock_profile_dir), "%s", g_stock_dir);
    snprintf(opts.account_id_hex, sizeof(opts.account_id_hex), "%s", cfg.stock.account_id_hex);
    snprintf(opts.target_user_id_hex, sizeof(opts.target_user_id_hex), "%s", cfg.stock.user_id_hex);
    opts.hardware_id = cfg.stock.hardware_id;
    opts.metadata_only = 1;
    opts.event_cb = dt_event_bridge;
    opts.cb_ctx = &idx;
    opts.cancel_flag = &g_jobs[idx].cancel_flag;

    ps5st_dt_dl_result_t res;
    if (ps5st_dt_download(&opts, &res, err, sizeof(err)) < 0) {
        emit_done_or_err(idx, "error", NULL, err);
        return NULL;
    }

    ps5st_config_load(g_config_path, &cfg);
    if (res.user_id_hex[0]) snprintf(cfg.stock.user_id_hex, sizeof(cfg.stock.user_id_hex), "%s", res.user_id_hex);
    if (res.firmware[0]) snprintf(cfg.stock.firmware, sizeof(cfg.stock.firmware), "%s", res.firmware);
    if (res.resolved_account_id_hex[0]) {
        snprintf(cfg.stock.account_id_hex, sizeof(cfg.stock.account_id_hex), "%s", res.resolved_account_id_hex);
    }
    ps5st_config_save(g_config_path, &cfg);

    char msg[256];
    snprintf(msg, sizeof(msg), "Stock PS5 profile synced (user %s). Stock PS5 is rebooting.",
             res.user_id_hex[0] ? res.user_id_hex : "unknown");
    emit_done_or_err(idx, "done", NULL, msg);
    return NULL;
}

typedef struct {
    int idx;
    char stock_ip[64];
    char host_id[32];
    char system_version[16];
} pair_args_t;

static void *pair_stock_thread(void *arg) {
    pair_args_t *pa = (pair_args_t *)arg;
    int idx = pa->idx;
    char err[512] = {0};

    ps5st_config_t cfg;
    ps5st_config_load(g_config_path, &cfg);
    const char *sip = pa->stock_ip[0] ? pa->stock_ip : cfg.stock.ip;
    if (!sip[0]) {
        free(pa);
        emit_done_or_err(idx, "error", NULL, "Configure Stock PS5 IP in Settings first.");
        return NULL;
    }
    char hid[32], fw[16];
    snprintf(hid, sizeof(hid), "%s", pa->host_id[0] ? pa->host_id : cfg.stock.host_id);
    snprintf(fw, sizeof(fw), "%s", pa->system_version[0] ? pa->system_version : cfg.stock.firmware);
    if (!hid[0] || !fw[0]) {
        emit_step(idx, "discover", "Discovering Stock PS5 identity...");
        ps5st_discovered_console_t list[8];
        int n = ps5st_dt_discover(2500, 1006, list, 8);
        for (int i = 0; i < n; i++) {
            if (strcmp(list[i].host, sip) == 0) {
                snprintf(hid, sizeof(hid), "%s", list[i].host_id);
                snprintf(fw, sizeof(fw), "%s", list[i].firmware);
                break;
            }
        }
    }
    if (!hid[0] || !fw[0]) {
        free(pa);
        emit_done_or_err(idx, "error", NULL, "Could not discover Stock PS5 host ID/firmware; ensure it is awake.");
        return NULL;
    }

    ps5st_sb_t pr;
    ps5st_sb_init(&pr, 512);
    ps5st_sb_append(&pr, "{\"type\":\"prompt\",\"kind\":\"stock_pair\",\"message\":");
    ps5st_sb_append_json_str(&pr,
        "On your Stock PS5: Settings -> System -> System Software -> Data Transfer -> Continue -> "
        "select 'GarlicTransfer Pairing'. PS5 Save Transfer will capture this console's pairing key without transferring any data.");
    ps5st_sb_append(&pr, "}");
    emit_event(idx, "prompt", pr.data);
    ps5st_sb_free(&pr);
    emit_step(idx, "pair", "Waiting for Stock PS5 pairing connection...");

    ps5st_dt_pair_opts_t popts;
    memset(&popts, 0, sizeof(popts));
    snprintf(popts.stock_ip, sizeof(popts.stock_ip), "%s", sip);
    snprintf(popts.host_id, sizeof(popts.host_id), "%s", hid);
    snprintf(popts.system_version, sizeof(popts.system_version), "%s", fw);
    snprintf(popts.prefix_path, sizeof(popts.prefix_path), "%s/Transfer-Metadata/pairing.prefix", g_stock_dir);
    popts.duration_sec = 180;
    popts.event_cb = dt_event_bridge;
    popts.cb_ctx = &idx;
    popts.cancel_flag = &g_jobs[idx].cancel_flag;

    if (ps5st_dt_pair(&popts, err, sizeof(err)) < 0) {
        free(pa);
        emit_done_or_err(idx, "error", NULL, err);
        return NULL;
    }
    emit_event(idx, "prompt_clear", "{\"type\":\"prompt_clear\"}");

    ps5st_config_load(g_config_path, &cfg);
    snprintf(cfg.stock.ip, sizeof(cfg.stock.ip), "%s", sip);
    snprintf(cfg.stock.host_id, sizeof(cfg.stock.host_id), "%s", hid);
    snprintf(cfg.stock.firmware, sizeof(cfg.stock.firmware), "%s", fw);
    ps5st_config_save(g_config_path, &cfg);

    emit_step(idx, "browse", "Downloading Stock PS5 user list & metadata...");
    if (wait_stock_online(idx, sip, err, sizeof(err)) < 0) {
        free(pa);
        emit_done_or_err(idx, "error", NULL, err);
        return NULL;
    }

    ps5st_dt_dl_opts_t dopts;
    memset(&dopts, 0, sizeof(dopts));
    snprintf(dopts.stock_ip, sizeof(dopts.stock_ip), "%s", sip);
    snprintf(dopts.stock_profile_dir, sizeof(dopts.stock_profile_dir), "%s", g_stock_dir);
    dopts.hardware_id = cfg.stock.hardware_id;
    dopts.metadata_only = 1;
    dopts.event_cb = dt_event_bridge;
    dopts.cb_ctx = &idx;
    dopts.cancel_flag = &g_jobs[idx].cancel_flag;

    ps5st_dt_dl_result_t dres;
    if (ps5st_dt_download(&dopts, &dres, err, sizeof(err)) < 0) {
        free(pa);
        emit_done_or_err(idx, "error", NULL, err);
        return NULL;
    }
    ps5st_config_load(g_config_path, &cfg);
    if (dres.user_id_hex[0]) snprintf(cfg.stock.user_id_hex, sizeof(cfg.stock.user_id_hex), "%s", dres.user_id_hex);
    if (dres.firmware[0]) snprintf(cfg.stock.firmware, sizeof(cfg.stock.firmware), "%s", dres.firmware);
    if (dres.resolved_account_id_hex[0])
        snprintf(cfg.stock.account_id_hex, sizeof(cfg.stock.account_id_hex), "%s", dres.resolved_account_id_hex);
    ps5st_config_save(g_config_path, &cfg);
    free(pa);

    char done_msg[256];
    snprintf(done_msg, sizeof(done_msg), "Stock PS5 paired and synced (user %s). Stock PS5 is rebooting.",
             dres.user_id_hex[0] ? dres.user_id_hex : "pick in Settings");
    emit_done_or_err(idx, "done", NULL, done_msg);
    return NULL;
}

typedef struct {
    int idx;
    char modded_uid[16];
    char modded_aid[17];
    ps5st_config_t cfg;
    char stock_tid[16];
    char modded_tid[16];
} browse_ctx_t;

static int live_select_callback(const ps5st_stock_inv_t *inv, uint32_t *out_entry_id, void *ctx) {
    browse_ctx_t *bc = (browse_ctx_t *)ctx;
    int idx = bc->idx;

    ps5st_plat_save_t *msaves = calloc(512, sizeof(ps5st_plat_save_t));
    char m_tids[128][16];
    int m_cnt = 0;
    if (msaves) {
        int scnt = ps5st_plat_list_saves(msaves, 512);
        for (int i = 0; i < scnt && m_cnt < 128; i++) {
            if (msaves[i].is_ps4 || msaves[i].is_backup || msaves[i].is_usb) continue;
            if (strcasecmp(msaves[i].uid, bc->modded_uid) != 0) continue;
            snprintf(m_tids[m_cnt++], 16, "%s", msaves[i].title_id);
        }
        free(msaves);
    }

    ps5st_sb_t sb;
    ps5st_sb_init(&sb, 1024);
    ps5st_sb_append(&sb,
        "{\"type\":\"stock_select\",\"message\":\"Pick the Stock PS5 game to download and transfer to your Modded PS5 (this session stays open — no extra reboot needed).\",\"saves\":[");
    int first = 1;
    ps5st_title_info_t *sibs = calloc(32, sizeof(ps5st_title_info_t));
    for (int i = 0; i < inv->save_count; i++) {
        if (bc->cfg.stock.user_id_hex[0] &&
            strcasecmp(inv->saves[i].owner, bc->cfg.stock.user_id_hex) != 0) {
            continue;
        }
        char tname[256], reg[32];
        title_label_info(inv->saves[i].title_id, tname, sizeof(tname), reg, sizeof(reg));
        const char *oname = inv->saves[i].owner;
        for (int u = 0; u < inv->user_count; u++) {
            if (strcasecmp(inv->users[u].id, inv->saves[i].owner) == 0) {
                oname = inv->users[u].name;
                break;
            }
        }
        char suggested[16];
        snprintf(suggested, sizeof(suggested), "%s", inv->saves[i].title_id);
        int on_modded = 0;
        for (int k = 0; k < m_cnt; k++) {
            if (strcasecmp(m_tids[k], inv->saves[i].title_id) == 0) { on_modded = 1; break; }
        }
        if (!on_modded && sibs) {
            int n_sib = ps5st_titles_siblings(g_titles_db, inv->saves[i].title_id, sibs, 32);
            for (int s = 0; s < n_sib; s++) {
                for (int k = 0; k < m_cnt; k++) {
                    if (strcasecmp(m_tids[k], sibs[s].title_id) == 0) {
                        snprintf(suggested, sizeof(suggested), "%s", sibs[s].title_id);
                        on_modded = 1;
                        break;
                    }
                }
                if (on_modded) break;
            }
        }
        if (!first) ps5st_sb_append(&sb, ",");
        first = 0;
        ps5st_sb_appendf(&sb, "{\"entry_id\":%u,\"title_id\":", inv->saves[i].id);
        ps5st_sb_append_json_str(&sb, inv->saves[i].title_id);
        ps5st_sb_append(&sb, ",\"name\":");
        ps5st_sb_append_json_str(&sb, tname);
        ps5st_sb_append(&sb, ",\"region\":");
        ps5st_sb_append_json_str(&sb, reg);
        ps5st_sb_append(&sb, ",\"owner\":");
        ps5st_sb_append_json_str(&sb, inv->saves[i].owner);
        ps5st_sb_append(&sb, ",\"owner_name\":");
        ps5st_sb_append_json_str(&sb, oname);
        ps5st_sb_appendf(&sb, ",\"size\":%llu,\"suggested_modded_title_id\":",
                         (unsigned long long)inv->saves[i].size);
        ps5st_sb_append_json_str(&sb, suggested);
        ps5st_sb_append(&sb, "}");
    }
    free(sibs);
    ps5st_sb_append(&sb, "]}");

    pthread_mutex_lock(&g_job_mtx);
    g_jobs[idx].waiting_selection = 1;
    g_jobs[idx].selection_submitted = 0;
    pthread_mutex_unlock(&g_job_mtx);
    emit_event(idx, "stock_select", sb.data);
    ps5st_sb_free(&sb);

    pthread_mutex_lock(&g_job_mtx);
    while (!g_jobs[idx].selection_submitted && !g_jobs[idx].cancel_flag) {
        pthread_cond_wait(&g_job_cond, &g_job_mtx);
    }
    g_jobs[idx].waiting_selection = 0;
    int ok = g_jobs[idx].selection_submitted && !g_jobs[idx].cancel_flag;
    if (ok) {
        *out_entry_id = g_jobs[idx].selected_entry_id;
        snprintf(bc->stock_tid, sizeof(bc->stock_tid), "%s", g_jobs[idx].selected_stock_tid);
        snprintf(bc->modded_tid, sizeof(bc->modded_tid), "%s", g_jobs[idx].selected_modded_tid);
    }
    pthread_mutex_unlock(&g_job_mtx);

    emit_event(idx, "prompt_clear", "{\"type\":\"prompt_clear\"}");
    return ok ? 0 : -1;
}

static void *stock_browse_transfer_thread(void *arg) {
    int idx = *(int *)arg;
    free(arg);
    char err[512] = {0};
    char bundle_id[128] = {0};

    ps5st_config_t cfg;
    ps5st_config_load(g_config_path, &cfg);
    if (!cfg.stock.ip[0]) {
        emit_done_or_err(idx, "error", NULL, "Configure Stock PS5 IP in Settings first.");
        return NULL;
    }

    emit_step(idx, "preflight", "Checking Modded PS5 services...");
    browse_ctx_t bc;
    memset(&bc, 0, sizeof(bc));
    bc.idx = idx;
    bc.cfg = cfg;
    resolve_modded_uid(&cfg, bc.modded_uid, bc.modded_aid, err, sizeof(err));
    if (err[0]) {
        emit_done_or_err(idx, "error", NULL, err);
        return NULL;
    }
    if (!bc.modded_aid[0]) {
        emit_done_or_err(idx, "error", NULL, "Modded PS5 Account ID is required; check Settings.");
        return NULL;
    }

    emit_step(idx, "browse", "Connecting to Stock PS5 to list games...");
    if (wait_stock_online(idx, cfg.stock.ip, err, sizeof(err)) < 0) {
        emit_done_or_err(idx, "error", NULL, err);
        return NULL;
    }

    ps5st_dt_dl_opts_t dopts;
    memset(&dopts, 0, sizeof(dopts));
    snprintf(dopts.stock_ip, sizeof(dopts.stock_ip), "%s", cfg.stock.ip);
    snprintf(dopts.stock_profile_dir, sizeof(dopts.stock_profile_dir), "%s", g_stock_dir);
    snprintf(dopts.account_id_hex, sizeof(dopts.account_id_hex), "%s", cfg.stock.account_id_hex);
    snprintf(dopts.target_user_id_hex, sizeof(dopts.target_user_id_hex), "%s", cfg.stock.user_id_hex);
    dopts.hardware_id = cfg.stock.hardware_id;
    dopts.select_cb = live_select_callback;
    dopts.event_cb = dt_event_bridge;
    dopts.cb_ctx = &idx;
    dopts.cancel_flag = &g_jobs[idx].cancel_flag;
    /* dt_event_bridge expects idx directly, while select_cb expects browse_ctx_t! Fix cb_ctx split: */
    /* Wait: live_select_callback was passed cb_ctx! Let's pass &bc to both and read idx = *(int *)ctx cleanly! */
    dopts.cb_ctx = &bc; /* bc.idx is the first int field! */

    ps5st_dt_dl_result_t dl;
    if (ps5st_dt_download(&dopts, &dl, err, sizeof(err)) < 0 || !dl.found || dl.downloaded_count == 0) {
        emit_done_or_err(idx, "error", NULL, err[0] ? err : "No Stock game selected or downloaded");
        return NULL;
    }

    ps5st_config_load(g_config_path, &cfg);
    if (dl.user_id_hex[0]) snprintf(cfg.stock.user_id_hex, sizeof(cfg.stock.user_id_hex), "%s", dl.user_id_hex);
    if (dl.firmware[0]) snprintf(cfg.stock.firmware, sizeof(cfg.stock.firmware), "%s", dl.firmware);
    if (dl.resolved_account_id_hex[0])
        snprintf(cfg.stock.account_id_hex, sizeof(cfg.stock.account_id_hex), "%s", dl.resolved_account_id_hex);
    ps5st_config_save(g_config_path, &cfg);

    ps5st_backup_manifest_t bm;
    if (ps5st_backup_create(g_backups_dir, "stock_to_modded", bc.stock_tid, bc.modded_tid,
                            cfg.stock.account_id_hex, bc.modded_aid, "modded", &bm) < 0) {
        emit_done_or_err(idx, "error", NULL, "Failed creating backup bundle");
        return NULL;
    }
    snprintf(bundle_id, sizeof(bundle_id), "%s", bm.id);
    pthread_mutex_lock(&g_job_mtx);
    snprintf(g_jobs[idx].bundle_id, sizeof(g_jobs[idx].bundle_id), "%s", bundle_id);
    pthread_mutex_unlock(&g_job_mtx);

    char src_dir[1024], tgt_dir[1024], conv_dir[1024];
    snprintf(src_dir, sizeof(src_dir), "%s/%s/source", g_backups_dir, bundle_id);
    snprintf(tgt_dir, sizeof(tgt_dir), "%s/%s/target", g_backups_dir, bundle_id);
    snprintf(conv_dir, sizeof(conv_dir), "%s/%s/converted", g_backups_dir, bundle_id);
    char (*src_copies)[1024] = calloc(32, 1024);
    char (*conv_files)[1024] = calloc(32, 1024);
    char (*tgt_files)[1024] = calloc(32, 1024);
    int tgt_cnt = 0, conv_cnt = 0;

    for (int i = 0; i < dl.downloaded_count; i++) {
        const char *bn = strrchr(dl.downloaded_files[i], '/');
        bn = bn ? bn + 1 : dl.downloaded_files[i];
        snprintf(src_copies[i], 1024, "%s/%s", src_dir, bn);
        ps5st_copy_file(dl.downloaded_files[i], src_copies[i]);
    }
    ps5st_backup_record_dir(g_backups_dir, bundle_id, "source", src_dir);

    emit_step(idx, "backup_target", "Backing up Modded PS5 save...");
    if (backup_modded_user_title(bc.modded_uid, bc.modded_tid, tgt_dir, tgt_files, &tgt_cnt, err, sizeof(err)) < 0) {
        goto fail;
    }
    ps5st_backup_record_dir(g_backups_dir, bundle_id, "target", tgt_dir);

    emit_step(idx, "transform", "Decrypting, re-regioning, encrypting, and verifying...");
    if (transform_and_verify(idx, src_copies, dl.downloaded_count, conv_dir,
                             bc.stock_tid, bc.modded_tid, bc.modded_aid,
                             conv_files, &conv_cnt, err, sizeof(err)) < 0) {
        goto fail;
    }

    emit_step(idx, "import_target", "Importing save onto Modded PS5...");
    if (import_converted_to_modded(idx, bc.modded_uid, bc.modded_tid, conv_files, conv_cnt,
                                   bundle_id, err, sizeof(err)) < 0) {
        goto fail;
    }

    ps5st_backup_mark_pending(g_backups_dir, bundle_id);
    char done_msg[256];
    snprintf(done_msg, sizeof(done_msg),
             "Transfer complete (%s -> %s, %d file(s)). Test the game on Modded PS5, then Confirm Working or Revert.",
             bc.stock_tid, bc.modded_tid, conv_cnt);
    emit_done_or_err(idx, "done", bundle_id, done_msg);
    free(src_copies); free(conv_files); free(tgt_files);
    return NULL;

fail:
    if (bundle_id[0]) ps5st_backup_mark_failed(g_backups_dir, bundle_id, err);
    emit_done_or_err(idx, "error", bundle_id, err);
    free(src_copies); free(conv_files); free(tgt_files);
    return NULL;
}

typedef struct {
    int idx;
    char direction[32];
    char stock_tid[16];
    char modded_tid[16];
    int skip_stock_backup;
} transfer_args_t;

static void *transfer_thread(void *arg) {
    transfer_args_t *ta = (transfer_args_t *)arg;
    int idx = ta->idx;
    char err[512] = {0};
    char bundle_id[128] = {0};
    char stage_dir[512] = {0};
    snprintf(stage_dir, sizeof(stage_dir), "%s/%s", g_staging_dir, g_jobs[idx].id);

    ps5st_config_t cfg;
    ps5st_config_load(g_config_path, &cfg);
    if (!cfg.stock.ip[0]) {
        free(ta);
        emit_done_or_err(idx, "error", NULL, "Configure Stock PS5 IP in Settings first.");
        return NULL;
    }

    char modded_uid[16] = {0}, modded_aid[17] = {0};
    emit_step(idx, "preflight", "Checking Modded PS5 services...");
    resolve_modded_uid(&cfg, modded_uid, modded_aid, err, sizeof(err));
    if (err[0]) { free(ta); emit_done_or_err(idx, "error", NULL, err); return NULL; }
    if (!modded_aid[0]) {
        free(ta);
        emit_done_or_err(idx, "error", NULL, "Modded PS5 Account ID is required; check Settings.");
        return NULL;
    }

    int is_s2m = (strcmp(ta->direction, "stock_to_modded") == 0);
    ps5st_backup_manifest_t bm;
    if (ps5st_backup_create(g_backups_dir, ta->direction,
                            is_s2m ? ta->stock_tid : ta->modded_tid,
                            is_s2m ? ta->modded_tid : ta->stock_tid,
                            is_s2m ? cfg.stock.account_id_hex : modded_aid,
                            is_s2m ? modded_aid : cfg.stock.account_id_hex,
                            is_s2m ? "modded" : "stock", &bm) < 0) {
        free(ta);
        emit_done_or_err(idx, "error", NULL, "Failed creating backup bundle");
        return NULL;
    }
    snprintf(bundle_id, sizeof(bundle_id), "%s", bm.id);
    pthread_mutex_lock(&g_job_mtx);
    snprintf(g_jobs[idx].bundle_id, sizeof(g_jobs[idx].bundle_id), "%s", bundle_id);
    pthread_mutex_unlock(&g_job_mtx);

    char src_dir[1024], tgt_dir[1024], conv_dir[1024];
    snprintf(src_dir, sizeof(src_dir), "%s/%s/source", g_backups_dir, bundle_id);
    snprintf(tgt_dir, sizeof(tgt_dir), "%s/%s/target", g_backups_dir, bundle_id);
    snprintf(conv_dir, sizeof(conv_dir), "%s/%s/converted", g_backups_dir, bundle_id);

    char (*src_files)[1024] = calloc(32, 1024);
    char (*tgt_files)[1024] = calloc(32, 1024);
    char (*conv_files)[1024] = calloc(32, 1024);
    int src_cnt = 0, tgt_cnt = 0, conv_cnt = 0;

    if (is_s2m) {
        emit_step(idx, "backup_target", "Backing up Modded PS5 save...");
        if (backup_modded_user_title(modded_uid, ta->modded_tid, tgt_dir, tgt_files, &tgt_cnt, err, sizeof(err)) < 0)
            goto fail;
        ps5st_backup_record_dir(g_backups_dir, bundle_id, "target", tgt_dir);

        emit_step(idx, "backup_source", "Downloading Stock PS5 save...");
        if (wait_stock_online(idx, cfg.stock.ip, err, sizeof(err)) < 0) goto fail;

        ps5st_dt_dl_opts_t dopts;
        memset(&dopts, 0, sizeof(dopts));
        snprintf(dopts.stock_ip, sizeof(dopts.stock_ip), "%s", cfg.stock.ip);
        snprintf(dopts.stock_profile_dir, sizeof(dopts.stock_profile_dir), "%s", g_stock_dir);
        snprintf(dopts.account_id_hex, sizeof(dopts.account_id_hex), "%s", cfg.stock.account_id_hex);
        snprintf(dopts.target_title_id, sizeof(dopts.target_title_id), "%s", ta->stock_tid);
        snprintf(dopts.target_user_id_hex, sizeof(dopts.target_user_id_hex), "%s", cfg.stock.user_id_hex);
        dopts.hardware_id = cfg.stock.hardware_id;
        dopts.event_cb = dt_event_bridge;
        dopts.cb_ctx = &idx;
        dopts.cancel_flag = &g_jobs[idx].cancel_flag;

        ps5st_dt_dl_result_t dl;
        if (ps5st_dt_download(&dopts, &dl, err, sizeof(err)) < 0) goto fail;
        if (!dl.found || dl.downloaded_count == 0) {
            snprintf(err, sizeof(err), "No save found on Stock PS5 for %s", ta->stock_tid);
            goto fail;
        }
        for (int i = 0; i < dl.downloaded_count; i++) {
            const char *bn = strrchr(dl.downloaded_files[i], '/');
            bn = bn ? bn + 1 : dl.downloaded_files[i];
            snprintf(src_files[i], 1024, "%s/%s", src_dir, bn);
            ps5st_copy_file(dl.downloaded_files[i], src_files[i]);
            src_cnt++;
        }
        ps5st_backup_record_dir(g_backups_dir, bundle_id, "source", src_dir);

        emit_step(idx, "transform", "Decrypting, re-regioning, encrypting, and verifying...");
        if (transform_and_verify(idx, src_files, src_cnt, conv_dir,
                                 ta->stock_tid, ta->modded_tid, modded_aid,
                                 conv_files, &conv_cnt, err, sizeof(err)) < 0) goto fail;

        emit_step(idx, "import_target", "Importing save onto Modded PS5...");
        if (import_converted_to_modded(idx, modded_uid, ta->modded_tid, conv_files, conv_cnt,
                                       bundle_id, err, sizeof(err)) < 0) goto fail;

        ps5st_backup_mark_pending(g_backups_dir, bundle_id);
        char done_msg[256];
        snprintf(done_msg, sizeof(done_msg),
                 "Transfer complete (%d file(s)). Test the game on your Modded PS5, then Confirm Working or Revert.",
                 conv_cnt);
        emit_done_or_err(idx, "done", bundle_id, done_msg);
    } else {
        char stock_uid[16] = {0};
        snprintf(stock_uid, sizeof(stock_uid), "%s", cfg.stock.user_id_hex);
        int target_existed = 0;
        if (ta->skip_stock_backup) {
            ps5st_stock_inv_t inv;
            ps5st_stock_read_inventory(g_stock_dir, &inv);
            if (!inv.synced) {
                ps5st_stock_inv_free(&inv);
                snprintf(err, sizeof(err), "Stock PS5 profile is not synced yet.");
                goto fail;
            }
            if (!stock_uid[0]) ps5st_stock_resolve_user_for_account(g_stock_dir, cfg.stock.account_id_hex, stock_uid);
            ps5st_stock_inv_free(&inv);
            emit_step(idx, "backup_target", "Skipped Stock backup (unplayed game confirmed).");
        } else {
            emit_step(idx, "backup_target", "Checking/backing up Stock PS5 save...");
            if (wait_stock_online(idx, cfg.stock.ip, err, sizeof(err)) < 0) goto fail;
            ps5st_dt_dl_opts_t dopts;
            memset(&dopts, 0, sizeof(dopts));
            snprintf(dopts.stock_ip, sizeof(dopts.stock_ip), "%s", cfg.stock.ip);
            snprintf(dopts.stock_profile_dir, sizeof(dopts.stock_profile_dir), "%s", g_stock_dir);
            snprintf(dopts.account_id_hex, sizeof(dopts.account_id_hex), "%s", cfg.stock.account_id_hex);
            snprintf(dopts.target_title_id, sizeof(dopts.target_title_id), "%s", ta->stock_tid);
            snprintf(dopts.target_user_id_hex, sizeof(dopts.target_user_id_hex), "%s", stock_uid);
            dopts.hardware_id = cfg.stock.hardware_id;
            dopts.event_cb = dt_event_bridge;
            dopts.cb_ctx = &idx;
            dopts.cancel_flag = &g_jobs[idx].cancel_flag;

            ps5st_dt_dl_result_t dl;
            if (ps5st_dt_download(&dopts, &dl, err, sizeof(err)) < 0) goto fail;
            if (dl.user_id_hex[0]) snprintf(stock_uid, sizeof(stock_uid), "%s", dl.user_id_hex);
            if (dl.firmware[0]) snprintf(cfg.stock.firmware, sizeof(cfg.stock.firmware), "%s", dl.firmware);
            if (dl.resolved_account_id_hex[0])
                snprintf(cfg.stock.account_id_hex, sizeof(cfg.stock.account_id_hex), "%s", dl.resolved_account_id_hex);
            ps5st_config_save(g_config_path, &cfg);
            if (dl.found && dl.downloaded_count > 0) {
                for (int i = 0; i < dl.downloaded_count; i++) {
                    const char *bn = strrchr(dl.downloaded_files[i], '/');
                    bn = bn ? bn + 1 : dl.downloaded_files[i];
                    snprintf(tgt_files[i], 1024, "%s/%s", tgt_dir, bn);
                    ps5st_copy_file(dl.downloaded_files[i], tgt_files[i]);
                }
                ps5st_backup_record_dir(g_backups_dir, bundle_id, "target", tgt_dir);
                target_existed = 1;
            }
        }
        if (!stock_uid[0]) ps5st_stock_resolve_user_for_account(g_stock_dir, cfg.stock.account_id_hex, stock_uid);
        if (!stock_uid[0]) { snprintf(err, sizeof(err), "Could not resolve Stock PS5 User ID."); goto fail; }
        if (!cfg.stock.account_id_hex[0]) { snprintf(err, sizeof(err), "Stock PSN Account ID is required."); goto fail; }

        emit_step(idx, "backup_source", "Backing up Modded PS5 save...");
        if (backup_modded_user_title(modded_uid, ta->modded_tid, src_dir, src_files, &src_cnt, err, sizeof(err)) < 0)
            goto fail;
        if (src_cnt == 0) {
            snprintf(err, sizeof(err), "No save found on Modded PS5 for %s", ta->modded_tid);
            goto fail;
        }
        ps5st_backup_record_dir(g_backups_dir, bundle_id, "source", src_dir);

        emit_step(idx, "transform", "Decrypting, re-regioning, encrypting, and verifying...");
        if (transform_and_verify(idx, src_files, src_cnt, conv_dir,
                                 ta->modded_tid, ta->stock_tid, cfg.stock.account_id_hex,
                                 conv_files, &conv_cnt, err, sizeof(err)) < 0) goto fail;

        emit_step(idx, "stage", "Staging Stock PS5 upload metadata...");
        char meta_db_path[512];
        ps5st_upload_entry_t uent;
        if (ps5st_dt_stage_external_upload(stage_dir, g_stock_dir, stock_uid, ta->stock_tid, conv_dir,
                                           meta_db_path, sizeof(meta_db_path), &uent, err, sizeof(err)) < 0)
            goto fail;

        emit_step(idx, "upload_target", "Waiting for Stock PS5 Data Transfer...");
        ps5st_sb_t pr;
        ps5st_sb_init(&pr, 1024);
        build_upload_steps_prompt(&pr, ta->stock_tid, cfg.upload_display_name, target_existed, 0);
        emit_event(idx, "prompt", pr.data);
        ps5st_sb_free(&pr);

        ps5st_dt_upload_opts_t uopts;
        memset(&uopts, 0, sizeof(uopts));
        snprintf(uopts.metadata_db_path, sizeof(uopts.metadata_db_path), "%s", meta_db_path);
        uopts.entry = &uent;
        snprintf(uopts.display_name, sizeof(uopts.display_name), "%s", cfg.upload_display_name);
        snprintf(uopts.system_version, sizeof(uopts.system_version), "%s", cfg.stock.firmware);
        uopts.event_cb = dt_event_bridge;
        uopts.cb_ctx = &idx;
        uopts.cancel_flag = &g_jobs[idx].cancel_flag;

        int urc = ps5st_dt_upload(&uopts, err, sizeof(err));
        ps5st_upload_entry_free(&uent);
        if (urc < 0) goto fail;

        ps5st_backup_mark_pending(g_backups_dir, bundle_id);
        emit_done_or_err(idx, "done", bundle_id,
                         "Upload complete! Stock PS5 is rebooting. Launch the game to test, then Confirm Working or Revert.");
    }

    ps5st_rm_rf(stage_dir);
    free(ta); free(src_files); free(tgt_files); free(conv_files);
    return NULL;

fail:
    if (bundle_id[0]) ps5st_backup_mark_failed(g_backups_dir, bundle_id, err);
    emit_done_or_err(idx, "error", bundle_id, err);
    ps5st_rm_rf(stage_dir);
    free(ta); free(src_files); free(tgt_files); free(conv_files);
    return NULL;
}

typedef struct {
    int idx;
    ps5st_backup_manifest_t bm;
} revert_args_t;

static void *revert_thread(void *arg) {
    revert_args_t *ra = (revert_args_t *)arg;
    int idx = ra->idx;
    char err[512] = {0};
    char stage_dir[512];
    snprintf(stage_dir, sizeof(stage_dir), "%s/%s", g_staging_dir, g_jobs[idx].id);

    ps5st_config_t cfg;
    ps5st_config_load(g_config_path, &cfg);
    char tgt_dir[1024];
    snprintf(tgt_dir, sizeof(tgt_dir), "%s/%s/target", g_backups_dir, ra->bm.id);

    if (strcmp(ra->bm.target_console, "modded") == 0) {
        char muid[16] = {0}, maid[17] = {0};
        emit_step(idx, "preflight", "Checking Modded PS5...");
        resolve_modded_uid(&cfg, muid, maid, err, sizeof(err));
        if (err[0]) goto fail;

        emit_step(idx, "revert", "Restoring Modded PS5 backup...");
        ps5st_plat_delete_user_saves(muid, ra->bm.dst_title_id, NULL, 0, NULL, 0);
        if (ra->bm.target_existed) {
            DIR *d = opendir(tgt_dir);
            int restored = 0;
            if (d) {
                struct dirent *ent;
                while ((ent = readdir(d)) != NULL) {
                    if (ent->d_name[0] == '.') continue;
                    char fp[1024];
                    snprintf(fp, sizeof(fp), "%s/%s", tgt_dir, ent->d_name);
                    struct stat st;
                    if (stat(fp, &st) == 0 && S_ISREG(st.st_mode)) {
                        if (ps5st_plat_install_save(fp, muid, NULL, 0, NULL, 0, err, sizeof(err)) < 0) {
                            closedir(d);
                            goto fail;
                        }
                        restored++;
                    }
                }
                closedir(d);
            }
            if (restored == 0) {
                snprintf(err, sizeof(err), "Backup target folder is empty; cannot restore");
                goto fail;
            }
        }
    } else {
        if (!ra->bm.target_existed) {
            snprintf(err, sizeof(err), "Nothing existed on Stock PS5 before transfer — delete manually on PS5.");
            goto fail;
        }
        char stock_uid[16] = {0};
        snprintf(stock_uid, sizeof(stock_uid), "%s", cfg.stock.user_id_hex);
        if (!stock_uid[0]) ps5st_stock_resolve_user_for_account(g_stock_dir, cfg.stock.account_id_hex, stock_uid);
        if (!stock_uid[0]) { snprintf(err, sizeof(err), "Stock PS5 User ID missing."); goto fail; }

        emit_step(idx, "stage", "Staging Stock backup for restore...");
        char meta_db_path[512];
        ps5st_upload_entry_t uent;
        if (ps5st_dt_stage_external_upload(stage_dir, g_stock_dir, stock_uid, ra->bm.dst_title_id,
                                           tgt_dir, meta_db_path, sizeof(meta_db_path),
                                           &uent, err, sizeof(err)) < 0)
            goto fail;

        ps5st_sb_t pr;
        ps5st_sb_init(&pr, 1024);
        build_upload_steps_prompt(&pr, ra->bm.dst_title_id, cfg.upload_display_name, 1, 1);
        emit_event(idx, "prompt", pr.data);
        ps5st_sb_free(&pr);

        ps5st_dt_upload_opts_t uopts;
        memset(&uopts, 0, sizeof(uopts));
        snprintf(uopts.metadata_db_path, sizeof(uopts.metadata_db_path), "%s", meta_db_path);
        uopts.entry = &uent;
        snprintf(uopts.display_name, sizeof(uopts.display_name), "%s", cfg.upload_display_name);
        snprintf(uopts.system_version, sizeof(uopts.system_version), "%s", cfg.stock.firmware);
        uopts.event_cb = dt_event_bridge;
        uopts.cb_ctx = &idx;
        uopts.cancel_flag = &g_jobs[idx].cancel_flag;

        int urc = ps5st_dt_upload(&uopts, err, sizeof(err));
        ps5st_upload_entry_free(&uent);
        if (urc < 0) goto fail;
    }

    ps5st_backup_mark_reverted(g_backups_dir, ra->bm.id);
    emit_done_or_err(idx, "done", ra->bm.id, "Reverted PS5 back to pre-transfer backup.");
    ps5st_rm_rf(stage_dir);
    free(ra);
    return NULL;

fail:
    emit_done_or_err(idx, "error", ra->bm.id, err);
    ps5st_rm_rf(stage_dir);
    free(ra);
    return NULL;
}

static void launch_detached(void *(*fn)(void *), void *arg) {
    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1024 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, fn, arg) != 0) fn(arg);
    pthread_attr_destroy(&attr);
}

int ps5st_job_start_sync_stock(char out_job_id[32], char *err, size_t err_sz) {
    pthread_mutex_lock(&g_job_mtx);
    int idx = begin_job_unlocked("sync_stock", "Sync Stock PS5 Profile", err, err_sz);
    if (idx < 0) { pthread_mutex_unlock(&g_job_mtx); return idx; }
    snprintf(out_job_id, 32, "%s", g_jobs[idx].id);
    pthread_mutex_unlock(&g_job_mtx);
    int *pidx = malloc(sizeof(int));
    *pidx = idx;
    launch_detached(sync_stock_thread, pidx);
    return 0;
}

int ps5st_job_start_pair_stock(const char *req_json, char out_job_id[32], char *err, size_t err_sz) {
    pair_args_t *pa = calloc(1, sizeof(pair_args_t));
    if (req_json && *req_json) {
        ps5st_jget_str(req_json, "stock_ip", pa->stock_ip, sizeof(pa->stock_ip));
        ps5st_jget_str(req_json, "host_id", pa->host_id, sizeof(pa->host_id));
        ps5st_jget_str(req_json, "system_version", pa->system_version, sizeof(pa->system_version));
    }
    pthread_mutex_lock(&g_job_mtx);
    int idx = begin_job_unlocked("pair_stock", "Pair Stock PS5 (No Account ID)", err, err_sz);
    if (idx < 0) { pthread_mutex_unlock(&g_job_mtx); free(pa); return idx; }
    pa->idx = idx;
    snprintf(out_job_id, 32, "%s", g_jobs[idx].id);
    pthread_mutex_unlock(&g_job_mtx);
    launch_detached(pair_stock_thread, pa);
    return 0;
}

int ps5st_job_start_stock_browse_transfer(char out_job_id[32], char *err, size_t err_sz) {
    pthread_mutex_lock(&g_job_mtx);
    int idx = begin_job_unlocked("stock_to_modded", "Browse Stock PS5 & Transfer -> Modded", err, err_sz);
    if (idx < 0) { pthread_mutex_unlock(&g_job_mtx); return idx; }
    snprintf(out_job_id, 32, "%s", g_jobs[idx].id);
    pthread_mutex_unlock(&g_job_mtx);
    int *pidx = malloc(sizeof(int));
    *pidx = idx;
    launch_detached(stock_browse_transfer_thread, pidx);
    return 0;
}

int ps5st_job_start_transfer(const char *req_json, char out_job_id[32], char *err, size_t err_sz) {
    transfer_args_t *ta = calloc(1, sizeof(transfer_args_t));
    if (ps5st_jget_str(req_json, "direction", ta->direction, sizeof(ta->direction)) < 0 ||
        ps5st_jget_str(req_json, "stock_title_id", ta->stock_tid, sizeof(ta->stock_tid)) < 0 ||
        ps5st_jget_str(req_json, "modded_title_id", ta->modded_tid, sizeof(ta->modded_tid)) < 0) {
        free(ta);
        snprintf(err, err_sz, "direction, stock_title_id, and modded_title_id are required");
        return -1;
    }
    for (int i = 0; ta->stock_tid[i]; i++) ta->stock_tid[i] = (char)toupper((unsigned char)ta->stock_tid[i]);
    for (int i = 0; ta->modded_tid[i]; i++) ta->modded_tid[i] = (char)toupper((unsigned char)ta->modded_tid[i]);
    if (!ps5st_is_valid_ppsa(ta->stock_tid) || !ps5st_is_valid_ppsa(ta->modded_tid)) {
        free(ta);
        snprintf(err, err_sz, "Title IDs must match PPSA#####");
        return -1;
    }
    if (strcmp(ta->direction, "stock_to_modded") != 0 && strcmp(ta->direction, "modded_to_stock") != 0) {
        free(ta);
        snprintf(err, err_sz, "Invalid transfer direction");
        return -1;
    }
    ps5st_jget_bool(req_json, "skip_stock_backup", &ta->skip_stock_backup);

    char summary[256];
    snprintf(summary, sizeof(summary),
             strcmp(ta->direction, "stock_to_modded") == 0 ? "Stock (%s) -> Modded (%s)" : "Modded (%s) -> Stock (%s)",
             strcmp(ta->direction, "stock_to_modded") == 0 ? ta->stock_tid : ta->modded_tid,
             strcmp(ta->direction, "stock_to_modded") == 0 ? ta->modded_tid : ta->stock_tid);

    pthread_mutex_lock(&g_job_mtx);
    int idx = begin_job_unlocked(ta->direction, summary, err, err_sz);
    if (idx < 0) { pthread_mutex_unlock(&g_job_mtx); free(ta); return idx; }
    ta->idx = idx;
    snprintf(out_job_id, 32, "%s", g_jobs[idx].id);
    pthread_mutex_unlock(&g_job_mtx);
    launch_detached(transfer_thread, ta);
    return 0;
}

int ps5st_job_start_revert(const char *req_json, char out_job_id[32], char *err, size_t err_sz) {
    char bid[128] = {0};
    if (ps5st_jget_str(req_json, "bundle_id", bid, sizeof(bid)) < 0) {
        snprintf(err, err_sz, "bundle_id is required");
        return -1;
    }
    revert_args_t *ra = calloc(1, sizeof(revert_args_t));
    if (ps5st_backup_load(g_backups_dir, bid, &ra->bm) < 0) {
        free(ra);
        snprintf(err, err_sz, "Backup bundle not found: %s", bid);
        return -1;
    }
    char summary[256];
    snprintf(summary, sizeof(summary), "Revert (%s)", ra->bm.dst_title_id);
    pthread_mutex_lock(&g_job_mtx);
    int idx = begin_job_unlocked("revert", summary, err, err_sz);
    if (idx < 0) { pthread_mutex_unlock(&g_job_mtx); free(ra); return idx; }
    ra->idx = idx;
    snprintf(out_job_id, 32, "%s", g_jobs[idx].id);
    pthread_mutex_unlock(&g_job_mtx);
    launch_detached(revert_thread, ra);
    return 0;
}

int ps5st_job_select_entry(const char *job_id, const char *req_json, char *err, size_t err_sz) {
    char stid[16] = {0}, mtid[16] = {0};
    int64_t eid = -1;
    if (ps5st_jget_str(req_json, "stock_title_id", stid, sizeof(stid)) < 0 ||
        ps5st_jget_str(req_json, "modded_title_id", mtid, sizeof(mtid)) < 0 ||
        ps5st_jget_i64(req_json, "entry_id", &eid) < 0 || eid < 0) {
        if (err && err_sz) snprintf(err, err_sz, "Invalid selection payload");
        return -1;
    }
    for (int i = 0; stid[i]; i++) stid[i] = (char)toupper((unsigned char)stid[i]);
    for (int i = 0; mtid[i]; i++) mtid[i] = (char)toupper((unsigned char)mtid[i]);
    if (!ps5st_is_valid_ppsa(stid) || !ps5st_is_valid_ppsa(mtid)) {
        if (err && err_sz) snprintf(err, err_sz, "Invalid PPSA Title ID");
        return -1;
    }

    pthread_mutex_lock(&g_job_mtx);
    int idx = find_job_idx_unlocked(job_id);
    if (idx < 0 || strcmp(g_jobs[idx].status, "running") != 0 || !g_jobs[idx].waiting_selection) {
        pthread_mutex_unlock(&g_job_mtx);
        if (err && err_sz) snprintf(err, err_sz, "Active waiting Stock selection job not found");
        return -1;
    }
    g_jobs[idx].selected_entry_id = (uint32_t)eid;
    snprintf(g_jobs[idx].selected_stock_tid, sizeof(g_jobs[idx].selected_stock_tid), "%s", stid);
    snprintf(g_jobs[idx].selected_modded_tid, sizeof(g_jobs[idx].selected_modded_tid), "%s", mtid);
    g_jobs[idx].selection_submitted = 1;
    pthread_cond_broadcast(&g_job_cond);
    pthread_mutex_unlock(&g_job_mtx);
    return 0;
}

int ps5st_job_cancel(const char *job_id) {
    pthread_mutex_lock(&g_job_mtx);
    int idx = find_job_idx_unlocked(job_id);
    if (idx < 0 || strcmp(g_jobs[idx].status, "running") != 0) {
        pthread_mutex_unlock(&g_job_mtx);
        return -1;
    }
    g_jobs[idx].cancel_flag = 1;
    pthread_cond_broadcast(&g_job_cond);
    pthread_mutex_unlock(&g_job_mtx);
    return 0;
}

int ps5st_job_retry(const char *job_id) {
    pthread_mutex_lock(&g_job_mtx);
    int idx = find_job_idx_unlocked(job_id);
    if (idx < 0 || strcmp(g_jobs[idx].status, "running") != 0) {
        pthread_mutex_unlock(&g_job_mtx);
        return -1;
    }
    g_jobs[idx].retry_flag = 1;
    pthread_cond_broadcast(&g_job_cond);
    pthread_mutex_unlock(&g_job_mtx);
    return 0;
}

static int send_sse_chunk(int fd, const char *json_line) {
    size_t jlen = strlen(json_line);
    char *frame = malloc(jlen + 16);
    if (!frame) return -1;
    int n = snprintf(frame, jlen + 16, "data: %s\n\n", json_line);
    ssize_t sent = 0;
    while (sent < n) {
        ssize_t w = send(fd, frame + sent, (size_t)(n - sent), 0);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { free(frame); return -1; }
        sent += w;
    }
    free(frame);
    return 0;
}

void ps5st_job_stream_sse(int client_fd, const char *job_id) {
    const char *hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Cache-Control: no-cache\r\n"
        "X-Accel-Buffering: no\r\n"
        "Connection: close\r\n\r\n";
    send(client_fd, hdr, strlen(hdr), 0);

    int cursor = 0;
    while (1) {
        char *pending_json = NULL;
        int is_terminal = 0;

        pthread_mutex_lock(&g_job_mtx);
        int idx = find_job_idx_unlocked(job_id);
        if (idx < 0) {
            pthread_mutex_unlock(&g_job_mtx);
            break;
        }
        while (cursor >= g_jobs[idx].event_count) {
            if (strcmp(g_jobs[idx].status, "running") != 0) break;
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 1;
            pthread_cond_timedwait(&g_job_cond, &g_job_mtx, &ts);
        }
        if (cursor < g_jobs[idx].event_count) {
            pending_json = strdup(g_jobs[idx].events[cursor].json_payload);
            const char *t = g_jobs[idx].events[cursor].type;
            is_terminal = (strcmp(t, "done") == 0 || strcmp(t, "error") == 0);
            cursor++;
        } else if (strcmp(g_jobs[idx].status, "running") != 0) {
            is_terminal = 1;
        }
        pthread_mutex_unlock(&g_job_mtx);

        if (pending_json) {
            int s = send_sse_chunk(client_fd, pending_json);
            free(pending_json);
            if (s < 0) break;
        } else {
            /* Keepalive comment so closed sockets fail fast */
            if (send(client_fd, ": keepalive\n\n", 13, 0) <= 0) break;
        }
        if (is_terminal) break;
    }
}
