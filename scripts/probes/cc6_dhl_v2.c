#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <time.h>

static uint8_t *g_raw_dhl = NULL;
static uint32_t g_raw_dhl_len = 0;
static int g_raw_dhl_fd = -1;

static void open_raw_dhl(void) {
    if (g_raw_dhl) return;
    int fd = open("/dev/ccci_raw_dhl", O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "[raw_dhl] open failed: %d (%s)\n", errno, strerror(errno));
        return;
    }
    uint32_t base_p = 0, len = 0;
    if (ioctl(fd, 0x80044330, &base_p) != 0 || ioctl(fd, 0x80044331, &len) != 0 || len == 0) {
        fprintf(stderr, "[raw_dhl] ioctl failed: %d (%s)\n", errno, strerror(errno));
        close(fd);
        return;
    }
    void *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        fprintf(stderr, "[raw_dhl] mmap failed: %d (%s)\n", errno, strerror(errno));
        close(fd);
        return;
    }
    g_raw_dhl = (uint8_t *)m;
    g_raw_dhl_len = len;
    g_raw_dhl_fd = fd;
    printf("[raw_dhl] mapped %p len=0x%x (phys=0x%x)\n", m, len, base_p);
}

typedef int (*fn_ccb_register_t)(int md_id, int user_id);
typedef int (*fn_ccb_unregister_t)(void);
typedef int (*fn_ccb_query_status_t)(void);
typedef int (*fn_ccb_get_config_t)(int md_id, int user_id, int buf_id, uint32_t out[5]);
typedef uint32_t *(*fn_ccb_write_alloc_t)(uint32_t buf_id);
typedef int (*fn_ccb_write_done_t)(uint32_t buf_id, uint32_t *ptr, uint32_t len);
typedef int (*fn_ccb_read_get_t)(uint32_t buf_id, void **out_buf, uint32_t *out_len);
typedef int (*fn_ccb_read_done_t)(uint32_t buf_id);

static fn_ccb_register_t p_register;
static fn_ccb_unregister_t p_unregister;
static fn_ccb_query_status_t p_query_status;
static fn_ccb_get_config_t p_get_config;
static fn_ccb_write_alloc_t p_write_alloc;
static fn_ccb_write_done_t p_write_done;
static fn_ccb_read_get_t p_read_get;
static fn_ccb_read_done_t p_read_done;

static uint16_t get_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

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

static void hexdump(const char *tag, const uint8_t *buf, uint32_t len) {
    for (uint32_t i = 0; i < len; i += 16) {
        printf("%s%04x: ", tag, i);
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
}

static int hex2bytes(const char *s, uint8_t *out, uint32_t max_out) {
    size_t slen = strlen(s);
    if (slen % 2 != 0 || slen / 2 > max_out) return -1;
    for (size_t i = 0; i < slen / 2; i++) {
        unsigned int v = 0;
        if (sscanf(s + 2 * i, "%2x", &v) != 1) return -1;
        out[i] = (uint8_t)v;
    }
    return (int)(slen / 2);
}

static int load_ccci(void) {
    void *h = dlopen("/vendor/lib64/libccci_util.so", RTLD_NOW);
    if (!h) {
        fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return -1;
    }
    p_register = (fn_ccb_register_t)dlsym(h, "ccci_ccb_register");
    p_unregister = (fn_ccb_unregister_t)dlsym(h, "ccci_ccb_unregister");
    p_query_status = (fn_ccb_query_status_t)dlsym(h, "ccci_ccb_query_status");
    p_get_config = (fn_ccb_get_config_t)dlsym(h, "ccci_ccb_get_config");
    p_write_alloc = (fn_ccb_write_alloc_t)dlsym(h, "ccci_ccb_write_alloc");
    p_write_done = (fn_ccb_write_done_t)dlsym(h, "ccci_ccb_write_done");
    p_read_get = (fn_ccb_read_get_t)dlsym(h, "ccci_ccb_read_get");
    p_read_done = (fn_ccb_read_done_t)dlsym(h, "ccci_ccb_read_done");
    if (!p_register || !p_unregister || !p_query_status || !p_get_config ||
        !p_write_alloc || !p_write_done || !p_read_get || !p_read_done) {
        fprintf(stderr, "missing dlsym\n");
        return -1;
    }
    return 0;
}

static void safe_smem_copy(void *dst, const void *src, uint32_t len) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < len; i++) {
        d[i] = s[i];
        __asm__ volatile("" ::: "memory");
    }
}

static int open_ccb(int uid, int *nbufs_out) {
    int r = p_register(0, uid);
    printf("[ccb] register(0, 0x%02x) -> %d (errno=%d %s)\n", uid, r, errno, strerror(errno));
    if (r < 0) return -1;
    int st = -1;
    for (int i = 0; i < 20; i++) {
        st = p_query_status();
        if (st == 0) break;
        usleep(50000);
    }
    printf("[ccb] query_status -> %d\n", st);
    int nbufs = (r > 0) ? r : 1;
    for (int b = 0; b < 24; b++) {
        uint32_t cfg[5] = {0};
        int gc = p_get_config(0, uid, b, cfg);
        if (gc == 0) {
            printf("  cfg[uid=0x%02x, buf=%2d]: [0]=%u dl_pg=%u ul_pg=%u dl_tot=%u ul_tot=%u\n",
                   uid, b, cfg[0], cfg[1], cfg[2], cfg[3], cfg[4]);
            if (b + 1 > nbufs) nbufs = b + 1;
        }
    }
    if (nbufs_out) *nbufs_out = nbufs;
    return (st == 0) ? 0 : -1;
}

// Build: [optional 16B ups_mux] + [8B sync] + [4B w] + [legacy: 4B hdr + payload + 4B tail]
static uint32_t build_legacy_pkt(uint8_t *out, uint8_t cmd, uint8_t seq,
                                 const uint8_t *pay, uint32_t pay_len, int wrap_mux) {
    uint32_t legacy_len = 4U + pay_len + 4U;
    uint32_t inner_len = 8U + 4U + legacy_len;
    uint32_t pos = 0;

    if (wrap_mux) {
        uint32_t magic = 0x10efcaacU;
        uint32_t flags = 0x10U | (((uint32_t)seq) << 8);
        put_le32(out + 0, magic);
        put_le32(out + 4, inner_len);
        put_le32(out + 8, flags);
        put_le32(out + 12, magic ^ inner_len ^ flags);
        pos += 16;
    }

    static const uint8_t sync8[8] = {0x17, 0x08, 0x00, 0x00, 0xac, 0xdb, 0xcf, 0xe5};
    memcpy(out + pos, sync8, 8);
    pos += 8;

    uint32_t w = ((4U + legacy_len) << 8) | 0x06U;
    put_le32(out + pos, w);
    pos += 4;

    uint8_t *lp = out + pos;
    lp[0] = 0x55;
    lp[1] = cmd;
    lp[2] = seq;
    lp[3] = (uint8_t)(lp[0] ^ lp[1] ^ lp[2]);
    if (pay_len && pay) memcpy(lp + 4, pay, pay_len);

    uint16_t sum = 0;
    for (uint32_t i = 0; i < 4U + pay_len; i++) {
        sum = (uint16_t)(sum + lp[i]);
    }
    lp[4U + pay_len + 0] = 0xbd;
    lp[4U + pay_len + 1] = 0xdb;
    put_le16(lp + 4U + pay_len + 2, sum);
    return pos + legacy_len;
}

static int send_ccb_pkt(int buf_id, const uint8_t *pkt, uint32_t len) {
    uint32_t *uptr = NULL;
    printf("[tx] calling write_alloc(%d)...\n", buf_id);
    for (int i = 0; i < 20; i++) {
        uptr = p_write_alloc((uint32_t)buf_id);
        if (uptr) break;
        usleep(10000);
    }
    printf("[tx] write_alloc(%d) -> %p\n", buf_id, (void *)uptr);
    if (!uptr) {
        fprintf(stderr, "[tx] write_alloc(%d) failed!\n", buf_id);
        return -1;
    }
    safe_smem_copy(uptr, pkt, len);
    int r = p_write_done((uint32_t)buf_id, uptr, len);
    printf("[tx] buf=%d len=%u write_done -> %d\n", buf_id, len, r);
    return r;
}

static int g_found_reply = 0;
static uint8_t g_last_read[4096];
static uint32_t g_last_read_len = 0;
static uint8_t g_seq = 1;

static void inspect_dl_buf(int buf_id, const uint8_t *buf, uint32_t len, uint32_t expect_va, int verbose) {
    if (len == 0) return;
    // Scan for type=0x15 primitive frames: [w:4][h:4 where h[2]==0xf8 && (h[0]^0xf8)==h[3]][24B prim_hdr][lp][peer]
    // Notice in _dhl_print_primitive_impl, frame len = (w >> 8).
    uint32_t off = 0;
    int shown_hdr = 0;
    while (off + 8 <= len) {
        uint8_t b0 = buf[off];
        if (b0 == 0x20 && off + 4 <= len && buf[off + 1] == 0x03) {
            uint16_t plen = get_le16(buf + off + 2);
            if (off + 4U + plen <= len) {
                if (verbose) {
                    printf("[dl buf=%d] trace2003 off=%u len=%u\n", buf_id, off, plen);
                }
                off += 4U + plen;
                // Check optional 4-byte suffix alignment observed in trace stream
                continue;
            }
        }
        if (b0 == 0x15 && off + 8 <= len) {
            uint32_t w = get_le32(buf + off);
            uint32_t tlen = w >> 8;
            const uint8_t *h4 = buf + off + 4;
            if (tlen >= 0x20 && off + tlen <= len && h4[2] == 0xf8 && ((h4[0] ^ 0xf8U) == h4[3])) {
                const uint8_t *pr = buf + off + 8;
                uint16_t src = get_le16(pr + 0);
                uint16_t dst = get_le16(pr + 2);
                uint16_t sap = get_le16(pr + 4);
                uint16_t msg_id = get_le16(pr + 6);
                uint32_t lp_len = get_le32(pr + 8);
                uint32_t peer_len = get_le32(pr + 12);
                if (msg_id == 0x1fd2 || msg_id == 0x1fff || verbose) {
                    printf("[dl buf=%d prim@0x%x] src=0x%x dst=0x%x sap=0x%x msg_id=0x%04x lp=%u peer=%u tlen=%u\n",
                           buf_id, off, src, dst, sap, msg_id, lp_len, peer_len, tlen);
                }
                if (0x20U + lp_len + peer_len <= tlen) {
                    const uint8_t *lp = buf + off + 0x20;
                    const uint8_t *peer = lp + lp_len;
                    if (msg_id == 0x1fd2 && lp_len >= 12) {
                        uint32_t rva = get_le32(lp + 4);
                        uint32_t rlen = get_le32(lp + 8);
                        printf("  [MEM_READ_CNF] va=0x%08x rlen=%u peer_len=%u (expect=0x%08x)\n",
                               rva, rlen, peer_len, expect_va);
                        if (verbose || expect_va == 0) hexdump("    DATA ", peer, peer_len);
                        if (rva == expect_va) {
                            uint32_t cp = (peer_len < sizeof(g_last_read)) ? peer_len : (uint32_t)sizeof(g_last_read);
                            memcpy(g_last_read, peer, cp);
                            g_last_read_len = cp;
                            g_found_reply = 1;
                        }
                    } else if (msg_id == 0x1fff) {
                        printf("  [LOOPBACK_CNF]\n");
                        hexdump("    LP   ", lp, lp_len);
                    } else if (verbose && (msg_id < 0x100 || (msg_id >= 0x1f00 && msg_id <= 0x2000))) {
                        hexdump("    PRIM ", pr, (tlen - 8 < 64) ? (tlen - 8) : 64);
                    }
                }
                off += tlen;
                continue;
            }
        }
        // Fallback: print first 128B if non-trace chunk starts cleanly
        if (!shown_hdr && (verbose || (b0 != 0x20))) {
            shown_hdr = 1;
            if (verbose) {
                printf("[dl buf=%d raw off=0x%x total=%u]\n", buf_id, off, len);
                hexdump("  ", buf + off, (len - off > 128) ? 128 : (len - off));
            }
        }
        // Also scan forward for pattern 0xf8 followed by msg_id 0x1fd2 or 0x1fff!
        off++;
    }
    // Safety net: brute scan for 0xf8 xx followed closely by d2 1f / ff 1f
    for (uint32_t i = 0; i + 16 <= len; i++) {
        if (buf[i] == 0x15 && buf[i + 6] == 0xf8 && ((buf[i + 4] ^ 0xf8U) == buf[i + 7])) {
            uint16_t mid = get_le16(buf + i + 14);
            if ((mid == 0x1fd2 || mid == 0x1fff) && i > 0) {
                uint32_t tlen = get_le32(buf + i) >> 8;
                printf("  [SCAN-HIT@0x%x] msg_id=0x%04x tlen=%u\n", i, mid, tlen);
                uint32_t dumpn = (i + tlen <= len) ? tlen : (len - i);
                if (dumpn > 256) dumpn = 256;
                hexdump("    HIT ", buf + i, dumpn);
            }
        }
    }
}

static uint8_t g_dl_tmp[524288];
static uint8_t g_raw_chunk[2097152];

static void decode_ccb_raw_desc(int buf_id, const uint8_t *desc, uint32_t expect_va, int verbose) {
    uint32_t cnt = get_le32(desc + 0);
    uint32_t hdr_tot = get_le32(desc + 0x44);
    uint32_t mux_magic = get_le32(desc + 0x4c);
    uint32_t mux_len = get_le32(desc + 0x50);
    printf("[raw-desc buf=%d] cnt=%u hdr_tot=0x%x mux=0x%08x mux_len=%u\n",
           buf_id, cnt, hdr_tot, mux_magic, mux_len);
    if (cnt > 8) {
        hexdump("  DESC ", desc, 0xcc);
        return;
    }
    uint32_t total = 0;
    for (uint32_t k = 0; k < cnt; k++) {
        uint32_t off = get_le32(desc + 4 + k * 4);
        uint32_t slen = get_le32(desc + 36 + k * 4);
        if (verbose) {
            printf("  seg[%u]: shm_off=0x%x len=%u\n", k, off, slen);
        }
        if (g_raw_dhl && off + slen <= g_raw_dhl_len && total + slen <= sizeof(g_raw_chunk)) {
            safe_smem_copy(g_raw_chunk + total, g_raw_dhl + off, slen);
            total += slen;
        }
    }
    if (total > 0) {
        if (verbose) printf("[raw-desc] extracted %u bytes from /dev/ccci_raw_dhl\n", total);
        inspect_dl_buf(buf_id, g_raw_chunk, total, expect_va, verbose);
    }
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static int drain_once(int nbufs, uint32_t expect_va, int inspect_pkts, int verbose, int *rx_pkts) {
    int got = 0;
    for (int b = 0; b < nbufs; b++) {
        for (int burst = 0; burst < 64; burst++) {
            void *ptr = NULL;
            uint32_t rlen = 0;
            int gr = p_read_get((uint32_t)b, &ptr, &rlen);
            if (!(gr == 0 && ptr && rlen > 0)) break;
            got = 1;
            (*rx_pkts)++;
            if (inspect_pkts) {
                uint32_t clen = (rlen < sizeof(g_dl_tmp)) ? rlen : (uint32_t)sizeof(g_dl_tmp);
                safe_smem_copy(g_dl_tmp, ptr, clen);
                if (verbose) {
                    printf("[rx buf=%d pkt#%d len=%u]\n", b, *rx_pkts, rlen);
                }
                if (clen == 0xcc && ((g_dl_tmp[0x4c] == 0xac && g_dl_tmp[0x4d] == 0xca &&
                    g_dl_tmp[0x4e] == 0xef && g_dl_tmp[0x4f] == 0x10) || b == 2 || b == 3 || b == 4)) {
                    decode_ccb_raw_desc(b, g_dl_tmp, expect_va, verbose);
                } else {
                    inspect_dl_buf(b, g_dl_tmp, clen, expect_va, verbose);
                }
            }
            p_read_done((uint32_t)b);
            if (expect_va && g_found_reply) return got;
        }
    }
    return got;
}

static void pre_drain(int nbufs, int max_ms, int verbose) {
    if (max_ms <= 0) return;
    uint64_t t0 = now_ms();
    int rx_pkts = 0;
    int empty_streak = 0;
    while (now_ms() - t0 < (uint64_t)max_ms) {
        int got = drain_once(nbufs, 0, 0, verbose, &rx_pkts);
        if (got) {
            empty_streak = 0;
            if (rx_pkts >= 4096) break;
        } else {
            empty_streak++;
            if (empty_streak >= 3) break;
            usleep(4000);
        }
    }
    if (verbose || rx_pkts > 0) {
        printf("[pre_drain] cleared %d pkts in %llums\n", rx_pkts, (unsigned long long)(now_ms() - t0));
    }
}

static void drain_all(int nbufs, int ms, uint32_t expect_va, int verbose) {
    g_found_reply = 0;
    g_last_read_len = 0;
    uint64_t t0 = now_ms();
    int rx_pkts = 0;
    while (now_ms() - t0 < (uint64_t)ms) {
        int got = drain_once(nbufs, expect_va, 1, verbose, &rx_pkts);
        if (expect_va && g_found_reply) break;
        if (!got) usleep(2000);
    }
    printf("[drain] finished %llums (budget %d ms), rx_pkts=%d\n",
           (unsigned long long)(now_ms() - t0), ms, rx_pkts);
}

static int do_write_bytes(int buf_id, int wrap_mux, uint32_t va, const uint8_t *data, uint32_t dlen) {
    uint8_t pkt[4600], pay[4104];
    if (dlen == 0 || dlen >= 0x1000) return -1;
    put_le32(pay + 0, va);
    put_le32(pay + 4, dlen);
    memcpy(pay + 8, data, dlen);
    uint32_t plen = build_legacy_pkt(pkt, 0x18, g_seq++, pay, 8 + dlen, wrap_mux);
    if (g_seq == 0) g_seq = 1;
    return send_ccb_pkt(buf_id, pkt, plen);
}

static void print_hex_line(const char *tag, uint32_t va, const uint8_t *buf, uint32_t len) {
    printf("%s VA=0x%08x LEN=%u HEX=", tag, va, len);
    for (uint32_t i = 0; i < len; i++) printf("%02x", buf[i]);
    printf("\n");
}

static int do_read_exact(int buf_id, int nbufs, uint32_t va, uint32_t len, uint8_t width,
                         int wrap_mux, int ms, int verbose, uint8_t *out) {
    if (len == 0 || len > 1024) {
        fprintf(stderr, "[read_exact] unsupported len=%u\n", len);
        return -1;
    }
    uint8_t pkt[256];
    uint8_t pay[20];
    memset(pay, 0, sizeof(pay));
    pay[0] = g_seq++;
    if (g_seq == 0) g_seq = 1;
    pay[1] = 0;
    put_le16(pay + 2, 0x0400);
    put_le32(pay + 4, va);
    put_le32(pay + 8, len);
    put_le32(pay + 12, 0);
    pay[16] = width;
    uint32_t plen = build_legacy_pkt(pkt, 0x15, g_seq++, pay, 20, wrap_mux);
    if (g_seq == 0) g_seq = 1;
    if (send_ccb_pkt(buf_id, pkt, plen) < 0) return -1;
    drain_all(nbufs, ms, va, verbose);
    if (!g_found_reply || g_last_read_len != len) {
        fprintf(stderr, "[read_exact] va=0x%08x failed: found=%d got=%u want=%u\n",
                va, g_found_reply, g_last_read_len, len);
        return -1;
    }
    if (out) memcpy(out, g_last_read, len);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <config|ping|read|write|sync-nvram> [--uid 0x39] [--buf 0] [--nomux] [--va 0x...] [--len N] [--width 4] [--hex HEX] [--file PATH] [--ms 1500] [-v]\n", argv[0]);
        return 1;
    }
    const char *mode = argv[1];
    int uid = 0x39;
    int buf_id = 0;
    int wrap_mux = 1;
    uint32_t va = 0x28475a98U;
    uint32_t rlen = 4;
    uint8_t width = 4;
    const char *hex_str = NULL;
    const char *file_path = NULL;
    int ms = 1500;
    int predrain_ms = 1200;
    const char *batch_spec = NULL;
    int verbose = 0;

    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--uid") && i + 1 < argc) uid = (int)strtol(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--buf") && i + 1 < argc) buf_id = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--nomux")) wrap_mux = 0;
        else if (!strcmp(argv[i], "--va") && i + 1 < argc) va = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--len") && i + 1 < argc) rlen = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--width") && i + 1 < argc) width = (uint8_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--hex") && i + 1 < argc) hex_str = argv[++i];
        else if (!strcmp(argv[i], "--file") && i + 1 < argc) file_path = argv[++i];
        else if (!strcmp(argv[i], "--ms") && i + 1 < argc) ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--predrain") && i + 1 < argc) predrain_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--batch") && i + 1 < argc) batch_spec = argv[++i];
        else if (!strcmp(argv[i], "--count") && i + 1 < argc) rlen = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "-v")) verbose = 1;
    }

    if (load_ccci() < 0) return 2;

    if (!strcmp(mode, "config")) {
        int nb = 0;
        if (open_ccb(uid, &nb) == 0) {
            drain_all(nb, 400, 0, verbose);
            p_unregister();
        }
        if (uid == 0x39) {
            if (open_ccb(0x3b, &nb) == 0) {
                drain_all(nb, 200, 0, verbose);
                p_unregister();
            }
        }
        return 0;
    }

    int nbufs = 0;
    open_raw_dhl();
    if (open_ccb(uid, &nbufs) < 0) return 3;

    uint8_t pkt[4600];
    uint32_t plen = 0;
    uint32_t expect_va = 0;

    pre_drain(nbufs, predrain_ms, verbose);
    int rc = 0;
    if (!strcmp(mode, "batch")) {
        if (!batch_spec) {
            fprintf(stderr, "batch needs --batch va1:len1,va2:len2,...\n");
            p_unregister();
            return 4;
        }
        char *copy = strdup(batch_spec);
        char *tok = strtok(copy, ",");
        uint8_t out[1024];
        while (tok) {
            uint32_t bva = 0, blen = 0;
            if (sscanf(tok, "%i:%u", &bva, &blen) == 2 && blen > 0 && blen <= sizeof(out)) {
                if (do_read_exact(buf_id, nbufs, bva, blen, width, wrap_mux, ms, verbose, out) == 0) {
                    printf("OK VA=0x%08x LEN=%u HEX=", bva, blen);
                    for (uint32_t k = 0; k < blen; k++) printf("%02x", out[k]);
                    printf("\n");
                } else {
                    printf("FAIL VA=0x%08x LEN=%u\n", bva, blen);
                    rc = 5;
                }
            } else {
                fprintf(stderr, "bad batch item: %s\n", tok);
                rc = 4;
            }
            tok = strtok(NULL, ",");
        }
        free(copy);
    } else if (!strcmp(mode, "bench-read")) {
        uint32_t count = (rlen > 0 && rlen <= 500) ? rlen : 20;
        uint8_t out[64];
        uint64_t sum = 0, mn = 999999ULL, mx = 0;
        uint32_t ok = 0;
        for (uint32_t c = 0; c < count; c++) {
            uint64_t t1 = now_ms();
            int r = do_read_exact(buf_id, nbufs, va, 16, width, wrap_mux, ms, 0, out);
            uint64_t dt = now_ms() - t1;
            if (r == 0) {
                ok++;
                sum += dt;
                if (dt < mn) mn = dt;
                if (dt > mx) mx = dt;
            }
        }
        printf("[bench-read] va=0x%08x ok=%u/%u min=%llums avg=%.1fms max=%llums\n",
               va, ok, count, (unsigned long long)mn, ok ? (double)sum / ok : -1.0, (unsigned long long)mx);
    } else if (!strcmp(mode, "test-vectors")) {
        uint8_t b0[16], r63[32], r6b[48], r69[48];
        printf("=== TEST 1: Vector A (0x256c0d8d TTI_BOUNDARY_DELAY_NONPRACH) ===\n");
        if (do_read_exact(buf_id, nbufs, 0x256c0d88U, 16, 4, wrap_mux, ms, 0, b0) == 0)
            print_hex_line("[A-before]", 0x256c0d88U, b0, 16);
        uint8_t val = 0x14; // +2.0 us (20 * 0.1 us)
        uint64_t tw0 = now_ms();
        do_write_bytes(buf_id, wrap_mux, 0x256c0d8dU, &val, 1);
        uint64_t tw1 = now_ms();
        usleep(120000);
        if (do_read_exact(buf_id, nbufs, 0x256c0d88U, 16, 4, wrap_mux, ms, 0, b0) == 0)
            print_hex_line("[A-after120ms]", 0x256c0d88U, b0, 16);
        if (do_read_exact(buf_id, nbufs, 0x256c63a4U, 32, 4, wrap_mux, ms, 0, r63) == 0)
            print_hex_line("[A-TXHW-63a4]", 0x256c63a4U, r63, 32);
        if (do_read_exact(buf_id, nbufs, 0x256c69e8U, 48, 4, wrap_mux, ms, 0, r69) == 0)
            print_hex_line("[A-hist-69e8]", 0x256c69e8U, r69, 48);
        uint8_t zero = 0x00;
        do_write_bytes(buf_id, wrap_mux, 0x256c0d8dU, &zero, 1);
        usleep(20000);
        if (do_read_exact(buf_id, nbufs, 0x256c0d88U, 16, 4, wrap_mux, ms, 0, b0) == 0)
            print_hex_line("[A-restored]", 0x256c0d88U, b0, 16);
        printf("[A-write-submit-ms]=%llu\n", (unsigned long long)(tw1 - tw0));

        printf("=== TEST 2: Vector C (0x256c6b3c TA_acc -0x20 = +0.52us slew) ===\n");
        if (do_read_exact(buf_id, nbufs, 0x256c6b34U, 48, 4, wrap_mux, ms, 0, r6b) == 0 &&
            do_read_exact(buf_id, nbufs, 0x256c69e8U, 48, 4, wrap_mux, ms, 0, r69) == 0) {
            uint32_t old_ta = get_le32(r6b + 8);
            print_hex_line("[C-before-6b34]", 0x256c6b34U, r6b, 48);
            print_hex_line("[C-before-69e8]", 0x256c69e8U, r69, 48);
            uint32_t new_ta = (old_ta >= 0x20U) ? (old_ta - 0x20U) : (old_ta + 0x20U);
            uint8_t wbuf[4];
            put_le32(wbuf, new_ta);
            printf("[C-write] old_ta=0x%x -> new_ta=0x%x\n", old_ta, new_ta);
            do_write_bytes(buf_id, wrap_mux, 0x256c6b3cU, wbuf, 4);
            int waits[4] = {0, 80000, 200000, 350000};
            for (int k = 0; k < 4; k++) {
                if (waits[k]) usleep((useconds_t)waits[k]);
                if (do_read_exact(buf_id, nbufs, 0x256c6b34U, 16, 4, wrap_mux, ms, 0, r6b) == 0)
                    print_hex_line("[C-sample-6b34]", 0x256c6b34U, r6b, 16);
                if (do_read_exact(buf_id, nbufs, 0x256c69e8U, 48, 4, wrap_mux, ms, 0, r69) == 0)
                    print_hex_line("[C-sample-69e8]", 0x256c69e8U, r69, 48);
            }
            put_le32(wbuf, old_ta);
            do_write_bytes(buf_id, wrap_mux, 0x256c6b3cU, wbuf, 4);
            usleep(60000);
            if (do_read_exact(buf_id, nbufs, 0x256c6b34U, 16, 4, wrap_mux, ms, 0, r6b) == 0)
                print_hex_line("[C-restored-6b34]", 0x256c6b34U, r6b, 16);
        } else {
            printf("[C-ERR] failed baseline read\n");
            rc = 5;
        }
    } else if (!strcmp(mode, "ping")) {
        uint8_t pay[8] = {0x11, 0x22, 0x33, 0x44, 0x00, 0x00, 0x00, 0x00};
        plen = build_legacy_pkt(pkt, 0x30, 1, pay, 8, wrap_mux);
        hexdump("[tx-ping] ", pkt, plen);
        send_ccb_pkt(buf_id, pkt, plen);
        drain_all(nbufs, ms, 0, verbose);
    } else if (!strcmp(mode, "connect")) {
        uint8_t pay[4] = {0, 0, 0, 0};
        plen = build_legacy_pkt(pkt, 0x2e, 1, pay, 4, wrap_mux);
        hexdump("[tx-conn] ", pkt, plen);
        send_ccb_pkt(buf_id, pkt, plen);
        drain_all(nbufs, ms, 0, verbose);
    } else if (!strcmp(mode, "read")) {
        uint8_t pay[20];
        memset(pay, 0, sizeof(pay));
        pay[0] = 0x22;                 // seq
        pay[1] = 0;
        put_le16(pay + 2, 0x0400);     // max chunk
        put_le32(pay + 4, va);         // target VA
        put_le32(pay + 8, rlen);       // total bytes
        put_le32(pay + 12, 0);         // mode = 0
        pay[16] = width;               // access width (4/2/1)
        expect_va = va;
        plen = build_legacy_pkt(pkt, 0x15, 2, pay, 20, wrap_mux);
        hexdump("[tx-read] ", pkt, plen);
        send_ccb_pkt(buf_id, pkt, plen);
        drain_all(nbufs, ms, expect_va, verbose);
        if (g_found_reply) hexdump("    DATA ", g_last_read, g_last_read_len);
        else rc = 5;
    } else if (!strcmp(mode, "write")) {
        if (!hex_str && !file_path) {
            fprintf(stderr, "write needs --hex or --file\n");
            p_unregister();
            return 4;
        }
        uint8_t pay[4104];
        int dlen = -1;
        if (file_path) {
            FILE *fp = fopen(file_path, "rb");
            if (!fp) {
                fprintf(stderr, "fopen %s failed: %d (%s)\n", file_path, errno, strerror(errno));
                p_unregister();
                return 4;
            }
            dlen = (int)fread(pay + 8, 1, 4095, fp);
            fclose(fp);
        } else {
            dlen = hex2bytes(hex_str, pay + 8, 4095);
        }
        if (dlen <= 0 || dlen >= 0x1000) {
            fprintf(stderr, "bad write len=%d\n", dlen);
            p_unregister();
            return 4;
        }
        put_le32(pay + 0, va);
        put_le32(pay + 4, (uint32_t)dlen);
        plen = build_legacy_pkt(pkt, 0x18, 3, pay, (uint32_t)(8 + dlen), wrap_mux);
        hexdump("[tx-write] ", pkt, plen > 64 ? 64 : plen);
        send_ccb_pkt(buf_id, pkt, plen);
        drain_all(nbufs, ms, 0, verbose);
    } else if (!strcmp(mode, "sync-nvram")) {
        if (!file_path) {
            fprintf(stderr, "sync-nvram needs --file <LD0B_001>\n");
            p_unregister();
            return 4;
        }
        uint8_t fbuf[1024];
        FILE *fp = fopen(file_path, "rb");
        if (!fp) {
            fprintf(stderr, "fopen %s failed: %d (%s)\n", file_path, errno, strerror(errno));
            p_unregister();
            return 4;
        }
        size_t flen = fread(fbuf, 1, sizeof(fbuf), fp);
        fclose(fp);
        if (flen != 384 || memcmp(fbuf, "LDI\0", 4) != 0) {
            fprintf(stderr, "[sync-nvram] unexpected file len=%zu or missing LDI magic\n", flen);
            p_unregister();
            return 4;
        }
        uint8_t tmp[16];
        if (do_read_exact(buf_id, nbufs, 0x28475a98U, 4, 4, wrap_mux, ms, verbose, tmp) < 0) {
            p_unregister();
            return 5;
        }
        uint32_t cache_base = get_le32(tmp);
        if (cache_base < 0x40000000U || cache_base >= 0x80000000U) {
            fprintf(stderr, "[sync-nvram] bad cache_base=0x%08x\n", cache_base);
            p_unregister();
            return 6;
        }
        if (do_read_exact(buf_id, nbufs, cache_base + 0x18U, 4, 4, wrap_mux, ms, verbose, tmp) < 0) {
            p_unregister();
            return 5;
        }
        uint32_t data_off = get_le32(tmp);
        if (data_off > 0x200000U) {
            fprintf(stderr, "[sync-nvram] bad data_off=0x%08x\n", data_off);
            p_unregister();
            return 6;
        }
        uint32_t ef10_va = cache_base + data_off + 0x376100U;
        if (do_read_exact(buf_id, nbufs, ef10_va, 16, 4, wrap_mux, ms, verbose, tmp) < 0) {
            p_unregister();
            return 5;
        }
        if (memcmp(tmp, "LDI\0", 4) != 0) {
            fprintf(stderr, "[sync-nvram] target VA 0x%08x lacks LDI magic (got %02x %02x %02x %02x)\n",
                    ef10_va, tmp[0], tmp[1], tmp[2], tmp[3]);
            p_unregister();
            return 7;
        }
        printf("[sync-nvram] resolved base=0x%08x data_off=0x%x -> ef10_va=0x%08x (LDI magic OK)\n",
               cache_base, data_off, ef10_va);
        uint8_t pay[8 + 1024];
        put_le32(pay + 0, ef10_va);
        put_le32(pay + 4, (uint32_t)flen);
        memcpy(pay + 8, fbuf, flen);
        plen = build_legacy_pkt(pkt, 0x18, g_seq++, pay, (uint32_t)(8 + flen), wrap_mux);
        if (send_ccb_pkt(buf_id, pkt, plen) < 0) {
            p_unregister();
            return 8;
        }
        drain_all(nbufs, 250, 0, verbose);
        uint8_t verify[1024];
        if (do_read_exact(buf_id, nbufs, ef10_va, (uint32_t)flen, 4, wrap_mux, ms, verbose, verify) < 0) {
            p_unregister();
            return 9;
        }
        if (memcmp(verify, fbuf, flen) != 0) {
            fprintf(stderr, "[sync-nvram] VERIFY MISMATCH at 0x%08x!\n", ef10_va);
            p_unregister();
            return 10;
        }
        printf("[sync-nvram] VERIFIED exact %zuB match at 0x%08x\n", flen, ef10_va);
    } else if (!strcmp(mode, "test-cclist")) {
        /* Safe empirical test of EL1_TXDFE_CCList[0] (+0x34/+0x38/+0x48) + 0x256c3954[0]
         * Disassembly guard: Dfe_Rt_On_Ctrl & Get_DFE_Timing use unsigned SRL >>3 / >>1,
         * so +0x34/+0x38/+0x48 and 0x256c3954[0] must remain strictly > 0.
         */
        uint8_t warmup[16];
        if (do_read_exact(buf_id, nbufs, 0x256c3954U, 16, 4, wrap_mux, ms > 2500 ? ms : 2500, 0, warmup) != 0) {
            printf("[warmup] retrying read 0x256c3954...\n");
            if (do_read_exact(buf_id, nbufs, 0x256c3954U, 16, 4, wrap_mux, 2500, 0, warmup) != 0) {
                fprintf(stderr, "[cclist] warmup failed\n");
                p_unregister();
                return 5;
            }
        }

        uint8_t orig_cc0[112], orig_nrt[16], snap38[64], snap69[64], snap6b[48], snap63[48], snapae[24];
        if (do_read_exact(buf_id, nbufs, 0x256c0d98U, 112, 4, wrap_mux, ms, 0, orig_cc0) != 0 ||
            do_read_exact(buf_id, nbufs, 0x256c3954U, 16, 4, wrap_mux, ms, 0, orig_nrt) != 0 ||
            do_read_exact(buf_id, nbufs, 0x256c3890U, 64, 4, wrap_mux, ms, 0, snap38) != 0 ||
            do_read_exact(buf_id, nbufs, 0x256c69e8U, 64, 4, wrap_mux, ms, 0, snap69) != 0 ||
            do_read_exact(buf_id, nbufs, 0x256c6b34U, 48, 4, wrap_mux, ms, 0, snap6b) != 0 ||
            do_read_exact(buf_id, nbufs, 0x256c63a4U, 48, 4, wrap_mux, ms, 0, snap63) != 0 ||
            do_read_exact(buf_id, nbufs, 0x268ae560U, 24, 4, wrap_mux, ms, 0, snapae) != 0) {
            fprintf(stderr, "[cclist] baseline read failed\n");
            p_unregister();
            return 5;
        }

        uint32_t orig_34 = get_le32(orig_cc0 + 0x34);
        uint32_t orig_38 = get_le32(orig_cc0 + 0x38);
        uint32_t orig_48 = get_le32(orig_cc0 + 0x48);
        uint32_t orig_nrt0 = get_le32(orig_nrt + 0);
        uint32_t orig_nrt1 = get_le32(orig_nrt + 4);
        printf("=== BASELINE ===\n");
        print_hex_line("[base-cc0+0x34..0x4f]", 0x256c0dccU, orig_cc0 + 0x34, 28);
        print_hex_line("[base-cc0+0x50..0x67]", 0x256c0de8U, orig_cc0 + 0x50, 24);
        print_hex_line("[base-nrt-3954]", 0x256c3954U, orig_nrt, 16);
        print_hex_line("[base-3890]", 0x256c3890U, snap38, 64);
        print_hex_line("[base-69e8]", 0x256c69e8U, snap69, 64);
        print_hex_line("[base-6b34]", 0x256c6b34U, snap6b, 48);
        print_hex_line("[base-63a4]", 0x256c63a4U, snap63, 48);
        print_hex_line("[base-ae560]", 0x268ae560U, snapae, 24);
        printf("[base-decoded] +0x34=%u +0x38=%u +0x48=%u nrt[0]=%u nrt[1]=%u 69fc_diff=%u TA_acc=0x%x\n",
               orig_34, orig_38, orig_48, orig_nrt0, orig_nrt1,
               get_le32(snap69 + 0x18) - get_le32(snap69 + 0x14), get_le32(snap6b + 8));

        if (orig_34 < 500 || orig_38 < 500 || orig_48 < 200 || orig_nrt0 < 70 ||
            orig_34 > 5000 || orig_38 > 5000 || orig_48 > 10000 || orig_nrt0 > 1000) {
            fprintf(stderr, "[cclist] unexpected baseline values, refusing write\n");
            p_unregister();
            return 6;
        }

        const char *spec = batch_spec ? batch_spec : "-74:-74,0:0,123:123,0:0,-61:0,0:0,0:-61";
        char *sc = strdup(spec);
        char *sp = NULL;
        uint8_t rb_cc[28], rb_nrt[16];
        int step_idx = 0;
        for (char *tok = strtok_r(sc, ",", &sp); tok; tok = strtok_r(NULL, ",", &sp)) {
            int d_cc = 0, d_nrt = 0;
            if (sscanf(tok, "%d:%d", &d_cc, &d_nrt) != 2) {
                fprintf(stderr, "[cclist] bad step spec: %s\n", tok);
                continue;
            }
            step_idx++;
            int32_t d_491 = (int32_t)d_cc * 8;
            int32_t d_156 = (int32_t)((double)d_cc * (156.0 / 61.44) + (d_cc >= 0 ? 0.5 : -0.5));
            int32_t new_34 = (int32_t)orig_34 + d_491;
            int32_t new_38 = (int32_t)orig_38 + d_491;
            int32_t new_48 = (int32_t)orig_48 + d_156;
            int32_t new_nrt0 = (int32_t)orig_nrt0 + d_nrt;
            if (new_34 < 1 || new_38 < 1 || new_48 < 1 || new_34 > 4000 || new_38 > 4000 ||
                new_48 > 6000 || new_nrt0 < 10 || new_nrt0 > 500) {
                fprintf(stderr, "[cclist] STEP %d (%s) out of safe bounds (%d/%d/%d/%d), skipping\n",
                        step_idx, tok, new_34, new_38, new_48, new_nrt0);
                continue;
            }
            printf("\n=== STEP %d (d_cc=%d d_nrt=%d half-Ts -> %+.3fus / %+.3fus RF delay) ===\n",
                   step_idx, d_cc, d_nrt, -d_cc / 61.44, -d_nrt / 61.44);
            printf("[write-plan] +0x34: %u->%d  +0x38: %u->%d  +0x48: %u->%d  3954[0]: %u->%d\n",
                   orig_34, new_34, orig_38, new_38, orig_48, new_48, orig_nrt0, new_nrt0);

            uint8_t w4[4];
            put_le32(w4, (uint32_t)new_34);   do_write_bytes(buf_id, wrap_mux, 0x256c0dccU, w4, 4);
            put_le32(w4, (uint32_t)new_38);   do_write_bytes(buf_id, wrap_mux, 0x256c0dd0U, w4, 4);
            put_le32(w4, (uint32_t)new_48);   do_write_bytes(buf_id, wrap_mux, 0x256c0de0U, w4, 4);
            put_le32(w4, (uint32_t)new_nrt0); do_write_bytes(buf_id, wrap_mux, 0x256c3954U, w4, 4);
            usleep(60000);

            if (do_read_exact(buf_id, nbufs, 0x256c0dccU, 28, 4, wrap_mux, ms, 0, rb_cc) != 0 ||
                do_read_exact(buf_id, nbufs, 0x256c3954U, 16, 4, wrap_mux, ms, 0, rb_nrt) != 0) {
                fprintf(stderr, "[pre-ping] readback failed, restoring baseline!\n");
                rc = 5;
                break;
            }
            printf("[pre-ping] +0x34=%u +0x38=%u +0x48=%u nrt[0]=%u\n",
                   get_le32(rb_cc + 0), get_le32(rb_cc + 4),
                   get_le32(rb_cc + 0x14), get_le32(rb_nrt + 0));

            printf("[ul-traffic] running ping -c 5 -i 0.2 -W 2 -I ccmni2 1.1.1.1 ...\n");
            int prc = system("ping -c 5 -i 0.2 -W 2 -I ccmni2 1.1.1.1");
            printf("[ul-traffic] ping exit=%d\n", prc);

            if (do_read_exact(buf_id, nbufs, 0x256c0dccU, 28, 4, wrap_mux, ms, 0, rb_cc) == 0 &&
                do_read_exact(buf_id, nbufs, 0x256c3954U, 16, 4, wrap_mux, ms, 0, rb_nrt) == 0 &&
                do_read_exact(buf_id, nbufs, 0x256c3890U, 64, 4, wrap_mux, ms, 0, snap38) == 0 &&
                do_read_exact(buf_id, nbufs, 0x256c69e8U, 64, 4, wrap_mux, ms, 0, snap69) == 0 &&
                do_read_exact(buf_id, nbufs, 0x256c6b34U, 48, 4, wrap_mux, ms, 0, snap6b) == 0 &&
                do_read_exact(buf_id, nbufs, 0x268ae560U, 24, 4, wrap_mux, ms, 0, snapae) == 0) {
                printf("[post-ping-decoded] +0x34=%u +0x38=%u +0x48=%u nrt[0]=%u 3890[+28]=%u 69fc_diff=%u TA_acc=0x%x TA_raw=0x%x ucnt_off=0x%x ucnt_on=0x%x\n",
                       get_le32(rb_cc + 0), get_le32(rb_cc + 4), get_le32(rb_cc + 0x14),
                       get_le32(rb_nrt + 0), get_le32(snap38 + 0x28),
                       get_le32(snap69 + 0x18) - get_le32(snap69 + 0x14),
                       get_le32(snap6b + 8), get_le32(snap6b + 12),
                       get_le32(snapae + 0x10), get_le32(snapae + 0x14));
            } else {
                printf("[post-ping] read failed\n");
            }
        }
        free(sc);

        /* Always restore exact snapshotted baseline */
        printf("\n=== RESTORE BASELINE ===\n");
        uint8_t w4r[4];
        put_le32(w4r, orig_34);   do_write_bytes(buf_id, wrap_mux, 0x256c0dccU, w4r, 4);
        put_le32(w4r, orig_38);   do_write_bytes(buf_id, wrap_mux, 0x256c0dd0U, w4r, 4);
        put_le32(w4r, orig_48);   do_write_bytes(buf_id, wrap_mux, 0x256c0de0U, w4r, 4);
        put_le32(w4r, orig_nrt0); do_write_bytes(buf_id, wrap_mux, 0x256c3954U, w4r, 4);
        usleep(60000);
        int prc_end = system("ping -c 3 -i 0.2 -W 2 -I ccmni2 1.1.1.1");
        printf("[restore-ping] exit=%d\n", prc_end);
        if (do_read_exact(buf_id, nbufs, 0x256c0dccU, 28, 4, wrap_mux, ms, 0, rb_cc) == 0 &&
            do_read_exact(buf_id, nbufs, 0x256c3954U, 16, 4, wrap_mux, ms, 0, rb_nrt) == 0 &&
            do_read_exact(buf_id, nbufs, 0x256c6b34U, 48, 4, wrap_mux, ms, 0, snap6b) == 0) {
            print_hex_line("[restored-cc0+34]", 0x256c0dccU, rb_cc, 28);
            print_hex_line("[restored-nrt]", 0x256c3954U, rb_nrt, 16);
            int match = (memcmp(rb_cc, orig_cc0 + 0x34, 28) == 0 && memcmp(rb_nrt, orig_nrt, 8) == 0);
            printf("[restored-match]=%d TA_acc=0x%x\n", match, get_le32(snap6b + 8));
            if (!match) rc = 7;
        } else {
            fprintf(stderr, "[restore] readback failed!\n");
            rc = 8;
        }
    } else {
        fprintf(stderr, "Unknown mode: %s\n", mode);
        rc = 1;
    }

    p_unregister();
    return rc;
}
