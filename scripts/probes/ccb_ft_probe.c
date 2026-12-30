#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef int (*fn_ccb_register_t)(int md_id, int user_id);
typedef int (*fn_ccb_unregister_t)(void);
typedef int (*fn_ccb_query_status_t)(void);
typedef void *(*fn_ccb_write_alloc_t)(int ch);
typedef int (*fn_ccb_write_done_t)(int ch, void *buf, unsigned int len);
typedef int (*fn_ccb_poll_t)(int flag);
typedef int (*fn_ccb_read_get_t)(int ch, unsigned long *ptr_out, unsigned int *len_out);
typedef int (*fn_ccb_read_done_t)(int ch);

static fn_ccb_register_t p_register;
static fn_ccb_unregister_t p_unregister;
static fn_ccb_query_status_t p_query_status;
static fn_ccb_write_alloc_t p_write_alloc;
static fn_ccb_write_done_t p_write_done;
static fn_ccb_poll_t p_poll;
static fn_ccb_read_get_t p_read_get;
static fn_ccb_read_done_t p_read_done;

static volatile int g_stop = 0;
static volatile int g_rx_count = 0;
static int g_show_at = 0;
static int g_dumpall = 0;

static void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static uint16_t get_le16(const uint8_t *p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static int luhn_check_digit(const char *d14) {
    int sum = 0;
    for (int i = 0; i < 14; i++) {
        int v = d14[i] - '0';
        if ((i & 1) != 0) {
            v *= 2;
            if (v >= 10) v -= 9;
        }
        sum += v;
    }
    return (10 - (sum % 10)) % 10;
}

static int is_valid_imei15(const char *s) {
    if (!s || strlen(s) != 15) return 0;
    for (int i = 0; i < 15; i++) {
        if (!isdigit((unsigned char)s[i])) return 0;
    }
    return (s[14] - '0') == luhn_check_digit(s);
}

static int gen_random_imei15(char out16[16]) {
    uint8_t rnd[16];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, rnd, sizeof(rnd));
    close(fd);
    if (n != (ssize_t)sizeof(rnd)) return -1;
    out16[0] = '8';
    out16[1] = '6';
    for (int i = 2; i < 14; i++) {
        out16[i] = (char)('0' + (rnd[i] % 10));
    }
    out16[14] = (char)('0' + luhn_check_digit(out16));
    out16[15] = '\0';
    return 0;
}

static void encode_imei_bcd10(const char *s15, uint8_t out10[10]) {
    memset(out10, 0, 10);
    for (int i = 0; i < 7; i++) {
        uint8_t d0 = (uint8_t)(s15[2 * i] - '0');
        uint8_t d1 = (uint8_t)(s15[2 * i + 1] - '0');
        out10[i] = (uint8_t)(d0 | (d1 << 4));
    }
    out10[7] = (uint8_t)((uint8_t)(s15[14] - '0') | 0xf0U);
}

static void decode_imei_bcd8(const uint8_t *bcd8, char out16[16]) {
    for (int i = 0; i < 7; i++) {
        out16[2 * i] = (char)('0' + (bcd8[i] & 0x0fU));
        out16[2 * i + 1] = (char)('0' + ((bcd8[i] >> 4) & 0x0fU));
    }
    out16[14] = (char)('0' + (bcd8[7] & 0x0fU));
    out16[15] = '\0';
}

static int parse_hex_bytes(const char *hex, uint8_t *out, uint32_t max_len) {
    uint32_t n = 0;
    const char *p = hex;
    while (*p) {
        while (*p == ' ' || *p == ':') p++;
        if (!*p) break;
        if (!isxdigit((unsigned char)p[0]) || !isxdigit((unsigned char)p[1])) return -1;
        if (n >= max_len) return -1;
        char tmp[3] = {p[0], p[1], '\0'};
        out[n++] = (uint8_t)strtoul(tmp, NULL, 16);
        p += 2;
    }
    return (int)n;
}

static void hexdump(const char *tag, const uint8_t *buf, uint32_t len) {
    printf("%s (%u bytes):\n", tag, len);
    for (uint32_t i = 0; i < len; i += 16) {
        printf("  %04x: ", i);
        for (uint32_t j = 0; j < 16; j++) {
            if (i + j < len) printf("%02x ", buf[i + j]);
            else printf("   ");
        }
        printf(" |");
        for (uint32_t j = 0; j < 16 && i + j < len; j++) {
            uint8_t c = buf[i + j];
            putchar((c >= 32 && c < 127) ? c : '.');
        }
        printf("|\n");
    }
    fflush(stdout);
}

static void shm_write(volatile uint8_t *dst, const uint8_t *src, size_t len) {
    for (size_t i = 0; i < len; i++) {
        dst[i] = src[i];
    }
    __asm__ volatile("dmb sy" ::: "memory");
}

static void shm_read(uint8_t *dst, const volatile uint8_t *src, size_t len) {
    for (size_t i = 0; i < len; i++) {
        dst[i] = src[i];
    }
}

static void inspect_dhl_buf(const uint8_t *buf, uint32_t len) {
    if (len == 4 && memcmp(buf, "\xac\xdb\xcf\xe5", 4) == 0) {
        return; // sync4 heartbeat/ack
    }
    uint32_t off = 0;
    while (off + 4 <= len) {
        uint8_t b0 = buf[off];
        uint8_t b1 = buf[off + 1];
        if (b0 == 0x20 && b1 == 0x03) {
            uint16_t pay_len = (uint16_t)(buf[off + 2] | (buf[off + 3] << 8));
            uint32_t total = 8U + pay_len;
            if (off + total > len) {
                printf("[rx-dhl] truncated 20 03 at off=%u total=%u len=%u\n", off, total, len);
                hexdump("[rx-raw]", buf + off, (len - off) > 256 ? 256 : (len - off));
                break;
            }
            if (g_dumpall) {
                hexdump("[rx-pkt]", buf + off, total);
            }
            if (pay_len > 4) {
                const char *s = (const char *)(buf + off + 12);
                uint32_t slen = total - 12;
                int is_at_noise = (slen >= 4 && (strncmp(s, "[AT_", 4) == 0 || strncmp(s, "[ATCI_", 6) == 0));
                if (!is_at_noise || g_show_at) {
                    printf("[rx-str] off=%u mod=%02x%02x %.*s\n",
                           off, buf[off + 5], buf[off + 4], (int)slen, s);
                }
            }
            off += total;
            continue;
        }
        // Any non-(20 03) packet! Print full hex and decode 20 09 FT frames!
        const uint8_t *fp = buf + off;
        uint32_t frem = len - off;
        if (frem >= 4 && fp[0] == 0xac && fp[1] == 0xdb && fp[2] == 0xcf && fp[3] == 0xe5) {
            fp += 4;
            frem -= 4;
        }
        if (frem >= 28 && fp[0] == 0x20 && fp[1] == 0x09) {
            uint16_t pay_len = get_le16(fp + 2);
            const uint8_t *pay = fp + 4;
            if (4U + pay_len <= frem && pay_len >= 24) {
                uint16_t lp_len = get_le16(pay + 20);
                uint16_t peer_len = get_le16(pay + 22);
                if (24U + lp_len + peer_len <= pay_len && lp_len >= 8) {
                    const uint8_t *flp = pay + 24;
                    const uint8_t *fpeer = flp + lp_len;
                    uint16_t tok = get_le16(flp + 4);
                    uint16_t cmd = get_le16(flp + 6);
                    printf("[ft-cnf] cmd=0x%04x tok=0x%04x lp=%u peer=%u\n", cmd, tok, lp_len, peer_len);
                    if (cmd == 0x0017 && lp_len >= 13) {
                        uint16_t r_lid = get_le16(flp + 8);
                        uint16_t r_rec = get_le16(flp + 10);
                        uint8_t st = flp[12];
                        printf("  -> NVRAM_READ lid=0x%04x rec=%u status=0x%02x", r_lid, r_rec, st);
                        if (peer_len >= 8) {
                            uint16_t pdu_len = get_le16(fpeer + 0);
                            if (8U + pdu_len <= peer_len && pdu_len >= 8 && r_lid == 0xef10) {
                                char imei[16];
                                decode_imei_bcd8(fpeer + 8, imei);
                                printf(" imei=%s (luhn=%d)", imei, is_valid_imei15(imei));
                            }
                        }
                        printf("\n");
                    } else if (cmd == 0x0019 && lp_len >= 13) {
                        printf("  -> NVRAM_WRITE lid=0x%04x rec=%u status=0x%02x\n",
                               get_le16(flp + 8), get_le16(flp + 10), flp[12]);
                    } else if (cmd == 0x004a && lp_len >= 20) {
                        uint8_t op = flp[8];
                        uint8_t st = flp[10];
                        char imei[16];
                        decode_imei_bcd8(flp + 12, imei);
                        printf("  -> MISC_OP op=%u status=0x%02x imei=%s (luhn=%d)\n",
                               op, st, imei, is_valid_imei15(imei));
                    } else if (cmd == 0x0070 && lp_len >= 12) {
                        printf("  -> DENIED orig_cmd=0x%04x err=%u\n",
                               get_le16(flp + 8), get_le16(flp + 10));
                    }
                }
            }
        }
        printf("[rx-NON2003!] off=%u/%u b0=%02x b1=%02x\n", off, len, b0, b1);
        hexdump("[rx-non2003]", buf + off, (len - off) > 512 ? 512 : (len - off));
        break;
    }
    fflush(stdout);
}

static void *rx_thread(void *arg) {
    int poll_arg = *(int *)arg;
    static uint8_t local_buf[65536];
    while (!g_stop) {
        errno = 0;
        int prc = p_poll(poll_arg);
        if (g_stop) break;
        if (prc < 0) {
            printf("[rx] ccci_ccb_poll(%d) -> %d (errno=%d %s)\n", poll_arg, prc, errno, strerror(errno));
            fflush(stdout);
            usleep(100000);
            continue;
        }
        unsigned long ptr = 0;
        unsigned int len = 0;
        int rrc = p_read_get(0, &ptr, &len);
        if (rrc >= 0 && ptr != 0 && len > 0) {
            g_rx_count++;
            uint32_t copy_len = len > sizeof(local_buf) ? (uint32_t)sizeof(local_buf) : len;
            shm_read(local_buf, (const volatile uint8_t *)(uintptr_t)ptr, copy_len);
            if (!(len == 4 && memcmp(local_buf, "\xac\xdb\xcf\xe5", 4) == 0)) {
                printf("[rx] pkt len=%u\n", len);
            }
            inspect_dhl_buf(local_buf, copy_len);
        }
        p_read_done(0);
        if (rrc < 0 && prc == 0) {
            usleep(50000);
        }
    }
    return NULL;
}

static int build_legacy_frame(uint8_t *out, int wrap_mux, uint8_t leg_type,
                              const uint8_t *body, uint32_t body_len) {
    uint8_t leg[1040];
    if (8 + body_len > sizeof(leg)) return -1;
    leg[0] = 0x00;
    leg[1] = leg_type;
    leg[2] = 0x00;
    leg[3] = leg_type;
    if (body_len > 0) memcpy(leg + 4, body, body_len);
    uint16_t sum = 0;
    for (uint32_t i = 0; i < 4 + body_len; i++) sum = (uint16_t)(sum + leg[i]);
    leg[4 + body_len + 0] = 0xBD;
    leg[4 + body_len + 1] = 0xDB;
    put_le16(leg + 4 + body_len + 2, sum);
    uint32_t leg_len = 8 + body_len;

    uint8_t ups[1060];
    static const uint8_t sync8[8] = {0x17, 0x08, 0x00, 0x00, 0xAC, 0xDB, 0xCF, 0xE5};
    memcpy(ups, sync8, 8);
    uint32_t hdr = ((4 + leg_len) << 8) | 0x06U;
    put_le32(ups + 8, hdr);
    memcpy(ups + 12, leg, leg_len);
    uint32_t ups_len = 12 + leg_len;

    if (!wrap_mux) {
        memcpy(out, ups, ups_len);
        return (int)ups_len;
    }

    put_le32(out + 0, 0x10EFCAACU);
    put_le32(out + 4, ups_len);
    put_le32(out + 8, 0U);
    put_le32(out + 12, 0x10EFCAACU ^ 0U ^ ups_len);
    memcpy(out + 16, ups, ups_len);
    return (int)(16 + ups_len);
}

static int build_ft_frame_ex(uint8_t *out, int wrap_mux, uint16_t src_mod, uint16_t dst_mod,
                             uint16_t sap_id, uint16_t msg_id,
                             const uint8_t *lp, uint32_t lp_len) {
    uint8_t ut[1024];
    if (38 + lp_len > sizeof(ut)) return -1;
    memset(ut, 0, 38);
    ut[0] = 0x00;
    put_le16(ut + 1, 0x0008);
    put_le16(ut + 3, 0x000c);
    put_le16(ut + 5, src_mod);
    put_le16(ut + 7, dst_mod);
    put_le16(ut + 9, sap_id);
    put_le16(ut + 11, msg_id);
    put_le32(ut + 13, lp_len);
    put_le32(ut + 17, 0);
    ut[37] = 0x00; // tst_constStructList count=0 => data starts at +38
    if (lp_len > 0) memcpy(ut + 38, lp, lp_len);
    return build_legacy_frame(out, wrap_mux, 0x0e, ut, 38 + lp_len);
}

static int build_ft_frame(uint8_t *out, int wrap_mux, uint16_t msg_id,
                          const uint8_t *lp, uint32_t lp_len) {
    return build_ft_frame_ex(out, wrap_mux, 0x000f, 0x03dd, 0x0003, msg_id, lp, lp_len);
}

static int build_meta_frame(uint8_t *out, int with_sync, uint8_t flag0, uint8_t sub_type,
                            const uint8_t *lp, uint32_t lp_len,
                            const uint8_t *peer, uint32_t peer_len) {
    uint32_t pos = 0;
    if (with_sync) {
        out[pos++] = 0xAC;
        out[pos++] = 0xDB;
        out[pos++] = 0xCF;
        out[pos++] = 0xE5;
    }
    uint32_t pay_len = 20U + lp_len + peer_len;
    if (pos + 4U + pay_len + 8U > 1200U || (flag0 & 0x40U) == 0 || (flag0 & 0x01U) != 0) {
        return -1;
    }
    out[pos + 0] = flag0;
    out[pos + 1] = sub_type;
    out[pos + 2] = (uint8_t)(pay_len & 0xffU);
    out[pos + 3] = (uint8_t)((pay_len >> 8) & 0xffU);
    uint8_t sum1 = (uint8_t)(out[pos + 0] + out[pos + 1] + out[pos + 2] + out[pos + 3]);
    pos += 4;

    uint8_t *pay = out + pos;
    memset(pay, 0, 20);
    put_le16(pay + 16, (uint16_t)lp_len);
    put_le16(pay + 18, (uint16_t)peer_len);
    if (lp_len > 0 && lp) memcpy(pay + 20, lp, lp_len);
    if (peer_len > 0 && peer) memcpy(pay + 20 + lp_len, peer, peer_len);

    uint8_t sum2 = 0;
    for (uint32_t i = 0; i < pay_len; i++) sum2 = (uint8_t)(sum2 + pay[i]);
    pos += pay_len;

    out[pos + 0] = 0x00;
    out[pos + 1] = 0xFF;
    out[pos + 2] = 0x04;
    out[pos + 3] = 0x00;
    out[pos + 4] = 0x00;
    out[pos + 5] = 0x00;
    out[pos + 6] = sum2;
    out[pos + 7] = sum1;
    return (int)(pos + 8U);
}

static int send_ccb(const uint8_t *pkt, uint32_t len) {
    void *buf = NULL;
    for (int i = 0; i < 15; i++) {
        buf = p_write_alloc(0);
        if (buf) break;
        usleep(10000);
    }
    printf("[tx] ccci_ccb_write_alloc(0) -> %p\n", buf);
    fflush(stdout);
    if (!buf) return -1;
    shm_write((volatile uint8_t *)buf, pkt, len);
    errno = 0;
    int wrc = p_write_done(0, buf, len);
    int werr = errno;
    printf("[tx] ccci_ccb_write_done(0, %p, %u) -> %d (errno=%d %s)\n", buf, len, wrc, werr, strerror(werr));
    fflush(stdout);
    return wrc;
}

static int send_ft_nvram_read(uint16_t tok, uint16_t lid, uint16_t rec) {
    uint8_t pkt[1200], lp16[16];
    memset(lp16, 0, sizeof(lp16));
    put_le16(lp16 + 0, 1);
    put_le16(lp16 + 2, 16);
    put_le16(lp16 + 4, tok);
    put_le16(lp16 + 6, 0x0016);
    put_le16(lp16 + 8, lid);
    put_le16(lp16 + 10, rec);
    int len = build_meta_frame(pkt, 1, 0x60, 0x01, lp16, 16, NULL, 0);
    if (len < 0) return -1;
    return send_ccb(pkt, (uint32_t)len);
}

static int send_ft_nvram_write(uint16_t tok, uint16_t lid, uint16_t rec,
                               const uint8_t *data, uint16_t data_len) {
    uint8_t pkt[1200], lp12[12], peer[1024];
    if (8U + data_len > sizeof(peer)) return -1;
    memset(lp12, 0, sizeof(lp12));
    put_le16(lp12 + 0, 1);
    put_le16(lp12 + 2, 12);
    put_le16(lp12 + 4, tok);
    put_le16(lp12 + 6, 0x0018);
    put_le16(lp12 + 8, lid);
    put_le16(lp12 + 10, rec);
    memset(peer, 0, 8U + data_len);
    put_le16(peer + 0, data_len);
    put_le16(peer + 2, 1);
    if (data_len > 0 && data) memcpy(peer + 8, data, data_len);
    int len = build_meta_frame(pkt, 1, 0x60, 0x01, lp12, 12, peer, 8U + data_len);
    if (len < 0) return -1;
    return send_ccb(pkt, (uint32_t)len);
}

static int send_ft_misc_get_imei(uint16_t tok, uint16_t rec) {
    uint8_t pkt[1200], lp16[16];
    memset(lp16, 0, sizeof(lp16));
    put_le16(lp16 + 0, 1);
    put_le16(lp16 + 2, 16);
    put_le16(lp16 + 4, tok);
    put_le16(lp16 + 6, 0x0049);
    put_le16(lp16 + 8, 0x0001);
    put_le16(lp16 + 10, rec);
    int len = build_meta_frame(pkt, 1, 0x60, 0x01, lp16, 16, NULL, 0);
    if (len < 0) return -1;
    return send_ccb(pkt, (uint32_t)len);
}

int main(int argc, char **argv) {
    const char *mode = (argc >= 2) ? argv[1] : "alive";
    uint16_t msg_id = 0x1f69;
    int wrap_mux = 1;
    uint16_t lid = 0xef10;
    uint16_t rec = 1;
    int wait_ms = 2500;
    int poll_arg = 1;
    const char *imei1_arg = NULL;
    const char *imei2_arg = NULL;
    const char *hex_arg = NULL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--nomux") == 0) wrap_mux = 0;
        else if (strcmp(argv[i], "--show-at") == 0) g_show_at = 1;
        else if (strcmp(argv[i], "--dumpall") == 0) g_dumpall = 1;
        else if (strcmp(argv[i], "--msgid") == 0 && i + 1 < argc) msg_id = (uint16_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--lid") == 0 && i + 1 < argc) lid = (uint16_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--rec") == 0 && i + 1 < argc) rec = (uint16_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--wait") == 0 && i + 1 < argc) wait_ms = atoi(argv[++i]);
        else if (strcmp(argv[i], "--poll") == 0 && i + 1 < argc) poll_arg = atoi(argv[++i]);
        else if (strcmp(argv[i], "--imei1") == 0 && i + 1 < argc) imei1_arg = argv[++i];
        else if (strcmp(argv[i], "--imei2") == 0 && i + 1 < argc) imei2_arg = argv[++i];
        else if (strcmp(argv[i], "--hex") == 0 && i + 1 < argc) hex_arg = argv[++i];
    }

    alarm(20);
    void *h = dlopen("/vendor/lib64/libccci_util.so", RTLD_NOW);
    if (!h) {
        printf("dlopen /vendor/lib64/libccci_util.so failed: %s\n", dlerror());
        return 2;
    }

    p_register = (fn_ccb_register_t)dlsym(h, "ccci_ccb_register");
    p_unregister = (fn_ccb_unregister_t)dlsym(h, "ccci_ccb_unregister");
    p_query_status = (fn_ccb_query_status_t)dlsym(h, "ccci_ccb_query_status");
    p_write_alloc = (fn_ccb_write_alloc_t)dlsym(h, "ccci_ccb_write_alloc");
    p_write_done = (fn_ccb_write_done_t)dlsym(h, "ccci_ccb_write_done");
    p_poll = (fn_ccb_poll_t)dlsym(h, "ccci_ccb_poll");
    p_read_get = (fn_ccb_read_get_t)dlsym(h, "ccci_ccb_read_get");
    p_read_done = (fn_ccb_read_done_t)dlsym(h, "ccci_ccb_read_done");

    if (!p_register || !p_unregister || !p_query_status || !p_write_alloc ||
        !p_write_done || !p_poll || !p_read_get || !p_read_done) {
        printf("dlsym missing: reg=%p unreg=%p q=%p wa=%p wd=%p poll=%p rg=%p rd=%p\n",
               p_register, p_unregister, p_query_status, p_write_alloc,
               p_write_done, p_poll, p_read_get, p_read_done);
        return 3;
    }

    int reg_rc = p_register(0, 0x3b);
    printf("ccci_ccb_register(0, 59) -> %d\n", reg_rc);
    if (reg_rc < 0) return 4;

    int st = (reg_rc == 0) ? 0 : p_query_status();
    for (int i = 0; i < 15 && st != 0; i++) {
        printf("ccci_ccb_query_status() try %d -> %d\n", i, st);
        usleep(100000);
        st = p_query_status();
    }
    printf("final query_status -> %d\n", st);
    fflush(stdout);

    if (strcmp(mode, "status") == 0) {
        int urc = p_unregister();
        printf("ccci_ccb_unregister() -> %d\n", urc);
        return 0;
    }

    pthread_t th;
    pthread_create(&th, NULL, rx_thread, &poll_arg);
    usleep(100000);

    uint8_t lp[16];
    memset(lp, 0, sizeof(lp));
    put_le16(lp + 0, 1);
    put_le16(lp + 2, 12);
    put_le16(lp + 4, 0x1101);

    if (strcmp(mode, "seq") == 0) {
        uint8_t pkt[600];
        // 1. Drain initial messages for 500ms
        usleep(500000);
        // 2. FT_TestAlive (0x08)
        put_le16(lp + 4, 0x1101);
        put_le16(lp + 6, 0x0008);
        put_le16(lp + 8, 0);
        put_le16(lp + 10, 0);
        int pkt_len = build_ft_frame(pkt, wrap_mux, msg_id, lp, 12);
        printf("=== STEP 1: FT_TestAlive (0x08) ===\n");
        hexdump("[tx] alive", pkt, (uint32_t)pkt_len);
        send_ccb(pkt, (uint32_t)pkt_len);
        usleep(1500000);

        // 3. FT_MISC_Operation (0x49, op=1 get_imei_value, rec=1)
        put_le16(lp + 4, 0x1102);
        put_le16(lp + 6, 0x0049);
        put_le16(lp + 8, 0x0001);
        put_le16(lp + 10, rec);
        pkt_len = build_ft_frame(pkt, wrap_mux, msg_id, lp, 12);
        printf("=== STEP 2: FT_MISC_OP get_imei (0x49, op=1, rec=%u) ===\n", rec);
        hexdump("[tx] misc_imei", pkt, (uint32_t)pkt_len);
        send_ccb(pkt, (uint32_t)pkt_len);
        usleep(1500000);

        // 4. FT_Nvram_Read (0x16, lid=0xef10, rec=1)
        put_le16(lp + 4, 0x1103);
        put_le16(lp + 6, 0x0016);
        put_le16(lp + 8, lid);
        put_le16(lp + 10, rec);
        pkt_len = build_ft_frame(pkt, wrap_mux, msg_id, lp, 12);
        printf("=== STEP 3: FT_Nvram_Read (0x16, lid=0x%04x, rec=%u) ===\n", lid, rec);
        hexdump("[tx] nvram_read", pkt, (uint32_t)pkt_len);
        send_ccb(pkt, (uint32_t)pkt_len);
        usleep(1500000);

        g_stop = 1;
        int urc = p_unregister();
        printf("done rx_count=%d unregister=%d\n", g_rx_count, urc);
        fflush(stdout);
        _exit(0);
    }

    if (strcmp(mode, "listen") == 0) {
        int slept = 0;
        while (slept < wait_ms) {
            usleep(100000);
            slept += 100;
        }
        g_stop = 1;
        int urc = p_unregister();
        printf("listen done rx_count=%d unregister=%d\n", g_rx_count, urc);
        _exit(0);
    }

    if (strcmp(mode, "wire") == 0) {
        uint8_t pkt[1200];
        uint8_t big_lp[264];
        usleep(400000);

        // W1: legacy type=0x02 (dhl_cmd_check_db_signature) -> triggers 20 03 Error string regardless of task/UT!
        uint8_t db_body[16];
        memset(db_body, 0, sizeof(db_body));
        put_le32(db_body + 0, 0x24541605U);
        int len = build_legacy_frame(pkt, wrap_mux, 0x02, db_body, sizeof(db_body));
        printf("=== W1: legacy type=0x02 db_sig probe ===\n");
        hexdump("[tx] w1", pkt, (uint32_t)len);
        send_ccb(pkt, (uint32_t)len);
        usleep(1200000);

        // W2: UT (0x0e) to MOD_DHL (0x11->0x11) msg_id=0x1ff4 ("AT\r" at +4/+5)
        memset(big_lp, 0, sizeof(big_lp));
        put_le16(big_lp + 0, 1);
        put_le16(big_lp + 2, 262);
        memcpy(big_lp + 4, "AT\r\0", 4);
        len = build_ft_frame_ex(pkt, wrap_mux, 0x0011, 0x0011, 0x0000, 0x1ff4, big_lp, 262);
        printf("=== W2: UT 0x11->0x11 msg=0x1ff4 (dhl_cmd_msg_handler) ===\n");
        send_ccb(pkt, (uint32_t)len);
        usleep(1200000);

        // W3: UT (0x0e) FT_TestAlive (0x000f -> 0x03dd, sap=3, msg=0x1f69) with count=0 + 12B local_para
        put_le16(lp + 0, 1);
        put_le16(lp + 2, 12);
        put_le16(lp + 4, 0x1101);
        put_le16(lp + 6, 0x0008);
        put_le16(lp + 8, 0);
        put_le16(lp + 10, 0);
        len = build_ft_frame_ex(pkt, wrap_mux, 0x000f, 0x03dd, 0x0003, msg_id, lp, 12);
        printf("=== W3: Fixed UT FT_TestAlive (0x08) ===\n");
        hexdump("[tx] w3", pkt, (uint32_t)len);
        send_ccb(pkt, (uint32_t)len);
        usleep(1200000);

        // W4: Fixed UT FT_MISC_Operation (0x49, op=1 get_imei_value, rec=1)
        put_le16(lp + 4, 0x1102);
        put_le16(lp + 6, 0x0049);
        put_le16(lp + 8, 0x0001);
        put_le16(lp + 10, rec);
        len = build_ft_frame_ex(pkt, wrap_mux, 0x000f, 0x03dd, 0x0003, msg_id, lp, 12);
        printf("=== W4: Fixed UT FT_MISC_OP (0x49, op=1) ===\n");
        send_ccb(pkt, (uint32_t)len);
        usleep(1200000);

        // W5: Fixed UT FT_Nvram_Read (0x16, lid=0xef10, rec=1)
        put_le16(lp + 4, 0x1103);
        put_le16(lp + 6, 0x0016);
        put_le16(lp + 8, lid);
        put_le16(lp + 10, rec);
        len = build_ft_frame_ex(pkt, wrap_mux, 0x000f, 0x03dd, 0x0003, msg_id, lp, 12);
        printf("=== W5: Fixed UT FT_Nvram_Read (0x16, lid=0x%04x, rec=%u) ===\n", lid, rec);
        send_ccb(pkt, (uint32_t)len);
        usleep(1200000);

        g_stop = 1;
        int urc = p_unregister();
        printf("wire done rx_count=%d unregister=%d\n", g_rx_count, urc);
        fflush(stdout);
        _exit(0);
    }

    if (strcmp(mode, "meta") == 0) {
        uint8_t pkt[1200];
        uint8_t lp16[16];
        usleep(400000);

        // M1: FT_TestAlive (0x08) via dhl_hub_meta (sync + flag0=0x60 + sub_type=0x01 + 20B hdr + 12B lp + 8B trailer)
        memset(lp16, 0, sizeof(lp16));
        put_le16(lp16 + 0, 1);
        put_le16(lp16 + 2, 12);
        put_le16(lp16 + 4, 0x2101);
        put_le16(lp16 + 6, 0x0008);
        int len = build_meta_frame(pkt, 1, 0x60, 0x01, lp16, 12, NULL, 0);
        printf("=== M1: dhl_hub_meta FT_TestAlive (0x08) ===\n");
        hexdump("[tx] m1_alive", pkt, (uint32_t)len);
        send_ccb(pkt, (uint32_t)len);
        usleep(1200000);

        // M2: FT_GetVersionInfo (0x33)
        put_le16(lp16 + 4, 0x2102);
        put_le16(lp16 + 6, 0x0033);
        len = build_meta_frame(pkt, 1, 0x60, 0x01, lp16, 12, NULL, 0);
        printf("=== M2: dhl_hub_meta FT_GetVersionInfo (0x33) ===\n");
        hexdump("[tx] m2_ver", pkt, (uint32_t)len);
        send_ccb(pkt, (uint32_t)len);
        usleep(1200000);

        // M3: FT_GetSlaStatus (0x67)
        put_le16(lp16 + 4, 0x2103);
        put_le16(lp16 + 6, 0x0067);
        len = build_meta_frame(pkt, 1, 0x60, 0x01, lp16, 12, NULL, 0);
        printf("=== M3: dhl_hub_meta FT_GetSlaStatus (0x67) ===\n");
        hexdump("[tx] m3_sla", pkt, (uint32_t)len);
        send_ccb(pkt, (uint32_t)len);
        usleep(1200000);

        // M4: FT_MISC_Operation (0x49, op=1 get_imei_value, rec=1)
        memset(lp16, 0, sizeof(lp16));
        put_le16(lp16 + 0, 1);
        put_le16(lp16 + 2, 16);
        put_le16(lp16 + 4, 0x2104);
        put_le16(lp16 + 6, 0x0049);
        put_le16(lp16 + 8, 0x0001);
        put_le16(lp16 + 10, rec);
        len = build_meta_frame(pkt, 1, 0x60, 0x01, lp16, 16, NULL, 0);
        printf("=== M4: dhl_hub_meta FT_MISC_OP (0x49, op=1, rec=%u) ===\n", rec);
        hexdump("[tx] m4_misc", pkt, (uint32_t)len);
        send_ccb(pkt, (uint32_t)len);
        usleep(1200000);

        // M5: FT_Nvram_Read (0x16, lid=0xef10, rec=1)
        memset(lp16, 0, sizeof(lp16));
        put_le16(lp16 + 0, 1);
        put_le16(lp16 + 2, 16);
        put_le16(lp16 + 4, 0x2105);
        put_le16(lp16 + 6, 0x0016);
        put_le16(lp16 + 8, lid);
        put_le16(lp16 + 10, rec);
        len = build_meta_frame(pkt, 1, 0x60, 0x01, lp16, 16, NULL, 0);
        printf("=== M5: dhl_hub_meta FT_Nvram_Read (0x16, lid=0x%04x, rec=%u) ===\n", lid, rec);
        hexdump("[tx] m5_nvread", pkt, (uint32_t)len);
        send_ccb(pkt, (uint32_t)len);
        usleep(1500000);

        g_stop = 1;
        int urc = p_unregister();
        printf("meta done rx_count=%d unregister=%d\n", g_rx_count, urc);
        fflush(stdout);
        _exit(0);
    }

    if (strcmp(mode, "meta_wtest") == 0) {
        uint8_t pkt[1200];
        uint8_t lp16[16];
        uint8_t peer18[18];
        static const uint8_t imei_cur[10] = {0x68,0x48,0x97,0x60,0x26,0x39,0x01,0xf8,0x00,0x00};
        usleep(400000);

        // W1: FT_MISC_OP get_imei rec=2
        memset(lp16, 0, sizeof(lp16));
        put_le16(lp16 + 0, 1);
        put_le16(lp16 + 2, 16);
        put_le16(lp16 + 4, 0x2201);
        put_le16(lp16 + 6, 0x0049);
        put_le16(lp16 + 8, 0x0001);
        put_le16(lp16 + 10, 2);
        int len = build_meta_frame(pkt, 1, 0x60, 0x01, lp16, 16, NULL, 0);
        printf("=== W1: FT_MISC_OP get_imei (rec=2) ===\n");
        send_ccb(pkt, (uint32_t)len);
        usleep(1000000);

        // W2: FT_Nvram_Read 0xef10 rec=2
        put_le16(lp16 + 4, 0x2202);
        put_le16(lp16 + 6, 0x0016);
        put_le16(lp16 + 8, 0xef10);
        put_le16(lp16 + 10, 2);
        len = build_meta_frame(pkt, 1, 0x60, 0x01, lp16, 16, NULL, 0);
        printf("=== W2: FT_Nvram_Read (0xef10, rec=2) ===\n");
        send_ccb(pkt, (uint32_t)len);
        usleep(1000000);

        // W3: FT_Nvram_Read 0xef11 rec=1 (MetaSLA probe: should deny if SLA active)
        put_le16(lp16 + 4, 0x2203);
        put_le16(lp16 + 6, 0x0016);
        put_le16(lp16 + 8, 0xef11);
        put_le16(lp16 + 10, 1);
        len = build_meta_frame(pkt, 1, 0x60, 0x01, lp16, 16, NULL, 0);
        printf("=== W3: FT_Nvram_Read (0xef11, rec=1) SLA check ===\n");
        send_ccb(pkt, (uint32_t)len);
        usleep(1000000);

        // W4: Safe identical FT_Nvram_Write (0x18, 0xef10, rec=1, identical existing bytes!)
        put_le16(lp16 + 0, 1);
        put_le16(lp16 + 2, 12);
        put_le16(lp16 + 4, 0x2204);
        put_le16(lp16 + 6, 0x0018);
        put_le16(lp16 + 8, 0xef10);
        put_le16(lp16 + 10, 1);
        memset(peer18, 0, sizeof(peer18));
        put_le16(peer18 + 0, 10);
        put_le16(peer18 + 2, 1);
        memcpy(peer18 + 8, imei_cur, 10);
        len = build_meta_frame(pkt, 1, 0x60, 0x01, lp16, 12, peer18, 18);
        printf("=== W4: FT_Nvram_Write SAFE IDENTICAL (0xef10, rec=1) ===\n");
        hexdump("[tx] w4_nvwrite", pkt, (uint32_t)len);
        send_ccb(pkt, (uint32_t)len);
        usleep(2000000);

        g_stop = 1;
        int urc = p_unregister();
        printf("meta_wtest done rx_count=%d unregister=%d\n", g_rx_count, urc);
        fflush(stdout);
        _exit(0);
    }

    if (strcmp(mode, "meta_read") == 0) {
        usleep(300000);
        printf("=== meta_read: lid=0x%04x rec=%u ===\n", lid, rec);
        send_ft_nvram_read(0x2301, lid, rec);
        usleep(800000);
        if (lid == 0xef10) {
            send_ft_misc_get_imei(0x2302, rec);
            usleep(800000);
        }
        g_stop = 1;
        int urc = p_unregister();
        printf("meta_read done rx_count=%d unregister=%d\n", g_rx_count, urc);
        fflush(stdout);
        _exit(0);
    }

    if (strcmp(mode, "meta_write") == 0) {
        uint8_t raw[512];
        if (!hex_arg) {
            printf("meta_write requires --hex\n");
            p_unregister();
            return 6;
        }
        int nbytes = parse_hex_bytes(hex_arg, raw, sizeof(raw));
        if (nbytes <= 0) {
            printf("invalid --hex\n");
            p_unregister();
            return 6;
        }
        usleep(300000);
        printf("=== meta_write: lid=0x%04x rec=%u len=%d ===\n", lid, rec, nbytes);
        send_ft_nvram_write(0x2401, lid, rec, raw, (uint16_t)nbytes);
        usleep(1000000);
        send_ft_nvram_read(0x2402, lid, rec);
        usleep(1000000);
        g_stop = 1;
        int urc = p_unregister();
        printf("meta_write done rx_count=%d unregister=%d\n", g_rx_count, urc);
        fflush(stdout);
        _exit(0);
    }

    if (strcmp(mode, "meta_setimei") == 0) {
        char imei_buf[2][16];
        const char *args[2] = {imei1_arg, imei2_arg};
        int active[2] = {0, 0};
        for (int s = 0; s < 2; s++) {
            if (!args[s]) continue;
            if (strcmp(args[s], "rand") == 0) {
                if (gen_random_imei15(imei_buf[s]) != 0) {
                    printf("gen_random_imei15 failed\n");
                    p_unregister();
                    return 6;
                }
            } else {
                if (!is_valid_imei15(args[s])) {
                    printf("invalid Luhn 15-digit IMEI for slot %d: %s\n", s + 1, args[s]);
                    p_unregister();
                    return 6;
                }
                memcpy(imei_buf[s], args[s], 16);
            }
            active[s] = 1;
        }
        if (active[0] && active[1] && strcmp(imei_buf[0], imei_buf[1]) == 0) {
            if (gen_random_imei15(imei_buf[1]) != 0) {
                p_unregister();
                return 6;
            }
        }
        usleep(300000);
        printf("=== meta_setimei BEFORE ===\n");
        for (int s = 0; s < 2; s++) {
            send_ft_nvram_read((uint16_t)(0x2501 + s), 0xef10, (uint16_t)(s + 1));
            usleep(500000);
        }
        for (int s = 0; s < 2; s++) {
            if (!active[s]) continue;
            uint8_t bcd10[10];
            encode_imei_bcd10(imei_buf[s], bcd10);
            printf("=== meta_setimei WRITE rec=%d imei=%s (luhn=%d) ===\n",
                   s + 1, imei_buf[s], is_valid_imei15(imei_buf[s]));
            hexdump("[tx] bcd10", bcd10, 10);
            send_ft_nvram_write((uint16_t)(0x2510 + s), 0xef10, (uint16_t)(s + 1), bcd10, 10);
            usleep(800000);
        }
        printf("=== meta_setimei VERIFY AFTER ===\n");
        for (int s = 0; s < 2; s++) {
            send_ft_nvram_read((uint16_t)(0x2520 + s), 0xef10, (uint16_t)(s + 1));
            usleep(500000);
            send_ft_misc_get_imei((uint16_t)(0x2530 + s), (uint16_t)(s + 1));
            usleep(500000);
        }
        usleep(600000);
        g_stop = 1;
        int urc = p_unregister();
        printf("meta_setimei done rx_count=%d unregister=%d\n", g_rx_count, urc);
        fflush(stdout);
        _exit(0);
    }

    if (strcmp(mode, "diag") == 0) {
        uint8_t pkt[600];
        usleep(300000);
        put_le16(lp + 4, 0x1201);
        put_le16(lp + 6, 0x0008);
        // A: src=0x0f, dst=0x03dd, sap=0, msg_id=0 (muxed)
        int len = build_ft_frame_ex(pkt, 1, 0x000f, 0x03dd, 0x0000, 0x0000, lp, 12);
        printf("=== DIAG A: mux=1 src=0x0f dst=0x3dd sap=0 msg=0 ===\n");
        send_ccb(pkt, (uint32_t)len);
        usleep(1000000);
        // B: src=0x0f, dst=0x03dd, sap=0, msg_id=0 (nomux)
        put_le16(lp + 4, 0x1202);
        len = build_ft_frame_ex(pkt, 0, 0x000f, 0x03dd, 0x0000, 0x0000, lp, 12);
        printf("=== DIAG B: mux=0 src=0x0f dst=0x3dd sap=0 msg=0 ===\n");
        send_ccb(pkt, (uint32_t)len);
        usleep(1000000);
        // C: src=0x0f, dst=0x0011 (MOD_DHL), sap=0, msg_id=0 (muxed)
        put_le16(lp + 4, 0x1203);
        len = build_ft_frame_ex(pkt, 1, 0x000f, 0x0011, 0x0000, 0x0000, lp, 12);
        printf("=== DIAG C: mux=1 src=0x0f dst=0x0011 sap=0 msg=0 ===\n");
        send_ccb(pkt, (uint32_t)len);
        usleep(1000000);
        g_stop = 1;
        int urc = p_unregister();
        printf("diag done rx_count=%d unregister=%d\n", g_rx_count, urc);
        _exit(0);
    }

    if (strcmp(mode, "alive") == 0) {
        put_le16(lp + 6, 0x0008); // FT_TestAlive
    } else if (strcmp(mode, "nvram_read") == 0) {
        put_le16(lp + 6, 0x0016); // FT_NVRAM_READ
        put_le16(lp + 8, lid);
        put_le16(lp + 10, rec);
    } else if (strcmp(mode, "misc_imei") == 0) {
        put_le16(lp + 6, 0x0049); // FT_MISC_OP
        lp[8] = 1;                // case 1: get_imei_value
        put_le16(lp + 10, rec);
    } else {
        printf("unknown mode: %s\n", mode);
        g_stop = 1;
        p_unregister();
        return 5;
    }

    uint8_t pkt[600];
    int pkt_len = build_ft_frame(pkt, wrap_mux, msg_id, lp, 12);
    printf("mode=%s wrap_mux=%d msg_id=0x%04x lid=0x%04x rec=%u pkt_len=%d\n",
           mode, wrap_mux, msg_id, lid, rec, pkt_len);
    hexdump("[tx] frame", pkt, (uint32_t)pkt_len);
    send_ccb(pkt, (uint32_t)pkt_len);

    int slept = 0;
    while (slept < wait_ms) {
        usleep(100000);
        slept += 100;
    }

    g_stop = 1;
    int urc = p_unregister();
    printf("done rx_count=%d unregister=%d\n", g_rx_count, urc);
    fflush(stdout);
    _exit(0);
}
