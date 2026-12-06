/*
 * Mechanism D harness (experiments/d_storage), hardware-free: the batch sync
 * hook driving the production log writer, verify-log and verify-state on
 * synthetic files, the naive arm's bytes, the --ack format, the tmpfs
 * refusal, and analyze.py --selftest.
 */
#define _POSIX_C_SOURCE 200809L

#include "dbench_core.h"
#include "log.h"
#include "state.h"
#include "test.h"

#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define WORK "build/tests/dbench_tmp"
#define DBENCH "build/dbench"

/* ---- batch hook -------------------------------------------------------- */

static uint64_t g_calls[64];
static int g_ncalls;

static int counting_fsync(int fd)
{
    (void)fd;
    if (g_ncalls < 64)
        g_calls[g_ncalls] = dbench_hook_lines();
    g_ncalls++;
    return 0;
}

/* Write `lines` lines through log_write_line with policy `name`, close. */
static void run_policy(const char *name, int lines, const char *dir)
{
    struct dbench_policy p;
    CHECK_EQ(dbench_parse_policy(name, &p), 0);
    g_ncalls = 0;
    dbench_hook_init(&p, counting_fsync);
    log_set_sync(dbench_sync_hook);
    struct session_log log;
    CHECK_EQ(log_open(&log, dir, 1796229600), 0);
    char line[DBENCH_LINE_MAX + 1];
    for (int i = 1; i <= lines; i++) {
        CHECK_EQ(dbench_format_line(line, sizeof line, (uint64_t)i, 200), 0);
        CHECK_EQ(log_write_line(&log, line), 0);
    }
    CHECK_EQ(dbench_hook_close(fileno(log.fp)), 0);
    CHECK_EQ(log_close(&log), 0);
    log_set_sync(NULL);
}

static void test_batch_hook(void)
{
    struct dbench_policy p;
    CHECK_EQ(dbench_parse_policy("batch0", &p), -1);
    CHECK_EQ(dbench_parse_policy("batch", &p), -1);
    CHECK_EQ(dbench_parse_policy("batch5x", &p), -1);
    CHECK_EQ(dbench_parse_policy("sometimes", &p), -1);
    CHECK_EQ(dbench_parse_policy("batch30", &p), 0);
    CHECK_EQ(p.kind, DB_BATCH);
    CHECK_EQ(p.n, 30);

    run_policy("batch5", 12, WORK "/hook_b5");
    CHECK_EQ(g_ncalls, 3);  /* lines 5, 10, then once at close */
    CHECK_EQ(g_calls[0], 5);
    CHECK_EQ(g_calls[1], 10);
    CHECK_EQ(g_calls[2], 12);
    CHECK_EQ(dbench_hook_durable(), 12);

    run_policy("batch5", 10, WORK "/hook_b5b");
    CHECK_EQ(g_ncalls, 3);  /* 5, 10, and close still syncs once */

    run_policy("each", 12, WORK "/hook_each");
    CHECK_EQ(g_ncalls, 12);
    for (int i = 0; i < 12; i++)
        CHECK_EQ(g_calls[i], i + 1);

    run_policy("nosync", 12, WORK "/hook_nosync");
    CHECK_EQ(g_ncalls, 0);
    CHECK_EQ(dbench_hook_durable(), 12);  /* the policy's own "done": fflush */

    /* batch: what counts as durable between syncs */
    dbench_parse_policy("batch5", &p);
    dbench_hook_init(&p, counting_fsync);
    for (int i = 0; i < 7; i++)
        dbench_sync_hook(-1);
    CHECK_EQ(dbench_hook_durable(), 5);
}

/* ---- lines and verify-log ---------------------------------------------- */

static void test_lines(void)
{
    char a[DBENCH_LINE_MAX + 1];
    uint64_t seq = 0;
    CHECK_EQ(dbench_format_line(a, sizeof a, 42, 200), 0);
    CHECK_EQ(strlen(a), 199);  /* + log_write_line's '\n' = 200 */
    CHECK(strncmp(a, "seq=0000000042 ", 15) == 0);
    CHECK(dbench_check_line(a, strlen(a), &seq));
    CHECK_EQ(seq, 42);
    a[100] ^= 1;
    CHECK(!dbench_check_line(a, strlen(a), &seq));
    CHECK_EQ(dbench_format_line(a, sizeof a, 1, DBENCH_LINE_MIN - 1), -1);
    CHECK_EQ(dbench_format_line(a, sizeof a, 1, DBENCH_LINE_MAX + 1), -1);
    CHECK_EQ(dbench_crc32("123456789", 9), 0xCBF43926u);  /* the standard check value */
}

/* A session file in `dir` with lines `from`..`to`, skipping `skip`, the line
 * `bad` with one byte flipped, then `tail` raw bytes (no newline). */
static void make_log(const char *dir, int from, int to, int skip, int bad, const char *tail,
                     size_t tail_len)
{
    mkdir(dir, 0755);
    char path[256];
    snprintf(path, sizeof path, "%s/session_20261205_120000.txt", dir);
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    if (!f)
        return;
    char line[DBENCH_LINE_MAX + 1];
    for (int i = from; i <= to; i++) {
        if (i == skip)
            continue;
        dbench_format_line(line, sizeof line, (uint64_t)i, 200);
        if (i == bad)
            line[50] = '#';
        fprintf(f, "%s\n", line);
    }
    if (tail_len)
        fwrite(tail, 1, tail_len, f);
    fclose(f);
}

static void report_str(const struct dbench_log_report *r, int64_t last_ack, char *buf,
                       size_t len)
{
    FILE *f = fmemopen(buf, len, "w");
    CHECK(f != NULL);
    if (!f)
        return;
    dbench_print_log_report(f, r, last_ack);
    fclose(f);
}

static void test_verify_log(void)
{
    struct dbench_log_report r;
    char out[256];

    make_log(WORK "/v_clean", 1, 10, 0, 0, NULL, 0);
    CHECK_EQ(dbench_verify_log_dir(WORK "/v_clean", &r), 0);
    CHECK_EQ(r.present_max, 10);
    CHECK_EQ(r.lines, 10);
    CHECK_EQ(r.holes, 0);
    CHECK_EQ(r.torn_tail, 0);
    CHECK_EQ(r.bad_checksums, 0);
    CHECK_EQ(r.file_missing, 0);
    report_str(&r, 10, out, sizeof out);
    CHECK_STR(out, "present_max=10 lost_acked=0 holes=0 torn_tail=0 bad_checksums=0"
                   " file_missing=0 lines=10\n");

    make_log(WORK "/v_tail", 1, 7, 0, 0, NULL, 0);  /* acked 10, 8..10 lost */
    CHECK_EQ(dbench_verify_log_dir(WORK "/v_tail", &r), 0);
    CHECK_EQ(r.present_max, 7);
    CHECK_EQ(r.holes, 0);
    CHECK_EQ(r.torn_tail, 0);
    report_str(&r, 10, out, sizeof out);
    CHECK(strstr(out, " lost_acked=3 ") != NULL);
    report_str(&r, 5, out, sizeof out);  /* more present than acked: no loss */
    CHECK(strstr(out, " lost_acked=0 ") != NULL);
    report_str(&r, -1, out, sizeof out);  /* no --last-ack */
    CHECK(strstr(out, "lost_acked") == NULL);

    make_log(WORK "/v_hole", 1, 10, 4, 0, NULL, 0);
    CHECK_EQ(dbench_verify_log_dir(WORK "/v_hole", &r), 0);
    CHECK_EQ(r.present_max, 10);
    CHECK_EQ(r.holes, 1);
    CHECK_EQ(r.torn_tail, 0);
    CHECK_EQ(r.bad_checksums, 0);

    char partial[DBENCH_LINE_MAX + 1];
    dbench_format_line(partial, sizeof partial, 6, 200);
    make_log(WORK "/v_torn", 1, 5, 0, 0, partial, 80);  /* line 6 cut, no '\n' */
    CHECK_EQ(dbench_verify_log_dir(WORK "/v_torn", &r), 0);
    CHECK_EQ(r.present_max, 5);
    CHECK_EQ(r.lines, 5);
    CHECK_EQ(r.torn_tail, 1);
    CHECK_EQ(r.bad_checksums, 0);
    CHECK_EQ(r.holes, 0);

    char zeros[200] = { 0 };  /* delayed allocation's classic: a zero-filled tail */
    make_log(WORK "/v_zero", 1, 5, 0, 0, zeros, sizeof zeros);
    CHECK_EQ(dbench_verify_log_dir(WORK "/v_zero", &r), 0);
    CHECK_EQ(r.present_max, 5);
    CHECK_EQ(r.torn_tail, 1);

    make_log(WORK "/v_badlast", 1, 5, 0, 5, NULL, 0);  /* full last line, bad crc */
    CHECK_EQ(dbench_verify_log_dir(WORK "/v_badlast", &r), 0);
    CHECK_EQ(r.present_max, 4);
    CHECK_EQ(r.torn_tail, 1);
    CHECK_EQ(r.bad_checksums, 0);

    make_log(WORK "/v_bad", 1, 10, 0, 3, NULL, 0);  /* garbage mid-file */
    CHECK_EQ(dbench_verify_log_dir(WORK "/v_bad", &r), 0);
    CHECK_EQ(r.present_max, 10);
    CHECK_EQ(r.bad_checksums, 1);
    CHECK_EQ(r.holes, 1);  /* line 3 is not present */
    CHECK_EQ(r.torn_tail, 0);

    mkdir(WORK "/v_missing", 0755);  /* directory, no session file */
    CHECK_EQ(dbench_verify_log_dir(WORK "/v_missing", &r), 0);
    CHECK_EQ(r.file_missing, 1);
    CHECK_EQ(r.present_max, 0);
    report_str(&r, 3, out, sizeof out);
    CHECK(strstr(out, " lost_acked=3 ") != NULL);
    CHECK_EQ(dbench_verify_log_dir(WORK "/v_nodir", &r), 0);  /* no directory at all */
    CHECK_EQ(r.file_missing, 1);

    make_log(WORK "/v_empty", 1, 0, 0, 0, NULL, 0);
    CHECK_EQ(dbench_verify_log_dir(WORK "/v_empty", &r), 0);
    CHECK_EQ(r.file_missing, 0);
    CHECK_EQ(r.lines, 0);
    CHECK_EQ(r.torn_tail, 0);
}

/* ---- state ------------------------------------------------------------- */

static void write_file(const char *path, const char *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    if (!f)
        return;
    CHECK_EQ(fwrite(data, 1, len, f), len);
    fclose(f);
}

static void test_state(void)
{
    /* The naive ablation writes exactly the bytes the shipped save writes. */
    mkdir(WORK "/s_bytes", 0755);
    CHECK_EQ(dbench_state_write(WORK "/s_bytes", DS_ATOMIC, 77), 0);
    char want[512], got[512] = "";
    int n = dbench_state_format(want, sizeof want, 77);
    CHECK(n > 0);
    FILE *f = fopen(WORK "/s_bytes/state.txt", "rb");
    CHECK(f != NULL);
    if (f) {
        size_t r = fread(got, 1, sizeof got - 1, f);
        got[r] = '\0';
        fclose(f);
    }
    CHECK_STR(got, want);
    CHECK_EQ(dbench_state_write(WORK "/s_bytes", DS_NAIVE, 77), 0);
    f = fopen(WORK "/s_bytes/state.txt", "rb");
    CHECK(f != NULL);
    if (f) {
        size_t r = fread(got, 1, sizeof got - 1, f);
        got[r] = '\0';
        fclose(f);
    }
    CHECK_STR(got, want);

    struct dbench_state_report r;
    enum dbench_state_mode m;
    CHECK_EQ(dbench_parse_state_mode("naive", &m), 0);
    CHECK_EQ(m, DS_NAIVE);
    CHECK_EQ(dbench_parse_state_mode("atomicish", &m), -1);

    mkdir(WORK "/s", 0755);
    CHECK_EQ(dbench_state_write(WORK "/s", DS_ATOMIC, 9), 0);
    CHECK_EQ(dbench_verify_state(WORK "/s", 9, &r), 0);
    CHECK_EQ(r.cls, DSC_OK_LATEST);
    CHECK_EQ(r.seq, 9);
    CHECK_EQ(r.leftover_tmp, 0);
    CHECK_EQ(dbench_verify_state(WORK "/s", 8, &r), 0);  /* newer than the last ACK */
    CHECK_EQ(r.cls, DSC_OK_LATEST);
    CHECK_EQ(dbench_verify_state(WORK "/s", 12, &r), 0);
    CHECK_EQ(r.cls, DSC_OK_OLD);
    CHECK_EQ(r.seq, 9);

    char out[128];
    FILE *mf = fmemopen(out, sizeof out, "w");
    CHECK(mf != NULL);
    if (mf) {
        dbench_print_state_report(mf, &r);
        fclose(mf);
        CHECK_STR(out, "class=OK_OLD seq=9 leftover_tmp=0\n");
    }

    write_file(WORK "/s/state.txt.tmp", "started=1\n", 10);  /* leftover temp */
    CHECK_EQ(dbench_verify_state(WORK "/s", 9, &r), 0);
    CHECK_EQ(r.cls, DSC_OK_LATEST);
    CHECK_EQ(r.leftover_tmp, 1);

    mkdir(WORK "/s_torn", 0755);
    write_file(WORK "/s_torn/state.txt", want, (size_t)n / 2);
    CHECK_EQ(dbench_verify_state(WORK "/s_torn", 1, &r), 0);
    CHECK_EQ(r.cls, DSC_TORN);
    CHECK_EQ(r.seq, -1);

    mkdir(WORK "/s_empty", 0755);
    write_file(WORK "/s_empty/state.txt", "", 0);
    CHECK_EQ(dbench_verify_state(WORK "/s_empty", 1, &r), 0);
    CHECK_EQ(r.cls, DSC_EMPTY);

    mkdir(WORK "/s_missing", 0755);
    CHECK_EQ(dbench_verify_state(WORK "/s_missing", 1, &r), 0);
    CHECK_EQ(r.cls, DSC_MISSING);
    CHECK_EQ(r.leftover_tmp, 0);
}

/* ---- the binary: --ack format and the tmpfs refusal --------------------- */

static void test_ack_format(void)
{
    FILE *p = popen(DBENCH " log --policy batch5 --dir " WORK "/ack --lines 12"
                    " --interval-ms 0 --size 64 --ack", "r");
    CHECK(p != NULL);
    if (!p)
        return;
    char line[512];
    unsigned long long acks[8];
    int nacks = 0, other = 0;
    while (fgets(line, sizeof line, p)) {
        unsigned long long v;
        char nl;
        if (strncmp(line, "# ", 2) == 0)
            continue;
        if (sscanf(line, "ACK %llu%c", &v, &nl) == 2 && nl == '\n'
            && strspn(line + 4, "0123456789") == strlen(line) - 5) {
            if (nacks < 8)
                acks[nacks] = v;
            nacks++;
        } else {
            other++;
            fprintf(stderr, "unexpected stdout line: %s", line);
        }
    }
    CHECK_EQ(pclose(p), 0);
    CHECK_EQ(other, 0);
    CHECK_EQ(nacks, 3);
    if (nacks == 3) {
        CHECK_EQ(acks[0], 5);
        CHECK_EQ(acks[1], 10);
        CHECK_EQ(acks[2], 12);
    }

    p = popen(DBENCH " state --mode atomic --dir " WORK "/ack_state --lines 3"
              " --interval-ms 0 --ack", "r");
    CHECK(p != NULL);
    if (!p)
        return;
    char all[4096] = "";
    while (fgets(line, sizeof line, p))
        if (strncmp(line, "# ", 2) != 0 && strlen(all) + strlen(line) < sizeof all)
            strcat(all, line);
    CHECK_EQ(pclose(p), 0);
    CHECK_STR(all, "ACK 1\nACK 2\nACK 3\n");
}

static void test_tmpfs_refusal(void)
{
    CHECK(dbench_fs_refused(0x01021994ul));   /* tmpfs */
    CHECK(dbench_fs_refused(0x794c7630ul));   /* overlayfs */
    CHECK(!dbench_fs_refused(0xEF53ul));      /* ext4: the Pi's SD card */
    CHECK(!dbench_fs_refused(0x9123683Eul));  /* btrfs */

    struct statfs sf;
    CHECK_EQ(statfs("/dev/shm", &sf), 0);
    CHECK(dbench_fs_refused((unsigned long)sf.f_type));  /* /dev/shm is tmpfs */

    char dir[128], cmd[512];
    snprintf(dir, sizeof dir, "/dev/shm/plantsense_dbench_%ld", (long)getpid());
    snprintf(cmd, sizeof cmd, DBENCH " log --policy each --dir %s --lines 5"
             " --interval-ms 0 >/dev/null 2>&1", dir);
    int st = system(cmd);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 3);
    struct dbench_log_report r;
    CHECK_EQ(dbench_verify_log_dir(dir, &r), 0);
    CHECK_EQ(r.file_missing, 1);  /* refused before writing anything */
    snprintf(cmd, sizeof cmd, DBENCH " state --mode naive --dir %s --lines 1"
             " --interval-ms 0 >/dev/null 2>&1", dir);
    st = system(cmd);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 3);
    rmdir(dir);
}

int main(void)
{
    if (system("rm -rf " WORK " && mkdir -p " WORK) != 0)
        return 1;
    test_batch_hook();
    test_lines();
    test_verify_log();
    test_state();
    test_ack_format();
    test_tmpfs_refusal();
    CHECK_EQ(system("python3 -I experiments/d_storage/analyze.py --selftest >/dev/null"), 0);
    return test_report("test_dbench");
}
