/*
 * Mechanism E supervisor, hardware-free: the restart policy as a pure
 * state machine on a fake clock, then real fork/exec with /bin/sh stub
 * children and tiny injected backoffs: restart counts, incarnations,
 * independence, fatal exit codes, stop order, SIGKILL of stragglers, and
 * no zombies left behind.
 */
#define _GNU_SOURCE

#include "exit_codes.h"
#include "supervisor.h"
#include "test.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WORK "build/tests/supervisor_tmp"

/* Real wait statuses, built by real processes (no encoding assumptions). */
static int status_of_exit(int code)
{
    pid_t pid = fork();
    if (pid == 0)
        _exit(code);
    int st = 0;
    waitpid(pid, &st, 0);
    return st;
}

static int status_of_signal(int sig)
{
    pid_t pid = fork();
    if (pid == 0) {
        signal(sig, SIG_DFL);
        raise(sig);
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return st;
}

static void test_backoff(void)
{
    struct sup_policy p;
    sup_policy_defaults(&p);
    CHECK_EQ(p.backoff_min_ms, SUP_BACKOFF_MIN_S * 1000);
    CHECK_EQ(p.backoff_max_ms, SUP_BACKOFF_MAX_S * 1000);
    CHECK_EQ(p.healthy_ms, SUP_HEALTHY_S * 1000);

    /* Crash loop: 1, 2, 4, 8, 16, 30, 30 s. */
    struct sup_backoff b;
    sup_backoff_init(&b, &p);
    const int64_t want[] = { 1000, 2000, 4000, 8000, 16000, 30000, 30000, 30000 };
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++)
        CHECK_EQ(sup_backoff_next(&b, &p, 50), want[i]);

    /* A healthy run (>= 60 s) starts over; just under does not. */
    CHECK_EQ(sup_backoff_next(&b, &p, 59999), 30000);
    CHECK_EQ(sup_backoff_next(&b, &p, 60000), 1000);
    CHECK_EQ(sup_backoff_next(&b, &p, 10), 2000);
    CHECK_EQ(sup_backoff_next(&b, &p, 3600000), 1000);

    /* Each child has its own state machine. */
    struct sup_backoff cam, soil;
    sup_backoff_init(&cam, &p);
    sup_backoff_init(&soil, &p);
    for (int i = 0; i < 4; i++)
        sup_backoff_next(&cam, &p, 0);
    CHECK_EQ(sup_backoff_next(&soil, &p, 0), 1000);
    CHECK_EQ(sup_backoff_next(&cam, &p, 0), 16000);

    /* Injected tiny values for the fork tests. */
    struct sup_policy t = { 10, 40, 60000 };
    sup_backoff_init(&b, &t);
    CHECK_EQ(sup_backoff_next(&b, &t, 0), 10);
    CHECK_EQ(sup_backoff_next(&b, &t, 0), 20);
    CHECK_EQ(sup_backoff_next(&b, &t, 0), 40);
    CHECK_EQ(sup_backoff_next(&b, &t, 0), 40);

    /* Restart cannot fix: config, usage, already running, socket path. */
    CHECK(sup_exit_is_fatal(status_of_exit(PS_EXIT_CONFIG)));
    CHECK(sup_exit_is_fatal(status_of_exit(PS_EXIT_USAGE)));
    CHECK(sup_exit_is_fatal(status_of_exit(PS_EXIT_LOCKED)));
    CHECK(sup_exit_is_fatal(status_of_exit(PS_EXIT_SOCKPATH)));
    CHECK(!sup_exit_is_fatal(status_of_exit(0)));
    CHECK(!sup_exit_is_fatal(status_of_exit(1)));
    CHECK(!sup_exit_is_fatal(status_of_exit(PS_EXIT_IO)));
    CHECK(!sup_exit_is_fatal(status_of_exit(127)));
    CHECK(!sup_exit_is_fatal(status_of_signal(SIGKILL)));
    CHECK(!sup_exit_is_fatal(status_of_signal(SIGSEGV)));

    char buf[32];
    sup_format_status(buf, sizeof buf, status_of_exit(3));
    CHECK_STR(buf, "exit(3)");
    sup_format_status(buf, sizeof buf, status_of_signal(SIGKILL));
    CHECK_STR(buf, "killed(9)");
}

/* ---- real processes ------------------------------------------------------ */

static char g_text[1 << 16];

static const char *slurp(const char *path)
{
    FILE *f = fopen(path, "r");
    size_t n = f ? fread(g_text, 1, sizeof g_text - 1, f) : 0;
    g_text[n] = '\0';
    if (f)
        fclose(f);
    return g_text;
}

static int count(const char *hay, const char *needle)
{
    int n = 0;
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p++)
        n++;
    return n;
}

static void stub(struct sup_child_spec *c, const char *name, bool hub, const char *script)
{
    *c = (struct sup_child_spec){ name, hub, "/bin/sh", { "sh", "-c", script, NULL } };
}

static struct sup_config base_config(void)
{
    struct sup_config c;
    memset(&c, 0, sizeof c);
    c.n_children = 3;
    c.policy = (struct sup_policy){ 10, 40, 60000 };
    c.grace_workers_ms = 2000;
    c.grace_hub_ms = 2000;
    c.log_path = "sup.log";
    c.status_path = "sup.txt";
    return c;
}

static bool no_children_left(void)
{
    errno = 0;
    return waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD;
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

#define LOOPER "while :; do sleep 0.05; done"

/* Crashing children restart with growing backoff; a healthy one is untouched. */
static void test_restarts(void)
{
    unlink("sup.log");
    struct sup_config c = base_config();
    stub(&c.child[0], "hub", true, LOOPER);
    stub(&c.child[1], "camera", false, "exit 3");
    stub(&c.child[2], "soil", false, "kill -9 $$");
    c.run_for_ms = 500;
    struct sup_report r;
    CHECK_EQ(sup_run(&c, &r), 0);
    CHECK(no_children_left());

    CHECK_EQ(r.child[0].restarts, 0);
    CHECK_EQ(r.child[0].incarnation, 1);
    CHECK_EQ(r.child[0].first_pid, r.child[0].last_pid);
    for (int i = 1; i <= 2; i++) {
        CHECK(r.child[i].restarts >= 4);  /* 10+20+40+40 ms < 500 ms */
        CHECK(r.child[i].restarts <= 20); /* and backoff really waited */
        CHECK_EQ(r.child[i].incarnation, (uint32_t)r.child[i].restarts + 1);
        CHECK(r.child[i].first_pid != r.child[i].last_pid);
    }
    const char *log = slurp("sup.log");
    CHECK_EQ(count(log, "child=camera event=RESTART n=1 backoff=10ms incarnation=2 pid="), 1);
    CHECK_EQ(count(log, "child=camera event=RESTART n=2 backoff=20ms incarnation=3 pid="), 1);
    CHECK_EQ(count(log, "child=camera event=RESTART n=3 backoff=40ms incarnation=4 pid="), 1);
    CHECK_EQ(count(log, "child=soil event=RESTART n=1 backoff=10ms incarnation=2 pid="), 1);
    CHECK(count(log, "event=DIED status=exit(3) uptime=0s") >= 4);
    CHECK(count(log, "event=DIED status=killed(9) uptime=0s") >= 4);
    CHECK_EQ(count(log, "child=hub event=RESTART"), 0);
    CHECK_EQ(count(log, "child=hub event=START incarnation=1 pid="), 1);
    CHECK_EQ(count(log, "supervisor event=EXIT code=0"), 1);
    CHECK_EQ(count(log, "\n"), count(log, " mono="));  /* every line complete */

    const char *st = slurp("sup.txt");
    CHECK_EQ(count(st, "child=hub pid=0 state=stopped "), 1);
    CHECK_EQ(count(st, " incarnation=1 restarts=0 last_exit="), 1);
    CHECK(strstr(st, "child=camera ") != NULL);
    CHECK(strstr(st, "child=soil ") != NULL);
}

/* Stop: workers first, then the hub; everything reaped. */
static void test_stop_order(void)
{
    unlink("order.txt");
    struct sup_config c = base_config();
    stub(&c.child[0], "hub", true, "trap 'echo hub >> order.txt; exit 0' TERM; " LOOPER);
    stub(&c.child[1], "camera", false, "trap 'echo camera >> order.txt; exit 0' TERM; " LOOPER);
    stub(&c.child[2], "soil", false, "trap 'echo soil >> order.txt; exit 0' TERM; " LOOPER);
    c.run_for_ms = 300;
    struct sup_report r;
    CHECK_EQ(sup_run(&c, &r), 0);
    CHECK(no_children_left());
    const char *order = slurp("order.txt");
    CHECK_EQ(count(order, "\n"), 3);
    size_t n = strlen(order);
    CHECK(n >= 4 && strcmp(order + n - 4, "hub\n") == 0);  /* the hub went last */
    CHECK_EQ(r.child[0].stop_rank, 3);
    CHECK(r.child[1].stop_rank >= 1 && r.child[1].stop_rank <= 2);
    for (int i = 0; i < 3; i++) {
        CHECK(WIFEXITED(r.child[i].last_status));
        CHECK_EQ(WEXITSTATUS(r.child[i].last_status), 0);
        CHECK_EQ(r.child[i].restarts, 0);
    }
}

/* A worker that ignores SIGTERM is SIGKILLed after the grace period. */
static void test_straggler(void)
{
    unlink("sup.log");
    struct sup_config c = base_config();
    stub(&c.child[0], "hub", true, LOOPER);
    stub(&c.child[1], "camera", false, "trap '' TERM; " LOOPER);
    stub(&c.child[2], "soil", false, LOOPER);
    c.grace_workers_ms = 300;
    c.run_for_ms = 200;
    struct sup_report r;
    int64_t t0 = now_ms();
    CHECK_EQ(sup_run(&c, &r), 0);
    int64_t took = now_ms() - t0;
    CHECK(took >= 450 && took < 3000);
    CHECK(no_children_left());
    CHECK(WIFSIGNALED(r.child[1].last_status) && WTERMSIG(r.child[1].last_status) == SIGKILL);
    CHECK(WIFSIGNALED(r.child[2].last_status) && WTERMSIG(r.child[2].last_status) == SIGTERM);
    const char *log = slurp("sup.log");
    CHECK_EQ(count(log, "child=camera pid="), 3);  /* STOP, KILL, DIED */
    CHECK_EQ(count(log, " event=KILL reason=still running after 300ms"), 1);
    CHECK_EQ(count(log, "child=soil pid="), 2);  /* STOP, DIED: no KILL needed */
}

/* A fatal exit code stops everything and becomes our exit code. */
static void test_fatal(void)
{
    unlink("sup.log");
    struct sup_config c = base_config();
    stub(&c.child[0], "hub", true, "trap 'exit 0' TERM; " LOOPER);
    stub(&c.child[1], "camera", false, "sleep 0.1; exit 2");  /* config invalid */
    stub(&c.child[2], "soil", false, "trap 'exit 0' TERM; " LOOPER);
    c.run_for_ms = 10000;
    struct sup_report r;
    int64_t t0 = now_ms();
    CHECK_EQ(sup_run(&c, &r), PS_EXIT_CONFIG);
    CHECK(now_ms() - t0 < 3000);  /* did not wait for run_for */
    CHECK(no_children_left());
    CHECK_EQ(r.child[1].restarts, 0);
    CHECK_EQ(r.child[0].restarts, 0);
    CHECK_EQ(r.child[0].stop_rank, 2);  /* soil (1), then the hub */
    const char *log = slurp("sup.log");
    CHECK_EQ(count(log, "child=camera event=FATAL code=2"), 1);
    CHECK_EQ(count(log, "supervisor event=EXIT code=2"), 1);

    /* Same for the socket-path code, from the hub this time. */
    stub(&c.child[0], "hub", true, "exit 9");
    CHECK_EQ(sup_run(&c, &r), PS_EXIT_SOCKPATH);
    CHECK(no_children_left());
}

/* A child that cannot even exec (exit 127) just backs off like any crash. */
static void test_exec_failure(void)
{
    struct sup_config c = base_config();
    stub(&c.child[0], "hub", true, LOOPER);
    c.child[1] = (struct sup_child_spec){ "camera", false, "/nonexistent/plantsense",
                                          { "plantsense", "--worker", "camera", NULL } };
    stub(&c.child[2], "soil", false, LOOPER);
    c.run_for_ms = 200;
    struct sup_report r;
    CHECK_EQ(sup_run(&c, &r), 0);
    CHECK(r.child[1].restarts >= 2);
    CHECK_EQ(r.child[2].restarts, 0);
    CHECK(no_children_left());
}

int main(void)
{
    if (system("rm -rf " WORK " && mkdir -p " WORK) != 0 || chdir(WORK) != 0)
        return 1;
    test_backoff();
    /* The supervisor echoes its log to stdout; keep the test output readable. */
    fflush(stdout);
    int saved_out = dup(STDOUT_FILENO);
    int devnull = open("/dev/null", O_WRONLY);
    if (saved_out < 0 || devnull < 0 || dup2(devnull, STDOUT_FILENO) < 0)
        return 1;
    close(devnull);
    test_restarts();
    test_stop_order();
    test_straggler();
    test_fatal();
    test_exec_failure();
    fflush(stdout);
    if (dup2(saved_out, STDOUT_FILENO) < 0)
        return 1;
    close(saved_out);
    return test_report("test_supervisor");
}
