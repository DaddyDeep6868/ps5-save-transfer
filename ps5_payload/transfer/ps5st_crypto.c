#include "ps5st_crypto.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

static const uint8_t DT_PSK[16] = {
    0x59, 0xe6, 0x32, 0x88, 0xb0, 0x4e, 0x7f, 0x68,
    0xf8, 0xb8, 0xdb, 0x83, 0x86, 0x1e, 0x07, 0x50
};

static const uint8_t SBOX[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static const uint8_t INV_SBOX[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d
};

static inline uint8_t xtime(uint8_t x) {
    return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0x00));
}

static inline uint8_t gf_mul(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    while (b) {
        if (b & 1) r ^= a;
        a = xtime(a);
        b >>= 1;
    }
    return r;
}

void ps5st_aes128_expand_key(const uint8_t key[16], uint8_t round_keys[176]) {
    memcpy(round_keys, key, 16);
    uint8_t rcon = 1;
    for (int i = 4; i < 44; i++) {
        uint8_t t[4];
        memcpy(t, round_keys + (i - 1) * 4, 4);
        if (i % 4 == 0) {
            uint8_t tmp = t[0];
            t[0] = SBOX[t[1]] ^ rcon;
            t[1] = SBOX[t[2]];
            t[2] = SBOX[t[3]];
            t[3] = SBOX[tmp];
            rcon = xtime(rcon);
        }
        for (int j = 0; j < 4; j++) {
            round_keys[i * 4 + j] = round_keys[(i - 4) * 4 + j] ^ t[j];
        }
    }
}

static void add_round_key(uint8_t s[16], const uint8_t *rk) {
    for (int i = 0; i < 16; i++) s[i] ^= rk[i];
}

void ps5st_aes128_encrypt_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    memcpy(s, in, 16);
    add_round_key(s, rk);
    for (int rnd = 1; rnd <= 10; rnd++) {
        for (int i = 0; i < 16; i++) s[i] = SBOX[s[i]];
        uint8_t t[16];
        for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 4; c++) {
                t[r + 4 * c] = s[r + 4 * ((c + r) & 3)];
            }
        }
        if (rnd < 10) {
            for (int c = 0; c < 4; c++) {
                uint8_t *col = t + 4 * c;
                uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                s[4 * c + 0] = gf_mul(a0, 2) ^ gf_mul(a1, 3) ^ a2 ^ a3;
                s[4 * c + 1] = a0 ^ gf_mul(a1, 2) ^ gf_mul(a2, 3) ^ a3;
                s[4 * c + 2] = a0 ^ a1 ^ gf_mul(a2, 2) ^ gf_mul(a3, 3);
                s[4 * c + 3] = gf_mul(a0, 3) ^ a1 ^ a2 ^ gf_mul(a3, 2);
            }
        } else {
            memcpy(s, t, 16);
        }
        add_round_key(s, rk + rnd * 16);
    }
    memcpy(out, s, 16);
}

void ps5st_aes128_decrypt_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    memcpy(s, in, 16);
    add_round_key(s, rk + 160);
    for (int rnd = 9; rnd >= 0; rnd--) {
        uint8_t t[16];
        for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 4; c++) {
                t[r + 4 * c] = s[r + 4 * ((c - r + 4) & 3)];
            }
        }
        for (int i = 0; i < 16; i++) s[i] = INV_SBOX[t[i]];
        add_round_key(s, rk + rnd * 16);
        if (rnd > 0) {
            for (int c = 0; c < 4; c++) {
                uint8_t a0 = s[4*c+0], a1 = s[4*c+1], a2 = s[4*c+2], a3 = s[4*c+3];
                s[4*c+0] = gf_mul(a0, 14) ^ gf_mul(a1, 11) ^ gf_mul(a2, 13) ^ gf_mul(a3, 9);
                s[4*c+1] = gf_mul(a0, 9) ^ gf_mul(a1, 14) ^ gf_mul(a2, 11) ^ gf_mul(a3, 13);
                s[4*c+2] = gf_mul(a0, 13) ^ gf_mul(a1, 9) ^ gf_mul(a2, 14) ^ gf_mul(a3, 11);
                s[4*c+3] = gf_mul(a0, 11) ^ gf_mul(a1, 13) ^ gf_mul(a2, 9) ^ gf_mul(a3, 14);
            }
        }
    }
    memcpy(out, s, 16);
}

/* GF(2^128) multiplication for GCM GHASH */
static void ghash_mul(uint8_t X[16], const uint8_t H[16]) {
    uint8_t Z[16] = {0};
    uint8_t V[16];
    memcpy(V, H, 16);
    for (int i = 0; i < 128; i++) {
        if ((X[i >> 3] >> (7 - (i & 7))) & 1) {
            for (int j = 0; j < 16; j++) Z[j] ^= V[j];
        }
        int lsb = V[15] & 1;
        for (int j = 15; j > 0; j--) V[j] = (uint8_t)((V[j] >> 1) | ((V[j - 1] & 1) << 7));
        V[0] >>= 1;
        if (lsb) V[0] ^= 0xe1;
    }
    memcpy(X, Z, 16);
}

static void ghash_update_padded(uint8_t acc[16], const uint8_t H[16],
                                const uint8_t *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        size_t chunk = (len - off >= 16) ? 16 : (len - off);
        for (size_t i = 0; i < chunk; i++) acc[i] ^= data[off + i];
        ghash_mul(acc, H);
        off += chunk;
    }
}

static void inc32(uint8_t ctr[16]) {
    uint32_t v = ((uint32_t)ctr[12] << 24) | ((uint32_t)ctr[13] << 16) |
                 ((uint32_t)ctr[14] << 8) | (uint32_t)ctr[15];
    v++;
    ctr[12] = (uint8_t)(v >> 24);
    ctr[13] = (uint8_t)(v >> 16);
    ctr[14] = (uint8_t)(v >> 8);
    ctr[15] = (uint8_t)(v);
}

static void gcm_crypt_ctr(const uint8_t rk[176], const uint8_t icb[16],
                          const uint8_t *in, size_t len, uint8_t *out) {
    uint8_t ctr[16];
    memcpy(ctr, icb, 16);
    size_t off = 0;
    while (off < len) {
        inc32(ctr);
        uint8_t ks[16];
        ps5st_aes128_encrypt_block(rk, ctr, ks);
        size_t chunk = (len - off >= 16) ? 16 : (len - off);
        for (size_t i = 0; i < chunk; i++) out[off + i] = in[off + i] ^ ks[i];
        off += chunk;
    }
}

static void gcm_compute_tag(const uint8_t rk[176], const uint8_t H[16],
                            const uint8_t J0[16],
                            const uint8_t *aad, size_t aad_len,
                            const uint8_t *ct, size_t ct_len,
                            uint8_t tag[16]) {
    uint8_t acc[16] = {0};
    ghash_update_padded(acc, H, aad, aad_len);
    ghash_update_padded(acc, H, ct, ct_len);

    uint8_t lengths[16];
    uint64_t aad_bits = (uint64_t)aad_len * 8ULL;
    uint64_t ct_bits = (uint64_t)ct_len * 8ULL;
    for (int i = 0; i < 8; i++) {
        lengths[i] = (uint8_t)(aad_bits >> (56 - 8 * i));
        lengths[8 + i] = (uint8_t)(ct_bits >> (56 - 8 * i));
    }
    ghash_update_padded(acc, H, lengths, 16);

    uint8_t s[16];
    ps5st_aes128_encrypt_block(rk, J0, s);
    for (int i = 0; i < 16; i++) tag[i] = acc[i] ^ s[i];
}

int ps5st_aes128_gcm_encrypt(const uint8_t key[16], const uint8_t nonce[12],
                             const uint8_t *aad, size_t aad_len,
                             const uint8_t *pt, size_t len,
                             uint8_t *ct, uint8_t tag[16]) {
    uint8_t rk[176], H[16] = {0}, J0[16] = {0};
    ps5st_aes128_expand_key(key, rk);
    ps5st_aes128_encrypt_block(rk, H, H);
    memcpy(J0, nonce, 12);
    J0[15] = 1;
    gcm_crypt_ctr(rk, J0, pt, len, ct);
    gcm_compute_tag(rk, H, J0, aad, aad_len, ct, len, tag);
    return 0;
}

int ps5st_aes128_gcm_decrypt(const uint8_t key[16], const uint8_t nonce[12],
                             const uint8_t *aad, size_t aad_len,
                             const uint8_t *ct, size_t len,
                             const uint8_t tag[16], uint8_t *pt) {
    uint8_t rk[176], H[16] = {0}, J0[16] = {0}, calc_tag[16];
    ps5st_aes128_expand_key(key, rk);
    ps5st_aes128_encrypt_block(rk, H, H);
    memcpy(J0, nonce, 12);
    J0[15] = 1;
    gcm_compute_tag(rk, H, J0, aad, aad_len, ct, len, calc_tag);
    uint8_t diff = 0;
    for (int i = 0; i < 16; i++) diff |= (uint8_t)(calc_tag[i] ^ tag[i]);
    if (diff != 0) return -1;
    gcm_crypt_ctr(rk, J0, ct, len, pt);
    return 0;
}

static void cmac_left_shift_xor(const uint8_t in[16], uint8_t out[16]) {
    uint8_t carry = 0;
    for (int i = 15; i >= 0; i--) {
        uint8_t next = (in[i] & 0x80) ? 1 : 0;
        out[i] = (uint8_t)((in[i] << 1) | carry);
        carry = next;
    }
    if (in[0] & 0x80) out[15] ^= 0x87;
}

void ps5st_aes128_cmac(const uint8_t key[16], const uint8_t *msg, size_t len, uint8_t mac[16]) {
    uint8_t rk[176], L[16] = {0}, K1[16], K2[16];
    ps5st_aes128_expand_key(key, rk);
    ps5st_aes128_encrypt_block(rk, L, L);
    cmac_left_shift_xor(L, K1);
    cmac_left_shift_xor(K1, K2);

    size_t n = (len + 15) / 16;
    int complete = (len > 0 && len % 16 == 0);
    if (n == 0) {
        n = 1;
        complete = 0;
    }

    uint8_t X[16] = {0}, Y[16], M_last[16];
    for (size_t i = 0; i + 1 < n; i++) {
        for (int j = 0; j < 16; j++) Y[j] = X[j] ^ msg[i * 16 + j];
        ps5st_aes128_encrypt_block(rk, Y, X);
    }

    size_t tail_off = (n - 1) * 16;
    size_t tail_len = (len > tail_off) ? (len - tail_off) : 0;
    if (complete) {
        for (int j = 0; j < 16; j++) M_last[j] = msg[tail_off + j] ^ K1[j];
    } else {
        uint8_t padded[16] = {0};
        if (tail_len) memcpy(padded, msg + tail_off, tail_len);
        padded[tail_len] = 0x80;
        for (int j = 0; j < 16; j++) M_last[j] = padded[j] ^ K2[j];
    }
    for (int j = 0; j < 16; j++) Y[j] = X[j] ^ M_last[j];
    ps5st_aes128_encrypt_block(rk, Y, mac);
}

static void dt_psk_aes_dec(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    memcpy(s, in, 16);
    add_round_key(s, rk + 160);
    for (int rnd = 9; rnd >= 1; rnd--) {
        uint8_t t[16];
        for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 4; c++) {
                t[r + 4 * c] = s[r + 4 * ((c - r + 4) & 3)];
            }
        }
        for (int i = 0; i < 16; i++) s[i] = INV_SBOX[t[i]];
        for (int c = 0; c < 4; c++) {
            uint8_t a0 = s[4*c+0], a1 = s[4*c+1], a2 = s[4*c+2], a3 = s[4*c+3];
            t[4*c+0] = gf_mul(a0, 14) ^ gf_mul(a1, 11) ^ gf_mul(a2, 13) ^ gf_mul(a3, 9);
            t[4*c+1] = gf_mul(a0, 9) ^ gf_mul(a1, 14) ^ gf_mul(a2, 11) ^ gf_mul(a3, 13);
            t[4*c+2] = gf_mul(a0, 13) ^ gf_mul(a1, 9) ^ gf_mul(a2, 14) ^ gf_mul(a3, 11);
            t[4*c+3] = gf_mul(a0, 11) ^ gf_mul(a1, 13) ^ gf_mul(a2, 9) ^ gf_mul(a3, 14);
        }
        memcpy(s, t, 16);
        add_round_key(s, rk + rnd * 16);
    }
    uint8_t t[16];
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            t[r + 4 * c] = s[r + 4 * ((c - r + 4) & 3)];
        }
    }
    for (int i = 0; i < 16; i++) s[i] = INV_SBOX[t[i]];
    add_round_key(s, rk);
    memcpy(out, s, 16);
}

void ps5st_psk_derive_keys(const uint8_t client_val[16], const uint8_t server_val[16],
                           uint8_t send_key[16], uint8_t recv_key[16],
                           uint8_t send_nonce[4], uint8_t recv_nonce[4]) {
    uint8_t rk[176], buf[2 + 2 + 16 + 16 + 16];
    ps5st_aes128_expand_key(DT_PSK, rk);
    buf[2] = 0x00;
    buf[3] = 0x10;
    memcpy(buf + 4, DT_PSK, 16);
    dt_psk_aes_dec(rk, client_val, buf + 20);
    dt_psk_aes_dec(rk, server_val, buf + 36);

    uint8_t out[3][16];
    for (int counter = 1; counter <= 3; counter++) {
        buf[0] = 0;
        buf[1] = (uint8_t)counter;
        ps5st_aes128_cmac(DT_PSK, buf, sizeof(buf), out[counter - 1]);
    }
    memcpy(send_key, out[0], 16);
    memcpy(recv_key, out[1], 16);
    memcpy(send_nonce, out[2], 4);
    memcpy(recv_nonce, out[2] + 4, 4);
}

/* SHA-256 */
static const uint32_t SHA256_K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

static inline uint32_t rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(uint32_t st[8], const uint8_t b[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)b[i*4] << 24) | ((uint32_t)b[i*4+1] << 16) |
               ((uint32_t)b[i*4+2] << 8) | (uint32_t)b[i*4+3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i-15], 7) ^ rotr32(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = rotr32(w[i-2], 17) ^ rotr32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=st[0], b0=st[1], c=st[2], d=st[3], e=st[4], f=st[5], g=st[6], h=st[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b0) ^ (a & c) ^ (b0 & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b0; b0 = a; a = t1 + t2;
    }
    st[0]+=a; st[1]+=b0; st[2]+=c; st[3]+=d; st[4]+=e; st[5]+=f; st[6]+=g; st[7]+=h;
}

void ps5st_sha256_init(ps5st_sha256_ctx_t *ctx) {
    static const uint32_t iv[8] = {
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
        0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
    };
    memcpy(ctx->state, iv, sizeof(iv));
    ctx->total_len = 0;
    ctx->buf_len = 0;
}

void ps5st_sha256_update(ps5st_sha256_ctx_t *ctx, const uint8_t *data, size_t len) {
    ctx->total_len += len;
    if (ctx->buf_len > 0) {
        size_t take = 64 - ctx->buf_len;
        if (take > len) take = len;
        memcpy(ctx->buf + ctx->buf_len, data, take);
        ctx->buf_len += take;
        data += take;
        len -= take;
        if (ctx->buf_len == 64) {
            sha256_block(ctx->state, ctx->buf);
            ctx->buf_len = 0;
        }
    }
    while (len >= 64) {
        sha256_block(ctx->state, data);
        data += 64;
        len -= 64;
    }
    if (len > 0) {
        memcpy(ctx->buf, data, len);
        ctx->buf_len = len;
    }
}

void ps5st_sha256_final(ps5st_sha256_ctx_t *ctx, uint8_t digest[32]) {
    uint64_t bits = ctx->total_len * 8ULL;
    ctx->buf[ctx->buf_len++] = 0x80;
    if (ctx->buf_len > 56) {
        memset(ctx->buf + ctx->buf_len, 0, 64 - ctx->buf_len);
        sha256_block(ctx->state, ctx->buf);
        ctx->buf_len = 0;
    }
    memset(ctx->buf + ctx->buf_len, 0, 56 - ctx->buf_len);
    for (int i = 0; i < 8; i++) ctx->buf[56 + i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_block(ctx->state, ctx->buf);
    for (int i = 0; i < 8; i++) {
        digest[i*4+0] = (uint8_t)(ctx->state[i] >> 24);
        digest[i*4+1] = (uint8_t)(ctx->state[i] >> 16);
        digest[i*4+2] = (uint8_t)(ctx->state[i] >> 8);
        digest[i*4+3] = (uint8_t)(ctx->state[i]);
    }
}

void ps5st_sha256(const uint8_t *data, size_t len, uint8_t digest[32]) {
    ps5st_sha256_ctx_t ctx;
    ps5st_sha256_init(&ctx);
    ps5st_sha256_update(&ctx, data, len);
    ps5st_sha256_final(&ctx, digest);
}

int ps5st_sha256_file(const char *path, char hex_out[65]) {
    static const char hex[] = "0123456789abcdef";
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t *buf = malloc(65536);
    if (!buf) { close(fd); return -1; }
    ps5st_sha256_ctx_t ctx;
    ps5st_sha256_init(&ctx);
    ssize_t r;
    while ((r = read(fd, buf, 65536)) > 0) {
        ps5st_sha256_update(&ctx, buf, (size_t)r);
    }
    free(buf);
    close(fd);
    if (r < 0) return -1;
    uint8_t digest[32];
    ps5st_sha256_final(&ctx, digest);
    for (int i = 0; i < 32; i++) {
        hex_out[i*2] = hex[digest[i] >> 4];
        hex_out[i*2+1] = hex[digest[i] & 0xF];
    }
    hex_out[64] = '\0';
    return 0;
}

static void put_u64_le(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static uint64_t get_u64_le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

int ps5st_send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = send(fd, p + done, len - done, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

int ps5st_recv_exact(int fd, void *buf, size_t len, int timeout_sec) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        if (timeout_sec > 0) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(fd, &rfds);
            struct timeval tv = { .tv_sec = timeout_sec, .tv_usec = 0 };
            int s = select(fd + 1, &rfds, NULL, NULL, &tv);
            if (s < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
            if (s == 0) {
                errno = ETIMEDOUT;
                return -1;
            }
        }
        ssize_t n = recv(fd, p + done, len - done, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return (done == 0) ? -2 : -1;
        done += (size_t)n;
    }
    return 0;
}

int ps5st_dt_send_record(int fd, const uint8_t key[16], const uint8_t nonce_prefix[4],
                         uint64_t seq, const uint8_t *pt, size_t pt_len) {
    size_t pad_count = 16 - (pt_len % 16);
    size_t padded_len = pt_len + pad_count;
    uint8_t *buf = malloc(24 + padded_len + 16);
    if (!buf) return -1;

    uint8_t *header = buf;
    uint8_t *ct = buf + 24;
    uint8_t *tag = buf + 24 + padded_len;

    put_u64_le(header + 0, 8ULL);
    put_u64_le(header + 8, seq);
    put_u64_le(header + 16, (uint64_t)padded_len);

    /* Borrow ct temporarily as padded plaintext (gcm_crypt_ctr supports in-place!) */
    if (pt_len > 0) memcpy(ct, pt, pt_len);
    if (pad_count > 1) memset(ct + pt_len, 0, pad_count - 1);
    ct[padded_len - 1] = (uint8_t)pad_count;

    uint8_t nonce[12];
    memcpy(nonce, nonce_prefix, 4);
    put_u64_le(nonce + 4, seq);

    ps5st_aes128_gcm_encrypt(key, nonce, header, 24, ct, padded_len, ct, tag);
    int rc = ps5st_send_all(fd, buf, 24 + padded_len + 16);
    free(buf);
    return rc;
}

int ps5st_dt_recv_record(int fd, const uint8_t key[16], const uint8_t nonce_prefix[4],
                         uint64_t seq, uint8_t *out_buf, size_t max_len,
                         size_t *out_len, int timeout_sec) {
    uint8_t header[24];
    int rr = ps5st_recv_exact(fd, header, 24, timeout_sec);
    if (rr < 0) return rr;

    uint64_t version = get_u64_le(header + 0);
    uint64_t wire_seq = get_u64_le(header + 8);
    uint64_t size = get_u64_le(header + 16);
    if (version != 8ULL || wire_seq != seq || size == 0 || size > 0x400000ULL || size > max_len) {
        return -1;
    }

    uint8_t *enc = malloc((size_t)size + 16);
    if (!enc) return -1;
    rr = ps5st_recv_exact(fd, enc, (size_t)size + 16, timeout_sec);
    if (rr < 0) {
        free(enc);
        return -1;
    }

    uint8_t nonce[12];
    memcpy(nonce, nonce_prefix, 4);
    put_u64_le(nonce + 4, seq);

    int dec_rc = ps5st_aes128_gcm_decrypt(key, nonce, header, 24, enc, (size_t)size,
                                          enc + size, out_buf);
    free(enc);
    if (dec_rc < 0) return -1;

    uint8_t pad_count = out_buf[size - 1];
    if (pad_count < 1 || pad_count > 16 || (size_t)pad_count > (size_t)size) {
        return -1;
    }
    *out_len = (size_t)size - (size_t)pad_count;
    return 0;
}
