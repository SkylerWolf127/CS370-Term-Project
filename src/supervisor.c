#define _GNU_SOURCE  /* signalfd, ppoll, prctl names */

/*
 * The supervisor: team-written restart policy for mechanism E (spec 3.2).
 *
 * Its only job is to keep three children alive: the hub and one worker per
 * sensor. It touches no hardware, parses no logs and allocates nothing
 * after start-up, so there is very little in it that can fail.
 *
 *   - Spawn: fork + execv("/proc/self/exe", role args). In the child,
 *     PR_SET_PDEATHSIG(SIGKILL) and then a getppid() re-check (we may have
 *     died before the prctl took effect), the signal mask restored, stdin
 *     from /dev/null, stdout/stderr inherited (the journal).
 *   - Reap: SIGCHLD through a signalfd, then waitpid(-1, WNOHANG) until
 *     empty; the child is identified by pid. All waiting is ppoll with a
 *     timeout: no busy loops.
 *   - Restart: per child, exponential backoff 1, 2, 4, 8, 16, 30, 30... s,
 *     back to 1 s once a child has run SUP_HEALTHY_S. Never gives up,
 *     except on an exit code restarting cannot fix (config invalid, usage,
 *     already running, socket path too long): then everything stops and
 *     we exit with that code, so systemd's RestartPreventExitStatus stops
 *     too.
 *   - Stop (SIGTERM/SIGINT): workers first (SIGTERM, SUP_TERM_GRACE_WORKERS_S,
 *     SIGKILL), then the hub (SUP_TERM_GRACE_HUB_S), so the hub logs to the
 *     end. Worst case 14 s, under the unit's TimeoutStopSec=20.
 *   - If we are SIGKILLed, PDEATHSIG kills every child: nothing is orphaned.
 *     systemd restarts us, and the new hub logs RECOVERY as before.
 *
 * logs/supervisor.log is append-only and fsynced per line. state/supervisor.txt
 * is rewritten atomically after every change; we are its only writer.
 */

#include "supervisor.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "durable.h"
#include "exit_codes.h"
#include "heartbeat.h"
#include "ipc.h"
#include "metrics.h"
#include "worker.h"

#define NS_PER_MS ((int64_t)1000000)
#define IDLE_WAKE_NS (60 * NS_PER_S)  /* nothing scheduled: still wake once a minute */

/* ---- policy ------------------------------------------------------------- */

void sup_policy_defaults(struct sup_policy *p)
{
    p->backoff_min_ms = (int64_t)SUP_BACKOFF_MIN_S * 1000;
    p->backoff_max_ms = (int64_t)SUP_BACKOFF_MAX_S * 1000;
    p->healthy_ms = (int64_t)SUP_HEALTHY_S * 1000;
}

void sup_backoff_init(struct sup_backoff *b, const struct sup_policy *p)
{
    b->next_ms = p->backoff_min_ms;
}

int64_t sup_backoff_next(struct sup_backoff *b, const struct sup_policy *p, int64_t uptime_ms)
{
    if (uptime_ms >= p->healthy_ms)
        b->next_ms = p->backoff_min_ms;
    int64_t delay = b->next_ms;
    b->next_ms = delay > p->backoff_max_ms / 2 ? p->backoff_max_ms : delay * 2;
    return delay < p->backoff_max_ms ? delay : p->backoff_max_ms;
}

bool sup_exit_is_fatal(int st)
{
    if (!WIFEXITED(st))
        return false;
    int code = WEXITSTATUS(st);
    return code == PS_EXIT_CONFIG || code == PS_EXIT_USAGE || code == PS_EXIT_LOCKED
        || code == PS_EXIT_SOCKPATH;
}

void sup_format_status(char *buf, size_t len, int st)
{
    if (WIFEXITED(st))
        snprintf(buf, len, "exit(%d)", WEXITSTATUS(st));
    else if (WIFSIGNALED(st))
        snprintf(buf, len, "killed(%d)", WTERMSIG(st));
    else
        snprintf(buf, len, "unknown(%d)", st);
}

/* ---- production config -------------------------------------------------- */

#define SELF "/proc/self/exe"

void sup_config_defaults(struct sup_config *c)
{
    memset(c, 0, sizeof *c);
    c->child[0] = (struct sup_child_spec){ "hub", true, SELF, { "plantsense", "--hub", NULL } };
    c->child[1] = (struct sup_child_spec){ "camera", false, SELF,
                                           { "plantsense", "--worker", "camera", NULL } };
    c->child[2] = (struct sup_child_spec){ "soil", false, SELF,
                                           { "plantsense", "--worker", "soil", NULL } };
    c->n_children = 3;
    sup_policy_defaults(&c->policy);
    c->grace_workers_ms = (int64_t)SUP_TERM_GRACE_WORKERS_S * 1000;
    c->grace_hub_ms = (int64_t)SUP_TERM_GRACE_HUB_S * 1000;
    c->log_path = SUP_LOG_PATH;
    c->status_path = SUP_STATUS_PATH;
}

/* ---- runtime ------------------------------------------------------------ */

enum child_state { CH_RUNNING, CH_WAITING, CH_STOPPED };

struct child {
    const struct sup_child_spec *spec;
    enum child_state state;
    pid_t pid;
    int64_t started_ns;    /* mono */
    time_t started_wall;
    uint32_t incarnation;
    int restarts;
    bool have_status;
    int last_status;
    struct sup_backoff backoff;
    int64_t restart_at_ns;
    int64_t backoff_ms;    /* delay chosen for the pending restart */
};

static struct {
    const struct sup_config *cfg;
    struct child ch[SUP_MAX_CHILDREN];
    int n;
    int log_fd;
    int sfd;
    sigset_t origmask;
    struct sup_report *report;
    bool stopping;         /* no more restarts */
    int fatal_code;        /* 0, or the exit code that stopped us */
    int stop_rank;
    time_t started_wall;
    int64_t started_ns;
    uint64_t hb_seq;
    int64_t hb_next;       /* mono deadline of the next periodic heartbeat */
} S;

/* Append `n` bytes to the supervisor log and fsync. Failures go to stderr. */
static void sup_write(const char *line, size_t n)
{
    fputs(line, stdout);
    fflush(stdout);
    if (S.log_fd < 0)
        return;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(S.log_fd, line + off, n - off);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            fprintf(stderr, "ps-super: writing %s: %s\n", S.cfg->log_path, strerror(errno));
            return;
        }
        off += (size_t)w;
    }
    if (fsync(S.log_fd) != 0)
        fprintf(stderr, "ps-super: fsync %s: %s\n", S.cfg->log_path, strerror(errno));
}

static void sup_log(const char *fmt, ...)
{
    char text[256], line[LOG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    log_format_note(line, sizeof line - 32, time(NULL), text);
    size_t n = strlen(line);
    /* mono= lets experiments line these up with metrics CSV timestamps. */
    snprintf(line + n, sizeof line - n, " mono=%lld\n", (long long)mono_ns());
    sup_write(line, strlen(line));
}

/* Our own heartbeat: our own /proc/self/status only, never the children's. */
static void sup_heartbeat(const char *reason)
{
    int64_t rss, hwm;
    hb_read_self(&rss, &hwm);  /* -1: prints NA */
    struct hb_child kids[SUP_MAX_CHILDREN];
    for (int i = 0; i < S.n; i++)
        kids[i] = (struct hb_child){ S.ch[i].spec->name,
                                     S.ch[i].state == CH_RUNNING ? (int32_t)S.ch[i].pid : 0,
                                     S.ch[i].restarts };
    struct hb_super h = {
        .when = time(NULL), .seq = S.hb_seq++, .reason = reason, .pid = (int32_t)getpid(),
        .uptime_s = (mono_ns() - S.started_ns) / NS_PER_S, .rss_kb = rss, .hwm_kb = hwm,
        .children = kids, .n_children = S.n,
    };
    char line[HB_LINE_MAX];
    int n = hb_format_super(line, sizeof line - 1, &h);
    if (n < 0)
        return;
    line[n] = '\n';
    sup_write(line, (size_t)n + 1);
}

static const char *state_str(enum child_state s)
{
    return s == CH_RUNNING ? "running" : s == CH_WAITING ? "waiting" : "stopped";
}

static void write_status(void)
{
    if (!S.cfg->status_path)
        return;
    char buf[1024];
    size_t used = 0;
    int n = snprintf(buf, sizeof buf, "updated=%lld\nsupervisor pid=%d started_at=%lld\n",
                     (long long)time(NULL), (int)getpid(), (long long)S.started_wall);
    if (n > 0)
        used = (size_t)n;
    for (int i = 0; i < S.n && used < sizeof buf; i++) {
        const struct child *c = &S.ch[i];
        char st[32] = "none";
        if (c->have_status)
            sup_format_status(st, sizeof st, c->last_status);
        n = snprintf(buf + used, sizeof buf - used,
                     "child=%s pid=%d state=%s started_at=%lld incarnation=%u restarts=%d"
                     " last_exit=%s\n",
                     c->spec->name, c->state == CH_RUNNING ? (int)c->pid : 0,
                     state_str(c->state), (long long)c->started_wall,
                     (unsigned)c->incarnation, c->restarts, st);
        if (n > 0)
            used += (size_t)n;
    }
    if (used >= sizeof buf || durable_replace(S.cfg->status_path, buf, used) != 0)
        fprintf(stderr, "ps-super: cannot write %s: %s\n", S.cfg->status_path, strerror(errno));
}

/* fork + execv. Returns the pid, or -1 (errno set) if fork failed. */
static pid_t spawn(const struct sup_child_spec *spec, uint32_t incarnation)
{
    char inc[16];
    snprintf(inc, sizeof inc, "%u", (unsigned)incarnation);
    const char *argv[SUP_MAX_ARGS + SUP_MAX_EXTRA + 3];
    int k = 0;
    for (int i = 0; i < SUP_MAX_ARGS - 1 && spec->argv[i]; i++)
        argv[k++] = spec->argv[i];
    argv[k++] = "--incarnation";
    argv[k++] = inc;
    for (int i = 0; i < SUP_MAX_EXTRA && S.cfg->extra[i]; i++)
        argv[k++] = S.cfg->extra[i];
    argv[k] = NULL;

    pid_t parent = getpid();
    pid_t pid = fork();
    if (pid != 0)
        return pid;
    /* Child. Only async-signal-safe calls until execv. */
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != parent)
        _exit(127);  /* the supervisor is already gone: do not start orphaned */
    sigprocmask(SIG_SETMASK, &S.origmask, NULL);
    int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (devnull >= 0 && devnull != STDIN_FILENO) {
        dup2(devnull, STDIN_FILENO);  /* the dup is not close-on-exec */
        close(devnull);
    }
    execv(spec->path, (char *const *)argv);
    _exit(127);
}

static void start_child(int i, bool restart)
{
    struct child *c = &S.ch[i];
    c->incarnation++;
    pid_t pid = spawn(c->spec, c->incarnation);
    int64_t now = mono_ns();
    if (pid < 0) {
        int e = errno;
        c->backoff_ms = sup_backoff_next(&c->backoff, &S.cfg->policy, 0);
        c->state = CH_WAITING;
        c->restart_at_ns = now + c->backoff_ms * NS_PER_MS;
        sup_log("child=%s event=SPAWN_FAILED error=%s retry_in=%lldms", c->spec->name,
                strerror(e), (long long)c->backoff_ms);
        return;
    }
    c->pid = pid;
    c->state = CH_RUNNING;
    c->started_ns = now;
    c->started_wall = time(NULL);
    if (restart) {
        c->restarts++;
        if (c->backoff_ms % 1000 == 0)
            sup_log("child=%s event=RESTART n=%d backoff=%llds incarnation=%u pid=%d",
                    c->spec->name, c->restarts, (long long)(c->backoff_ms / 1000),
                    (unsigned)c->incarnation, (int)pid);
        else
            sup_log("child=%s event=RESTART n=%d backoff=%lldms incarnation=%u pid=%d",
                    c->spec->name, c->restarts, (long long)c->backoff_ms,
                    (unsigned)c->incarnation, (int)pid);
    } else {
        sup_log("child=%s event=START incarnation=%u pid=%d", c->spec->name,
                (unsigned)c->incarnation, (int)pid);
    }
    if (S.report) {
        struct sup_child_report *r = &S.report->child[i];
        if (r->first_pid == 0)
            r->first_pid = pid;
        r->last_pid = pid;
        r->incarnation = c->incarnation;
        r->restarts = c->restarts;
    }
}

/* One child is gone: log it and decide what happens next. */
static void on_exit_of(int i, int st)
{
    struct child *c = &S.ch[i];
    int64_t now = mono_ns();
    int64_t uptime_ms = (now - c->started_ns) / NS_PER_MS;
    char sts[32];
    sup_format_status(sts, sizeof sts, st);
    sup_log("child=%s pid=%d event=DIED status=%s uptime=%llds", c->spec->name, (int)c->pid,
            sts, (long long)(uptime_ms / 1000));
    c->pid = 0;
    c->have_status = true;
    c->last_status = st;
    c->state = CH_STOPPED;
    if (S.report) {
        S.report->child[i].last_status = st;
        if (S.stopping)
            S.report->child[i].stop_rank = ++S.stop_rank;
    }
    if (S.stopping)
        return;
    if (sup_exit_is_fatal(st)) {
        S.fatal_code = WEXITSTATUS(st);
        S.stopping = true;
        sup_log("child=%s event=FATAL code=%d (a restart cannot fix this; stopping)",
                c->spec->name, S.fatal_code);
        return;
    }
    c->backoff_ms = sup_backoff_next(&c->backoff, &S.cfg->policy, uptime_ms);
    c->state = CH_WAITING;
    c->restart_at_ns = now + c->backoff_ms * NS_PER_MS;
}

static void reap(void)
{
    bool changed = false;
    for (;;) {
        int st;
        pid_t pid = waitpid(-1, &st, WNOHANG);
        if (pid < 0 && errno == EINTR)
            continue;
        if (pid <= 0)
            break;
        for (int i = 0; i < S.n; i++)
            if (S.ch[i].state == CH_RUNNING && S.ch[i].pid == pid) {
                on_exit_of(i, st);
                changed = true;
                break;
            }
    }
    if (changed)
        write_status();
}

enum { GOT_CHLD = 1, GOT_STOP = 2, GOT_HUP = 4 };

/* Wait for a signal or until `deadline` (mono ns). Returns GOT_* bits. */
static int wait_signals(int64_t deadline)
{
    int64_t left = deadline - mono_ns();
    if (left < 0)
        left = 0;
    struct timespec ts = { (time_t)(left / NS_PER_S), (long)(left % NS_PER_S) };
    struct pollfd pfd = { .fd = S.sfd, .events = POLLIN };
    int r = ppoll(&pfd, 1, &ts, NULL);  /* our signals are blocked: they arrive on sfd */
    if (r < 0 && errno != EINTR) {
        fprintf(stderr, "ps-super: ppoll: %s\n", strerror(errno));
        struct timespec nap = { 0, 200 * 1000 * 1000 };  /* never spin on an error */
        nanosleep(&nap, NULL);
    }
    int got = 0;
    struct signalfd_siginfo si;
    while (read(S.sfd, &si, sizeof si) == (ssize_t)sizeof si) {
        if (si.ssi_signo == SIGCHLD)
            got |= GOT_CHLD;
        else if (si.ssi_signo == SIGHUP)
            got |= GOT_HUP;
        else
            got |= GOT_STOP;
    }
    return got;
}

static bool group_running(bool hub)
{
    for (int i = 0; i < S.n; i++)
        if (S.ch[i].spec->is_hub == hub && S.ch[i].state == CH_RUNNING)
            return true;
    return false;
}

/* SIGTERM one group, wait up to grace, SIGKILL whatever is left, reap it all. */
static void stop_group(bool hub, int64_t grace_ms)
{
    for (int i = 0; i < S.n; i++) {
        struct child *c = &S.ch[i];
        if (c->spec->is_hub != hub)
            continue;
        if (c->state == CH_WAITING)
            c->state = CH_STOPPED;
        if (c->state == CH_RUNNING) {
            sup_log("child=%s pid=%d event=STOP signal=TERM", c->spec->name, (int)c->pid);
            kill(c->pid, SIGTERM);
        }
    }
    int64_t deadline = mono_ns() + grace_ms * NS_PER_MS;
    while (group_running(hub) && mono_ns() < deadline) {
        wait_signals(deadline);  /* a second SIGTERM changes nothing now */
        reap();
    }
    for (int i = 0; i < S.n; i++) {
        struct child *c = &S.ch[i];
        if (c->spec->is_hub != hub || c->state != CH_RUNNING)
            continue;
        sup_log("child=%s pid=%d event=KILL reason=still running after %lldms",
                c->spec->name, (int)c->pid, (long long)grace_ms);
        kill(c->pid, SIGKILL);
        int st = 0;
        while (waitpid(c->pid, &st, 0) < 0 && errno == EINTR)
            ;
        on_exit_of(i, st);
    }
    write_status();
}

int sup_run(const struct sup_config *cfg, struct sup_report *report)
{
    memset(&S, 0, sizeof S);
    S.cfg = cfg;
    S.n = cfg->n_children < SUP_MAX_CHILDREN ? cfg->n_children : SUP_MAX_CHILDREN;
    S.report = report;
    S.log_fd = -1;
    S.started_wall = time(NULL);
    S.started_ns = mono_ns();
    if (report)
        memset(report, 0, sizeof *report);

    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGHUP);
    if (sigprocmask(SIG_BLOCK, &set, &S.origmask) != 0) {
        perror("ps-super: sigprocmask");
        return PS_EXIT_IO;
    }
    S.sfd = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
    if (S.sfd < 0) {
        perror("ps-super: signalfd");
        sigprocmask(SIG_SETMASK, &S.origmask, NULL);
        return PS_EXIT_IO;
    }
    if (cfg->log_path) {
        S.log_fd = open(cfg->log_path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
        if (S.log_fd < 0)
            fprintf(stderr, "ps-super: cannot open %s: %s (logging to stdout only)\n",
                    cfg->log_path, strerror(errno));
    }
    sup_log("supervisor event=START pid=%d", (int)getpid());

    for (int i = 0; i < S.n; i++) {
        S.ch[i].spec = &cfg->child[i];
        S.ch[i].state = CH_STOPPED;
        sup_backoff_init(&S.ch[i].backoff, &cfg->policy);
    }
    for (int i = 0; i < S.n; i++)  /* hub first: it is listening when readings start */
        start_child(i, false);
    write_status();
    int64_t hb_ns = (int64_t)cfg->heartbeat_s * NS_PER_S;
    S.hb_next = INT64_MAX;
    if (cfg->heartbeat_s > 0) {
        S.hb_next = mono_ns() + hb_ns;
        sup_heartbeat("start");
    }

    int64_t run_until = cfg->run_for_ms > 0 ? mono_ns() + cfg->run_for_ms * NS_PER_MS : 0;
    while (!S.stopping) {
        int64_t wake = mono_ns() + IDLE_WAKE_NS;
        for (int i = 0; i < S.n; i++)
            if (S.ch[i].state == CH_WAITING && S.ch[i].restart_at_ns < wake)
                wake = S.ch[i].restart_at_ns;
        if (run_until && run_until < wake)
            wake = run_until;
        if (S.hb_next < wake)
            wake = S.hb_next;
        int got = wait_signals(wake);
        if (got & GOT_CHLD)
            reap();
        if (got & GOT_HUP) {
            for (int i = 0; i < S.n; i++)
                if (S.ch[i].state == CH_RUNNING)
                    kill(S.ch[i].pid, SIGHUP);
            sup_log("supervisor event=RELOAD forwarded=SIGHUP");
        }
        if (got & GOT_STOP) {
            S.stopping = true;
            sup_log("supervisor event=STOP");
        }
        int64_t now = mono_ns();
        if (run_until && now >= run_until && !S.stopping) {
            S.stopping = true;
            sup_log("supervisor event=STOP reason=run_for");
        }
        if (S.stopping)
            break;
        if (now >= S.hb_next) {
            sup_heartbeat("periodic");
            S.hb_next = next_heartbeat_deadline(S.hb_next, now, hb_ns);
        }
        bool started = false;
        for (int i = 0; i < S.n; i++)
            if (S.ch[i].state == CH_WAITING && S.ch[i].restart_at_ns <= now) {
                start_child(i, true);
                started = true;
            }
        if (started)
            write_status();
    }

    if (cfg->heartbeat_s > 0)
        sup_heartbeat("stop");  /* the last view of the children, before stopping them */
    stop_group(false, cfg->grace_workers_ms);
    stop_group(true, cfg->grace_hub_ms);
    reap();  /* anything else that was ours */
    sup_log("supervisor event=EXIT code=%d", S.fatal_code);
    close(S.sfd);
    if (S.log_fd >= 0)
        close(S.log_fd);
    sigprocmask(SIG_SETMASK, &S.origmask, NULL);
    return S.fatal_code;
}

int sup_main(const char *const *extra, bool metrics)
{
    return sup_main_hb(extra, metrics, 0);
}

int sup_main_hb(const char *const *extra, bool metrics, int heartbeat_s)
{
    prctl(PR_SET_NAME, "ps-super", 0, 0, 0);
    if (mkdir(STATE_DIR, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "ERROR: cannot create %s/: %s\n", STATE_DIR, strerror(errno));
        return PS_EXIT_IO;
    }
    int lock_fd = -1;
    int lr = state_lock(LOCK_PATH, &lock_fd);
    if (lr == 1) {
        fprintf(stderr, "plantsense is already running\n");
        return PS_EXIT_LOCKED;
    }
    if (lr != 0) {
        fprintf(stderr, "ERROR: cannot lock %s: %s\n", LOCK_PATH, strerror(errno));
        return PS_EXIT_IO;
    }
    char path[PATH_MAX] = "<working directory>/" IPC_SOCK_PATH;
    struct sockaddr_un addr;
    socklen_t alen;
    if (ipc_default_path(path, sizeof path) != 0 || ipc_addr(path, &addr, &alen) != 0) {
        fprintf(stderr, "ERROR: socket path %s is too long for AF_UNIX (max %zu bytes);"
                        " move the repo to a shorter path\n", path, sizeof addr.sun_path - 1);
        state_unlock(&lock_fd);
        return PS_EXIT_SOCKPATH;
    }
    if (mkdir(LOG_DIR, 0755) != 0 && errno != EEXIST)
        fprintf(stderr, "ps-super: cannot create %s/: %s\n", LOG_DIR, strerror(errno));

    struct sup_config cfg;
    sup_config_defaults(&cfg);
    cfg.heartbeat_s = heartbeat_s;
    int n = 0;
    for (; n < SUP_MAX_EXTRA && extra && extra[n]; n++)
        cfg.extra[n] = extra[n];
    static char mpath[128], marg[160];
    if (metrics && n < SUP_MAX_EXTRA) {
        metrics_default_path(mpath, sizeof mpath, time(NULL));
        if (metrics_open(mpath, METRICS_SUPER, true) != 0) {
            fprintf(stderr, "ps-super: cannot open %s: %s\n", mpath, strerror(errno));
        } else {
            snprintf(marg, sizeof marg, "--metrics=%s", mpath);
            cfg.extra[n++] = marg;
            printf("ps-super: metrics in %s\n", mpath);
        }
    }
    int code = sup_run(&cfg, NULL);
    metrics_close();
    state_unlock(&lock_fd);
    return code;
}
