#include <ctype.h>
#include <sys/socket.h>
#include <sys/time.h>

// Function Job Checking
static int local_job_id(const char *id) {
    if (strlen(id) != 36) return 0;
    for (size_t i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (id[i] != '-') return 0;
        } else if (!isxdigit((unsigned char)id[i])) return 0;
    }
    return 1;
}

// Function Local Jobs
void worker_loop_local(int listener) {
    worker_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.connection_mode = 1;
    g_transport_mode = 1;
    for (;;) {
        tcp_conn_t connection;
        connection.sock = accept(listener, NULL, NULL);
        if (connection.sock < 0) continue;
        connection.connected = 1;
        struct timeval timeout = {120, 0};
        setsockopt(connection.sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(connection.sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        g_tcp = &connection;
        char request[8192], type[32] = {0}, id[64] = {0}, operation[32] = {0};
        char params[8192] = {0};
        if (tcp_send_msg(&connection,
                "{\"type\":\"hello\",\"protocol\":\"garlic-local-v1\",\"platform\":\"ps5\"}") < 0 ||
            tcp_recv_msg(&connection, request, sizeof(request)) < 0) {
            tcp_disconnect(&connection); g_tcp = NULL; continue;
        }
        json_get_string(request, "type", type, sizeof(type));
        json_get_string(request, "id", id, sizeof(id));
        json_get_string(request, "operation", operation, sizeof(operation));
        json_get_object(request, "params", params, sizeof(params));
        if (strcmp(type, "job") || !local_job_id(id)) {
            tcp_disconnect(&connection); g_tcp = NULL; continue;
        }
        int valid_operation = !strcmp(operation, "decrypt") || !strcmp(operation, "encrypt") ||
                              !strcmp(operation, "resign");
        if (!valid_operation) {
            worker_set_status(&cfg, id, "failed", "Unsupported local save operation");
            tcp_disconnect(&connection); g_tcp = NULL; continue;
        }
        if (strcmp(operation, "decrypt")) {
            char account[64] = {0};
            json_get_string(params, "account_id", account, sizeof(account));
            int valid_account = strlen(account) == 16;
            for (size_t i = 0; account[i]; i++)
                if (!isxdigit((unsigned char)account[i])) valid_account = 0;
            if (!valid_account) {
                worker_set_status(&cfg, id, "failed", "A 16-digit hexadecimal account ID is required");
                tcp_disconnect(&connection); g_tcp = NULL; continue;
            }
        }
        char work_dir[MAX_PATH_LEN];
        snprintf(work_dir, sizeof(work_dir), "/data/garlic/local-work/%s-XXXXXX", id);
        if (!mkdtemp(work_dir)) {
            worker_set_status(&cfg, id, "failed", "Could not create local job folder");
            tcp_disconnect(&connection); g_tcp = NULL; continue;
        }
        pthread_mutex_lock(local_operation_mutex_ptr);
        local_credentials_t saved;
        local_credentials_save(&saved);
        g_last_error[0] = 0;
        g_last_error[0] = 0;
        worker_set_status(&cfg, id, "running", NULL);
        int result;
        if (!strcmp(operation, "decrypt")) result = process_decrypt(&cfg, id, params, work_dir);
        else if (!strcmp(operation, "encrypt")) result = process_encrypt(&cfg, id, params, work_dir, 0);
        else result = process_resign(&cfg, id, params, work_dir, 0);
        if (save_is_mounted()) save_unmount();
        local_credentials_restore(&saved);
        pthread_mutex_unlock(local_operation_mutex_ptr);
        if (result == 0) worker_set_status(&cfg, id, "done", NULL);
        else worker_set_status(&cfg, id, "failed",
                g_last_error[0] ? g_last_error : "Local save operation failed");
        tcp_disconnect(&connection);
        g_tcp = NULL;
        delete_recursive(work_dir);
    }
}

/* Direct in-process operations for the standalone web server (no TCP/ZIP overhead). */
static int direct_prepare_workdir(char work_dir[MAX_PATH_LEN], char *err, size_t err_sz) {
    mkdir("/data/garlic", 0777);
    mkdir("/data/garlic/local-work", 0777);
    snprintf(work_dir, MAX_PATH_LEN, "/data/garlic/local-work/direct-XXXXXX");
    if (!mkdtemp(work_dir)) {
        if (err && err_sz) snprintf(err, err_sz, "Could not create direct work directory");
        return -1;
    }
    char files_dir[MAX_PATH_LEN];
    snprintf(files_dir, sizeof(files_dir), "%s/files", work_dir);
    mkdir(files_dir, 0777);
    return 0;
}

int ps5st_worker_decrypt_file(const char *src_container, const char *out_dir,
                              int include_sce_sys, char *err, size_t err_sz) {
    char work_dir[MAX_PATH_LEN];
    if (direct_prepare_workdir(work_dir, err, err_sz) < 0) return -1;

    const char *base = strrchr(src_container, '/');
    base = base ? base + 1 : src_container;
    char dst_in[MAX_PATH_LEN];
    snprintf(dst_in, sizeof(dst_in), "%s/files/%s", work_dir, base);
    if (copy_file(src_container, dst_in) < 0) {
        delete_recursive(work_dir);
        rmdir(work_dir);
        if (err && err_sz) snprintf(err, err_sz, "Failed staging container for decrypt");
        return -1;
    }

    char params[64];
    snprintf(params, sizeof(params), "{\"include_sce_sys\":%s}", include_sce_sys ? "true" : "false");

    pthread_mutex_lock(local_operation_mutex_ptr);
    local_credentials_t saved;
    local_credentials_save(&saved);
    g_last_error[0] = 0;
    g_direct_mode = 1;
    worker_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    int rc = process_decrypt(&cfg, "direct", params, work_dir);
    g_direct_mode = 0;
    if (save_is_mounted()) save_unmount();
    local_credentials_restore(&saved);

    int out_rc = -1;
    if (rc == 0) {
        char res_sub[MAX_PATH_LEN];
        snprintf(res_sub, sizeof(res_sub), "%s/result/%s", work_dir, base);
        if (copy_dir_recursive(res_sub, out_dir) == 0) out_rc = 0;
        else if (err && err_sz) snprintf(err, err_sz, "Failed copying decrypted files to output");
    } else if (err && err_sz) {
        snprintf(err, err_sz, "%s", g_last_error[0] ? g_last_error : "Local decrypt failed");
    }
    pthread_mutex_unlock(local_operation_mutex_ptr);

    delete_recursive(work_dir);
    rmdir(work_dir);
    return out_rc;
}

int ps5st_worker_encrypt_dir(const char *files_dir, const char *savename,
                             const char *account_id_hex, const char *out_container,
                             char *err, size_t err_sz) {
    char work_dir[MAX_PATH_LEN];
    if (direct_prepare_workdir(work_dir, err, err_sz) < 0) return -1;

    char dst_files[MAX_PATH_LEN];
    snprintf(dst_files, sizeof(dst_files), "%s/files", work_dir);
    if (copy_dir_recursive(files_dir, dst_files) < 0) {
        delete_recursive(work_dir);
        rmdir(work_dir);
        if (err && err_sz) snprintf(err, err_sz, "Failed staging files for encrypt");
        return -1;
    }

    char params[512];
    snprintf(params, sizeof(params),
             "{\"savename\":\"%s\",\"account_id\":\"%s\"}",
             savename, account_id_hex);

    pthread_mutex_lock(local_operation_mutex_ptr);
    local_credentials_t saved;
    local_credentials_save(&saved);
    g_last_error[0] = 0;
    g_direct_mode = 1;
    worker_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    int rc = process_encrypt(&cfg, "direct", params, work_dir, 0);
    g_direct_mode = 0;
    if (save_is_mounted()) save_unmount();
    local_credentials_restore(&saved);

    int out_rc = -1;
    if (rc == 0) {
        char res_file[MAX_PATH_LEN];
        snprintf(res_file, sizeof(res_file), "%s/result/%s", work_dir, savename);
        if (copy_file(res_file, out_container) == 0) out_rc = 0;
        else if (err && err_sz) snprintf(err, err_sz, "Failed copying encrypted save to output");
    } else if (err && err_sz) {
        snprintf(err, err_sz, "%s", g_last_error[0] ? g_last_error : "Local encrypt failed");
    }
    pthread_mutex_unlock(local_operation_mutex_ptr);

    delete_recursive(work_dir);
    rmdir(work_dir);
    return out_rc;
}

int ps5st_worker_resign_file(const char *src_container, const char *account_id_hex,
                             const char *out_container, char *err, size_t err_sz) {
    char work_dir[MAX_PATH_LEN];
    if (direct_prepare_workdir(work_dir, err, err_sz) < 0) return -1;

    const char *base = strrchr(src_container, '/');
    base = base ? base + 1 : src_container;
    char dst_in[MAX_PATH_LEN];
    snprintf(dst_in, sizeof(dst_in), "%s/files/%s", work_dir, base);
    if (copy_file(src_container, dst_in) < 0) {
        delete_recursive(work_dir);
        rmdir(work_dir);
        if (err && err_sz) snprintf(err, err_sz, "Failed staging save for resign");
        return -1;
    }

    char params[256];
    snprintf(params, sizeof(params), "{\"account_id\":\"%s\"}", account_id_hex);

    pthread_mutex_lock(local_operation_mutex_ptr);
    local_credentials_t saved;
    local_credentials_save(&saved);
    g_last_error[0] = 0;
    g_direct_mode = 1;
    worker_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    int rc = process_resign(&cfg, "direct", params, work_dir, 0);
    g_direct_mode = 0;
    if (save_is_mounted()) save_unmount();
    local_credentials_restore(&saved);

    int out_rc = -1;
    if (rc == 0) {
        char res_file[MAX_PATH_LEN];
        snprintf(res_file, sizeof(res_file), "%s/result/%s", work_dir, base);
        if (copy_file(res_file, out_container) == 0) out_rc = 0;
        else if (err && err_sz) snprintf(err, err_sz, "Failed copying resigned save to output");
    } else if (err && err_sz) {
        snprintf(err, err_sz, "%s", g_last_error[0] ? g_last_error : "Local resign failed");
    }
    pthread_mutex_unlock(local_operation_mutex_ptr);

    delete_recursive(work_dir);
    rmdir(work_dir);
    return out_rc;
}
