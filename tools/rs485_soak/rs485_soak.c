#define _GNU_SOURCE
#include <asm/termbits.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MIN_PKT_SIZE 17
#define MAX_PKT_SIZE 1024
#define MAGIC0 0xEB
#define MAGIC1 0x5A

/* 1 us resolution histogram up to 20,000 us (20 ms), plus overflow bucket */
#define HIST_MAX_US 20000
#define HIST_BINS (HIST_MAX_US + 1)

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint16_t crc16_ccitt(const uint8_t *buf, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)buf[i] << 8;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static int open_tty_baud(const char *path, uint32_t baud) {
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "open(%s): %s\n", path, strerror(errno));
        return -1;
    }
    struct termios2 tio;
    memset(&tio, 0, sizeof(tio));
    if (ioctl(fd, TCGETS2, &tio) < 0) {
        fprintf(stderr, "TCGETS2(%s): %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }
    tio.c_iflag = 0;
    tio.c_oflag = 0;
    tio.c_lflag = 0;
    tio.c_cflag = CS8 | CREAD | CLOCAL;
    tio.c_cflag &= ~CBAUD;
    tio.c_cflag |= BOTHER;
    tio.c_ispeed = baud;
    tio.c_ospeed = baud;
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 0;
    if (ioctl(fd, TCSETS2, &tio) < 0) {
        fprintf(stderr, "TCSETS2(%s, %u): %s\n", path, baud, strerror(errno));
        close(fd);
        return -1;
    }
    ioctl(fd, TCFLSH, TCIOFLUSH);
    return fd;
}

static void drain_fd(int fd) {
    uint8_t buf[1024];
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    while (poll(&pfd, 1, 5) > 0) {
        if (read(fd, buf, sizeof(buf)) <= 0)
            break;
    }
}

static int read_exact(int fd, uint8_t *buf, size_t len, int timeout_ms) {
    size_t got = 0;
    uint64_t dl = now_ns() + (uint64_t)timeout_ms * 1000000ULL;
    while (got < len && !g_stop) {
        uint64_t cur = now_ns();
        if (cur >= dl)
            return (int)got;
        int rem_ms = (int)((dl - cur + 999999ULL) / 1000000ULL);
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, rem_ms > 0 ? rem_ms : 1);
        if (pr > 0) {
            ssize_t n = read(fd, buf + got, len - got);
            if (n > 0)
                got += (size_t)n;
            else if (n < 0 && errno != EAGAIN && errno != EINTR)
                return -1;
        }
    }
    return (int)got;
}

static void build_pkt(uint8_t *pkt, size_t pkt_size, uint32_t seq, uint64_t ts_ns, uint8_t tag) {
    pkt[0] = MAGIC0;
    pkt[1] = MAGIC1;
    memcpy(pkt + 2, &seq, 4);
    memcpy(pkt + 6, &ts_ns, 8);
    pkt[14] = tag;
    for (size_t i = 15; i < pkt_size - 2; i++) {
        pkt[i] = (uint8_t)((seq + i) & 0xFF);
    }
    uint16_t crc = crc16_ccitt(pkt, pkt_size - 2);
    memcpy(pkt + pkt_size - 2, &crc, 2);
}

static int verify_pkt(const uint8_t *pkt, size_t pkt_size, uint32_t *seq_out, uint64_t *ts_out) {
    if (pkt[0] != MAGIC0 || pkt[1] != MAGIC1)
        return 0;
    uint16_t got_crc, exp_crc = crc16_ccitt(pkt, pkt_size - 2);
    memcpy(&got_crc, pkt + pkt_size - 2, 2);
    if (got_crc != exp_crc)
        return 0;
    memcpy(seq_out, pkt + 2, 4);
    memcpy(ts_out, pkt + 6, 8);
    return 1;
}

struct lat_stats {
    uint64_t sent;
    uint64_t ok;
    uint64_t lost;
    uint64_t bad_crc;
    uint64_t bad_seq;
    uint64_t over_1ms;
    uint64_t over_2ms;
    uint64_t min_ns;
    uint64_t max_ns;
    double sum_ns;
    uint64_t hist[HIST_BINS];
};

static void stats_reset(struct lat_stats *s) {
    memset(s, 0, sizeof(*s));
    s->min_ns = UINT64_MAX;
}

static void stats_record_ok(struct lat_stats *s, uint64_t lat_ns) {
    s->ok++;
    if (lat_ns < s->min_ns) s->min_ns = lat_ns;
    if (lat_ns > s->max_ns) s->max_ns = lat_ns;
    s->sum_ns += (double)lat_ns;
    if (lat_ns > 1000000ULL) s->over_1ms++;
    if (lat_ns > 2000000ULL) s->over_2ms++;
    uint64_t us = lat_ns / 1000ULL;
    if (us > HIST_MAX_US) us = HIST_MAX_US;
    s->hist[us]++;
}

static uint64_t hist_percentile_us(const struct lat_stats *s, double pct) {
    if (s->ok == 0) return 0;
    uint64_t target = (uint64_t)((double)s->ok * pct / 100.0);
    if (target == 0) target = 1;
    uint64_t acc = 0;
    for (uint64_t us = 0; us < HIST_BINS; us++) {
        acc += s->hist[us];
        if (acc >= target) return us;
    }
    return HIST_MAX_US;
}

static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_ts_fp = NULL;
static FILE *g_anom_fp = NULL;

struct pair_ctx {
    const char *name;
    const char *tx_dev;
    const char *rx_dev;
    uint32_t baud;
    uint32_t freq_hz;
    size_t pkt_size;
    uint32_t duration_s;
    uint32_t report_interval_s;
    uint64_t spike_thresh_us;
    int pingpong;
    struct lat_stats total;
    double actual_elapsed_s;
};

static void log_anomaly(double elapsed_s, const char *pair, uint32_t seq,
                        const char *type, double lat_us) {
    if (!g_anom_fp) return;
    pthread_mutex_lock(&g_log_mu);
    fprintf(g_anom_fp, "%.3f,%s,%u,%s,%.1f\n", elapsed_s, pair, seq, type, lat_us);
    fflush(g_anom_fp);
    pthread_mutex_unlock(&g_log_mu);
}

static void report_window(double elapsed_s, const char *pair,
                          const struct lat_stats *w, double win_s) {
    double rate = (win_s > 0.0) ? ((double)w->sent / win_s) : 0.0;
    double min_us = (w->ok > 0) ? ((double)w->min_ns / 1000.0) : 0.0;
    double avg_us = (w->ok > 0) ? ((w->sum_ns / (double)w->ok) / 1000.0) : 0.0;
    double max_us = (w->ok > 0) ? ((double)w->max_ns / 1000.0) : 0.0;
    uint64_t p50 = hist_percentile_us(w, 50.0);
    uint64_t p95 = hist_percentile_us(w, 95.0);
    uint64_t p99 = hist_percentile_us(w, 99.0);

    pthread_mutex_lock(&g_log_mu);
    printf("[%7.1fs] %-8s sent=%-5lu ok=%-5lu lost=%-3lu crc=%-2lu seq=%-2lu rate=%6.1fHz "
           "lat(us): min=%5.1f avg=%5.1f p50=%4lu p95=%4lu p99=%4lu max=%6.1f >1ms=%lu\n",
           elapsed_s, pair,
           (unsigned long)w->sent, (unsigned long)w->ok,
           (unsigned long)w->lost, (unsigned long)w->bad_crc, (unsigned long)w->bad_seq,
           rate, min_us, avg_us,
           (unsigned long)p50, (unsigned long)p95, (unsigned long)p99,
           max_us, (unsigned long)w->over_1ms);
    fflush(stdout);

    if (g_ts_fp) {
        fprintf(g_ts_fp, "%.3f,%s,%lu,%lu,%lu,%lu,%lu,%.2f,%.1f,%.1f,%lu,%lu,%lu,%.1f,%lu,%lu\n",
                elapsed_s, pair,
                (unsigned long)w->sent, (unsigned long)w->ok,
                (unsigned long)w->lost, (unsigned long)w->bad_crc, (unsigned long)w->bad_seq,
                rate, min_us, avg_us,
                (unsigned long)p50, (unsigned long)p95, (unsigned long)p99,
                max_us, (unsigned long)w->over_1ms, (unsigned long)w->over_2ms);
        fflush(g_ts_fp);
    }
    pthread_mutex_unlock(&g_log_mu);
}

static void *worker_fn(void *arg) {
    struct pair_ctx *ctx = (struct pair_ctx *)arg;
    stats_reset(&ctx->total);

    int tx_fd = open_tty_baud(ctx->tx_dev, ctx->baud);
    int rx_fd = open_tty_baud(ctx->rx_dev, ctx->baud);
    if (tx_fd < 0 || rx_fd < 0) {
        if (tx_fd >= 0) close(tx_fd);
        if (rx_fd >= 0) close(rx_fd);
        return NULL;
    }
    usleep(50000);
    drain_fd(tx_fd);
    drain_fd(rx_fd);

    uint8_t tx_pkt[MAX_PKT_SIZE], rx_pkt[MAX_PKT_SIZE];
    uint8_t rsp_pkt[MAX_PKT_SIZE], back_pkt[MAX_PKT_SIZE];

    struct lat_stats win;
    stats_reset(&win);

    uint64_t period_ns = 1000000000ULL / ctx->freq_hz;
    uint64_t t_start = now_ns();
    uint64_t t_end = t_start + (uint64_t)ctx->duration_s * 1000000000ULL;
    uint64_t t_win_start = t_start;
    uint64_t report_ns = (uint64_t)ctx->report_interval_s * 1000000000ULL;

    struct timespec next_ts;
    clock_gettime(CLOCK_MONOTONIC, &next_ts);

    uint32_t seq = 0;
    while (!g_stop) {
        next_ts.tv_nsec += (long)period_ns;
        while (next_ts.tv_nsec >= 1000000000L) {
            next_ts.tv_nsec -= 1000000000L;
            next_ts.tv_sec += 1;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next_ts, NULL);

        uint64_t t0 = now_ns();
        if (t0 >= t_end || g_stop)
            break;

        double elapsed_s = (double)(t0 - t_start) / 1e9;
        ctx->total.sent++;
        win.sent++;

        build_pkt(tx_pkt, ctx->pkt_size, seq, t0, 0x01);
        if (write(tx_fd, tx_pkt, ctx->pkt_size) != (ssize_t)ctx->pkt_size) {
            ctx->total.lost++;
            win.lost++;
            log_anomaly(elapsed_s, ctx->name, seq, "TX_WRITE_ERR", 0.0);
            seq++;
            goto check_report;
        }

        int n = read_exact(rx_fd, rx_pkt, ctx->pkt_size, 50);
        if (n != (int)ctx->pkt_size) {
            ctx->total.lost++;
            win.lost++;
            log_anomaly(elapsed_s, ctx->name, seq, "RX_TIMEOUT", 0.0);
            drain_fd(rx_fd);
            seq++;
            goto check_report;
        }

        uint32_t rseq = 0;
        uint64_t rts = 0;
        if (!verify_pkt(rx_pkt, ctx->pkt_size, &rseq, &rts)) {
            ctx->total.bad_crc++;
            win.bad_crc++;
            log_anomaly(elapsed_s, ctx->name, seq, "RX_BAD_CRC", 0.0);
            drain_fd(rx_fd);
            seq++;
            goto check_report;
        }
        if (rseq != seq) {
            ctx->total.bad_seq++;
            win.bad_seq++;
            log_anomaly(elapsed_s, ctx->name, seq, "RX_BAD_SEQ", 0.0);
            drain_fd(rx_fd);
            seq++;
            goto check_report;
        }

        if (ctx->pingpong) {
            build_pkt(rsp_pkt, ctx->pkt_size, seq, t0, 0x02);
            if (write(rx_fd, rsp_pkt, ctx->pkt_size) != (ssize_t)ctx->pkt_size) {
                ctx->total.lost++;
                win.lost++;
                log_anomaly(elapsed_s, ctx->name, seq, "PONG_WRITE_ERR", 0.0);
                seq++;
                goto check_report;
            }
            int n2 = read_exact(tx_fd, back_pkt, ctx->pkt_size, 50);
            if (n2 != (int)ctx->pkt_size) {
                ctx->total.lost++;
                win.lost++;
                log_anomaly(elapsed_s, ctx->name, seq, "PONG_TIMEOUT", 0.0);
                drain_fd(tx_fd);
                seq++;
                goto check_report;
            }
            if (!verify_pkt(back_pkt, ctx->pkt_size, &rseq, &rts)) {
                ctx->total.bad_crc++;
                win.bad_crc++;
                log_anomaly(elapsed_s, ctx->name, seq, "PONG_BAD_CRC", 0.0);
                drain_fd(tx_fd);
                seq++;
                goto check_report;
            }
            if (rseq != seq) {
                ctx->total.bad_seq++;
                win.bad_seq++;
                log_anomaly(elapsed_s, ctx->name, seq, "PONG_BAD_SEQ", 0.0);
                drain_fd(tx_fd);
                seq++;
                goto check_report;
            }
        }

        uint64_t t1 = now_ns();
        uint64_t lat_ns = t1 - t0;
        stats_record_ok(&ctx->total, lat_ns);
        stats_record_ok(&win, lat_ns);

        if (ctx->spike_thresh_us > 0 && lat_ns > ctx->spike_thresh_us * 1000ULL) {
            log_anomaly(elapsed_s, ctx->name, seq, "LAT_SPIKE", (double)lat_ns / 1000.0);
        }
        seq++;

check_report:
        {
            uint64_t now = now_ns();
            if (now - t_win_start >= report_ns) {
                double win_s = (double)(now - t_win_start) / 1e9;
                report_window((double)(now - t_start) / 1e9, ctx->name, &win, win_s);
                stats_reset(&win);
                t_win_start = now;
            }
        }
    }

    uint64_t t_final = now_ns();
    if (win.sent > 0) {
        double win_s = (double)(t_final - t_win_start) / 1e9;
        report_window((double)(t_final - t_start) / 1e9, ctx->name, &win, win_s);
    }
    ctx->actual_elapsed_s = (double)(t_final - t_start) / 1e9;

    close(tx_fd);
    close(rx_fd);
    return NULL;
}

static void write_summary_and_hist(FILE *fp, const char *out_dir, const struct pair_ctx *ctx) {
    const struct lat_stats *s = &ctx->total;
    double min_us = (s->ok > 0) ? ((double)s->min_ns / 1000.0) : 0.0;
    double avg_us = (s->ok > 0) ? ((s->sum_ns / (double)s->ok) / 1000.0) : 0.0;
    double max_us = (s->ok > 0) ? ((double)s->max_ns / 1000.0) : 0.0;
    double rate = (ctx->actual_elapsed_s > 0.0) ? ((double)s->sent / ctx->actual_elapsed_s) : 0.0;
    double loss_pct = (s->sent > 0) ? (100.0 * (double)(s->lost + s->bad_crc + s->bad_seq) / (double)s->sent) : 0.0;

    fprintf(fp,
            "=== Pair: %s (%s %s %s) ===\n"
            "  duration_s : %.2f\n"
            "  sent       : %lu (avg %.2f Hz)\n"
            "  ok         : %lu\n"
            "  lost       : %lu\n"
            "  bad_crc    : %lu\n"
            "  bad_seq    : %lu\n"
            "  error_rate : %.6f%%\n"
            "  latency_us : min=%.1f avg=%.1f p50=%lu p90=%lu p95=%lu p99=%lu p99.9=%lu p99.99=%lu max=%.1f\n"
            "  over_1ms   : %lu (%.4f%%)\n"
            "  over_2ms   : %lu (%.4f%%)\n\n",
            ctx->name, ctx->tx_dev, ctx->pingpong ? "<->" : "->", ctx->rx_dev,
            ctx->actual_elapsed_s,
            (unsigned long)s->sent, rate,
            (unsigned long)s->ok,
            (unsigned long)s->lost,
            (unsigned long)s->bad_crc,
            (unsigned long)s->bad_seq,
            loss_pct,
            min_us, avg_us,
            (unsigned long)hist_percentile_us(s, 50.0),
            (unsigned long)hist_percentile_us(s, 90.0),
            (unsigned long)hist_percentile_us(s, 95.0),
            (unsigned long)hist_percentile_us(s, 99.0),
            (unsigned long)hist_percentile_us(s, 99.9),
            (unsigned long)hist_percentile_us(s, 99.99),
            max_us,
            (unsigned long)s->over_1ms, s->ok ? 100.0 * s->over_1ms / s->ok : 0.0,
            (unsigned long)s->over_2ms, s->ok ? 100.0 * s->over_2ms / s->ok : 0.0);

    if (out_dir) {
        char hpath[512];
        snprintf(hpath, sizeof(hpath), "%s/histogram_%s.csv", out_dir, ctx->name);
        FILE *hf = fopen(hpath, "w");
        if (hf) {
            fprintf(hf, "latency_us,count\n");
            for (uint64_t us = 0; us < HIST_BINS; us++) {
                if (s->hist[us] > 0)
                    fprintf(hf, "%lu,%lu\n", (unsigned long)us, (unsigned long)s->hist[us]);
            }
            fclose(hf);
        }
    }
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  -m, --mode <dual|single|pingpong>  Test mode (default: dual)\n"
            "  -d, --duration <sec>               Duration in seconds (default: 1800 = 30 min)\n"
            "  -b, --baud <bps>                   Baud rate (default: 8000000)\n"
            "  -f, --freq <hz>                    Control frequency Hz (default: 1000)\n"
            "  -s, --pkt-size <bytes>             Packet size >=17 (default: 17)\n"
            "  -r, --report-interval <sec>        Window report interval sec (default: 10)\n"
            "  -t, --spike-us <us>                Log latency spikes above threshold (default: 2000)\n"
            "  -o, --out-dir <dir>                Output directory for CSV/summary\n"
            "      --pair-a <tx,rx>               Pair A devices (default: /dev/ttyEB0,/dev/ttyEB1)\n"
            "      --pair-b <tx,rx>               Pair B devices (default: /dev/ttyEB2,/dev/ttyEB3)\n"
            "  -h, --help                         Show this help\n",
            prog);
}

static int split_pair(const char *spec, char *a, size_t alen, char *b, size_t blen) {
    const char *sep = strchr(spec, ',');
    if (!sep) return -1;
    size_t la = (size_t)(sep - spec);
    size_t lb = strlen(sep + 1);
    if (la == 0 || lb == 0 || la >= alen || lb >= blen) return -1;
    memcpy(a, spec, la);
    a[la] = '\0';
    memcpy(b, sep + 1, lb + 1);
    return 0;
}

int main(int argc, char **argv) {
    const char *mode = "dual";
    uint32_t duration_s = 1800;
    uint32_t baud = 8000000;
    uint32_t freq_hz = 1000;
    size_t pkt_size = 17;
    uint32_t report_interval_s = 10;
    uint64_t spike_thresh_us = 2000;
    const char *out_dir = NULL;
    char a_tx[128] = "/dev/ttyEB0", a_rx[128] = "/dev/ttyEB1";
    char b_tx[128] = "/dev/ttyEB2", b_rx[128] = "/dev/ttyEB3";

    static struct option opts[] = {
        {"mode", required_argument, 0, 'm'},
        {"duration", required_argument, 0, 'd'},
        {"baud", required_argument, 0, 'b'},
        {"freq", required_argument, 0, 'f'},
        {"pkt-size", required_argument, 0, 's'},
        {"report-interval", required_argument, 0, 'r'},
        {"spike-us", required_argument, 0, 't'},
        {"out-dir", required_argument, 0, 'o'},
        {"pair-a", required_argument, 0, 1001},
        {"pair-b", required_argument, 0, 1002},
        {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0}
    };

    int c;
    while ((c = getopt_long(argc, argv, "m:d:b:f:s:r:t:o:h", opts, NULL)) != -1) {
        switch (c) {
        case 'm': mode = optarg; break;
        case 'd': duration_s = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'b': baud = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'f': freq_hz = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 's': pkt_size = (size_t)strtoul(optarg, NULL, 10); break;
        case 'r': report_interval_s = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 't': spike_thresh_us = strtoull(optarg, NULL, 10); break;
        case 'o': out_dir = optarg; break;
        case 1001:
            if (split_pair(optarg, a_tx, sizeof(a_tx), a_rx, sizeof(a_rx)) < 0) {
                fprintf(stderr, "Invalid --pair-a format (expected tx,rx)\n");
                return 2;
            }
            break;
        case 1002:
            if (split_pair(optarg, b_tx, sizeof(b_tx), b_rx, sizeof(b_rx)) < 0) {
                fprintf(stderr, "Invalid --pair-b format (expected tx,rx)\n");
                return 2;
            }
            break;
        case 'h':
        default:
            usage(argv[0]);
            return c == 'h' ? 0 : 2;
        }
    }

    if (pkt_size < MIN_PKT_SIZE || pkt_size > MAX_PKT_SIZE || freq_hz == 0 || duration_s == 0) {
        fprintf(stderr, "Invalid parameters (pkt_size=%zu, freq=%u, duration=%u)\n",
                pkt_size, freq_hz, duration_s);
        return 2;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (out_dir) {
        mkdir(out_dir, 0755);
        char path[512];
        snprintf(path, sizeof(path), "%s/timeseries.csv", out_dir);
        g_ts_fp = fopen(path, "w");
        if (g_ts_fp) {
            fprintf(g_ts_fp,
                    "elapsed_s,pair,sent,ok,lost,bad_crc,bad_seq,rate_hz,"
                    "min_us,avg_us,p50_us,p95_us,p99_us,max_us,over_1ms,over_2ms\n");
        }
        snprintf(path, sizeof(path), "%s/anomalies.csv", out_dir);
        g_anom_fp = fopen(path, "w");
        if (g_anom_fp) {
            fprintf(g_anom_fp, "elapsed_s,pair,seq,type,latency_us\n");
        }
    }

    printf("RS-485 Soak Test: mode=%s duration=%us (%.1f min) baud=%u freq=%uHz pkt=%zuB report=%us spike>%luus\n",
           mode, duration_s, duration_s / 60.0, baud, freq_hz, pkt_size,
           report_interval_s, (unsigned long)spike_thresh_us);
    printf("Press Ctrl+C to stop early and dump full summary.\n\n");

    struct pair_ctx ctx_a = {
        .name = "pair_a", .tx_dev = a_tx, .rx_dev = a_rx,
        .baud = baud, .freq_hz = freq_hz, .pkt_size = pkt_size,
        .duration_s = duration_s, .report_interval_s = report_interval_s,
        .spike_thresh_us = spike_thresh_us,
        .pingpong = (strcmp(mode, "pingpong") == 0)
    };
    struct pair_ctx ctx_b = {
        .name = "pair_b", .tx_dev = b_tx, .rx_dev = b_rx,
        .baud = baud, .freq_hz = freq_hz, .pkt_size = pkt_size,
        .duration_s = duration_s, .report_interval_s = report_interval_s,
        .spike_thresh_us = spike_thresh_us,
        .pingpong = 0
    };

    int is_dual = (strcmp(mode, "dual") == 0);
    if (!is_dual && strcmp(mode, "single") != 0 && strcmp(mode, "pingpong") != 0) {
        fprintf(stderr, "Unknown mode: %s\n", mode);
        return 2;
    }

    if (is_dual) {
        pthread_t ta, tb;
        pthread_create(&ta, NULL, worker_fn, &ctx_a);
        pthread_create(&tb, NULL, worker_fn, &ctx_b);
        pthread_join(ta, NULL);
        pthread_join(tb, NULL);
    } else {
        worker_fn(&ctx_a);
    }

    printf("\n==================== FINAL SUMMARY ====================\n");
    write_summary_and_hist(stdout, out_dir, &ctx_a);
    if (is_dual) {
        write_summary_and_hist(stdout, out_dir, &ctx_b);
    }

    if (out_dir) {
        char spath[512];
        snprintf(spath, sizeof(spath), "%s/summary.txt", out_dir);
        FILE *sf = fopen(spath, "w");
        if (sf) {
            fprintf(sf, "mode=%s duration_target=%us baud=%u freq=%uHz pkt=%zuB\n\n",
                    mode, duration_s, baud, freq_hz, pkt_size);
            write_summary_and_hist(sf, NULL, &ctx_a);
            if (is_dual) write_summary_and_hist(sf, NULL, &ctx_b);
            fclose(sf);
        }
    }

    if (g_ts_fp) fclose(g_ts_fp);
    if (g_anom_fp) fclose(g_anom_fp);
    return 0;
}
