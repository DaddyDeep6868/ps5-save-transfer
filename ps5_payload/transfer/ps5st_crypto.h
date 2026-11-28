#ifndef PS5ST_CRYPTO_H
#define PS5ST_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* AES-128 block and GCM/CMAC operations */
void ps5st_aes128_expand_key(const uint8_t key[16], uint8_t round_keys[176]);
void ps5st_aes128_encrypt_block(const uint8_t round_keys[176], const uint8_t in[16], uint8_t out[16]);
void ps5st_aes128_decrypt_block(const uint8_t round_keys[176], const uint8_t in[16], uint8_t out[16]);

int ps5st_aes128_gcm_encrypt(const uint8_t key[16], const uint8_t nonce[12],
                             const uint8_t *aad, size_t aad_len,
                             const uint8_t *pt, size_t len,
                             uint8_t *ct, uint8_t tag[16]);

int ps5st_aes128_gcm_decrypt(const uint8_t key[16], const uint8_t nonce[12],
                             const uint8_t *aad, size_t aad_len,
                             const uint8_t *ct, size_t len,
                             const uint8_t tag[16], uint8_t *pt);

void ps5st_aes128_cmac(const uint8_t key[16], const uint8_t *msg, size_t len, uint8_t mac[16]);

/* DT IPv6 PSK derivation matching poc/dt_psk_client.py derive_keys() */
void ps5st_psk_derive_keys(const uint8_t client_val[16], const uint8_t server_val[16],
                           uint8_t send_key[16], uint8_t recv_key[16],
                           uint8_t send_nonce[4], uint8_t recv_nonce[4]);

/* SHA-256 */
typedef struct {
    uint32_t state[8];
    uint64_t total_len;
    uint8_t buf[64];
    size_t buf_len;
} ps5st_sha256_ctx_t;

void ps5st_sha256_init(ps5st_sha256_ctx_t *ctx);
void ps5st_sha256_update(ps5st_sha256_ctx_t *ctx, const uint8_t *data, size_t len);
void ps5st_sha256_final(ps5st_sha256_ctx_t *ctx, uint8_t digest[32]);
void ps5st_sha256(const uint8_t *data, size_t len, uint8_t digest[32]);
int ps5st_sha256_file(const char *path, char hex_out[65]);

/* Exact socket helpers and DT record wire framing */
int ps5st_send_all(int fd, const void *buf, size_t len);
int ps5st_recv_exact(int fd, void *buf, size_t len, int timeout_sec);

int ps5st_dt_send_record(int fd, const uint8_t key[16], const uint8_t nonce_prefix[4],
                         uint64_t seq, const uint8_t *pt, size_t pt_len);

/* Receives and decrypts one DT record. Caller passes heap buffer of capacity max_len
 * (typically 0x400000). Sets *out_len on success. Returns 0 on success, -1 on error, -2 on EOF. */
int ps5st_dt_recv_record(int fd, const uint8_t key[16], const uint8_t nonce_prefix[4],
                         uint64_t seq, uint8_t *out_buf, size_t max_len,
                         size_t *out_len, int timeout_sec);

#ifdef __cplusplus
}
#endif

#endif
