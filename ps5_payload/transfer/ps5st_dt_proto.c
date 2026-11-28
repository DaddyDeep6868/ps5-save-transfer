#include "ps5st_dt_proto.h"
#include "ps5st_crypto.h"
#include "ps5st_platform.h"
#include "ps5st_sfo.h"
#include "sqlite3.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static const uint8_t CAPTURED_BODY[88] = {
    0xc6,0xe4,0x69,0xcc,0x82,0x42,0xa4,0xe1,0xc3,0xdb,0xda,0xf6,0xe2,0x06,0xd6,0xc6,
    0x7b,0xab,0x7d,0x47,0x1e,0x62,0xdc,0x60,0xca,0xe6,0xb9,0x59,0x6a,0x78,0x3b,0x7e,
    0x5c,0x84,0x3c,0xc6,0xd7,0x27,0x00,0x00,0x2c,0x01,0x00,0x00,0x02,0x00,0x00,0x00,
    0x82,0x02,0x00,0x00,0x01,0x00,0x00,0x00,0x6e,0x70,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x07,0x00,0x60,0x13,
    0x01,0x00,0x00,0x00,0x07,0x00,0x60,0x13
};

static const char DDP_SRCH[] =
    "SRCH * HTTP/1.1\ndevice-discovery-protocol-version:00030000\n";
static const char DDP_LAUNCH4[] =
    "LAUNCH4 * HTTP/1.1\ndevice-discovery-protocol-version:00030000\n";
static const char SRC_HOST_ID[] = "020000000001";

static uint16_t rd_u16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64_le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

static void wr_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void wr_u64_le(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static void build_cmd_header(uint8_t hdr[16], uint8_t cmd, uint8_t sub,
                             uint16_t version, uint32_t result, uint64_t size) {
    hdr[0] = cmd;
    hdr[1] = sub;
    wr_u16_le(hdr + 2, version);
    wr_u32_le(hdr + 4, result);
    wr_u64_le(hdr + 8, size);
}

static void emit_ev(ps5st_dt_event_cb cb, void *ctx, const char *kind,
                    const char *prompt_kind, const char *fmt, ...) {
    if (!cb) return;
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    cb(kind, prompt_kind, msg, ctx);
}

static void rand_bytes(uint8_t *out, size_t n) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t done = 0;
        while (done < n) {
            ssize_t r = read(fd, out + done, n - done);
            if (r <= 0) break;
            done += (size_t)r;
        }
        close(fd);
        if (done == n) return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t s = (uint64_t)ts.tv_nsec ^ ((uint64_t)ts.tv_sec << 32) ^ (uint64_t)getpid();
    for (size_t i = 0; i < n; i++) {
        s = s * 6364136223846793005ULL + 1442695040888963407ULL;
        out[i] = (uint8_t)(s >> 32);
    }
}

static int hex_to_bytes(const char *hex, uint8_t *out, size_t max_out) {
    size_t len = strlen(hex);
    if (len % 2 != 0 || len / 2 > max_out) return -1;
    for (size_t i = 0; i < len / 2; i++) {
        unsigned v = 0;
        for (int k = 0; k < 2; k++) {
            char c = hex[i * 2 + k];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
            else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
            else return -1;
        }
        out[i] = (uint8_t)v;
    }
    return (int)(len / 2);
}

static void parse_ddp_fields(const char *resp, const char *peer_ip, ps5st_discovered_console_t *c) {
    memset(c, 0, sizeof(*c));
    snprintf(c->host, sizeof(c->host), "%s", peer_ip);
    snprintf(c->name, sizeof(c->name), "PS5");
    snprintf(c->type, sizeof(c->type), "PS5");
    snprintf(c->firmware, sizeof(c->firmware), "unknown");

    const char *p = resp;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t l = eol ? (size_t)(eol - p) : strlen(p);
        while (l > 0 && (p[l - 1] == '\r' || p[l - 1] == '\n')) l--;
        char line[256];
        if (l < sizeof(line)) {
            memcpy(line, p, l);
            line[l] = '\0';
            char *colon = strchr(line, ':');
            if (colon) {
                *colon = '\0';
                const char *val = colon + 1;
                if (strcmp(line, "host-name") == 0) snprintf(c->name, sizeof(c->name), "%s", val);
                else if (strcmp(line, "host-type") == 0) snprintf(c->type, sizeof(c->type), "%s", val);
                else if (strcmp(line, "host-id") == 0) snprintf(c->host_id, sizeof(c->host_id), "%s", val);
                else if (strcmp(line, "system-version") == 0) snprintf(c->firmware, sizeof(c->firmware), "%s", val);
                else if (strcmp(line, "host-request-port") == 0) snprintf(c->request_port, sizeof(c->request_port), "%s", val);
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
}

static int is_local_ip(const char *ip) {
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) < 0) return 0;
    int match = 0;
    for (struct ifaddrs *ifa = ifap; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        char buf[INET_ADDRSTRLEN];
        struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
        if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)) && strcmp(buf, ip) == 0) {
            match = 1;
            break;
        }
    }
    freeifaddrs(ifap);
    return match;
}

int ps5st_dt_discover(int timeout_ms, int disc_port,
                      ps5st_discovered_console_t *out, int max_out) {
    if (disc_port <= 0) disc_port = 1006;
    if (timeout_ms <= 0) timeout_ms = 2500;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    int bcast = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)disc_port);
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    sendto(fd, DDP_SRCH, strlen(DDP_SRCH), 0, (struct sockaddr *)&dst, sizeof(dst));

    /* Also send on each subnet broadcast for multi-NIC / BSD routing */
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) == 0) {
        for (struct ifaddrs *ifa = ifap; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
            if (!ifa->ifa_broadaddr) continue;
            struct sockaddr_in baddr = *(struct sockaddr_in *)ifa->ifa_broadaddr;
            if (baddr.sin_addr.s_addr == 0) continue;
            baddr.sin_port = htons((uint16_t)disc_port);
            sendto(fd, DDP_SRCH, strlen(DDP_SRCH), 0, (struct sockaddr *)&baddr, sizeof(baddr));
        }
        freeifaddrs(ifap);
    }

    int count = 0;
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (count < max_out) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed_ms = (now.tv_sec - start.tv_sec) * 1000L +
                          (now.tv_nsec - start.tv_nsec) / 1000000L;
        if (elapsed_ms >= timeout_ms) break;
        long rem = timeout_ms - elapsed_ms;
        if (rem > 200) rem = 200;

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv = { .tv_sec = rem / 1000, .tv_usec = (rem % 1000) * 1000 };
        int s = select(fd + 1, &rfds, NULL, NULL, &tv);
        if (s <= 0) continue;

        char buf[4096];
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        ssize_t r = recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &flen);
        if (r <= 0) continue;
        buf[r] = '\0';
        if (strncmp(buf, "HTTP/1.1", 8) != 0) continue;

        char ip[INET_ADDRSTRLEN];
        if (!inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip))) continue;
        if (ps5st_plat_is_standalone() && is_local_ip(ip)) continue;

        ps5st_discovered_console_t item;
        parse_ddp_fields(buf, ip, &item);
        int dup = 0;
        for (int i = 0; i < count; i++) {
            if (strcmp(out[i].host, item.host) == 0) {
                dup = 1;
                break;
            }
        }
        if (!dup) out[count++] = item;
    }
    close(fd);
    return count;
}

int ps5st_dt_probe(const char *stock_ip, int timeout_ms, int disc_port,
                   char *out_state, size_t state_cap) {
    snprintf(out_state, state_cap, "offline");
    if (!stock_ip || !*stock_ip) return 0;
    if (disc_port <= 0) disc_port = 1006;
    if (timeout_ms <= 0) timeout_ms = 2000;

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)disc_port);
    if (inet_pton(AF_INET, stock_ip, &dst.sin_addr) != 1) {
        close(fd);
        return 0;
    }

    sendto(fd, DDP_SRCH, strlen(DDP_SRCH), 0, (struct sockaddr *)&dst, sizeof(dst));
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
    int s = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (s <= 0) {
        close(fd);
        return 0;
    }
    char buf[4096];
    ssize_t r = recvfrom(fd, buf, sizeof(buf) - 1, 0, NULL, NULL);
    close(fd);
    if (r <= 0) return 0;
    buf[r] = '\0';
    if (strncmp(buf, "HTTP/1.1 200", 12) == 0) {
        snprintf(out_state, state_cap, "awake");
        return 1;
    }
    if (strncmp(buf, "HTTP/1.1 620", 12) == 0) {
        snprintf(out_state, state_cap, "standby");
        return 0;
    }
    return 0;
}

static int tcp_connect_host(const char *ip, int port, int timeout_sec) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);
    if (getaddrinfo(ip, port_str, &hints, &res) != 0 || !res) return -1;

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        int s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s < 0) continue;
        struct timeval tv = { .tv_sec = timeout_sec, .tv_usec = 0 };
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(s, ai->ai_addr, ai->ai_addrlen) == 0) {
            fd = s;
            break;
        }
        close(s);
    }
    freeaddrinfo(res);
    return fd;
}

static int local_ipv4_for_peer(const char *peer_ip, char out_ip[INET_ADDRSTRLEN]) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(1006);
    if (inet_pton(AF_INET, peer_ip, &dst.sin_addr) != 1 ||
        connect(fd, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
        close(fd);
        return -1;
    }
    struct sockaddr_in local;
    socklen_t llen = sizeof(local);
    if (getsockname(fd, (struct sockaddr *)&local, &llen) < 0) {
        close(fd);
        return -1;
    }
    close(fd);
    if (!inet_ntop(AF_INET, &local.sin_addr, out_ip, INET_ADDRSTRLEN)) return -1;
    if (strcmp(out_ip, "0.0.0.0") == 0) return -1;
    return 0;
}

typedef struct {
    int fd;
    uint8_t send_key[16];
    uint8_t recv_key[16];
    uint8_t send_nonce[4];
    uint8_t recv_nonce[4];
    uint64_t send_seq;
    uint64_t recv_seq;
    uint8_t sub;
    uint16_t version;
} dt_chan_t;

static int dt_chan_open(dt_chan_t *ch, const char *host, int port, uint16_t version,
                        char *err, size_t err_sz) {
    memset(ch, 0, sizeof(*ch));
    ch->fd = tcp_connect_host(host, port, 10);
    if (ch->fd < 0) {
        if (err && err_sz) snprintf(err, err_sz, "Failed connecting to %s:%d (%s)", host, port, strerror(errno));
        return -1;
    }
    struct timeval tv = { .tv_sec = 310, .tv_usec = 0 };
    setsockopt(ch->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(ch->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    uint8_t c_hello[64] = {0}, s_hello[64] = {0};
    rand_bytes(c_hello, 16);
    if (ps5st_send_all(ch->fd, c_hello, 64) < 0 ||
        ps5st_recv_exact(ch->fd, s_hello, 64, 30) < 0) {
        close(ch->fd);
        ch->fd = -1;
        if (err && err_sz) snprintf(err, err_sz, "AE handshake failed on %s:%d", host, port);
        return -1;
    }

    if (strchr(host, ':') != NULL) {
        ps5st_psk_derive_keys(c_hello, s_hello, ch->send_key, ch->recv_key,
                              ch->send_nonce, ch->recv_nonce);
    } else {
        uint8_t seed[32], derived[40];
        memcpy(seed, c_hello, 16);
        memcpy(seed + 16, s_hello, 16);
        if (ps5st_plat_ppr_derive(seed, derived) < 0) {
            close(ch->fd);
            ch->fd = -1;
            if (err && err_sz) snprintf(err, err_sz, "PPR key derivation failed via /dev/ncdt");
            return -1;
        }
        memcpy(ch->send_key, derived + 0, 16);
        memcpy(ch->recv_key, derived + 16, 16);
        memcpy(ch->send_nonce, derived + 32, 4);
        memcpy(ch->recv_nonce, derived + 36, 4);
    }

    if (ps5st_dt_send_record(ch->fd, ch->send_key, ch->send_nonce, 0, NULL, 0) < 0) {
        close(ch->fd);
        ch->fd = -1;
        if (err && err_sz) snprintf(err, err_sz, "Failed sending handshake completion");
        return -1;
    }
    ch->send_seq = 1;
    ch->recv_seq = 0;
    ch->sub = 1;
    ch->version = version;
    return 0;
}

static void dt_chan_close(dt_chan_t *ch) {
    if (ch && ch->fd >= 0) {
        close(ch->fd);
        ch->fd = -1;
    }
}

static int dt_chan_request(dt_chan_t *ch, uint8_t cmd, const uint8_t *body, size_t body_len,
                           uint8_t *out_sub) {
    uint8_t sub = ch->sub;
    ch->sub = (uint8_t)(ch->sub + 1);
    uint8_t hdr[16];
    build_cmd_header(hdr, cmd, sub, ch->version, 0, body_len);
    if (ps5st_dt_send_record(ch->fd, ch->send_key, ch->send_nonce, ch->send_seq++, hdr, 16) < 0) {
        return -1;
    }
    size_t off = 0;
    while (off < body_len) {
        size_t chunk = (body_len - off > 0x200000U) ? 0x200000U : (body_len - off);
        if (ps5st_dt_send_record(ch->fd, ch->send_key, ch->send_nonce, ch->send_seq++,
                                 body + off, chunk) < 0) {
            return -1;
        }
        off += chunk;
    }
    if (out_sub) *out_sub = sub;
    return 0;
}

static int dt_chan_response(dt_chan_t *ch, uint8_t expect_cmd, uint8_t expect_sub,
                            uint32_t *out_result, uint8_t **out_body, size_t *out_len,
                            int timeout_sec) {
    if (out_body) *out_body = NULL;
    if (out_len) *out_len = 0;
    uint8_t *rec = malloc(0x400000U);
    if (!rec) return -1;
    size_t rec_len = 0;
    int rc = ps5st_dt_recv_record(ch->fd, ch->recv_key, ch->recv_nonce, ch->recv_seq++,
                                  rec, 0x400000U, &rec_len, timeout_sec);
    if (rc < 0 || rec_len != 16 || rec[0] != expect_cmd || rec[1] != expect_sub) {
        free(rec);
        return (rc == -2) ? -2 : -1;
    }
    uint32_t result = rd_u32_le(rec + 4);
    uint64_t size = rd_u64_le(rec + 8);
    free(rec);
    *out_result = result;
    if (size == 0) return 0;

    if (size > 128ULL * 1024ULL * 1024ULL) return -1;
    uint8_t *body = malloc((size_t)size);
    uint8_t *chunk_buf = malloc(0x400000U);
    if (!body || !chunk_buf) {
        free(body);
        free(chunk_buf);
        return -1;
    }
    size_t done = 0;
    while (done < (size_t)size) {
        size_t chunk_len = 0;
        if (ps5st_dt_recv_record(ch->fd, ch->recv_key, ch->recv_nonce, ch->recv_seq++,
                                 chunk_buf, 0x400000U, &chunk_len, timeout_sec) < 0 ||
            done + chunk_len > (size_t)size) {
            free(body);
            free(chunk_buf);
            return -1;
        }
        memcpy(body + done, chunk_buf, chunk_len);
        done += chunk_len;
    }
    free(chunk_buf);
    if (out_body) *out_body = body;
    else free(body);
    if (out_len) *out_len = done;
    return 0;
}

static int download_once(const ps5st_dt_dl_opts_t *opts, const char *attempt_aid,
                         int allow_prefix_fallback, ps5st_dt_dl_result_t *res,
                         int *out_status_code, char *err, size_t err_sz) {
    memset(res, 0, sizeof(*res));
    *out_status_code = -1;
    int disc_port = opts->disc_port > 0 ? opts->disc_port : 1006;
    int cmd_port = opts->cmd_port > 0 ? opts->cmd_port : 1004;
    int data_port = opts->data_port > 0 ? opts->data_port : 1005;

    emit_ev(opts->event_cb, opts->cb_ctx, "log", "", "Discovering the client console.");
    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp < 0) {
        snprintf(err, err_sz, "UDP socket failed");
        return -1;
    }
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)disc_port);
    if (inet_pton(AF_INET, opts->stock_ip, &dst.sin_addr) != 1) {
        close(udp);
        snprintf(err, err_sz, "Invalid Stock PS5 IP: %s", opts->stock_ip);
        return -1;
    }

    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(udp, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sendto(udp, DDP_SRCH, strlen(DDP_SRCH), 0, (struct sockaddr *)&dst, sizeof(dst));
    char srch_resp[4096];
    ssize_t sr = recvfrom(udp, srch_resp, sizeof(srch_resp) - 1, 0, NULL, NULL);
    if (sr <= 0 || strncmp(srch_resp, "HTTP/1.1 200", 12) != 0) {
        close(udp);
        snprintf(err, err_sz, "Stock PS5 DDP discovery failed on %s:%d", opts->stock_ip, disc_port);
        return -1;
    }
    srch_resp[sr] = '\0';

    ps5st_discovered_console_t dinfo;
    parse_ddp_fields(srch_resp, opts->stock_ip, &dinfo);
    if (strlen(dinfo.firmware) != 8) {
        close(udp);
        snprintf(err, err_sz, "Invalid discovery system-version: %s", dinfo.firmware);
        return -1;
    }
    uint32_t fw_ver = (uint32_t)strtoul(dinfo.firmware, NULL, 16);
    char proto_hex[8];
    snprintf(proto_hex, sizeof(proto_hex), "%c%c0", dinfo.firmware[0], dinfo.firmware[1]);
    uint16_t proto_ver = (uint16_t)strtoul(proto_hex, NULL, 16);
    snprintf(res->firmware, sizeof(res->firmware), "%08x", fw_ver);

    sendto(udp, DDP_LAUNCH4, strlen(DDP_LAUNCH4), 0, (struct sockaddr *)&dst, sizeof(dst));
    char l4_resp[4096];
    ssize_t lr = recvfrom(udp, l4_resp, sizeof(l4_resp) - 1, 0, NULL, NULL);
    close(udp);
    if (lr > 0) {
        l4_resp[lr] = '\0';
        if (strncmp(l4_resp, "HTTP/1.1 200", 12) != 0 &&
            strncmp(l4_resp, "HTTP/1.1 620", 12) != 0) {
            snprintf(err, err_sz, "LAUNCH4 rejected by Stock PS5");
            return -1;
        }
    }

    emit_ev(opts->event_cb, opts->cb_ctx, "log", "",
            "Protocol version: 0x%x; body firmware: 0x%08x", proto_ver, fw_ver);

    uint8_t prefix[32];
    char prefix_src[64] = {0};
    if (ps5st_dt_power_prefix(attempt_aid,
                              allow_prefix_fallback ? opts->stock_profile_dir : "",
                              prefix, prefix_src, sizeof(prefix_src), err, err_sz) < 0) {
        return -1;
    }

    uint8_t body[88];
    memcpy(body, CAPTURED_BODY, sizeof(body));
    memcpy(body, prefix, 32);
    if (strlen(dinfo.host_id) == 12) {
        hex_to_bytes(dinfo.host_id, body + 32, 6);
    }
    uint32_t hw = (uint32_t)(opts->hardware_id > 0 ? opts->hardware_id : 3);
    wr_u32_le(body + 44, hw);
    if (fw_ver >= 0x14220000U) wr_u32_le(body + 48, 0x284U);
    wr_u32_le(body + 76, fw_ver);
    wr_u32_le(body + 84, fw_ver);

    emit_ev(opts->event_cb, opts->cb_ctx, "log", "",
            "Approving Data Transfer (%s, hw=%u)...", prefix_src, hw);

    dt_chan_t cmd_ch, data_ch;
    memset(&cmd_ch, 0, sizeof(cmd_ch));
    memset(&data_ch, 0, sizeof(data_ch));
    cmd_ch.fd = -1;
    data_ch.fd = -1;

    if (dt_chan_open(&cmd_ch, opts->stock_ip, cmd_port, proto_ver, err, err_sz) < 0) return -1;

    uint8_t sub = 0;
    uint32_t cmd_res = 0;
    if (dt_chan_request(&cmd_ch, 0x91, body, sizeof(body), &sub) < 0 ||
        dt_chan_response(&cmd_ch, 0x91, sub, &cmd_res, NULL, NULL, 300) < 0) {
        dt_chan_close(&cmd_ch);
        snprintf(err, err_sz, "0x91 power request failed on command channel");
        return -1;
    }
    if (cmd_res == 33) {
        emit_ev(opts->event_cb, opts->cb_ctx, "prompt", "stock_power_download",
                "Briefly press the Stock PS5 power button until it beeps, then release.");
        if (dt_chan_response(&cmd_ch, 0x91, sub, &cmd_res, NULL, NULL, 300) < 0) {
            dt_chan_close(&cmd_ch);
            snprintf(err, err_sz, "Timed out waiting for Stock PS5 power button approval");
            return -1;
        }
        emit_ev(opts->event_cb, opts->cb_ctx, "prompt_clear", "", "");
    }
    if (cmd_res != 0) {
        *out_status_code = (int)cmd_res;
        dt_chan_close(&cmd_ch);
        if (cmd_res == 0x17) {
            snprintf(err, err_sz,
                     "Client rejected Data Transfer with hardware mismatch (0x17); set hardware ID to 1, 2, or 3.");
        } else if (cmd_res == 0x11) {
            snprintf(err, err_sz, "Client rejected Data Transfer with 0x11 (Request User does not exist).");
        } else {
            snprintf(err, err_sz, "Client rejected Data Transfer with result 0x%x", cmd_res);
        }
        return -1;
    }

    if (dt_chan_open(&data_ch, opts->stock_ip, data_port, proto_ver, err, err_sz) < 0) {
        dt_chan_close(&cmd_ch);
        return -1;
    }

    emit_ev(opts->event_cb, opts->cb_ctx, "log", "", "Downloading Stock save metadata...");
    uint8_t a0_body[8];
    wr_u64_le(a0_body, 11ULL);
    if (dt_chan_request(&data_ch, 0xA0, a0_body, sizeof(a0_body), &sub) < 0) {
        dt_chan_close(&data_ch);
        dt_chan_close(&cmd_ch);
        snprintf(err, err_sz, "Failed sending 0xA0 metadata prepare");
        return -1;
    }
    while (1) {
        if (opts->cancel_flag && *opts->cancel_flag) {
            dt_chan_close(&data_ch);
            dt_chan_close(&cmd_ch);
            snprintf(err, err_sz, "Canceled");
            return -1;
        }
        if (dt_chan_response(&data_ch, 0xA0, sub, &cmd_res, NULL, NULL, 300) < 0) {
            dt_chan_close(&data_ch);
            dt_chan_close(&cmd_ch);
            snprintf(err, err_sz, "0xA0 response failed");
            return -1;
        }
        if (cmd_res == 0) break;
        if (cmd_res != 0x23) {
            dt_chan_close(&data_ch);
            dt_chan_close(&cmd_ch);
            snprintf(err, err_sz, "0xA0 failed with 0x%x", cmd_res);
            return -1;
        }
        usleep(250000);
    }

    uint8_t b2_meta[8];
    wr_u32_le(b2_meta + 0, 1);
    wr_u32_le(b2_meta + 4, 1);
    uint8_t *meta_bytes = NULL;
    size_t meta_len = 0;
    if (dt_chan_request(&data_ch, 0xB2, b2_meta, sizeof(b2_meta), &sub) < 0 ||
        dt_chan_response(&data_ch, 0xB2, sub, &cmd_res, &meta_bytes, &meta_len, 120) < 0 ||
        cmd_res != 0 || !meta_bytes || meta_len == 0) {
        free(meta_bytes);
        dt_chan_close(&data_ch);
        dt_chan_close(&cmd_ch);
        snprintf(err, err_sz, "Failed downloading Stock metadata.db");
        return -1;
    }

    char meta_dir[1024], meta_path[1024];
    snprintf(meta_dir, sizeof(meta_dir), "%s/Transfer-Metadata", opts->stock_profile_dir);
    ps5st_mkdir_p(meta_dir);
    snprintf(meta_path, sizeof(meta_path), "%s/metadata.db", meta_dir);
    int wr_rc = ps5st_write_file_atomic(meta_path, meta_bytes, meta_len);
    free(meta_bytes);
    if (wr_rc < 0) {
        dt_chan_close(&data_ch);
        dt_chan_close(&cmd_ch);
        snprintf(err, err_sz, "Failed writing %s", meta_path);
        return -1;
    }
    emit_ev(opts->event_cb, opts->cb_ctx, "log", "", "[metadata] %zu bytes -> %s", meta_len, meta_path);

    ps5st_stock_inv_t inv;
    ps5st_stock_read_inventory(opts->stock_profile_dir, &inv);
    char resolved_uid[16] = {0};
    if (opts->target_user_id_hex[0]) {
        snprintf(resolved_uid, sizeof(resolved_uid), "%s", opts->target_user_id_hex);
    } else {
        ps5st_stock_resolve_user_for_account(opts->stock_profile_dir, attempt_aid, resolved_uid);
    }
    snprintf(res->user_id_hex, sizeof(res->user_id_hex), "%s", resolved_uid);
    for (int i = 0; i < inv.user_count; i++) {
        if (strcmp(inv.users[i].id, resolved_uid) == 0 && inv.users[i].account_id_hex[0]) {
            snprintf(res->resolved_account_id_hex, sizeof(res->resolved_account_id_hex),
                     "%s", inv.users[i].account_id_hex);
            break;
        }
    }
    if (!res->resolved_account_id_hex[0] && attempt_aid[0]) {
        snprintf(res->resolved_account_id_hex, sizeof(res->resolved_account_id_hex), "%s", attempt_aid);
    }

    uint32_t selected_entry_id = 0;
    int do_download = 0;
    if (!opts->metadata_only) {
        if (opts->select_cb) {
            if (opts->select_cb(&inv, &selected_entry_id, opts->cb_ctx) == 0 && selected_entry_id > 0) {
                do_download = 1;
            }
        } else if (opts->target_title_id[0]) {
            for (int i = 0; i < inv.save_count; i++) {
                if (strcasecmp(inv.saves[i].title_id, opts->target_title_id) == 0 &&
                    (!resolved_uid[0] || strcasecmp(inv.saves[i].owner, resolved_uid) == 0)) {
                    selected_entry_id = inv.saves[i].id;
                    do_download = 1;
                    break;
                }
            }
        }
    }
    ps5st_stock_inv_free(&inv);

    if (do_download) {
        emit_ev(opts->event_cb, opts->cb_ctx, "log", "", "Downloading Stock entry %u...", selected_entry_id);
        uint8_t b2_ent[8];
        wr_u32_le(b2_ent + 0, 2);
        wr_u32_le(b2_ent + 4, selected_entry_id);
        if (dt_chan_request(&data_ch, 0xB2, b2_ent, sizeof(b2_ent), &sub) < 0 ||
            dt_chan_response(&data_ch, 0xB2, sub, &cmd_res, NULL, NULL, 120) < 0 ||
            cmd_res != 0) {
            dt_chan_close(&data_ch);
            dt_chan_close(&cmd_ch);
            snprintf(err, err_sz, "Entry %u download request failed", selected_entry_id);
            return -1;
        }

        uint8_t *rec = malloc(0x400000U);
        if (!rec) {
            dt_chan_close(&data_ch);
            dt_chan_close(&cmd_ch);
            snprintf(err, err_sz, "Out of memory");
            return -1;
        }
        while (1) {
            size_t rlen = 0;
            if (ps5st_dt_recv_record(data_ch.fd, data_ch.recv_key, data_ch.recv_nonce,
                                     data_ch.recv_seq++, rec, 0x400000U, &rlen, 180) < 0 ||
                rlen != 1304 || rd_u32_le(rec) != 0x35504647U ||
                rd_u32_le(rec + 4) != selected_entry_id) {
                free(rec);
                dt_chan_close(&data_ch);
                dt_chan_close(&cmd_ch);
                snprintf(err, err_sz, "Invalid GFP5 header during entry %u download", selected_entry_id);
                return -1;
            }
            if (rec[274] != 0) break;

            char src_path[1025] = {0};
            memcpy(src_path, rec + 276, 1024);
            src_path[1024] = '\0';
            uint64_t fsize = rd_u64_le(rec + 240);
            const char *fname = strrchr(src_path, '/');
            fname = fname ? fname + 1 : src_path;
            char tid[16] = "UNKNOWN", uid[16] = "00000000";
            ps5st_parse_save_identity(src_path, tid, uid);

            char out_dir[1024], dst_file[1024], part_file[1024];
            snprintf(out_dir, sizeof(out_dir), "%s/Saves/%s/%s", opts->stock_profile_dir, uid, tid);
            ps5st_mkdir_p(out_dir);
            snprintf(dst_file, sizeof(dst_file), "%s/%s", out_dir, fname);
            snprintf(part_file, sizeof(part_file), "%s/%s.part", out_dir, fname);

            int fd = open(part_file, O_CREAT | O_WRONLY | O_TRUNC, 0644);
            if (fd < 0) {
                free(rec);
                dt_chan_close(&data_ch);
                dt_chan_close(&cmd_ch);
                snprintf(err, err_sz, "Cannot write %s", part_file);
                return -1;
            }
            uint64_t rem = fsize;
            int werr = 0;
            while (rem > 0) {
                size_t clen = 0;
                if (ps5st_dt_recv_record(data_ch.fd, data_ch.recv_key, data_ch.recv_nonce,
                                         data_ch.recv_seq++, rec, 0x400000U, &clen, 180) < 0) {
                    werr = 1;
                    break;
                }
                size_t wlen = (clen > rem) ? (size_t)rem : clen;
                size_t off = 0;
                while (off < wlen) {
                    ssize_t wn = write(fd, rec + off, wlen - off);
                    if (wn <= 0) { werr = 1; break; }
                    off += (size_t)wn;
                }
                if (werr) break;
                rem -= wlen;
            }
            close(fd);
            if (werr || rename(part_file, dst_file) < 0) {
                unlink(part_file);
                free(rec);
                dt_chan_close(&data_ch);
                dt_chan_close(&cmd_ch);
                snprintf(err, err_sz, "Failed writing payload file %s", dst_file);
                return -1;
            }
            emit_ev(opts->event_cb, opts->cb_ctx, "log", "", "[file] saved %s (%llu B)",
                    dst_file, (unsigned long long)fsize);
            if (res->downloaded_count < 32) {
                snprintf(res->downloaded_files[res->downloaded_count++], 1024, "%s", dst_file);
            }
        }
        free(rec);
        res->found = 1;
    }

    emit_ev(opts->event_cb, opts->cb_ctx, "log", "", "Sending DisconnectPS5; Stock PS5 is rebooting.");
    uint8_t disc_body[8] = {0};
    if (dt_chan_request(&cmd_ch, 0x94, disc_body, sizeof(disc_body), &sub) == 0) {
        dt_chan_response(&cmd_ch, 0x94, sub, &cmd_res, NULL, NULL, 10);
    }
    res->rebooting = 1;
    dt_chan_close(&data_ch);
    dt_chan_close(&cmd_ch);
    return 0;
}

int ps5st_dt_download(const ps5st_dt_dl_opts_t *opts, ps5st_dt_dl_result_t *res,
                      char *err, size_t err_sz) {
    int status_code = 0;
    int has_aid = opts->account_id_hex[0] != '\0';
    if (download_once(opts, opts->account_id_hex, !has_aid, res, &status_code, err, err_sz) == 0) {
        return 0;
    }
    if (has_aid && status_code == 0x11) {
        char rev[17];
        ps5st_reverse_hex16(opts->account_id_hex, rev);
        if (strcasecmp(rev, opts->account_id_hex) != 0) {
            emit_ev(opts->event_cb, opts->cb_ctx, "log", "",
                    "Stock PS5 returned 0x11 for %s; retrying byte-reversed %s...",
                    opts->account_id_hex, rev);
            if (download_once(opts, rev, 0, res, &status_code, err, err_sz) == 0) {
                return 0;
            }
        }
    }
    return -1;
}

static int bind_udp_discovery(int port, char *err, size_t err_sz) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        if (err && err_sz) snprintf(err, err_sz, "UDP socket failed: %s", strerror(errno));
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        return fd;
    }
    int saved = errno;
    close(fd);
    if (err && err_sz) {
        if (saved == EADDRINUSE && port == 1006) {
            snprintf(err, err_sz,
                     "UDP port 1006 is already held by another process (likely PS5 SceShellCore). "
                     "If uploading from Modded PS5 fails at discovery, use the Mac/PC companion app for Modded -> Stock.");
        } else {
            snprintf(err, err_sz, "Cannot bind UDP port %d: %s", port, strerror(saved));
        }
    }
    return -1;
}

static int bind_tcp_listener(int port, char *err, size_t err_sz) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        if (err && err_sz) snprintf(err, err_sz, "TCP socket failed: %s", strerror(errno));
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 4) < 0) {
        int saved = errno;
        close(fd);
        if (err && err_sz) snprintf(err, err_sz, "Cannot listen on TCP port %d: %s", port, strerror(saved));
        return -1;
    }
    return fd;
}

static void send_ddp_reply(int udp_fd, const struct sockaddr_in *peer,
                           const char *pkt, size_t pkt_len,
                           const char *host_name, const char *sys_ver,
                           int cmd_port, const uint8_t data_addr16[16]) {
    char cmd[32] = {0};
    for (size_t i = 0; i < pkt_len && i < sizeof(cmd) - 1 && pkt[i] != ' '; i++) cmd[i] = pkt[i];

    char resp[512];
    int n = 0;
    if (strcmp(cmd, "SRCH") == 0) {
        n = snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 Ok\n"
                     "host-id:%s\n"
                     "host-request-port:%d\n"
                     "device-discovery-protocol-version:00030010\n"
                     "host-type:PS5\n"
                     "host-name:%s\n"
                     "system-version:%s\n",
                     SRC_HOST_ID, cmd_port, host_name, sys_ver);
    } else if (strcmp(cmd, "LAUNCH4") == 0) {
        char hex32[33];
        static const char hx[] = "0123456789abcdef";
        for (int i = 0; i < 16; i++) {
            hex32[i * 2] = hx[data_addr16[i] >> 4];
            hex32[i * 2 + 1] = hx[data_addr16[i] & 0xF];
        }
        hex32[32] = '\0';
        n = snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 Ok\n"
                     "host-id:%s\n"
                     "host-request-port:%d\n"
                     "device-discovery-protocol-version:00030010\n"
                     "host-network:0\n"
                     "host-address:%s\n",
                     SRC_HOST_ID, cmd_port, hex32);
    }
    if (n > 0) {
        sendto(udp_fd, resp, (size_t)n, 0, (const struct sockaddr *)peer, sizeof(*peer));
    }
}

static void addr16_from_ipv4(const char *ip, uint8_t out[16]) {
    memset(out, 0, 16);
    out[10] = 0xff;
    out[11] = 0xff;
    struct in_addr in;
    if (inet_pton(AF_INET, ip, &in) == 1) {
        memcpy(out + 12, &in, 4);
    }
}

static int server_handshake_cmd(int fd, uint8_t recv_key[16], uint8_t send_key[16],
                                uint8_t recv_nonce[4], uint8_t send_nonce[4]) {
    uint8_t s_hello[64] = {0}, c_hello[64] = {0};
    rand_bytes(s_hello, 16);
    if (ps5st_send_all(fd, s_hello, 64) < 0 ||
        ps5st_recv_exact(fd, c_hello, 64, 30) < 0) return -1;

    uint8_t seed[32], derived[40];
    memcpy(seed, c_hello, 16);
    memcpy(seed + 16, s_hello, 16);
    if (ps5st_plat_ppr_derive(seed, derived) < 0) return -1;

    memcpy(recv_key, derived + 0, 16);
    memcpy(send_key, derived + 16, 16);
    memcpy(recv_nonce, derived + 32, 4);
    memcpy(send_nonce, derived + 36, 4);

    uint8_t comp[64];
    size_t clen = 0;
    if (ps5st_dt_recv_record(fd, recv_key, recv_nonce, 0, comp, sizeof(comp), &clen, 30) < 0) return -1;
    return 0;
}

static int server_handshake_data(int fd, uint8_t recv_key[16], uint8_t send_key[16],
                                 uint8_t recv_nonce[4], uint8_t send_nonce[4]) {
    uint8_t c_hello[64] = {0}, s_hello[64] = {0};
    if (ps5st_recv_exact(fd, c_hello, 64, 30) < 0) return -1;
    rand_bytes(s_hello, 16);
    if (ps5st_send_all(fd, s_hello, 64) < 0) return -1;

    uint8_t seed[32], derived[40];
    memcpy(seed, c_hello, 16);
    memcpy(seed + 16, s_hello, 16);
    if (ps5st_plat_ppr_derive(seed, derived) < 0) return -1;

    memcpy(recv_key, derived + 0, 16);
    memcpy(send_key, derived + 16, 16);
    memcpy(recv_nonce, derived + 32, 4);
    memcpy(send_nonce, derived + 36, 4);

    uint8_t comp[64];
    size_t clen = 0;
    if (ps5st_dt_recv_record(fd, recv_key, recv_nonce, 0, comp, sizeof(comp), &clen, 30) < 0) return -1;
    return 0;
}

int ps5st_dt_pair(const ps5st_dt_pair_opts_t *opts, char *err, size_t err_sz) {
    int disc_port = opts->disc_port > 0 ? opts->disc_port : 1006;
    int cmd_port = opts->cmd_port > 0 ? opts->cmd_port : 1004;
    int dur = opts->duration_sec > 0 ? opts->duration_sec : 180;

    int udp = bind_udp_discovery(disc_port, err, err_sz);
    if (udp < 0) return -1;
    int tcp = bind_tcp_listener(cmd_port, err, err_sz);
    if (tcp < 0) {
        close(udp);
        return -1;
    }

    char adv_ip[INET_ADDRSTRLEN] = "127.0.0.1";
    local_ipv4_for_peer(opts->stock_ip, adv_ip);
    uint8_t data_addr16[16];
    addr16_from_ipv4(adv_ip, data_addr16);

    emit_ev(opts->event_cb, opts->cb_ctx, "log", "",
            "Pairing listener ready. Select GarlicTransfer Pairing on your Stock PS5.");

    time_t deadline = time(NULL) + dur;
    int paired = 0;
    while (time(NULL) < deadline) {
        if (opts->cancel_flag && *opts->cancel_flag) {
            snprintf(err, err_sz, "Pairing canceled");
            break;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(udp, &rfds);
        FD_SET(tcp, &rfds);
        int maxfd = (udp > tcp ? udp : tcp) + 1;
        struct timeval tv = { .tv_sec = 0, .tv_usec = 500000 };
        int s = select(maxfd, &rfds, NULL, NULL, &tv);
        if (s <= 0) continue;

        if (FD_ISSET(udp, &rfds)) {
            char pkt[4096];
            struct sockaddr_in from;
            socklen_t flen = sizeof(from);
            ssize_t r = recvfrom(udp, pkt, sizeof(pkt) - 1, 0, (struct sockaddr *)&from, &flen);
            if (r > 0) {
                char ip[INET_ADDRSTRLEN] = {0};
                inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
                if (strcmp(ip, opts->stock_ip) == 0) {
                    send_ddp_reply(udp, &from, pkt, (size_t)r, "GarlicTransfer Pairing",
                                   opts->system_version[0] ? opts->system_version : "14200007",
                                   cmd_port, data_addr16);
                }
            }
        }

        if (FD_ISSET(tcp, &rfds)) {
            struct sockaddr_in from;
            socklen_t flen = sizeof(from);
            int client = accept(tcp, (struct sockaddr *)&from, &flen);
            if (client >= 0) {
                char ip[INET_ADDRSTRLEN] = {0};
                inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
                if (strcmp(ip, opts->stock_ip) == 0) {
                    emit_ev(opts->event_cb, opts->cb_ctx, "log", "",
                            "Stock PS5 connected; reading 0x91 pairing request...");
                    uint8_t rk[16], sk[16], rn[4], sn[4];
                    if (server_handshake_cmd(client, rk, sk, rn, sn) == 0) {
                        uint8_t *buf = malloc(0x10000U);
                        size_t rlen = 0;
                        if (buf && ps5st_dt_recv_record(client, rk, rn, 1, buf, 0x10000U, &rlen, 30) == 0 &&
                            rlen == 16 && buf[0] == 0x91 && rd_u64_le(buf + 8) == 88ULL) {
                            uint8_t pbody[88];
                            size_t got = 0;
                            uint64_t seq = 2;
                            while (got < 88) {
                                size_t cl = 0;
                                if (ps5st_dt_recv_record(client, rk, rn, seq++, buf, 0x10000U, &cl, 30) < 0 ||
                                    got + cl > 88) {
                                    break;
                                }
                                memcpy(pbody + got, buf, cl);
                                got += cl;
                            }
                            if (got == 88) {
                                uint8_t exp_host[6] = {0};
                                if (strlen(opts->host_id) == 12) hex_to_bytes(opts->host_id, exp_host, 6);
                                if (strlen(opts->host_id) != 12 || memcmp(pbody + 32, exp_host, 6) == 0) {
                                    char pdir[1024];
                                    snprintf(pdir, sizeof(pdir), "%s", opts->prefix_path);
                                    char *sl = strrchr(pdir, '/');
                                    if (sl) { *sl = '\0'; ps5st_mkdir_p(pdir); }
                                    if (ps5st_write_file_atomic(opts->prefix_path, pbody, 32) == 0) {
                                        paired = 1;
                                    }
                                } else {
                                    snprintf(err, err_sz, "Pairing console ID mismatch");
                                }
                            }
                        }
                        free(buf);
                    }
                    close(client);
                    if (paired || err[0]) break;
                } else {
                    close(client);
                }
            }
        }
    }

    close(tcp);
    close(udp);
    if (!paired && !err[0]) {
        snprintf(err, err_sz, "Pairing timed out before Stock PS5 connected");
    }
    return paired ? 0 : -1;
}

/* ── Upload Source Server ──────────────────────────────────────── */
typedef struct {
    const ps5st_dt_upload_opts_t *opts;
    int data_listen_fd;
    volatile int stop_flag;
    pthread_mutex_t mtx;
    int gfp5_files_sent;
    int saw_b3;
    int reboot_requested;
    int reboot_authenticated;
    int completed;
    char error_msg[512];
    uint8_t data_addr16[16];
} upload_ctx_t;

static void build_console_info(uint8_t body[72], uint32_t hw, uint32_t prod,
                               const uint8_t np_env[17], uint32_t va, uint32_t vb,
                               const uint8_t addr16[16]) {
    memset(body, 0, 72);
    hex_to_bytes(SRC_HOST_ID, body, 6);
    body[6] = 1;
    wr_u32_le(body + 8, hw);
    wr_u32_le(body + 12, prod);
    wr_u16_le(body + 18, 1);
    memcpy(body + 20, np_env, 17);
    wr_u32_le(body + 32, va);
    wr_u16_le(body + 16, 1);
    wr_u32_le(body + 40, 1);
    wr_u32_le(body + 44, vb);
    memcpy(body + 48, addr16, 16);
}

static void handle_data_session(upload_ctx_t *uc, int fd) {
    struct timeval tv = { .tv_sec = 310, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    uint8_t rk[16], sk[16], rn[4], sn[4];
    if (server_handshake_data(fd, rk, sk, rn, sn) < 0) return;

    uint8_t *buf = malloc(0x400000U);
    if (!buf) return;
    uint64_t rseq = 1, sseq = 0;

    while (!uc->stop_flag) {
        size_t hlen = 0;
        int rc = ps5st_dt_recv_record(fd, rk, rn, rseq++, buf, 0x400000U, &hlen, 310);
        if (rc < 0 || hlen != 16) break;

        uint8_t cmd = buf[0];
        uint8_t sub = buf[1];
        uint16_t ver = rd_u16_le(buf + 2);
        uint64_t size = rd_u64_le(buf + 8);
        emit_ev(uc->opts->event_cb, uc->opts->cb_ctx, "log", "",
                "[data] cmd=0x%02x sub=%u version=0x%x body=%llu",
                cmd, sub, ver, (unsigned long long)size);

        if (cmd == 0x92) {
            uint8_t hdr[16];
            build_cmd_header(hdr, cmd, sub, ver, 0, size);
            if (ps5st_dt_send_record(fd, sk, sn, sseq++, hdr, 16) < 0) break;
            uint64_t rem = size;
            while (rem > 0) {
                size_t cl = 0;
                if (ps5st_dt_recv_record(fd, rk, rn, rseq++, buf, 0x400000U, &cl, 310) < 0) break;
                if (ps5st_dt_send_record(fd, sk, sn, sseq++, buf, cl) < 0) break;
                rem -= cl;
            }
            break;
        }

        uint8_t *body = NULL;
        size_t blen = 0;
        if (size > 0) {
            if (size > 16ULL * 1024ULL * 1024ULL) break;
            body = malloc((size_t)size);
            if (!body) break;
            while (blen < (size_t)size) {
                size_t cl = 0;
                if (ps5st_dt_recv_record(fd, rk, rn, rseq++, buf, 0x400000U, &cl, 310) < 0 ||
                    blen + cl > (size_t)size) {
                    free(body);
                    body = NULL;
                    break;
                }
                memcpy(body + blen, buf, cl);
                blen += cl;
            }
            if (!body) break;
        }

        if (cmd == 0xA0) {
            static const uint32_t seq_res[7] = {0x23,0x23,0x23,0x23,0x23,0x23,0};
            for (int i = 0; i < 7; i++) {
                uint8_t hdr[16];
                build_cmd_header(hdr, cmd, sub, ver, seq_res[i], 0);
                if (ps5st_dt_send_record(fd, sk, sn, sseq++, hdr, 16) < 0) break;
            }
        } else if (cmd == 0xB2 && blen >= 8) {
            uint32_t ftype = rd_u32_le(body + 0);
            uint32_t fid = rd_u32_le(body + 4);
            if (ftype == 1) {
                uint8_t *mdb = NULL;
                size_t mlen = 0;
                if (ps5st_read_file_alloc(uc->opts->metadata_db_path, &mdb, &mlen, 64 * 1024 * 1024) == 0) {
                    uint8_t hdr[16];
                    build_cmd_header(hdr, cmd, sub, ver, 0, mlen);
                    ps5st_dt_send_record(fd, sk, sn, sseq++, hdr, 16);
                    for (size_t off = 0; off < mlen; off += 0x200000U) {
                        size_t cl = (mlen - off > 0x200000U) ? 0x200000U : (mlen - off);
                        ps5st_dt_send_record(fd, sk, sn, sseq++, mdb + off, cl);
                    }
                    free(mdb);
                }
            } else {
                uint8_t hdr[16];
                build_cmd_header(hdr, cmd, sub, ver, 0, 0);
                ps5st_dt_send_record(fd, sk, sn, sseq++, hdr, 16);

                const ps5st_upload_entry_t *ent = uc->opts->entry;
                if (ent && (ftype == 2 || ftype == 3) && ent->entry_id == fid && ent->file_count > 0) {
                    for (int i = 0; i < ent->file_count; i++) {
                        const ps5st_upload_file_t *uf = &ent->files[i];
                        emit_ev(uc->opts->event_cb, uc->opts->cb_ctx, "log", "",
                                "[data] GFP5 id=%u type=%u path=%s size=%llu",
                                fid, ftype, uf->remote_path, (unsigned long long)uf->size);
                        ps5st_dt_send_record(fd, sk, sn, sseq++, uf->header, 1304);
                        if (ftype == 2) {
                            int ffd = open(uf->staged_path, O_RDONLY);
                            if (ffd >= 0) {
                                uint64_t sent = 0;
                                ssize_t nr;
                                while ((nr = read(ffd, buf, 0x200000U)) > 0) {
                                    if (ps5st_dt_send_record(fd, sk, sn, sseq++, buf, (size_t)nr) < 0) break;
                                    sent += (uint64_t)nr;
                                }
                                close(ffd);
                                pthread_mutex_lock(&uc->mtx);
                                uc->gfp5_files_sent++;
                                pthread_mutex_unlock(&uc->mtx);
                                emit_ev(uc->opts->event_cb, uc->opts->cb_ctx, "log", "",
                                        "[data] GFP5 file complete id=%u bytes=%llu",
                                        fid, (unsigned long long)sent);
                            }
                        }
                    }
                    ps5st_dt_send_record(fd, sk, sn, sseq++, ent->final_header, 1304);
                } else {
                    uint8_t noent[1304] = {0};
                    wr_u32_le(noent + 0, 0x35504647U);
                    wr_u32_le(noent + 4, fid);
                    noent[274] = 1;
                    ps5st_dt_send_record(fd, sk, sn, sseq++, noent, 1304);
                }
            }
        } else if (cmd == 0xB4 && blen >= 16) {
            uint32_t gkey = rd_u32_le(body + 0);
            uint64_t vsz = rd_u64_le(body + 8);
            uint8_t hdr[16], desc[20], *val = calloc(vsz ? (size_t)vsz : 1, 1);
            build_cmd_header(hdr, cmd, sub, ver, 0, 0);
            ps5st_dt_send_record(fd, sk, sn, sseq++, hdr, 16);
            wr_u32_le(desc + 0, 0x35505247U);
            memcpy(desc + 4, body, 4);
            wr_u64_le(desc + 8, (uint64_t)body[4]);
            memcpy(desc + 16, body + 8, 4); /* keep 20B? dt_source uses <I + body[:4] + <Q body[4] + body[8:16] = 24B */
            uint8_t desc24[24];
            wr_u32_le(desc24 + 0, 0x35505247U);
            memcpy(desc24 + 4, body, 4);
            wr_u64_le(desc24 + 8, (uint64_t)body[4]);
            memcpy(desc24 + 16, body + 8, 8);
            ps5st_dt_send_record(fd, sk, sn, sseq++, desc24, 24);
            if (val) {
                if (gkey == 0x02020000U && vsz >= 4) wr_u32_le(val, 1);
                ps5st_dt_send_record(fd, sk, sn, sseq++, val, (size_t)vsz);
                free(val);
            }
            (void)desc;
        } else if (cmd == 0xB5 && blen >= 24) {
            uint32_t uid = rd_u32_le(body + 0);
            uint32_t rkey = rd_u32_le(body + 4);
            uint32_t vtype = rd_u32_le(body + 8);
            uint64_t vsz = rd_u64_le(body + 16);
            uint8_t *val = calloc(vsz ? (size_t)vsz : 1, 1);
            if (val && rkey == 0x101U && vtype == 1) {
                sqlite3 *db = NULL;
                if (sqlite3_open_v2(uc->opts->metadata_db_path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
                    sqlite3_stmt *stmt = NULL;
                    if (sqlite3_prepare_v2(db, "SELECT login_id FROM user_info_tbl WHERE user_id = ?",
                                           -1, &stmt, NULL) == SQLITE_OK) {
                        sqlite3_bind_int64(stmt, 1, (sqlite3_int64)uid);
                        if (sqlite3_step(stmt) == SQLITE_ROW) {
                            const char *lid = (const char *)sqlite3_column_text(stmt, 0);
                            if (lid && *lid) {
                                size_t l = strlen(lid) + 1;
                                if (l > (size_t)vsz) l = (size_t)vsz;
                                memcpy(val, lid, l);
                            }
                        }
                        sqlite3_finalize(stmt);
                    }
                    sqlite3_close(db);
                }
            }
            uint8_t hdr[16], desc[24];
            build_cmd_header(hdr, cmd, sub, ver, 0, 0);
            ps5st_dt_send_record(fd, sk, sn, sseq++, hdr, 16);
            wr_u32_le(desc + 0, 0x35525547U);
            memcpy(desc + 4, body, 12);
            memcpy(desc + 16, body + 16, 8);
            ps5st_dt_send_record(fd, sk, sn, sseq++, desc, 24);
            if (val) {
                ps5st_dt_send_record(fd, sk, sn, sseq++, val, (size_t)vsz);
                free(val);
            }
        } else if (cmd == 0xB1 || cmd == 0xB3) {
            if (cmd == 0xB3) {
                pthread_mutex_lock(&uc->mtx);
                uc->saw_b3 = 1;
                pthread_mutex_unlock(&uc->mtx);
            }
            uint8_t hdr[16];
            build_cmd_header(hdr, cmd, sub, ver, 0, 0);
            ps5st_dt_send_record(fd, sk, sn, sseq++, hdr, 16);
            free(body);
            if (cmd == 0xB3) break;
            continue;
        } else {
            free(body);
            break;
        }
        free(body);
    }
    free(buf);
}

static void *data_accept_thread(void *arg) {
    upload_ctx_t *uc = (upload_ctx_t *)arg;
    while (!uc->stop_flag) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(uc->data_listen_fd, &rfds);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 250000 };
        if (select(uc->data_listen_fd + 1, &rfds, NULL, NULL, &tv) <= 0) continue;
        int cfd = accept(uc->data_listen_fd, NULL, NULL);
        if (cfd >= 0) {
            handle_data_session(uc, cfd);
            close(cfd);
        }
    }
    return NULL;
}

static void handle_cmd_session(upload_ctx_t *uc, int fd) {
    struct timeval tv = { .tv_sec = 310, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    uint8_t rk[16], sk[16], rn[4], sn[4];
    if (server_handshake_cmd(fd, rk, sk, rn, sn) < 0) return;

    uint8_t *buf = malloc(0x100000U);
    if (!buf) return;
    uint64_t rseq = 1, sseq = 0;

    while (!uc->stop_flag) {
        size_t hlen = 0;
        if (ps5st_dt_recv_record(fd, rk, rn, rseq++, buf, 0x100000U, &hlen, 310) < 0 ||
            hlen != 16) {
            break;
        }
        uint8_t cmd = buf[0];
        uint8_t sub = buf[1];
        uint16_t ver = rd_u16_le(buf + 2);
        uint64_t size = rd_u64_le(buf + 8);
        emit_ev(uc->opts->event_cb, uc->opts->cb_ctx, "log", "",
                "[cmd] 0x%02x sub=%u version=0x%x body=%llu",
                cmd, sub, ver, (unsigned long long)size);

        uint8_t *body = NULL;
        size_t blen = 0;
        if (size > 0) {
            size_t rblen = 0;
            if (ps5st_dt_recv_record(fd, rk, rn, rseq++, buf, 0x100000U, &rblen, 310) < 0) break;
            body = malloc(rblen);
            if (!body) break;
            memcpy(body, buf, rblen);
            blen = rblen;
        }

        uint8_t resp_body[72];
        const uint8_t *send_b = NULL;
        size_t send_blen = 0;
        uint32_t result = 0;

        if ((cmd == 0x91 || cmd == 0x93) && blen == 88) {
            uint32_t hw = rd_u32_le(body + 44);
            uint32_t prod = rd_u32_le(body + 48);
            uint32_t va = rd_u32_le(body + 76);
            uint32_t vb = rd_u32_le(body + 84);
            build_console_info(resp_body, hw, prod, body + 56, va, vb, uc->data_addr16);
            send_b = resp_body;
            send_blen = 72;
            if (cmd == 0x91) {
                uint8_t whdr[16];
                build_cmd_header(whdr, cmd, sub, ver, 33, 0);
                ps5st_dt_send_record(fd, sk, sn, sseq++, whdr, 16);
                int delay = uc->opts->auto_power_delay_ms > 0 ? uc->opts->auto_power_delay_ms : 1000;
                usleep((useconds_t)delay * 1000U);
            }
        } else if (cmd == 0x92) {
            send_b = body;
            send_blen = blen;
        } else if (cmd == 0xA1 || cmd == 0x94 || cmd == 0xB0 || cmd == 0xB1 || cmd == 0xB3 || cmd == 0xB4) {
            result = 0;
        } else {
            result = 2;
        }

        uint8_t rhdr[16];
        build_cmd_header(rhdr, cmd, sub, ver, result, send_blen);
        ps5st_dt_send_record(fd, sk, sn, sseq++, rhdr, 16);
        if (send_b && send_blen > 0) {
            ps5st_dt_send_record(fd, sk, sn, sseq++, send_b, send_blen);
        }
        if (cmd == 0xA1) {
            uint8_t ms[4];
            wr_u32_le(ms, 1000);
            ps5st_dt_send_record(fd, sk, sn, sseq++, ms, 4);
        }
        free(body);

        emit_ev(uc->opts->event_cb, uc->opts->cb_ctx, "log", "",
                "[cmd] response complete cmd=0x%02x", cmd);

        pthread_mutex_lock(&uc->mtx);
        if (cmd == 0xB0) uc->reboot_requested = 1;
        if (cmd == 0x93 && uc->reboot_requested) uc->reboot_authenticated = 1;
        if (cmd == 0x94) {
            if (uc->saw_b3 && uc->gfp5_files_sent > 0) {
                uc->completed = 1;
            } else if (!uc->reboot_requested) {
                snprintf(uc->error_msg, sizeof(uc->error_msg),
                         "Stock PS5 disconnected (0x94) without downloading any save files "
                         "(files_sent=%d, cmd_0xb3=%d). Make sure existing save is deleted on Stock PS5 "
                         "first and ONLY User Data is checked.",
                         uc->gfp5_files_sent, uc->saw_b3);
            }
        }
        pthread_mutex_unlock(&uc->mtx);

        if (cmd == 0x92) break;
        if (cmd != 0x91 && cmd != 0x93 && cmd != 0xA1 && cmd != 0xB3) break;
    }

    pthread_mutex_lock(&uc->mtx);
    if (!uc->completed && !uc->error_msg[0]) {
        if (uc->reboot_authenticated && uc->gfp5_files_sent > 0) {
            uc->completed = 1;
        } else if (uc->saw_b3 && uc->gfp5_files_sent > 0) {
            uc->completed = 1;
        } else if (!uc->reboot_requested) {
            snprintf(uc->error_msg, sizeof(uc->error_msg),
                     "Stock PS5 closed connection before any save files were transferred.");
        }
    }
    pthread_mutex_unlock(&uc->mtx);
    free(buf);
}

int ps5st_dt_upload(const ps5st_dt_upload_opts_t *opts, char *err, size_t err_sz) {
    int disc_port = opts->disc_port > 0 ? opts->disc_port : 1006;
    int cmd_port = opts->cmd_port > 0 ? opts->cmd_port : 1004;
    int data_port = opts->data_port > 0 ? opts->data_port : 1005;
    int timeout_sec = opts->timeout_sec > 0 ? opts->timeout_sec : 1800;

    int udp = bind_udp_discovery(disc_port, err, err_sz);
    if (udp < 0) return -1;
    int tcp_cmd = bind_tcp_listener(cmd_port, err, err_sz);
    if (tcp_cmd < 0) { close(udp); return -1; }
    int tcp_data = bind_tcp_listener(data_port, err, err_sz);
    if (tcp_data < 0) { close(tcp_cmd); close(udp); return -1; }

    upload_ctx_t uc;
    memset(&uc, 0, sizeof(uc));
    uc.opts = opts;
    uc.data_listen_fd = tcp_data;
    pthread_mutex_init(&uc.mtx, NULL);
    addr16_from_ipv4("127.0.0.1", uc.data_addr16);

    pthread_t dt;
    pthread_create(&dt, NULL, data_accept_thread, &uc);

    emit_ev(opts->event_cb, opts->cb_ctx, "log", "",
            "[tcp] Data Transfer source listening (%s); select it on your Stock PS5.",
            opts->display_name);

    time_t deadline = time(NULL) + timeout_sec;
    while (time(NULL) < deadline) {
        if (opts->cancel_flag && *opts->cancel_flag) {
            snprintf(err, err_sz, "Stock PS5 upload canceled");
            break;
        }
        pthread_mutex_lock(&uc.mtx);
        int done = uc.completed || uc.error_msg[0] != '\0';
        pthread_mutex_unlock(&uc.mtx);
        if (done) break;

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(udp, &rfds);
        FD_SET(tcp_cmd, &rfds);
        int maxfd = (udp > tcp_cmd ? udp : tcp_cmd) + 1;
        struct timeval tv = { .tv_sec = 0, .tv_usec = 250000 };
        int s = select(maxfd, &rfds, NULL, NULL, &tv);
        if (s <= 0) continue;

        if (FD_ISSET(udp, &rfds)) {
            char pkt[4096];
            struct sockaddr_in from;
            socklen_t flen = sizeof(from);
            ssize_t r = recvfrom(udp, pkt, sizeof(pkt) - 1, 0, (struct sockaddr *)&from, &flen);
            if (r > 0) {
                char peer[INET_ADDRSTRLEN] = {0}, loc[INET_ADDRSTRLEN] = {0};
                inet_ntop(AF_INET, &from.sin_addr, peer, sizeof(peer));
                if (local_ipv4_for_peer(peer, loc) == 0) addr16_from_ipv4(loc, uc.data_addr16);
                send_ddp_reply(udp, &from, pkt, (size_t)r, opts->display_name,
                               opts->system_version[0] ? opts->system_version : "14200007",
                               cmd_port, uc.data_addr16);
            }
        }
        if (FD_ISSET(tcp_cmd, &rfds)) {
            struct sockaddr_in from;
            socklen_t flen = sizeof(from);
            int cfd = accept(tcp_cmd, (struct sockaddr *)&from, &flen);
            if (cfd >= 0) {
                char peer[INET_ADDRSTRLEN] = {0}, loc[INET_ADDRSTRLEN] = {0};
                inet_ntop(AF_INET, &from.sin_addr, peer, sizeof(peer));
                if (local_ipv4_for_peer(peer, loc) == 0) addr16_from_ipv4(loc, uc.data_addr16);
                emit_ev(opts->event_cb, opts->cb_ctx, "log", "", "[tcp] command session from %s", peer);
                handle_cmd_session(&uc, cfd);
                close(cfd);
            }
        }
    }

    uc.stop_flag = 1;
    pthread_join(dt, NULL);
    close(tcp_data);
    close(tcp_cmd);
    close(udp);
    pthread_mutex_destroy(&uc.mtx);

    if (uc.completed) return 0;
    if (!err[0]) {
        snprintf(err, err_sz, "%s",
                 uc.error_msg[0] ? uc.error_msg : "Stock PS5 upload timed out before completion");
    }
    return -1;
}
