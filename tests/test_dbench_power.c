/*
 * Mechanism D, the no-reboot control on this machine: run build/dbench with
 * --ack, kill -9 it mid-run, then verify. The page cache survives a process
 * death, so no arm may lose an acknowledged line (lost_acked = 0), and
 * none may show holes. The atomic state arm must hold the last ACK or newer.
 * (The naive state arm is left out: kill -9 between its truncate and its
 * write can legitimately leave an empty file.)
 */
#define _POSIX_C_SOURCE 200809L

#include "dbench_core.h"
#include "test.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#define WORK "build/tests/dbench_power_tmp"
#define DBENCH "build/dbench"
#define ACKS_BEFORE_KILL 3

/* Start dbench with `argv`, kill -9 it after ACKS_BEFORE_KILL ACKs, read the
 * rest of its stdout, and return the last complete ACK (-1 if none). */
static long long run_and_kill(char *const argv[])
{
    int fds[2];
    CHECK_EQ(pipe(fds), 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid < 0)
        return -1;
    if (pid == 0) {
        dup2(fds[1], STDOUT_FILENO);
        close(fds[0]);
        close(fds[1]);
        execv(DBENCH, argv);
        _exit(127);
    }
    close(fds[1]);
    FILE *in = fdopen(fds[0], "r");
    CHECK(in != NULL);
    if (!in) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return -1;
    }
    char line[256];
    long long last = -1;
    int acks = 0;
    bool killed = false;
    while (fgets(line, sizeof line, in)) {
        long long v;
        char nl;
        if (sscanf(line, "ACK %lld%c", &v, &nl) == 2 && nl == '\n') {
            last = v;
            if (++acks >= ACKS_BEFORE_KILL && !killed) {
                CHECK_EQ(kill(pid, SIGKILL), 0);
                killed = true;
            }
        }
    }
    fclose(in);
    int st = 0;
    CHECK_EQ(waitpid(pid, &st, 0), pid);
    CHECK(killed);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);  /* died mid-run */
    return last;
}

static void test_log_arm(const char *policy)
{
    char dir[128];
    snprintf(dir, sizeof dir, WORK "/%s", policy);
    char *argv[] = { DBENCH, "log", "--policy", (char *)policy, "--dir", dir,
                     "--lines", "0", "--interval-ms", "1", "--size", "200", "--ack", NULL };
    long long last = run_and_kill(argv);
    CHECK(last > 0);

    struct dbench_log_report r;
    CHECK_EQ(dbench_verify_log_dir(dir, &r), 0);
    long long lost = last > (long long)r.present_max ? last - (long long)r.present_max : 0;
    if (lost != 0)
        fprintf(stderr, "arm %s: last_ack=%lld present_max=%llu\n", policy, last,
                (unsigned long long)r.present_max);
    CHECK_EQ(lost, 0);
    CHECK_EQ(r.holes, 0);
    CHECK_EQ(r.bad_checksums, 0);
    CHECK_EQ(r.file_missing, 0);
}

static void test_atomic_state(void)
{
    char *argv[] = { DBENCH, "state", "--mode", "atomic", "--dir", WORK "/atomic",
                     "--interval-ms", "1", "--ack", NULL };
    long long last = run_and_kill(argv);
    CHECK(last > 0);
    struct dbench_state_report r;
    CHECK_EQ(dbench_verify_state(WORK "/atomic", last, &r), 0);
    CHECK_EQ(r.cls, DSC_OK_LATEST);
    CHECK(r.seq >= last);
}

int main(void)
{
    if (system("rm -rf " WORK " && mkdir -p " WORK) != 0)
        return 1;
    alarm(60);  /* a hung child must not hang make test */
    test_log_arm("nosync");
    test_log_arm("each");
    test_log_arm("batch5");
    test_log_arm("batch30");
    test_atomic_state();
    return test_report("test_dbench_power");
}
