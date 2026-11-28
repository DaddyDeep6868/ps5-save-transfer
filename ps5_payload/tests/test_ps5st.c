#include "ps5st_crypto.h"
#include "ps5st_dt_meta.h"
#include "ps5st_dt_proto.h"
#include "ps5st_http.h"
#include "ps5st_jobs.h"
#include "ps5st_json.h"
#include "ps5st_platform.h"
#include "ps5st_sfo.h"
#include "ps5st_store.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

extern void ps5st_mock_set_root(const char *root);

static void hex_to_bin(const char *hex, uint8_t *out, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned v = 0;
        sscanf(hex + i * 2, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

static size_t build_test_sfo(uint8_t *out, const char *title_id, const char *save_dir, const char *acct_hex) {
    uint32_t key_off = 20 + 3 * 16;
    const char *k0 = "ACCOUNT_ID";
    const char *k1 = "SAVEDATA_DIRECTORY";
    const char *k2 = "TITLE_ID";
    size_t klen = strlen(k0)+1 + strlen(k1)+1 + strlen(k2)+1;
    size_t pad_klen = (klen + 3) & ~3u;
    uint32_t data_off = key_off + (uint32_t)pad_klen;
    size_t total = data_off + 8 + 32 + 16;
    memset(out, 0, total);
    memcpy(out, "\x00PSF", 4);
    out[4] = 1; out[5] = 1;
    memcpy(out + 8, &key_off, 4);
    memcpy(out + 12, &data_off, 4);
    uint32_t cnt = 3;
    memcpy(out + 16, &cnt, 4);

    struct { uint16_t ko; uint16_t fmt; uint32_t ulen; uint32_t mlen; uint32_t doff; } ents[3] = {
        { 0, 0x0004, 8, 8, 0 },
        { (uint16_t)(strlen(k0)+1), 0x0204, (uint32_t)strlen(save_dir)+1, 32, 8 },
        { (uint16_t)(strlen(k0)+1+strlen(k1)+1), 0x0204, (uint32_t)strlen(title_id)+1, 16, 40 },
    };
    memcpy(out + 20, ents, sizeof(ents));
    strcpy((char *)(out + key_off + ents[0].ko), k0);
    strcpy((char *)(out + key_off + ents[1].ko), k1);
    strcpy((char *)(out + key_off + ents[2].ko), k2);

    uint64_t aid = strtoull(acct_hex, NULL, 16);
    for (int b = 0; b < 8; b++) out[data_off + b] = (uint8_t)(aid >> (b * 8));
    strcpy((char *)(out + data_off + 8), save_dir);
    strcpy((char *)(out + data_off + 40), title_id);
    return total;
}

static void test_crypto_and_records(void) {
    uint8_t cv[16], sv[16], sk[16], rk[16], sn[4], rn[4];
    hex_to_bin("00112233445566778899aabbccddeeff", cv, 16);
    hex_to_bin("ffeeddccbbaa99887766554433221100", sv, 16);
    ps5st_psk_derive_keys(cv, sv, sk, rk, sn, rn);

    uint8_t exp_sk[16], exp_rk[16], exp_sn[4], exp_rn[4];
    hex_to_bin("57454bc9c1b48a661115564747846765", exp_sk, 16);
    hex_to_bin("5679d11d62979c1b0b40256b5f3956e8", exp_rk, 16);
    hex_to_bin("58270d84", exp_sn, 4);
    hex_to_bin("59d3e35b", exp_rn, 4);
    assert(memcmp(sk, exp_sk, 16) == 0);
    assert(memcmp(rk, exp_rk, 16) == 0);
    assert(memcmp(sn, exp_sn, 4) == 0);
    assert(memcmp(rn, exp_rn, 4) == 0);

    uint8_t nonce[12];
    memcpy(nonce, sn, 4);
    memcpy(nonce + 4, "\x01\x02\x03\x04\x05\x06\x07\x08", 8);
    uint8_t ct[64], tag[16], pt[64];
    ps5st_aes128_gcm_encrypt(sk, nonce, (const uint8_t *)"aad-data", 8,
                             (const uint8_t *)"hello-ps5", 9, ct, tag);
    uint8_t exp_ct_tag[25];
    hex_to_bin("d000b2f768d5d7dbcdd7ccddcf33ce4d639b65765faae8fbc0", exp_ct_tag, 25);
    assert(memcmp(ct, exp_ct_tag, 9) == 0);
    assert(memcmp(tag, exp_ct_tag + 9, 16) == 0);
    assert(ps5st_aes128_gcm_decrypt(sk, nonce, (const uint8_t *)"aad-data", 8,
                                    ct, 9, tag, pt) == 0);
    assert(memcmp(pt, "hello-ps5", 9) == 0);

    uint8_t d[32], exp_sha[32];
    ps5st_sha256((const uint8_t *)"abc", 3, d);
    hex_to_bin("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", exp_sha, 32);
    assert(memcmp(d, exp_sha, 32) == 0);

    /* Socketpair record roundtrip */
    int sv_fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv_fds) == 0);
    assert(ps5st_dt_send_record(sv_fds[0], sk, sn, 42, (const uint8_t *)"test payload", 12) == 0);
    uint8_t *rbuf = malloc(4096);
    size_t rlen = 0;
    assert(ps5st_dt_recv_record(sv_fds[1], sk, sn, 42, rbuf, 4096, &rlen, 5) == 0);
    assert(rlen == 12 && memcmp(rbuf, "test payload", 12) == 0);
    free(rbuf);
    close(sv_fds[0]);
    close(sv_fds[1]);
    printf("[PASS] test_crypto_and_records\n");
}

static void test_sfo_and_reregion(const char *tmp_dir) {
    uint8_t sfo[256];
    size_t slen = build_test_sfo(sfo, "PPSA01547", "SAVEDATA00", "3211cfffc7e69851");
    ps5st_sfo_info_t info;
    char err[256] = {0};
    assert(ps5st_sfo_parse(sfo, slen, &info, err, sizeof(err)) == 0);
    assert(strcmp(info.title_id, "PPSA01547") == 0);
    assert(strcmp(info.savedata_directory, "SAVEDATA00") == 0);
    assert(strcmp(info.account_id_canonical, "3211cfffc7e69851") == 0);

    char dec_dir[512];
    snprintf(dec_dir, sizeof(dec_dir), "%s/dec_save/sce_sys", tmp_dir);
    ps5st_mkdir_p(dec_dir);
    char sfo_path[512];
    snprintf(sfo_path, sizeof(sfo_path), "%s/param.sfo", dec_dir);
    assert(ps5st_write_file_atomic(sfo_path, sfo, slen) == 0);

    char base_dec[512];
    snprintf(base_dec, sizeof(base_dec), "%s/dec_save", tmp_dir);
    int sc = 0, hits = 0;
    assert(ps5st_reregion_dir(base_dec, "PPSA01547", "PPSA38500", &sc, &hits, err, sizeof(err)) == 0);
    assert(sc == 1 && hits == 1);

    uint8_t *patched = NULL;
    size_t plen = 0;
    assert(ps5st_read_file_alloc(sfo_path, &patched, &plen, 4096) == 0);
    assert(ps5st_sfo_parse(patched, plen, &info, err, sizeof(err)) == 0);
    assert(strcmp(info.title_id, "PPSA38500") == 0);
    free(patched);

    char aid[17];
    assert(ps5st_normalize_account_hex("3607893473977866321", 0, aid, err, sizeof(err)) == 0);
    assert(strcmp(aid, "3211cfffc7e69851") == 0);
    printf("[PASS] test_sfo_and_reregion\n");
}

static void test_store_and_titles(const char *tmp_dir) {
    char err[256] = {0};
    assert(ps5st_app_init(tmp_dir, err, sizeof(err)) == 0);

    ps5st_title_info_t ti;
    assert(ps5st_titles_lookup(ps5st_app_titles_db_path(), "PPSA01547", &ti) == 0);
    assert(ti.name[0] != '\0');

    ps5st_sb_t sb;
    ps5st_sb_init(&sb, 512);
    ps5st_titles_search_json(ps5st_app_titles_db_path(), "PPSA01547", 5, &sb);
    assert(strstr(sb.data, "PPSA01547") != NULL);
    ps5st_sb_free(&sb);

    /* Backup lifecycle + prune */
    ps5st_backup_manifest_t bm1, bm2;
    assert(ps5st_backup_create(ps5st_app_backups_dir(), "stock_to_modded",
                               "PPSA01547", "PPSA38500", "3211cfffc7e69851",
                               "2ce94b4d2e264c29", "modded", &bm1) == 0);
    assert(ps5st_backup_mark_pending(ps5st_app_backups_dir(), bm1.id) == 0);
    ps5st_sb_init(&sb, 256);
    assert(ps5st_backup_confirm(ps5st_app_backups_dir(), bm1.id, 1, &sb, err, sizeof(err)) == 0);
    ps5st_sb_free(&sb);
    usleep(5000);
    assert(ps5st_backup_create(ps5st_app_backups_dir(), "stock_to_modded",
                               "PPSA01547", "PPSA38500", "3211cfffc7e69851",
                               "2ce94b4d2e264c29", "modded", &bm2) == 0);
    assert(ps5st_backup_mark_pending(ps5st_app_backups_dir(), bm2.id) == 0);
    ps5st_sb_init(&sb, 256);
    assert(ps5st_backup_confirm(ps5st_app_backups_dir(), bm2.id, 1, &sb, err, sizeof(err)) == 0);
    assert(strstr(sb.data, bm1.id) != NULL); /* pruned */
    ps5st_sb_free(&sb);
    printf("[PASS] test_store_and_titles\n");
}

typedef struct {
    ps5st_dt_upload_opts_t uopts;
    int rc;
    char err[256];
} dt_up_arg_t;

static void *dt_upload_worker(void *arg) {
    dt_up_arg_t *ua = (dt_up_arg_t *)arg;
    ua->rc = ps5st_dt_upload(&ua->uopts, ua->err, sizeof(ua->err));
    return NULL;
}

static void test_dt_loopback_transfer(const char *tmp_dir) {
    /* Seed stock metadata.db via embedded single-save.db so create_external_save works */
    extern const unsigned char ps5st_asset_single_save_db[];
    extern const unsigned int ps5st_asset_single_save_db_len;

    char stock_dir[512], meta_dir[512], meta_db[512], conv_dir[512], stg_dir[512];
    snprintf(stock_dir, sizeof(stock_dir), "%s/dt_stock", tmp_dir);
    snprintf(meta_dir, sizeof(meta_dir), "%s/Transfer-Metadata", stock_dir);
    snprintf(meta_db, sizeof(meta_db), "%s/metadata.db", meta_dir);
    snprintf(conv_dir, sizeof(conv_dir), "%s/conv", tmp_dir);
    snprintf(stg_dir, sizeof(stg_dir), "%s/stg", tmp_dir);
    ps5st_mkdir_p(meta_dir);
    ps5st_mkdir_p(conv_dir);

    assert(ps5st_write_file_atomic(meta_db, ps5st_asset_single_save_db,
                                   ps5st_asset_single_save_db_len) == 0);

    uint8_t sfo[256];
    size_t slen = build_test_sfo(sfo, "PPSA01547", "SAVEDATA00", "3211cfffc7e69851");
    uint8_t container[260];
    memcpy(container, "MOCK", 4);
    memcpy(container + 4, sfo, slen);
    char cfile[512];
    snprintf(cfile, sizeof(cfile), "%s/sdimg_SAVEDATA00", conv_dir);
    assert(ps5st_write_file_atomic(cfile, container, slen + 4) == 0);

    char gen_db[512], err[256] = {0};
    ps5st_upload_entry_t uent;
    assert(ps5st_dt_stage_external_upload(stg_dir, stock_dir, "1e4fdf1a", "PPSA01547", conv_dir,
                                          gen_db, sizeof(gen_db), &uent, err, sizeof(err)) == 0);
    assert(uent.file_count == 1);

    dt_up_arg_t ua;
    memset(&ua, 0, sizeof(ua));
    volatile int cancel_flag = 0;
    snprintf(ua.uopts.metadata_db_path, sizeof(ua.uopts.metadata_db_path), "%s", gen_db);
    ua.uopts.entry = &uent;
    snprintf(ua.uopts.display_name, sizeof(ua.uopts.display_name), "PS5TestSrc");
    snprintf(ua.uopts.system_version, sizeof(ua.uopts.system_version), "14230000");
    ua.uopts.disc_port = 11006;
    ua.uopts.cmd_port = 11004;
    ua.uopts.data_port = 11005;
    ua.uopts.timeout_sec = 20;
    ua.uopts.auto_power_delay_ms = 50;
    ua.uopts.cancel_flag = &cancel_flag;

    pthread_t th;
    pthread_create(&th, NULL, dt_upload_worker, &ua);
    usleep(100000);

    char dl_stock[512];
    snprintf(dl_stock, sizeof(dl_stock), "%s/dl_stock", tmp_dir);
    ps5st_dt_dl_opts_t dopts;
    memset(&dopts, 0, sizeof(dopts));
    snprintf(dopts.stock_ip, sizeof(dopts.stock_ip), "127.0.0.1");
    snprintf(dopts.stock_profile_dir, sizeof(dopts.stock_profile_dir), "%s", dl_stock);
    snprintf(dopts.account_id_hex, sizeof(dopts.account_id_hex), "3211cfffc7e69851");
    snprintf(dopts.target_title_id, sizeof(dopts.target_title_id), "PPSA01547");
    dopts.hardware_id = 3;
    dopts.disc_port = 11006;
    dopts.cmd_port = 11004;
    dopts.data_port = 11005;

    ps5st_dt_dl_result_t dres;
    int dl_rc = ps5st_dt_download(&dopts, &dres, err, sizeof(err));
    if (dl_rc != 0) {
        fprintf(stderr, "dt_download err=%s upload_rc=%d upload_err=%s\n", err, ua.rc, ua.err);
    }
    assert(dl_rc == 0);
    assert(dres.found == 1 && dres.downloaded_count == 1);

    char h1[65], h2[65];
    assert(ps5st_sha256_file(cfile, h1) == 0);
    assert(ps5st_sha256_file(dres.downloaded_files[0], h2) == 0);
    assert(strcmp(h1, h2) == 0);

    cancel_flag = 1;
    pthread_join(th, NULL);
    ps5st_upload_entry_free(&uent);
    printf("[PASS] test_dt_loopback_transfer\n");
}

static void http_req(int port, const char *raw_req, char *resp_buf, size_t cap) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(ps5st_send_all(fd, raw_req, strlen(raw_req)) == 0);
    size_t got = 0;
    while (got + 1 < cap) {
        ssize_t n = recv(fd, resp_buf + got, cap - 1 - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
    }
    resp_buf[got] = '\0';
    close(fd);
}

static void *http_accept_once_loop(void *arg) {
    int lfd = *(int *)arg;
    for (int i = 0; i < 6; i++) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) break;
        ps5st_http_handle(cfd);
        close(cfd);
    }
    return NULL;
}

static void test_http_endpoints(const char *tmp_dir) {
    char mroot[512];
    snprintf(mroot, sizeof(mroot), "%s/mock_ps5", tmp_dir);
    ps5st_mock_set_root(mroot);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(lfd, 8) == 0);
    socklen_t alen = sizeof(addr);
    getsockname(lfd, (struct sockaddr *)&addr, &alen);
    int port = ntohs(addr.sin_port);

    pthread_t th;
    pthread_create(&th, NULL, http_accept_once_loop, &lfd);

    char *resp = malloc(128 * 1024);
    http_req(port, "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n", resp, 128 * 1024);
    assert(strstr(resp, "200 OK") && strstr(resp, "PS5 Save Transfer"));

    http_req(port, "GET /static/app.js HTTP/1.1\r\nHost: localhost\r\n\r\n", resp, 128 * 1024);
    assert(strstr(resp, "200 OK") && strstr(resp, "loadHealth"));

    http_req(port, "GET /api/health HTTP/1.1\r\nHost: localhost\r\n\r\n", resp, 128 * 1024);
    assert(strstr(resp, "\"standalone\":true") && strstr(resp, "\"unified_ready\":true"));

    http_req(port, "GET /api/modded/users HTTP/1.1\r\nHost: localhost\r\n\r\n", resp, 128 * 1024);
    assert(strstr(resp, "19acb988") && strstr(resp, "2ce94b4d2e264c29"));

    http_req(port, "GET /api/titles/search?q=PPSA01547 HTTP/1.1\r\nHost: localhost\r\n\r\n", resp, 128 * 1024);
    assert(strstr(resp, "PPSA01547"));

    http_req(port, "GET /api/games HTTP/1.1\r\nHost: localhost\r\n\r\n", resp, 128 * 1024);
    assert(strstr(resp, "\"modded_reachable\":true"));

    free(resp);
    pthread_join(th, NULL);
    close(lfd);
    printf("[PASS] test_http_endpoints\n");
}

int main(void) {
    char tmp_dir[] = "/tmp/ps5st_test_XXXXXX";
    assert(mkdtemp(tmp_dir) != NULL);

    test_crypto_and_records();
    test_sfo_and_reregion(tmp_dir);
    test_store_and_titles(tmp_dir);
    test_dt_loopback_transfer(tmp_dir);
    test_http_endpoints(tmp_dir);

    ps5st_rm_rf(tmp_dir);
    printf("ALL C HOST TESTS PASSED\n");
    return 0;
}
