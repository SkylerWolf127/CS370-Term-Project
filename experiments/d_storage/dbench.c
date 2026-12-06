/*
 * dbench: the mechanism D storage experiment harness. See README.md here.
 *
 *   dbench log   --policy nosync|each|batchN --dir D --lines L --interval-ms M
 *                --size B [--ack] [--csv FILE --run R]
 *   dbench state --mode atomic|naive --dir D --interval-ms M [--lines L] [--ack]
 *                [--csv FILE --run R]
 *   dbench verify-log   --dir D [--last-ack S]
 *   dbench verify-state --dir D --last-ack S
 *   dbench env --dir D
 *
 * --lines 0 (the default for state) runs until SIGTERM, SIGINT or a reset.
 * Lines beginning "# " on stdout are the environment block and the summary;
 * with --ack, "ACK <seq>" follows each point the policy treats as durable.
 *
 * Exit: 0 ok, 1 I/O or memory error, 2 usage, 3 refused (tmpfs/overlayfs),
 * 4 stdout (the witness) went away. A signal stops the run cleanly (exit 0).
 */
#define _GNU_SOURCE

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "dbench_core.h"
#include "log.h"

enum { EX_OK = 0, EX_IO = 1, EX_USAGE = 2, EX_REFUSED = 3, EX_WITNESS = 4 };

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

struct opts {
    const char *policy, *mode, *dir, *csv;
    unsigned long long lines, interval_ms, size, run;
    long long last_ack;
    bool ack, have_lines;
};

static int usage(void)
{
    fprintf(stderr,
            "usage: dbench log --policy nosync|each|batchN --dir D --lines L --interval-ms M\n"
            "                  --size B [--ack] [--csv FILE --run R]\n"
            "       dbench state --mode atomic|naive --dir D --interval-ms M [--lines L] [--ack]\n"
            "                  [--csv FILE --run R]\n"
            "       dbench verify-log --dir D [--last-ack S]\n"
            "       dbench verify-state --dir D --last-ack S\n"
            "       dbench env --dir D\n");
    return EX_USAGE;
}

static bool parse_num(const char *s, unsigned long long *out)
{
    if (!s || *s < '0' || *s > '9')
        return false;
    char *end;
    errno = 0;
    *out = strtoull(s, &end, 10);
    return errno == 0 && *end == '\0';
}

static int parse_opts(int argc, char **argv, struct opts *o)
{
    *o = (struct opts){ .size = DBENCH_LINE_DEFAULT, .run = 1, .last_ack = -1 };
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        unsigned long long n;
        if (strcmp(a, "--ack") == 0) {
            o->ack = true;
            continue;
        }
        if (!v)
            return -1;
        i++;
        if (strcmp(a, "--policy") == 0)
            o->policy = v;
        else if (strcmp(a, "--mode") == 0)
            o->mode = v;
        else if (strcmp(a, "--dir") == 0)
            o->dir = v;
        else if (strcmp(a, "--csv") == 0)
            o->csv = v;
        else if (strcmp(a, "--lines") == 0 && parse_num(v, &o->lines))
            o->have_lines = true;
        else if (strcmp(a, "--interval-ms") == 0 && parse_num(v, &o->interval_ms))
            ;
        else if (strcmp(a, "--size") == 0 && parse_num(v, &o->size))
            ;
        else if (strcmp(a, "--run") == 0 && parse_num(v, &o->run))
            ;
        else if (strcmp(a, "--last-ack") == 0 && parse_num(v, &n) && n <= INT64_MAX)
            o->last_ack = (long long)n;
        else
            return -1;
    }
    return o->dir ? 0 : -1;
}

static int64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* Sleep until `next` (CLOCK_MONOTONIC ns), or until a stop signal. */
static void sleep_until(int64_t next)
{
    struct timespec ts = { (time_t)(next / 1000000000), (long)(next % 1000000000) };
    while (!g_stop && clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
        ;
}

/* "ACK <seq>" and flush: the witness on the other machine records it.
 * false if stdout is gone. */
static bool ack(uint64_t seq)
{
    return printf("ACK %llu\n", (unsigned long long)seq) > 0 && fflush(stdout) == 0;
}

static void setup_signals(void)
{
    struct sigaction sa = { 0 };
    sa.sa_handler = on_signal;  /* no SA_RESTART: a sleep returns at once */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);  /* a dead witness shows up as a write error */
}

/* mkdir D (one level) if needed, statfs it, print the environment. */
static int prepare_dir(const char *dir)
{
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "dbench: mkdir %s: %s\n", dir, strerror(errno));
        return EX_IO;
    }
    int rc = dbench_check_dir(dir, stdout);
    if (rc < 0)
        return EX_IO;
    if (rc > 0)
        return EX_REFUSED;
    dbench_print_env(dir, stdout);
    fflush(stdout);
    return EX_OK;
}

static int64_t *alloc_latencies(const struct opts *o)
{
    if (!o->csv)
        return NULL;
    int64_t *lat = calloc((size_t)o->lines, sizeof *lat);
    if (!lat)
        fprintf(stderr, "dbench: out of memory for %llu latencies\n", o->lines);
    return lat;
}

/* Append "arm,run,i,latency_ns" rows (a header first if the file is new). */
static int write_csv(const struct opts *o, const char *arm, const int64_t *lat, uint64_t n)
{
    FILE *f = fopen(o->csv, "a");
    if (!f) {
        fprintf(stderr, "dbench: cannot open %s: %s\n", o->csv, strerror(errno));
        return -1;
    }
    if (ftell(f) == 0)
        fprintf(f, "arm,run,i,latency_ns\n");
    for (uint64_t i = 0; i < n; i++)
        fprintf(f, "%s,%llu,%llu,%lld\n", arm, o->run, (unsigned long long)i + 1,
                (long long)lat[i]);
    if (fclose(f) != 0) {
        fprintf(stderr, "dbench: writing %s: %s\n", o->csv, strerror(errno));
        return -1;
    }
    return 0;
}

static int cmd_log(const struct opts *o)
{
    struct dbench_policy p;
    char line[DBENCH_LINE_MAX + 1], arm[32];
    if (!o->policy || dbench_parse_policy(o->policy, &p) != 0
        || o->size < DBENCH_LINE_MIN || o->size > DBENCH_LINE_MAX
        || (o->csv && o->lines == 0))
        return usage();
    dbench_policy_name(&p, arm, sizeof arm);
    int rc = prepare_dir(o->dir);
    if (rc != EX_OK)
        return rc;
    int64_t *lat = alloc_latencies(o);
    if (o->csv && !lat)
        return EX_IO;

    dbench_hook_init(&p, NULL);
    log_set_sync(dbench_sync_hook);  /* the production writer, our policy */
    struct session_log log;
    if (log_open(&log, o->dir, time(NULL)) != 0) {
        fprintf(stderr, "dbench: log_open %s: %s\n", o->dir, strerror(errno));
        free(lat);
        return EX_IO;
    }
    printf("# arm=%s file=%s size=%llu interval_ms=%llu\n", arm, log.path, o->size,
           o->interval_ms);
    fflush(stdout);

    uint64_t acked = 0, written = 0, sync_failures = 0;
    int64_t t0 = mono_ns(), next = t0;
    rc = EX_OK;
    for (uint64_t seq = 1; !g_stop && (o->lines == 0 || seq <= o->lines); seq++) {
        dbench_format_line(line, sizeof line, seq, (size_t)o->size);
        int64_t a = mono_ns();
        int w = log_write_line(&log, line);
        int64_t b = mono_ns();
        if (w < 0) {
            fprintf(stderr, "dbench: write line %llu: %s\n", (unsigned long long)seq,
                    strerror(errno));
            rc = EX_IO;
            break;
        }
        if (w == 1 && sync_failures++ == 0)
            fprintf(stderr, "dbench: fsync failed at line %llu: %s\n",
                    (unsigned long long)seq, strerror(errno));
        if (lat)
            lat[seq - 1] = b - a;
        written = seq;
        if (o->ack && dbench_hook_durable() > acked) {
            acked = dbench_hook_durable();
            if (!ack(acked)) {
                rc = EX_WITNESS;
                break;
            }
        }
        if (o->interval_ms) {
            next += (int64_t)o->interval_ms * 1000000;
            sleep_until(next);
        }
    }
    if (dbench_hook_close(fileno(log.fp)) != 0)
        sync_failures++;
    int64_t wall = mono_ns() - t0;
    if (rc == EX_OK && o->ack && dbench_hook_durable() > acked && !ack(dbench_hook_durable()))
        rc = EX_WITNESS;
    if (log_close(&log) != 0 && rc == EX_OK)
        rc = EX_IO;
    log_set_sync(NULL);
    if (lat && write_csv(o, arm, lat, written) != 0 && rc == EX_OK)
        rc = EX_IO;
    free(lat);
    printf("# summary arm=%s run=%llu lines=%llu wall_ns=%lld sync_failures=%llu\n", arm,
           o->run, (unsigned long long)written, (long long)wall,
           (unsigned long long)sync_failures);
    fflush(stdout);
    return rc;
}

static int cmd_state(const struct opts *o)
{
    enum dbench_state_mode m;
    if (!o->mode || dbench_parse_state_mode(o->mode, &m) != 0 || (o->csv && o->lines == 0))
        return usage();
    int rc = prepare_dir(o->dir);
    if (rc != EX_OK)
        return rc;
    int64_t *lat = alloc_latencies(o);
    if (o->csv && !lat)
        return EX_IO;
    printf("# arm=%s file=%s/%s interval_ms=%llu\n", o->mode, o->dir, DBENCH_STATE_FILE,
           o->interval_ms);
    fflush(stdout);

    uint64_t written = 0;
    int64_t t0 = mono_ns(), next = t0;
    for (uint64_t seq = 1; !g_stop && (o->lines == 0 || seq <= o->lines); seq++) {
        int64_t a = mono_ns();
        int w = dbench_state_write(o->dir, m, (int64_t)seq);
        int64_t b = mono_ns();
        if (w != 0) {
            fprintf(stderr, "dbench: state write %llu: %s\n", (unsigned long long)seq,
                    strerror(errno));
            rc = EX_IO;
            break;
        }
        if (lat)
            lat[seq - 1] = b - a;
        written = seq;
        if (o->ack && !ack(seq)) {
            rc = EX_WITNESS;
            break;
        }
        if (o->interval_ms) {
            next += (int64_t)o->interval_ms * 1000000;
            sleep_until(next);
        }
    }
    int64_t wall = mono_ns() - t0;
    if (lat && write_csv(o, o->mode, lat, written) != 0 && rc == EX_OK)
        rc = EX_IO;
    free(lat);
    printf("# summary arm=%s run=%llu lines=%llu wall_ns=%lld sync_failures=0\n", o->mode,
           o->run, (unsigned long long)written, (long long)wall);
    fflush(stdout);
    return rc;
}

int main(int argc, char **argv)
{
    struct opts o;
    if (argc < 2 || parse_opts(argc, argv, &o) != 0)
        return usage();
    setup_signals();
    const char *cmd = argv[1];
    if (strcmp(cmd, "log") == 0)
        return cmd_log(&o);
    if (strcmp(cmd, "state") == 0)
        return cmd_state(&o);
    if (strcmp(cmd, "verify-log") == 0) {
        struct dbench_log_report r;
        if (dbench_verify_log_dir(o.dir, &r) != 0)
            return EX_IO;
        dbench_print_log_report(stdout, &r, o.last_ack);
        return EX_OK;
    }
    if (strcmp(cmd, "verify-state") == 0) {
        if (o.last_ack < 0)
            return usage();
        struct dbench_state_report r;
        if (dbench_verify_state(o.dir, o.last_ack, &r) != 0)
            return EX_IO;
        dbench_print_state_report(stdout, &r);
        return EX_OK;
    }
    if (strcmp(cmd, "env") == 0) {
        int rc = dbench_check_dir(o.dir, stdout);
        dbench_print_env(o.dir, stdout);
        return rc < 0 ? EX_IO : rc > 0 ? EX_REFUSED : EX_OK;
    }
    return usage();
}
