/*
 * lte_tx_timingd.c - Persistent MTK MD1 LTE TXDFE CCList + NRT timing rotator/keeper
 * Target offsets:
 *   EL1_TXDFE_CCList[0] active (0x256c0d98) Slot 0 (+0x34/+0x38/+0x48) & Slot 1 (+0x50/+0x54/+0x64)
 *   EL1D_TX NRT timing (0x256c3954) [0]=non-PRACH, [1]=PRACH
 * Baseline oracle (untouched by AP writes, recomputed by FW per cell/BW):
 *   EL1_TXDFE_CCList[0] writebuffer (0x256c11e8) + BW table (0x91a53ba8 / 0x256c3abe)
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define BASE_DIR       "/data/adb/tx_timing"
#define DEFAULT_CFG    BASE_DIR "/config"
#define DEFAULT_STATE  BASE_DIR "/state"
#define DEFAULT_LOG    BASE_DIR "/tx_timing.log"
#define DEFAULT_PID    BASE_DIR "/lte_tx_timingd.pid"

#define VA_CC0_ACT     0x256c0d98U
#define VA_CC0_WB      0x256c11e8U
#define VA_NRT_TX      0x256c3954U
#define VA_NRT_META    0x256c3abcU
#define VA_TA_MON      0x256c6b34U

/* From ROM table 0x91a53ba8 for bw_idx 0..5 (1.4/3/5/10/15/20 MHz) */
static const uint32_t k_bw_off[6] = { 0x60U, 0x50U, 0x20U, 0x18U, 0x13U, 0x12U };

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_reload = 0;

static void on_sigterm(int sig) { (void)sig; g_stop = 1; }
static void on_sighup(int sig) { (void)sig; g_reload = 1; }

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

static uint8_t *g_raw_dhl = NULL;
static uint32_t g_raw_dhl_len = 0;
static int g_raw_dhl_fd = -1;
static int g_ccb_open = 0;
static uint8_t g_seq = 1;
static uint8_t g_dl_tmp[524288];
static uint8_t g_raw_chunk[2097152];
static uint8_t g_last_read[1024];
static uint32_t g_last_read_len = 0;
static int g_found_reply = 0;

typedef struct {
    int enabled;
    int random_mode;
    int min_half_ts;
    int max_half_ts;
    int fixed_half_ts;
    int sync_slot1;
    int rotate_min_ms;
    int rotate_max_ms;
    int poll_ms;
    int verify_ms;
    int state_sync_ms;
} config_t;

static void config_defaults(config_t *cfg) {
    cfg->enabled = 1;
    cfg->random_mode = 1;
    cfg->min_half_ts = -68;  /* +1.107 us delay */
    cfg->max_half_ts = 25;   /* -0.407 us advance */
    cfg->fixed_half_ts = 0;
    cfg->sync_slot1 = 1;
    cfg->rotate_min_ms = 300;
    cfg->rotate_max_ms = 500;
    cfg->poll_ms = 800;
    cfg->verify_ms = 1200;
    cfg->state_sync_ms = 2000;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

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

static void safe_smem_copy(void *dst, const void *src, uint32_t len) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < len; i++) {
        d[i] = s[i];
        __asm__ volatile("" ::: "memory");
    }
}

static int is_rescue_mode(void) {
    static const char *paths[] = {
        "/data/adb/.shield_safe_mode",
        "/sdcard/SHIELD_SAFE_MODE",
        "/sdcard/RESCUE",
        "/data/adb/SHIELD_SAFE_MODE",
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        if (access(paths[i], F_OK) == 0) return 1;
    }
    return 0;
}

static void log_line(const char *log_path, const char *fmt, ...) {
    FILE *fp = NULL;
    if (log_path && log_path[0]) {
        struct stat st;
        if (stat(log_path, &st) == 0 && st.st_size > 32768) {
            fp = fopen(log_path, "w"); /* rotate simply when >32 KB */
        } else {
            fp = fopen(log_path, "a");
        }
    }
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char tbuf[32];
    strftime(tbuf, sizeof(tbuf), "%m-%d %H:%M:%S", &tm);

    va_list ap;
    va_start(ap, fmt);
    if (fp) {
        va_list ap2;
        va_copy(ap2, ap);
        fprintf(fp, "[%s] ", tbuf);
        vfprintf(fp, fmt, ap2);
        fputc('\n', fp);
        fclose(fp);
        va_end(ap2);
    }
    fprintf(stdout, "[%s] ", tbuf);
    vfprintf(stdout, fmt, ap);
    fputc('\n', stdout);
    fflush(stdout);
    va_end(ap);
}

static int load_config(const char *cfg_path, config_t *cfg) {
    config_defaults(cfg);
    FILE *fp = fopen(cfg_path, "r");
    if (!fp) return -1;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\r' || *p == '\0') continue;
        char *nl = strpbrk(p, "\r\n");
        if (nl) *nl = '\0';
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = p;
        char *v = eq + 1;
        if (!strcmp(k, "ENABLED")) cfg->enabled = atoi(v);
        else if (!strcmp(k, "MODE")) cfg->random_mode = (!strcmp(v, "fixed") ? 0 : 1);
        else if (!strcmp(k, "MIN_HALF_TS")) cfg->min_half_ts = atoi(v);
        else if (!strcmp(k, "MAX_HALF_TS")) cfg->max_half_ts = atoi(v);
        else if (!strcmp(k, "FIXED_HALF_TS")) cfg->fixed_half_ts = atoi(v);
        else if (!strcmp(k, "SYNC_SLOT1")) cfg->sync_slot1 = atoi(v);
        else if (!strcmp(k, "ROTATE_MIN_MS")) cfg->rotate_min_ms = atoi(v);
        else if (!strcmp(k, "ROTATE_MAX_MS")) cfg->rotate_max_ms = atoi(v);
        else if (!strcmp(k, "POLL_MS")) cfg->poll_ms = atoi(v);
        else if (!strcmp(k, "VERIFY_MS")) cfg->verify_ms = atoi(v);
        else if (!strcmp(k, "STATE_SYNC_MS")) cfg->state_sync_ms = atoi(v);
    }
    fclose(fp);
    if (cfg->min_half_ts > cfg->max_half_ts) {
        int tmp = cfg->min_half_ts;
        cfg->min_half_ts = cfg->max_half_ts;
        cfg->max_half_ts = tmp;
    }
    if (cfg->rotate_min_ms < 100) cfg->rotate_min_ms = 100;
    if (cfg->rotate_max_ms < cfg->rotate_min_ms) cfg->rotate_max_ms = cfg->rotate_min_ms;
    if (cfg->poll_ms < 50) cfg->poll_ms = 50;
    if (cfg->verify_ms < 200) cfg->verify_ms = 200;
    if (cfg->state_sync_ms < 500) cfg->state_sync_ms = 500;
    return 0;
}

static uint32_t rand_u32(void) {
    uint32_t v = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        if (read(fd, &v, sizeof(v)) != (ssize_t)sizeof(v)) v = (uint32_t)now_ms() ^ (uint32_t)getpid();
        close(fd);
    } else {
        v = (uint32_t)now_ms() ^ ((uint32_t)getpid() << 16);
    }
    return v;
}

static int rand_range(int lo, int hi) {
    if (hi <= lo) return lo;
    uint32_t span = (uint32_t)(hi - lo + 1);
    return lo + (int)(rand_u32() % span);
}

static int load_ccci(void) {
    if (p_register) return 0;
    void *h = dlopen("/vendor/lib64/libccci_util.so", RTLD_NOW);
    if (!h) h = dlopen("libccci_util.so", RTLD_NOW);
    if (!h) return -1;
    p_register = (fn_ccb_register_t)dlsym(h, "ccci_ccb_register");
    p_unregister = (fn_ccb_unregister_t)dlsym(h, "ccci_ccb_unregister");
    p_query_status = (fn_ccb_query_status_t)dlsym(h, "ccci_ccb_query_status");
    p_get_config = (fn_ccb_get_config_t)dlsym(h, "ccci_ccb_get_config");
    p_write_alloc = (fn_ccb_write_alloc_t)dlsym(h, "ccci_ccb_write_alloc");
    p_write_done = (fn_ccb_write_done_t)dlsym(h, "ccci_ccb_write_done");
    p_read_get = (fn_ccb_read_get_t)dlsym(h, "ccci_ccb_read_get");
    p_read_done = (fn_ccb_read_done_t)dlsym(h, "ccci_ccb_read_done");
    return (p_register && p_unregister && p_query_status && p_get_config &&
            p_write_alloc && p_write_done && p_read_get && p_read_done) ? 0 : -1;
}

static void open_raw_dhl(void) {
    if (g_raw_dhl) return;
    int fd = open("/dev/ccci_raw_dhl", O_RDWR);
    if (fd < 0) return;
    uint32_t base_p = 0, len = 0;
    if (ioctl(fd, 0x80044330, &base_p) != 0 || ioctl(fd, 0x80044331, &len) != 0 || len == 0) {
        close(fd);
        return;
    }
    void *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        close(fd);
        return;
    }
    g_raw_dhl = (uint8_t *)m;
    g_raw_dhl_len = len;
    g_raw_dhl_fd = fd;
}

static void close_ccb(void) {
    if (g_ccb_open && p_unregister) {
        p_unregister();
        g_ccb_open = 0;
    }
    if (g_raw_dhl) {
        munmap(g_raw_dhl, g_raw_dhl_len);
        g_raw_dhl = NULL;
        g_raw_dhl_len = 0;
    }
    if (g_raw_dhl_fd >= 0) {
        close(g_raw_dhl_fd);
        g_raw_dhl_fd = -1;
    }
}

static int open_ccb(int *out_nbufs) {
    open_raw_dhl();
    int r = p_register(0, 0x39);
    if (r < 0) return -1;
    g_ccb_open = 1;
    int st = -1;
    for (int i = 0; i < 20; i++) {
        st = p_query_status();
        if (st == 0) break;
        usleep(50000);
    }
    if (st != 0) {
        close_ccb();
        return -1;
    }
    int nbufs = (r > 0) ? r : 1;
    for (int b = 0; b < 24; b++) {
        uint32_t cfg[5] = {0};
        if (p_get_config(0, 0x39, b, cfg) == 0 && b + 1 > nbufs) {
            nbufs = b + 1;
        }
    }
    if (out_nbufs) *out_nbufs = nbufs;
    return (nbufs > 2) ? 0 : -1;
}

static uint32_t build_legacy_pkt(uint8_t *out, uint8_t cmd, uint8_t seq,
                                 const uint8_t *pay, uint32_t pay_len) {
    uint32_t legacy_len = 4U + pay_len + 4U;
    uint32_t inner_len = 8U + 4U + legacy_len;
    uint32_t magic = 0x10efcaacU;
    uint32_t flags = 0x10U | (((uint32_t)seq) << 8);
    put_le32(out + 0, magic);
    put_le32(out + 4, inner_len);
    put_le32(out + 8, flags);
    put_le32(out + 12, magic ^ inner_len ^ flags);
    uint32_t pos = 16;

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

static int send_ccb_pkt(uint32_t buf_id, const uint8_t *pkt, uint32_t plen) {
    uint32_t *uptr = NULL;
    for (int i = 0; i < 20; i++) {
        uptr = p_write_alloc(buf_id);
        if (uptr) break;
        usleep(10000);
    }
    if (!uptr) return -1;
    safe_smem_copy(uptr, pkt, plen);
    return (p_write_done(buf_id, uptr, plen) == 0) ? 0 : -1;
}

static void inspect_dl_buf(const uint8_t *buf, uint32_t len, uint32_t expect_va) {
    uint32_t off = 0;
    while (off + 8 <= len) {
        uint8_t b0 = buf[off];
        if (b0 == 0x20 && off + 4 <= len && buf[off + 1] == 0x03) {
            uint16_t plen = get_le16(buf + off + 2);
            if (off + 4U + plen <= len) {
                off += 4U + plen;
                continue;
            }
        }
        if (b0 == 0x15 && off + 8 <= len) {
            uint32_t w = get_le32(buf + off);
            uint32_t tlen = w >> 8;
            const uint8_t *h4 = buf + off + 4;
            if (tlen >= 0x20 && off + tlen <= len && h4[2] == 0xf8 && ((h4[0] ^ 0xf8U) == h4[3])) {
                const uint8_t *pr = buf + off + 8;
                uint16_t msg_id = get_le16(pr + 6);
                uint32_t lp_len = get_le32(pr + 8);
                uint32_t peer_len = get_le32(pr + 12);
                if (0x20U + lp_len + peer_len <= tlen) {
                    const uint8_t *lp = buf + off + 0x20;
                    const uint8_t *peer = lp + lp_len;
                    if (msg_id == 0x1fd2 && lp_len >= 12) {
                        uint32_t rva = get_le32(lp + 4);
                        uint32_t rlen = get_le32(lp + 8);
                        if (rva == expect_va) {
                            uint32_t cp = (peer_len < sizeof(g_last_read)) ? peer_len : (uint32_t)sizeof(g_last_read);
                            memcpy(g_last_read, peer, cp);
                            g_last_read_len = cp;
                            g_found_reply = 1;
                            (void)rlen;
                            return;
                        }
                    }
                }
                off += tlen;
                continue;
            }
        }
        off++;
    }
}

static void decode_ccb_raw_desc(const uint8_t *desc, uint32_t expect_va) {
    uint32_t cnt = get_le32(desc + 0);
    if (cnt > 8) return;
    uint32_t total = 0;
    for (uint32_t k = 0; k < cnt; k++) {
        uint32_t off = get_le32(desc + 4 + k * 4);
        uint32_t slen = get_le32(desc + 36 + k * 4);
        if (g_raw_dhl && off + slen <= g_raw_dhl_len && total + slen <= sizeof(g_raw_chunk)) {
            safe_smem_copy(g_raw_chunk + total, g_raw_dhl + off, slen);
            total += slen;
        }
    }
    if (total > 0) inspect_dl_buf(g_raw_chunk, total, expect_va);
}

static int drain_once(int nbufs, uint32_t expect_va, int inspect_pkts, int max_burst) {
    int got = 0;
    if (inspect_pkts && nbufs > 2 && expect_va) {
        for (int burst = 0; burst < max_burst; burst++) {
            void *ptr = NULL;
            uint32_t rlen = 0;
            if (p_read_get(2U, &ptr, &rlen) != 0 || !ptr || rlen == 0) break;
            got = 1;
            if (!g_found_reply) {
                uint32_t clen = rlen < sizeof(g_dl_tmp) ? rlen : (uint32_t)sizeof(g_dl_tmp);
                safe_smem_copy(g_dl_tmp, ptr, clen);
                if (clen == 0xcc) decode_ccb_raw_desc(g_dl_tmp, expect_va);
                else inspect_dl_buf(g_dl_tmp, clen, expect_va);
            }
            p_read_done(2U);
            if (g_found_reply) return got;
        }
        return got;
    }
    for (int b = 0; b < nbufs; b++) {
        for (int burst = 0; burst < max_burst; burst++) {
            void *ptr = NULL;
            uint32_t rlen = 0;
            if (p_read_get((uint32_t)b, &ptr, &rlen) != 0 || !ptr || rlen == 0) break;
            got = 1;
            p_read_done((uint32_t)b);
        }
    }
    return got;
}

static void drain_backlog(int nbufs, int budget_ms) {
    uint64_t t0 = now_ms();
    int empty = 0;
    while (now_ms() - t0 < (uint64_t)budget_ms) {
        if (drain_once(nbufs, 0, 0, 64)) empty = 0;
        else if (++empty >= 2) break;
        else usleep(2000);
    }
}

static int ccb_connect_dhl(int nbufs) {
    uint8_t pkt[128];
    uint8_t pay[4] = { 0, 0, 0, 0 };
    uint32_t plen = build_legacy_pkt(pkt, 0x2e, 1, pay, 4);
    if (send_ccb_pkt(2, pkt, plen) < 0) return -1;
    drain_backlog(nbufs, 250);
    return 0;
}

static int do_read_exact(int nbufs, uint32_t va, uint32_t len, int timeout_ms, uint8_t *out) {
    if (len == 0 || len > 1024) return -1;
    uint8_t pkt[128], pay[20];
    for (int attempt = 0; attempt < 2; attempt++) {
        memset(pay, 0, sizeof(pay));
        pay[0] = g_seq++;
        if (g_seq == 0) g_seq = 1;
        put_le16(pay + 2, 0x0400);
        put_le32(pay + 4, va);
        put_le32(pay + 8, len);
        pay[16] = 4;
        uint32_t plen = build_legacy_pkt(pkt, 0x15, g_seq++, pay, 20);
        if (g_seq == 0) g_seq = 1;

        g_found_reply = 0;
        g_last_read_len = 0;
        if (send_ccb_pkt(2, pkt, plen) < 0) return -1;

        uint64_t t0 = now_ms();
        while (now_ms() - t0 < (uint64_t)timeout_ms) {
            int got = drain_once(nbufs, va, 1, 64);
            if (g_found_reply) break;
            if (!got) usleep(2000);
        }
        if (g_found_reply && g_last_read_len == len) {
            memcpy(out, g_last_read, len);
            return 0;
        }
    }
    return -1;
}

static int do_write_bytes(uint32_t va, const uint8_t *data, uint32_t dlen) {
    uint8_t pkt[256], pay[128];
    if (dlen == 0 || dlen > 64) return -1;
    put_le32(pay + 0, va);
    put_le32(pay + 4, dlen);
    memcpy(pay + 8, data, dlen);
    uint32_t plen = build_legacy_pkt(pkt, 0x18, g_seq++, pay, 8 + dlen);
    if (g_seq == 0) g_seq = 1;
    return send_ccb_pkt(2, pkt, plen);
}

typedef struct {
    int valid;
    uint8_t bw_idx;
    uint8_t prach_fmt;
    uint32_t b0_34, b0_38, b0_48;
    uint32_t b1_50, b1_54, b1_64;
    uint32_t b_nrt0, b_nrt1;
    uint32_t a0_34, a0_38, a0_48;
    uint32_t a1_50, a1_54, a1_64;
    uint32_t a_nrt0, a_nrt1;
    uint32_t ta_acc;
    int eff_min_hts, eff_max_hts;
} modem_snap_t;

static int delta_156_from_hts(int d_hts) {
    return (int)((double)d_hts * (156.0 / 61.44) + (d_hts >= 0 ? 0.5 : -0.5));
}

static void calc_safe_bounds(const config_t *cfg, modem_snap_t *s) {
    int d_min = cfg->min_half_ts;
    int d_max = cfg->max_half_ts;
    /* Keep Slot 0 +0x34/+0x38 >= 2 so unsigned SRL >>3 never underflows */
    int f0_34 = -((int)s->b0_34 - 2) / 8;
    int f0_38 = -((int)s->b0_38 - 2) / 8;
    int f0_nrt = -((int)s->b_nrt0 - 10);
    int f0_48 = -(int)(((double)(s->b0_48 - 100U)) * (61.44 / 156.0));
    if (f0_34 > d_min) d_min = f0_34;
    if (f0_38 > d_min) d_min = f0_38;
    if (f0_nrt > d_min) d_min = f0_nrt;
    if (f0_48 > d_min) d_min = f0_48;
    if (cfg->sync_slot1) {
        int f1_50 = -((int)s->b1_50 - 2) / 8;
        int f1_54 = -((int)s->b1_54 - 2) / 8;
        int f1_nrt = -((int)s->b_nrt1 - 10);
        int f1_64 = -(int)(((double)(s->b1_64 - 100U)) * (61.44 / 156.0));
        if (f1_50 > d_min) d_min = f1_50;
        if (f1_54 > d_min) d_min = f1_54;
        if (f1_nrt > d_min) d_min = f1_nrt;
        if (f1_64 > d_min) d_min = f1_64;
    }
    if (d_max < d_min) d_max = d_min;
    s->eff_min_hts = d_min;
    s->eff_max_hts = d_max;
}

static int read_snapshot(int nbufs, const config_t *cfg, int timeout_ms, modem_snap_t *s) {
    memset(s, 0, sizeof(*s));
    uint8_t wb[112], act[112], nrt[16], meta[16], tabuf[16];
    if (do_read_exact(nbufs, VA_CC0_WB, 112, timeout_ms, wb) != 0 ||
        do_read_exact(nbufs, VA_CC0_ACT, 112, timeout_ms, act) != 0 ||
        do_read_exact(nbufs, VA_NRT_TX, 16, timeout_ms, nrt) != 0 ||
        do_read_exact(nbufs, VA_NRT_META, 16, timeout_ms, meta) != 0 ||
        do_read_exact(nbufs, VA_TA_MON, 16, timeout_ms, tabuf) != 0) {
        return -1;
    }
    s->ta_acc = get_le32(tabuf + 8);
    if (wb[0] != 1 || act[0] != 1 || meta[2] > 5) return 1; /* inactive/sleep/unsupported */

    s->bw_idx = meta[2];
    s->prach_fmt = act[0x1c];
    s->b0_34 = get_le32(wb + 0x34);
    s->b0_38 = get_le32(wb + 0x38);
    s->b0_48 = get_le32(wb + 0x48);
    s->b1_50 = get_le32(wb + 0x50);
    s->b1_54 = get_le32(wb + 0x54);
    s->b1_64 = get_le32(wb + 0x64);

    if (s->b0_34 < 20 || s->b0_34 > 6000 || s->b0_38 < 20 || s->b0_38 > 6000 ||
        s->b0_48 < 200 || s->b0_48 > 12000 || s->b1_50 < 200 || s->b1_50 > 12000 ||
        s->b1_54 < 200 || s->b1_54 > 12000 || s->b1_64 < 200 || s->b1_64 > 12000) {
        return 1;
    }

    s->b_nrt0 = ((s->b0_34 + 0xf6U) >> 3) + k_bw_off[s->bw_idx];
    s->b_nrt1 = ((s->b1_50 + 0xf6U) >> 3) + (s->prach_fmt == 4 ? 0xa0U : 0x60U);

    s->a0_34 = get_le32(act + 0x34);
    s->a0_38 = get_le32(act + 0x38);
    s->a0_48 = get_le32(act + 0x48);
    s->a1_50 = get_le32(act + 0x50);
    s->a1_54 = get_le32(act + 0x54);
    s->a1_64 = get_le32(act + 0x64);
    s->a_nrt0 = get_le32(nrt + 0);
    s->a_nrt1 = get_le32(nrt + 4);

    calc_safe_bounds(cfg, s);
    s->valid = 1;
    return 0;
}

/* Lightweight poll when baseline snapshot is already valid: only reads ACT + NRT (2 reads) */
static int poll_fast_active(int nbufs, int timeout_ms, modem_snap_t *s) {
    uint8_t act[112], nrt[16];
    if (do_read_exact(nbufs, VA_CC0_ACT, 112, timeout_ms, act) != 0 ||
        do_read_exact(nbufs, VA_NRT_TX, 16, timeout_ms, nrt) != 0) {
        return -1;
    }
    if (act[0] != 1 || act[0x1c] != s->prach_fmt) return 1;
    s->a0_34 = get_le32(act + 0x34);
    s->a0_38 = get_le32(act + 0x38);
    s->a0_48 = get_le32(act + 0x48);
    s->a1_50 = get_le32(act + 0x50);
    s->a1_54 = get_le32(act + 0x54);
    s->a1_64 = get_le32(act + 0x64);
    s->a_nrt0 = get_le32(nrt + 0);
    s->a_nrt1 = get_le32(nrt + 4);
    return 0;
}

static int targets_match(const modem_snap_t *s, int sync_slot1, int d_hts) {
    int d_491 = d_hts * 8;
    int d_156 = delta_156_from_hts(d_hts);
    if ((int)s->a0_34 != (int)s->b0_34 + d_491) return 0;
    if ((int)s->a0_38 != (int)s->b0_38 + d_491) return 0;
    if ((int)s->a0_48 != (int)s->b0_48 + d_156) return 0;
    if ((int)s->a_nrt0 != (int)s->b_nrt0 + d_hts) return 0;
    if (sync_slot1) {
        if ((int)s->a1_50 != (int)s->b1_50 + d_491) return 0;
        if ((int)s->a1_54 != (int)s->b1_54 + d_491) return 0;
        if ((int)s->a1_64 != (int)s->b1_64 + d_156) return 0;
        if ((int)s->a_nrt1 != (int)s->b_nrt1 + d_hts) return 0;
    }
    return 1;
}

static int apply_delta(const modem_snap_t *s, int sync_slot1, int d_hts) {
    int d_491 = d_hts * 8;
    int d_156 = delta_156_from_hts(d_hts);
    uint8_t w8[8], w4[4];

    put_le32(w8 + 0, (uint32_t)((int32_t)s->b0_34 + d_491));
    put_le32(w8 + 4, (uint32_t)((int32_t)s->b0_38 + d_491));
    if (do_write_bytes(VA_CC0_ACT + 0x34U, w8, 8) < 0) return -1;

    put_le32(w4, (uint32_t)((int32_t)s->b0_48 + d_156));
    if (do_write_bytes(VA_CC0_ACT + 0x48U, w4, 4) < 0) return -1;

    if (sync_slot1) {
        put_le32(w8 + 0, (uint32_t)((int32_t)s->b1_50 + d_491));
        put_le32(w8 + 4, (uint32_t)((int32_t)s->b1_54 + d_491));
        if (do_write_bytes(VA_CC0_ACT + 0x50U, w8, 8) < 0) return -1;

        put_le32(w4, (uint32_t)((int32_t)s->b1_64 + d_156));
        if (do_write_bytes(VA_CC0_ACT + 0x64U, w4, 4) < 0) return -1;

        put_le32(w8 + 0, (uint32_t)((int32_t)s->b_nrt0 + d_hts));
        put_le32(w8 + 4, (uint32_t)((int32_t)s->b_nrt1 + d_hts));
        if (do_write_bytes(VA_NRT_TX, w8, 8) < 0) return -1;
    } else {
        put_le32(w4, (uint32_t)((int32_t)s->b_nrt0 + d_hts));
        if (do_write_bytes(VA_NRT_TX, w4, 4) < 0) return -1;
    }
    return 0;
}

static void write_state_file(const char *path, const config_t *cfg, const modem_snap_t *s,
                             int cur_d, uint64_t rot_cnt, uint64_t reapply_cnt, const char *status_str) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *fp = fopen(tmp, "w");
    if (!fp) return;
    fprintf(fp,
            "pid=%d\nstatus=%s\nmode=%s\nsync_slot1=%d\n"
            "delta_hts=%d\ndelta_us=%.3f\nbw_idx=%u\nprach_fmt=%u\n"
            "safe_range_hts=%d..%d\n"
            "base_s0=%u,%u,%u\nbase_s1=%u,%u,%u\nbase_nrt=%u,%u\n"
            "act_s0=%u,%u,%u\nact_s1=%u,%u,%u\nact_nrt=%u,%u\n"
            "ta_acc=0x%x\nrotations=%llu\nreapplies=%llu\nts=%llu\n",
            (int)getpid(), status_str, cfg->random_mode ? "random" : "fixed", cfg->sync_slot1,
            cur_d, -(double)cur_d / 61.44, s->bw_idx, s->prach_fmt,
            s->eff_min_hts, s->eff_max_hts,
            s->b0_34, s->b0_38, s->b0_48, s->b1_50, s->b1_54, s->b1_64, s->b_nrt0, s->b_nrt1,
            s->a0_34, s->a0_38, s->a0_48, s->a1_50, s->a1_54, s->a1_64, s->a_nrt0, s->a_nrt1,
            s->ta_acc, (unsigned long long)rot_cnt, (unsigned long long)reapply_cnt,
            (unsigned long long)time(NULL));
    fclose(fp);
    rename(tmp, path);
}

static int ensure_ccb_ready(int *nbufs, int *need_connect) {
    if (!g_ccb_open) {
        if (open_ccb(nbufs) < 0) {
            close_ccb();
            return -1;
        }
        *need_connect = 1;
    }
    if (*need_connect) {
        if (ccb_connect_dhl(*nbufs) < 0) {
            close_ccb();
            return -1;
        }
        *need_connect = 0;
        /* Warmup single read to flush initial DHL ring */
        uint8_t dummy[16];
        do_read_exact(*nbufs, VA_NRT_TX, 16, 2000, dummy);
    }
    return 0;
}

static int pick_next_delta(const config_t *cfg, const modem_snap_t *s, int prev_d, int has_prev) {
    if (!cfg->random_mode) {
        int d = cfg->fixed_half_ts;
        if (d < s->eff_min_hts) d = s->eff_min_hts;
        if (d > s->eff_max_hts) d = s->eff_max_hts;
        return d;
    }
    if (s->eff_max_hts <= s->eff_min_hts) return s->eff_min_hts;
    int d = rand_range(s->eff_min_hts, s->eff_max_hts);
    if (has_prev && d == prev_d && s->eff_max_hts > s->eff_min_hts) {
        d = rand_range(s->eff_min_hts, s->eff_max_hts);
    }
    return d;
}

static int run_daemon(const char *cfg_path, const char *state_path, const char *log_path,
                      const char *pid_path, int max_sec) {
    signal(SIGTERM, on_sigterm);
    signal(SIGINT, on_sigterm);
    signal(SIGHUP, on_sighup);

    int pid_fd = -1;
    if (pid_path && pid_path[0]) {
        pid_fd = open(pid_path, O_CREAT | O_RDWR, 0644);
        if (pid_fd < 0 || flock(pid_fd, LOCK_EX | LOCK_NB) != 0) {
            fprintf(stderr, "another lte_tx_timingd instance holds %s\n", pid_path);
            if (pid_fd >= 0) close(pid_fd);
            return 10;
        }
        ftruncate(pid_fd, 0);
        char pbuf[32];
        int plen = snprintf(pbuf, sizeof(pbuf), "%d\n", (int)getpid());
        if (plen > 0) write(pid_fd, pbuf, (size_t)plen);
    }

    config_t cfg;
    load_config(cfg_path, &cfg);
    log_line(log_path, "started pid=%d mode=%s range=[%d,%d] rot=[%d..%d]ms poll=%dms slot1=%d max_sec=%d",
             (int)getpid(), cfg.random_mode ? "random" : "fixed", cfg.min_half_ts, cfg.max_half_ts,
             cfg.rotate_min_ms, cfg.rotate_max_ms, cfg.poll_ms, cfg.sync_slot1, max_sec);

    int nbufs = 0, need_connect = 1;
    int cur_d = 0, has_d = 0;
    uint64_t t_start = now_ms(), next_rot_ms = 0, next_verify_ms = 0, next_ta_ms = 0, next_state_ms = 0;
    uint64_t rot_cnt = 0, reapply_cnt = 0;
    modem_snap_t snap;
    memset(&snap, 0, sizeof(snap));

    while (!g_stop) {
        uint64_t loop_now = now_ms();
        if (max_sec > 0 && (loop_now - t_start) >= (uint64_t)max_sec * 1000ULL) {
            log_line(log_path, "max_sec=%d reached, restoring baseline", max_sec);
            break;
        }
        if (is_rescue_mode()) {
            log_line(log_path, "rescue flag detected, restoring baseline and exiting");
            break;
        }
        if (g_reload) {
            g_reload = 0;
            load_config(cfg_path, &cfg);
            has_d = 0;
            next_rot_ms = 0;
            next_verify_ms = 0;
            next_state_ms = 0;
            log_line(log_path, "config reloaded: enabled=%d mode=%s range=[%d,%d] rot=[%d..%d]ms verify=%dms slot1=%d",
                     cfg.enabled, cfg.random_mode ? "random" : "fixed", cfg.min_half_ts,
                     cfg.max_half_ts, cfg.rotate_min_ms, cfg.rotate_max_ms, cfg.verify_ms, cfg.sync_slot1);
        }

        if (ensure_ccb_ready(&nbufs, &need_connect) < 0) {
            sleep(2);
            continue;
        }

        /* Fast sub-second jitter path when baseline already cached and verify window not yet due */
        int did_verify = 0;
        int verify_ok = -1;
        if (snap.valid && cfg.enabled && has_d && loop_now < next_verify_ms) {
            drain_once(nbufs, 0, 0, 64);
            if (cfg.random_mode && loop_now >= next_rot_ms) {
                int new_d = pick_next_delta(&cfg, &snap, cur_d, has_d);
                if (apply_delta(&snap, cfg.sync_slot1, new_d) < 0) {
                    close_ccb();
                    snap.valid = 0;
                    usleep(200000);
                    continue;
                }
                int d_491 = new_d * 8, d_156 = delta_156_from_hts(new_d);
                snap.a0_34 = (uint32_t)((int)snap.b0_34 + d_491);
                snap.a0_38 = (uint32_t)((int)snap.b0_38 + d_491);
                snap.a0_48 = (uint32_t)((int)snap.b0_48 + d_156);
                snap.a_nrt0 = (uint32_t)((int)snap.b_nrt0 + new_d);
                if (cfg.sync_slot1) {
                    snap.a1_50 = (uint32_t)((int)snap.b1_50 + d_491);
                    snap.a1_54 = (uint32_t)((int)snap.b1_54 + d_491);
                    snap.a1_64 = (uint32_t)((int)snap.b1_64 + d_156);
                    snap.a_nrt1 = (uint32_t)((int)snap.b_nrt1 + new_d);
                }
                cur_d = new_d;
                rot_cnt++;
                int interval = rand_range(cfg.rotate_min_ms, cfg.rotate_max_ms);
                next_rot_ms = now_ms() + (uint64_t)interval;
            }
        } else {
            did_verify = 1;
            drain_backlog(nbufs, 20);
            int sr = 1;
            if (snap.valid && cfg.enabled && has_d) {
                sr = poll_fast_active(nbufs, 1200, &snap);
                if (sr == 0 && now_ms() >= next_ta_ms) {
                    uint8_t tabuf[16];
                    if (do_read_exact(nbufs, VA_TA_MON, 16, 1200, tabuf) == 0) {
                        snap.ta_acc = get_le32(tabuf + 8);
                        next_ta_ms = now_ms() + 2400ULL;
                    }
                }
                if (sr > 0 || (sr == 0 && !targets_match(&snap, cfg.sync_slot1, cur_d))) {
                    sr = read_snapshot(nbufs, &cfg, 1200, &snap);
                }
            } else {
                sr = read_snapshot(nbufs, &cfg, 1200, &snap);
                next_ta_ms = now_ms() + 2400ULL;
            }

            if (sr < 0) {
                log_line(log_path, "read_snapshot failed, reconnecting CCB");
                close_ccb();
                snap.valid = 0;
                usleep(250000);
                continue;
            }
            if (sr > 0) {
                snap.valid = 0;
                write_state_file(state_path, &cfg, &snap, 0, rot_cnt, reapply_cnt, "inactive_or_sleep");
                usleep((useconds_t)cfg.poll_ms * 1000U);
                continue;
            }

            if (!cfg.enabled) {
                if (!targets_match(&snap, cfg.sync_slot1, 0)) {
                    modem_snap_t vsnap;
                    apply_delta(&snap, cfg.sync_slot1, 0);
                    usleep(25000);
                    if (read_snapshot(nbufs, &cfg, 1200, &vsnap) == 0) snap = vsnap;
                    log_line(log_path, "disabled: restored baseline");
                }
                write_state_file(state_path, &cfg, &snap, 0, rot_cnt, reapply_cnt, "disabled_baseline");
                usleep((useconds_t)cfg.poll_ms * 1000U);
                continue;
            }

            uint64_t tnow = now_ms();
            int rotate_due = (!has_d) || (cfg.random_mode && tnow >= next_rot_ms) ||
                             (cur_d < snap.eff_min_hts || cur_d > snap.eff_max_hts);
            if (rotate_due) {
                int new_d = pick_next_delta(&cfg, &snap, cur_d, has_d);
                if (apply_delta(&snap, cfg.sync_slot1, new_d) == 0) {
                    modem_snap_t vsnap = snap;
                    usleep(18000);
                    drain_once(nbufs, 0, 0, 64);
                    int vr = poll_fast_active(nbufs, 1200, &vsnap);
                    if (vr == 0) snap = vsnap;
                    cur_d = new_d;
                    has_d = 1;
                    rot_cnt++;
                    int interval = rand_range(cfg.rotate_min_ms, cfg.rotate_max_ms);
                    next_rot_ms = now_ms() + (uint64_t)interval;
                    verify_ok = (vr == 0) ? targets_match(&snap, cfg.sync_slot1, cur_d) : -1;
                    log_line(log_path, "ROT#%llu d=%d (%+.3fus) s0=%u,%u,%u s1=%u,%u,%u nrt=%u,%u ta=0x%x match=%d next=%dms",
                             (unsigned long long)rot_cnt, cur_d, -(double)cur_d / 61.44,
                             snap.a0_34, snap.a0_38, snap.a0_48, snap.a1_50, snap.a1_54, snap.a1_64,
                             snap.a_nrt0, snap.a_nrt1, snap.ta_acc, verify_ok, interval);
                }
            } else if (!targets_match(&snap, cfg.sync_slot1, cur_d)) {
                reapply_cnt++;
                if (apply_delta(&snap, cfg.sync_slot1, cur_d) == 0) {
                    modem_snap_t vsnap = snap;
                    usleep(18000);
                    drain_once(nbufs, 0, 0, 64);
                    int vr = poll_fast_active(nbufs, 1200, &vsnap);
                    if (vr == 0) snap = vsnap;
                    verify_ok = (vr == 0) ? targets_match(&snap, cfg.sync_slot1, cur_d) : -1;
                    log_line(log_path, "REAPPLY#%llu (NRT/reconfig detected) d=%d (%+.3fus) s0=%u,%u,%u s1=%u,%u,%u nrt=%u,%u match=%d",
                             (unsigned long long)reapply_cnt, cur_d, -(double)cur_d / 61.44,
                             snap.a0_34, snap.a0_38, snap.a0_48, snap.a1_50, snap.a1_54, snap.a1_64,
                             snap.a_nrt0, snap.a_nrt1, verify_ok);
                }
            } else {
                verify_ok = 1;
            }
            next_verify_ms = now_ms() + (uint64_t)cfg.verify_ms;
        }

        uint64_t tpost = now_ms();
        if (did_verify || tpost >= next_state_ms) {
            if (tpost >= next_state_ms) {
                write_state_file(state_path, &cfg, &snap, cur_d, rot_cnt, reapply_cnt, "active");
                next_state_ms = tpost + (uint64_t)cfg.state_sync_ms;
            }
        }
        uint64_t wake_ms = tpost + (uint64_t)cfg.poll_ms;
        if (has_d && next_verify_ms < wake_ms) wake_ms = next_verify_ms;
        if (cfg.random_mode && has_d && next_rot_ms < wake_ms) wake_ms = next_rot_ms;
        int sleep_ms = (wake_ms > tpost) ? (int)(wake_ms - tpost) : 20;
        if (sleep_ms < 20) sleep_ms = 20;
        if (sleep_ms > cfg.poll_ms) sleep_ms = cfg.poll_ms;
        usleep((useconds_t)sleep_ms * 1000U);
    }

    if (ensure_ccb_ready(&nbufs, &need_connect) == 0) {
        drain_backlog(nbufs, 40);
        if (read_snapshot(nbufs, &cfg, 1200, &snap) == 0) {
            apply_delta(&snap, 1, 0);
            usleep(25000);
            drain_backlog(nbufs, 20);
            read_snapshot(nbufs, &cfg, 1200, &snap);
            log_line(log_path, "exiting: baseline restored match=%d s0=%u,%u,%u s1=%u,%u,%u nrt=%u,%u",
                     targets_match(&snap, 1, 0), snap.a0_34, snap.a0_38, snap.a0_48,
                     snap.a1_50, snap.a1_54, snap.a1_64, snap.a_nrt0, snap.a_nrt1);
            write_state_file(state_path, &cfg, &snap, 0, rot_cnt, reapply_cnt, "stopped_restored");
        }
    }
    close_ccb();
    if (pid_fd >= 0) {
        flock(pid_fd, LOCK_UN);
        close(pid_fd);
    }
    if (pid_path && pid_path[0]) unlink(pid_path);
    return 0;
}

static int run_once_cmd(const char *cfg_path, int req_delta, int slot1, int restore) {
    config_t cfg;
    load_config(cfg_path, &cfg);
    cfg.sync_slot1 = slot1;
    int nbufs = 0, need_connect = 1;
    if (ensure_ccb_ready(&nbufs, &need_connect) < 0) {
        fprintf(stderr, "open CCB failed\n");
        return 3;
    }
    modem_snap_t snap;
    if (read_snapshot(nbufs, &cfg, 2000, &snap) != 0) {
        fprintf(stderr, "snapshot failed or LTE TXDFE inactive\n");
        close_ccb();
        return 4;
    }
    int d = restore ? 0 : req_delta;
    if (d < snap.eff_min_hts) d = snap.eff_min_hts;
    if (d > snap.eff_max_hts) d = snap.eff_max_hts;
    if (apply_delta(&snap, slot1, d) != 0) {
        fprintf(stderr, "apply_delta failed\n");
        close_ccb();
        return 5;
    }
    usleep(30000);
    drain_backlog(nbufs, 30);
    if (read_snapshot(nbufs, &cfg, 2000, &snap) != 0) {
        fprintf(stderr, "verify snapshot failed\n");
        close_ccb();
        return 6;
    }
    int ok = targets_match(&snap, slot1, d);
    printf("ONCE d=%d (%+.3fus) slot1=%d bw=%u prach_fmt=%u base_s0=%u,%u,%u base_s1=%u,%u,%u base_nrt=%u,%u -> act_s0=%u,%u,%u act_s1=%u,%u,%u act_nrt=%u,%u ta=0x%x match=%d\n",
           d, -(double)d / 61.44, slot1, snap.bw_idx, snap.prach_fmt,
           snap.b0_34, snap.b0_38, snap.b0_48, snap.b1_50, snap.b1_54, snap.b1_64, snap.b_nrt0, snap.b_nrt1,
           snap.a0_34, snap.a0_38, snap.a0_48, snap.a1_50, snap.a1_54, snap.a1_64, snap.a_nrt0, snap.a_nrt1,
           snap.ta_acc, ok);
    close_ccb();
    return ok ? 0 : 7;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <daemon|once|restore|status> [--cfg PATH] [--state PATH] [--log PATH] [--pid PATH] [--delta N] [--slot1 0|1] [--max-sec N]\n", argv[0]);
        return 1;
    }
    const char *mode = argv[1];
    const char *cfg_path = DEFAULT_CFG;
    const char *state_path = DEFAULT_STATE;
    const char *log_path = DEFAULT_LOG;
    const char *pid_path = DEFAULT_PID;
    int delta = 0, slot1 = 1, max_sec = 0;

    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--cfg") && i + 1 < argc) cfg_path = argv[++i];
        else if (!strcmp(argv[i], "--state") && i + 1 < argc) state_path = argv[++i];
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) log_path = argv[++i];
        else if (!strcmp(argv[i], "--pid") && i + 1 < argc) pid_path = argv[++i];
        else if (!strcmp(argv[i], "--delta") && i + 1 < argc) delta = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--slot1") && i + 1 < argc) slot1 = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--max-sec") && i + 1 < argc) max_sec = atoi(argv[++i]);
    }

    if (!strcmp(mode, "status")) {
        FILE *fp = fopen(state_path, "r");
        if (!fp) { fprintf(stderr, "no state file at %s\n", state_path); return 2; }
        char buf[1024];
        size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
        buf[n] = '\0';
        fclose(fp);
        fputs(buf, stdout);
        return 0;
    }

    if (load_ccci() < 0) {
        fprintf(stderr, "dlopen libccci_util.so failed\n");
        return 2;
    }

    if (!strcmp(mode, "daemon")) return run_daemon(cfg_path, state_path, log_path, pid_path, max_sec);
    if (!strcmp(mode, "once")) return run_once_cmd(cfg_path, delta, slot1, 0);
    if (!strcmp(mode, "restore")) return run_once_cmd(cfg_path, 0, 1, 1);

    fprintf(stderr, "Unknown mode: %s\n", mode);
    return 1;
}
