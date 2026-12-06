/*
 * Soak heartbeat, hardware-free: /proc/self/status parsing, the schedule,
 * golden HEARTBEAT lines, counter persistence, the worker heartbeat
 * datagram, and the real hub and in-process loops on fake clocks checking
 * that every counter equals the lines the pipeline actually wrote.
 */
#define _GNU_SOURCE

#include "camera.h"
#include "heartbeat.h"
#include "hub.h"
#include "ipc.h"
#include "log.h"
#include "monitor.h"
#include "sig.h"
#include "soil_i2c.h"
#include "supervisor.h"
#include "state.h"
#include "test.h"
#include "worker.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

#define WORK "build/tests/heartbeat_tmp"
#define T0 ((time_t)1796230680)  /* 2026-12-02T16:58:00 UTC */
#define IVL 60
#define IVL_NS ((int64_t)IVL * NS_PER_S)
#define MS ((int64_t)1000000)

static int count(const char *hay, const char *needle)
{
    int n = 0;
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p++)
        n++;
    return n;
}

/* ---- parse_status_kb and /proc/self/status ------------------------------ */

static void test_parse_status(void)
{
    static const char good[] = "Name:\tplantsense\nVmPeak:\t   9000 kB\nVmHWM:\t    2610 kB\n"
                               "VmRSS:\t  2480 kB\nThreads:\t1\n";
    int64_t v = -7;
    CHECK_EQ(parse_status_kb(good, "VmRSS", &v), 0);
    CHECK_EQ(v, 2480);
    CHECK_EQ(parse_status_kb(good, "VmHWM", &v), 0);
    CHECK_EQ(v, 2610);
    CHECK_EQ(parse_status_kb("VmRSS:\t  2480 kB", "VmRSS", &v), 0);  /* no final newline */
    CHECK_EQ(v, 2480);

    v = -7;
    CHECK_EQ(parse_status_kb(good, "VmSwap", &v), -1);              /* missing key */
    CHECK_EQ(parse_status_kb("XVmRSS:\t1 kB\n", "VmRSS", &v), -1);  /* not at line start */
    CHECK_EQ(parse_status_kb("VmRSS2:\t1 kB\n", "VmRSS", &v), -1);  /* a longer key */
    CHECK_EQ(parse_status_kb("VmRSS:\t kB\n", "VmRSS", &v), -1);    /* no number */
    CHECK_EQ(parse_status_kb("VmRSS:\t\n", "VmRSS", &v), -1);
    CHECK_EQ(parse_status_kb("VmRSS:\tabc kB\n", "VmRSS", &v), -1);
    CHECK_EQ(parse_status_kb("VmRSS:\t12x4 kB\n", "VmRSS", &v), -1);
    CHECK_EQ(parse_status_kb("VmRSS:\t-5 kB\n", "VmRSS", &v), -1);  /* negative */
    CHECK_EQ(parse_status_kb("VmRSS:\t9223372036854775808 kB\n", "VmRSS", &v), -1); /* overflow */
    CHECK_EQ(parse_status_kb("VmRSS:\t99999999999999999999999 kB\n", "VmRSS", &v), -1);
    CHECK_EQ(parse_status_kb("VmRSS:\t2480\n", "VmRSS", &v), -1);    /* unit missing */
    CHECK_EQ(parse_status_kb("VmRSS:\t2480kB\n", "VmRSS", &v), -1);  /* no space */
    CHECK_EQ(parse_status_kb("VmRSS:\t2480 MB\n", "VmRSS", &v), -1); /* other unit */
    CHECK_EQ(parse_status_kb("VmRSS:\t2480 kBx\n", "VmRSS", &v), -1);
    CHECK_EQ(parse_status_kb("VmRSS:\t2480 kb\n", "VmRSS", &v), -1);
    CHECK_EQ(v, -7);  /* untouched on every rejection */
    CHECK_EQ(parse_status_kb("VmRSS:\t9223372036854775807 kB\n", "VmRSS", &v), 0);
    CHECK(v == INT64_MAX);

    int64_t rss = 0, hwm = 0;
    CHECK_EQ(hb_read_self(&rss, &hwm), 0);  /* the real file */
    CHECK(rss > 0);
    CHECK(hwm >= rss);

    int n = 0;
    CHECK_EQ(hb_parse_interval("1", &n), 0);  /* the minimal override */
    CHECK_EQ(n, 1);
    CHECK_EQ(hb_parse_interval("1800", &n), 0);
    CHECK_EQ(n, 1800);
    CHECK_EQ(hb_parse_interval("0", &n), -1);
    CHECK_EQ(hb_parse_interval("-1", &n), -1);
    CHECK_EQ(hb_parse_interval("", &n), -1);
    CHECK_EQ(hb_parse_interval("5s", &n), -1);
    CHECK_EQ(hb_parse_interval("86401", &n), -1);
    CHECK_EQ(hb_parse_interval("99999999999999999999", &n), -1);
    CHECK_EQ(n, 1800);
}

/* ---- schedule ------------------------------------------------------------ */

static void test_deadline(void)
{
    const int64_t I = 1800 * NS_PER_S;
    CHECK(next_heartbeat_deadline(I, I, I) == 2 * I);              /* on time */
    CHECK(next_heartbeat_deadline(I, I + 3 * NS_PER_S, I) == 2 * I); /* late: no drift */
    CHECK(next_heartbeat_deadline(I, 2 * I - 1, I) == 2 * I);
    /* Stalled past several deadlines: one heartbeat now, the next a full
     * interval later; no catch-up burst. */
    CHECK(next_heartbeat_deadline(I, 2 * I, I) == 3 * I);
    CHECK(next_heartbeat_deadline(I, 5 * I + I / 2, I) == 6 * I + I / 2);
    CHECK_EQ(WORKER_HB_S(1800), 60);
    CHECK_EQ(WORKER_HB_S(1), 1);
    CHECK_EQ(WORKER_HB_STALE_S(1800), 180);
}

/* ---- golden lines -------------------------------------------------------- */

#define HB_WHEN ((time_t)1796551200)  /* 2026-12-06T10:00:00 UTC */

static struct hb_counters sample_counters(void)
{
    return (struct hb_counters){
        .ticks = 541, .light_err = 3, .soil_err = 1, .lost = 2, .recovered = 2,
        .recovery = 1, .watering = 1, .plant_changes = 7, .drying_fast = 0,
        .config_reloaded = 1, .config_rejected = 0, .clock_events = 0,
        .worker_restarts = 1, .ipc_malformed = 0, .fsync_err = 0, .log_write_err = 0,
        .rss_read_err = 0, .day_summaries = 1, .events = 34,
    };
}

static void test_golden_lines(void)
{
    struct hb_counters c = sample_counters();
    struct hb_worker w[2] = {
        { "camera", true, 4250, 3120, 12 },
        { "soil", true, 4251, 1480, 12 },
    };
    struct hb_session h = { HB_WHEN, 3, "periodic", 4242, 5400, 2, 2480, 2610, w, 2, &c };
    char line[HB_LINE_MAX];
    CHECK(hb_format_session(line, sizeof line, &h) > 0);
    CHECK_STR(line,
              "2026-12-06T10:00:00 HEARTBEAT seq=3 reason=periodic pid=4242 uptime=5400s"
              " starts=2 rss_kb=2480 hwm_kb=2610 camera(pid=4250 rss_kb=3120 age=12s)"
              " soil(pid=4251 rss_kb=1480 age=12s) ticks=541 light_err=3 soil_err=1 lost=2"
              " recovered=2 recovery=1 watering=1 plant_changes=7 drying_fast=0"
              " config_reloaded=1 config_rejected=0 clock_events=0 worker_restarts=1"
              " ipc_malformed=0 fsync_err=0 day_summaries=1 events=34"
              " log_write_err=0 rss_read_err=0");

    /* A stale (or never heard from) worker, and a worker that could not
     * read its own RSS; our own RSS unreadable too. */
    w[0] = (struct hb_worker){ .name = "camera" };
    w[1].rss_kb = -1;
    h.rss_kb = h.hwm_kb = -1;
    c.rss_read_err = 1;
    CHECK(hb_format_session(line, sizeof line, &h) > 0);
    CHECK(strstr(line, " rss_kb=NA hwm_kb=NA camera(pid=NA rss_kb=NA age=NA)"
                       " soil(pid=4251 rss_kb=NA age=12s) ticks=541 ") != NULL);
    CHECK(strstr(line, " rss_read_err=1") != NULL);

    /* In-process: no worker parts at all. */
    h = (struct hb_session){ HB_WHEN, 0, "start", 4242, 0, 1, 2480, 2610, NULL, 0, &c };
    c = (struct hb_counters){ 0 };
    CHECK(hb_format_session(line, sizeof line, &h) > 0);
    CHECK_STR(line,
              "2026-12-06T10:00:00 HEARTBEAT seq=0 reason=start pid=4242 uptime=0s starts=1"
              " rss_kb=2480 hwm_kb=2610 ticks=0 light_err=0 soil_err=0 lost=0 recovered=0"
              " recovery=0 watering=0 plant_changes=0 drying_fast=0 config_reloaded=0"
              " config_rejected=0 clock_events=0 worker_restarts=0 ipc_malformed=0"
              " fsync_err=0 day_summaries=0 events=0 log_write_err=0 rss_read_err=0");
    CHECK_EQ(hb_format_session(line, 40, &h), -1);  /* never a cut-off line */

    struct hb_child kids[3] = { { "hub", 4242, 1 }, { "camera", 4250, 0 }, { "soil", 4251, 2 } };
    struct hb_super s = { HB_WHEN, 3, "periodic", 4230, 5400, 910, 950, kids, 3 };
    CHECK(hb_format_super(line, sizeof line, &s) > 0);
    CHECK_STR(line,
              "2026-12-06T10:00:00 HEARTBEAT seq=3 reason=periodic role=supervisor pid=4230"
              " uptime=5400s rss_kb=910 hwm_kb=950 hub(pid=4242 restarts=1)"
              " camera(pid=4250 restarts=0) soil(pid=4251 restarts=2)");
    kids[2].pid = 0;  /* waiting for its restart */
    CHECK(hb_format_super(line, sizeof line, &s) > 0);
    CHECK(strstr(line, " soil(pid=NA restarts=2)") != NULL);
}

/* ---- persistence --------------------------------------------------------- */

static void write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static char g_buf[1 << 16];

static const char *slurp(const char *path)
{
    FILE *f = fopen(path, "r");
    size_t n = f ? fread(g_buf, 1, sizeof g_buf - 1, f) : 0;
    g_buf[n] = '\0';
    if (f)
        fclose(f);
    return g_buf;
}

static void test_persistence(void)
{
    struct run_state st = { .running = true, .last_tick = 1796230680, .session =
                            "session_20261202_165800.txt" };
    struct hb_counters c = sample_counters(), back;
    c.log_write_err = 4;
    c.rss_read_err = 5;
    uint64_t starts = 0;
    CHECK_EQ(state_save_counters("st.txt", &st, NULL, &c, 9), 0);
    CHECK(state_load_counters("st.txt", &back, &starts));
    CHECK(memcmp(&back, &c, sizeof c) == 0);
    CHECK_EQ(starts, 9);
    /* Old readers still load the file: the cnt_ keys are unknown to them. */
    struct run_state rs;
    char why[160] = "";
    CHECK_EQ(state_load("st.txt", &rs, why, sizeof why), STATE_LOADED);
    CHECK_EQ(rs.last_tick, 1796230680);
    const char *text = slurp("st.txt");
    CHECK(strncmp(text, "cnt_starts=9\ncnt_ticks=541\n", 27) == 0);  /* optional keys first */
    CHECK(strstr(text, "cnt_rss_read_err=5\n") != NULL);
    /* With the heartbeat off the old writer is used: no cnt_ keys at all. */
    CHECK_EQ(state_save_full("st.txt", &st, NULL), 0);
    CHECK(strstr(slurp("st.txt"), "cnt_") == NULL);

    /* Missing file: zeros. */
    unlink("none.txt");
    memset(&back, 0xff, sizeof back);
    starts = 77;
    CHECK(!state_load_counters("none.txt", &back, &starts));
    CHECK_EQ(back.ticks, 0);
    CHECK_EQ(back.events, 0);
    CHECK_EQ(starts, 0);
    /* No cnt_ keys (a pre-heartbeat file): zeros. */
    CHECK(!state_load_counters("st.txt", &back, &starts));
    CHECK_EQ(back.ticks, 0);
    CHECK_EQ(starts, 0);
    /* A bad value zeroes that counter only; unknown cnt_ keys are ignored. */
    write_text("st.txt", "cnt_starts=3\ncnt_ticks=banana\ncnt_lost=-2\ncnt_events=12\n"
                         "cnt_from_the_future=5\ncnt_recovered=99999999999999999999999\n"
                         "running=1\n");
    CHECK(!state_load_counters("st.txt", &back, &starts));
    CHECK_EQ(starts, 3);
    CHECK_EQ(back.ticks, 0);
    CHECK_EQ(back.lost, 0);
    CHECK_EQ(back.recovered, 0);
    CHECK_EQ(back.events, 12);
    /* Corrupt (garbage line, or the last line cut off): all zeros. */
    write_text("st.txt", "cnt_starts=3\ncnt_events=12\ngarbage\n");
    CHECK(!state_load_counters("st.txt", &back, &starts));
    CHECK_EQ(back.events, 0);
    CHECK_EQ(starts, 0);
    write_text("st.txt", "cnt_starts=3\ncnt_events=12\ncnt_ticks=4");
    CHECK(!state_load_counters("st.txt", &back, &starts));
    CHECK_EQ(back.events, 0);
    CHECK_EQ(back.ticks, 0);
    write_text("st.txt", "\x01\x02\xff\xfe binary junk with no newline");
    CHECK(!state_load_counters("st.txt", &back, &starts));
    CHECK_EQ(starts, 0);
}

/* ---- worker heartbeat datagram -------------------------------------------- */

static void test_whb(void)
{
    struct ipc_whb h, out;
    ipc_whb_init(&h, IPC_SENSOR_SOIL, 3, 4251, 1480, 5 * NS_PER_S);
    CHECK_EQ(ipc_whb_validate(&h, sizeof h, &out), IPC_VALID);
    CHECK(memcmp(&h, &out, sizeof h) == 0);

    unsigned char big[sizeof h + 1] = { 0 };
    memcpy(big, &h, sizeof h);
    CHECK_EQ(ipc_whb_validate(&h, sizeof h - 1, NULL), IPC_E_SIZE);  /* short */
    CHECK_EQ(ipc_whb_validate(big, sizeof big, NULL), IPC_E_SIZE);   /* long */
    struct ipc_whb b = h;
    b.sensor = 0;
    CHECK_EQ(ipc_whb_validate(&b, sizeof b, NULL), IPC_E_SENSOR);
    b.sensor = IPC_SENSOR_COUNT + 1;
    CHECK_EQ(ipc_whb_validate(&b, sizeof b, NULL), IPC_E_SENSOR);
    b = h;
    b.pid = 0;
    CHECK_EQ(ipc_whb_validate(&b, sizeof b, NULL), IPC_E_FIELD);
    b.pid = -5;
    CHECK_EQ(ipc_whb_validate(&b, sizeof b, NULL), IPC_E_FIELD);
    b = h;
    b.incarnation = 0;
    CHECK_EQ(ipc_whb_validate(&b, sizeof b, NULL), IPC_E_FIELD);
    b = h;
    b.version = 2;
    CHECK_EQ(ipc_whb_validate(&b, sizeof b, NULL), IPC_E_VERSION);
    b = h;
    b.rss_kb = -2;
    CHECK_EQ(ipc_whb_validate(&b, sizeof b, NULL), IPC_E_PAYLOAD);
    b.rss_kb = -1;  /* "could not read": allowed, printed as NA */
    CHECK_EQ(ipc_whb_validate(&b, sizeof b, NULL), IPC_VALID);

    /* Over a real socket: the hub's receive dispatches on magic. */
    int rx = -1, tx = -1;
    struct sockaddr_un addr;
    socklen_t alen;
    CHECK_EQ(ipc_bind("w.sock", &rx), 0);
    CHECK_EQ(ipc_sender_open(&tx), 0);
    CHECK_EQ(ipc_addr("w.sock", &addr, &alen), 0);
    struct ipc_msg m, mo;
    ipc_msg_init(&m, IPC_SENSOR_CAMERA, 1, 1);
    m.t_done = m.t_start = m.t_sched = NS_PER_S;
    m.light = 500000;
    ipc_set_reason(&m, "ok");
    CHECK_EQ(ipc_send_whb(tx, &addr, alen, &h), IPC_SENT);
    CHECK_EQ(ipc_send(tx, &addr, alen, &m), IPC_SENT);
    struct ipc_msg junk = m;
    junk.magic = 0xdeadbeefu;  /* an unknown magic */
    sendto(tx, &junk, sizeof junk, 0, (struct sockaddr *)&addr, alen);
    sendto(tx, &h, sizeof h - 1, 0, (struct sockaddr *)&addr, alen);  /* short whb */
    sendto(tx, "PW", 2, 0, (struct sockaddr *)&addr, alen);           /* shorter than a magic */

    enum ipc_check bad = IPC_VALID;
    memset(&out, 0, sizeof out);
    CHECK_EQ(ipc_recv_any(rx, &mo, &out, &bad), 3);
    CHECK_EQ(out.pid, 4251);
    CHECK_EQ(out.rss_kb, 1480);
    CHECK_EQ(ipc_recv_any(rx, &mo, &out, &bad), 1);  /* readings decode unchanged */
    CHECK(memcmp(&mo, &m, sizeof m) == 0);
    CHECK_EQ(ipc_recv_any(rx, &mo, &out, &bad), 2);
    CHECK_EQ(bad, IPC_E_MAGIC);                       /* still malformed */
    CHECK_EQ(ipc_recv_any(rx, &mo, &out, &bad), 2);
    CHECK_EQ(bad, IPC_E_SIZE);   /* a whb one byte short */
    CHECK_EQ(ipc_recv_any(rx, &mo, &out, &bad), 2);
    CHECK_EQ(bad, IPC_E_SIZE);   /* two bytes: not even a magic */
    CHECK_EQ(ipc_recv_any(rx, &mo, &out, &bad), 0);
    /* The old receive still sees a whb as just a malformed datagram. */
    CHECK_EQ(ipc_send_whb(tx, &addr, alen, &h), IPC_SENT);
    CHECK_EQ(ipc_recv(rx, &mo, &bad), 2);
    close(rx);
    close(tx);
    unlink("w.sock");

    /* Stale entries become NA. */
    struct hub_whb_slot s = { true, h, 10 * NS_PER_S };
    struct hb_worker w;
    const int64_t STALE = WORKER_HB_STALE_S(1800) * NS_PER_S;
    hub_whb_report(&s, "soil", 22 * NS_PER_S, STALE, &w);
    CHECK(w.known);
    CHECK_EQ(w.pid, 4251);
    CHECK_EQ(w.age_s, 12);
    hub_whb_report(&s, "soil", 10 * NS_PER_S + STALE, STALE, &w);
    CHECK(w.known);  /* exactly at the limit */
    hub_whb_report(&s, "soil", 10 * NS_PER_S + STALE + 1, STALE, &w);
    CHECK(!w.known);
    CHECK_STR(w.name, "soil");
    s.seen = false;
    hub_whb_report(&s, "soil", 11 * NS_PER_S, STALE, &w);
    CHECK(!w.known);
}

/* ---- the real hub loop, scripted ------------------------------------------ */

enum { EV_MSG = 1, EV_BAD, EV_WHB, EV_HUP, EV_JUMP };
struct ev {
    int64_t at;
    int kind;
    struct ipc_msg m;
    struct ipc_whb hb;
    const char *conf;   /* EV_HUP: plantsense.conf to write first */
    int64_t jump_s;     /* EV_JUMP: the wall clock steps by this */
};
static struct ev g_ev[256];
static int g_nev, g_iev;
static int64_t g_mono, g_end, g_wall_off;

static int64_t f_mono(void) { return g_mono; }
static time_t f_now(void) { return T0 + (time_t)(g_mono / NS_PER_S) + (time_t)g_wall_off; }

/* Signals and clock steps happen here, when the hub waits past them. */
static int f_wait(int64_t deadline)
{
    if (g_iev < g_nev && g_ev[g_iev].at <= deadline) {
        struct ev *e = &g_ev[g_iev];
        if (e->at > g_mono)
            g_mono = e->at;
        if (e->kind == EV_HUP) {
            g_iev++;
            write_text("plantsense.conf", e->conf);
            raise(SIGHUP);
            return -1;
        }
        if (e->kind == EV_JUMP) {
            g_iev++;
            g_wall_off += e->jump_s;
            return 0;
        }
        return 1;
    }
    if (g_iev < g_nev || deadline <= g_end) {
        g_mono = deadline;
        return 0;
    }
    g_mono = g_end;  /* script over: stop, like systemctl stop */
    raise(SIGTERM);
    return -1;
}

static int f_recv_any(struct ipc_msg *out, struct ipc_whb *hb, enum ipc_check *bad)
{
    if (g_iev >= g_nev || g_ev[g_iev].at > g_mono || g_ev[g_iev].kind >= EV_HUP)
        return 0;
    const struct ev *e = &g_ev[g_iev++];
    if (e->kind == EV_BAD) {
        *bad = IPC_E_MAGIC;
        return 2;
    }
    if (e->kind == EV_WHB) {
        *hb = e->hb;
        return 3;
    }
    *out = e->m;
    return 1;
}

static int f_recv(struct ipc_msg *out, enum ipc_check *bad)
{
    struct ipc_whb ignored;
    return f_recv_any(out, &ignored, bad);
}

static const struct hub_io FAKE_IO = { f_mono, f_wait, f_recv };

static struct ev *add_ev(int64_t at, int kind)
{
    static struct ev spare;
    if (g_nev >= (int)(sizeof g_ev / sizeof g_ev[0]))
        return &spare;
    /* keep the feed sorted by time (stable) */
    int i = g_nev++;
    while (i > 0 && g_ev[i - 1].at > at) {
        g_ev[i] = g_ev[i - 1];
        i--;
    }
    memset(&g_ev[i], 0, sizeof g_ev[i]);
    g_ev[i].at = at;
    g_ev[i].kind = kind;
    return &g_ev[i];
}

/* One slot's readings. cam/soil: 'o' ok, 'f' failed, '-' none sent. */
static void add_slot(int k, char cam, char soil, int32_t raw, uint32_t soil_inc)
{
    int64_t base = (int64_t)k * IVL_NS;
    if (soil != '-') {
        struct ipc_msg *m = &add_ev(base + 200 * MS, EV_MSG)->m;
        ipc_msg_init(m, IPC_SENSOR_SOIL, soil_inc, (uint32_t)k + 1);
        m->t_sched = base;
        m->t_start = base + 100 * MS;
        m->t_done = base + 200 * MS;
        m->soil_kind = IPC_SOIL_I2C;
        if (soil == 'o') {
            m->soil_raw = raw;
            m->temp_valid = 1;
            m->temp_x10 = 215;
            ipc_set_reason(m, "ok");
        } else {
            m->status = SOIL_I2C_E_NODEV;
            ipc_set_reason(m, "no device at 0x36");
        }
    }
    if (cam != '-') {
        struct ipc_msg *m = &add_ev(base + 500 * MS, EV_MSG)->m;
        ipc_msg_init(m, IPC_SENSOR_CAMERA, 1, (uint32_t)k + 1);
        m->t_sched = base;
        m->t_start = base + 1 * MS;
        m->t_done = base + 450 * MS;
        if (cam == 'o') {
            m->light = 612000;
            ipc_set_reason(m, "ok");
        } else {
            m->status = CAM_E_EXIT;
            ipc_set_reason(m, "rpicam-still exited with status 1");
        }
    }
}

static void add_whb(int64_t at, enum ipc_sensor s, int32_t pid, int64_t rss)
{
    struct ev *e = add_ev(at, EV_WHB);
    ipc_whb_init(&e->hb, s, 1, pid, rss, at);
}

static void start_feed(int64_t end_s)
{
    g_nev = g_iev = 0;
    g_mono = 0;
    g_wall_off = 0;
    g_end = end_s * NS_PER_S;
}

static const struct config CFG = { IVL, 500000 };
static const struct soil_config SOIL = { SOIL_BACKEND_I2C, 200, 2000, 500000 };
static const struct daylight_config DAY = { true, 7 * 60, 17 * 60, 60 };

static char g_log[1 << 17], g_state[4096];

static void read_outputs(void)
{
    char path[LOG_PATH_MAX];
    CHECK_EQ(log_find_newest(LOG_DIR, path, sizeof path), 0);
    FILE *f = fopen(path, "r");
    size_t n = f ? fread(g_log, 1, sizeof g_log - 1, f) : 0;
    g_log[n] = '\0';
    if (f)
        fclose(f);
    snprintf(g_state, sizeof g_state, "%s", slurp(STATE_PATH));
}

static void fresh_dir(const char *dir)
{
    char cmd[256];
    snprintf(cmd, sizeof cmd, "rm -rf %s && mkdir -p %s/tmpimg", dir, dir);
    CHECK_EQ(system(cmd), 0);
}

/* The production attachments, then one hub monitor_run in `dir` (not wiped). */
static enum monitor_result hub_once(const char *dir, int hb_s)
{
    CHECK_EQ(chdir(dir), 0);
    struct monitor_state m;
    struct fusion_config fusion = { true };
    monitor_init(&m);
    monitor_set_fusion(&fusion);
    monitor_attach_dry_model(true);
    monitor_attach_explain(true);
    monitor_set_heartbeat(hb_s);
    hub_attach(&m, &FAKE_IO, f_now, CFG.interval_s);
    if (hb_s > 0)
        hub_set_recv_any(f_recv_any);  /* as hub_run does with the heartbeat on */
    enum monitor_result r = monitor_run(&m, &CFG, &SOIL, &DAY);
    CHECK_EQ(monitor_close(&m), 0);
    hub_detach();
    monitor_set_heartbeat(0);
    read_outputs();
    CHECK_EQ(chdir(".."), 0);
    return r;
}

/* Value of " key=" in the first line containing `marker`; -1 if absent. */
static long long field(const char *text, const char *marker, const char *key)
{
    const char *line = strstr(text, marker);
    if (!line)
        return -1;
    while (line > text && line[-1] != '\n')
        line--;
    const char *eol = strchr(line, '\n');
    char pat[64];
    snprintf(pat, sizeof pat, " %s=", key);
    const char *p = strstr(line, pat);
    if (!p || (eol && p > eol))
        return -1;
    return strtoll(p + strlen(pat), NULL, 10);
}

/* Schedule in hub mode: start, every 20 s exactly, stop; ticks unaffected. */
static void test_hub_schedule(void)
{
    fresh_dir("hubsched");
    start_feed(300);
    for (int k = 0; k < 5; k++)
        add_slot(k, 'o', 'o', 1100, 1);
    CHECK_EQ(hub_once("hubsched", 20), MONITOR_TERMINATE);
    CHECK_EQ(count(g_log, " HEARTBEAT "), 17);
    CHECK_EQ(count(g_log, "2026-12-02T16:58:00 HEARTBEAT seq=0 reason=start pid="), 1);
    CHECK_EQ(count(g_log, "reason=periodic"), 15);  /* 20, 40, ... 300 s */
    CHECK_EQ(count(g_log, "2026-12-02T16:58:20 HEARTBEAT seq=1 reason=periodic "), 1);
    CHECK_EQ(count(g_log, "2026-12-02T16:59:00 HEARTBEAT seq=3 reason=periodic "), 1);
    CHECK_EQ(count(g_log, "2026-12-02T17:03:00 HEARTBEAT seq=15 reason=periodic "), 1);
    CHECK_EQ(count(g_log, "2026-12-02T17:03:00 HEARTBEAT seq=16 reason=stop "), 1);
    CHECK_EQ(field(g_log, "seq=15 reason=periodic", "uptime"), 300);
    CHECK_EQ(field(g_log, "reason=start", "starts"), 1);
    /* Multi mode always prints both worker parts; none reported here. */
    CHECK_EQ(count(g_log, " camera(pid=NA rss_kb=NA age=NA) soil(pid=NA rss_kb=NA age=NA) "),
             17);
    CHECK_EQ(count(g_log, " level=61.2000 "), 5);
    CHECK(strstr(g_state, "cnt_starts=1\n") != NULL);
    CHECK(strstr(g_state, "cnt_ticks=5\n") != NULL);
    CHECK(strstr(g_state, "running=0\n") != NULL);
    /* The stop heartbeat is the last line of the session. */
    const char *last = strstr(g_log, "reason=stop");
    CHECK(last && strchr(last, '\n') && strchr(last, '\n')[1] == '\0');

    /* --heartbeat-s 1, the minimal override: once a second. */
    int one = 0;
    CHECK_EQ(hb_parse_interval("1", &one), 0);
    fresh_dir("hubone");
    start_feed(5);
    CHECK_EQ(hub_once("hubone", one), MONITOR_TERMINATE);
    CHECK_EQ(count(g_log, "reason=periodic"), 5);
    CHECK_EQ(count(g_log, "2026-12-02T16:58:01 HEARTBEAT seq=1 reason=periodic"), 1);
    CHECK_EQ(count(g_log, "2026-12-02T16:58:05 HEARTBEAT seq=5 reason=periodic"), 1);
}

/* Both workers dead, no datagram at all: heartbeats still on schedule. */
static void test_hub_no_readings(void)
{
    fresh_dir("hubdead");
    start_feed(300);
    CHECK_EQ(hub_once("hubdead", 20), MONITOR_TERMINATE);
    CHECK_EQ(count(g_log, "reason=start"), 1);
    CHECK_EQ(count(g_log, "reason=periodic"), 15);
    CHECK_EQ(count(g_log, "reason=stop"), 1);
    CHECK_EQ(count(g_log, "ERROR capture failed: no reading from camera worker yet"), 4);
    CHECK_EQ(count(g_log, "soil=ERROR(no reading from soil worker yet)"), 4);
    CHECK_EQ(field(g_log, "reason=stop", "ticks"), 4);
    CHECK_EQ(field(g_log, "reason=stop", "light_err"), 4);
    CHECK_EQ(field(g_log, "reason=stop", "soil_err"), 4);
}

/* Worker heartbeats feed camera(...) soil(...); a silent worker turns NA. */
static void test_hub_workers(void)
{
    fresh_dir("hubwk");
    start_feed(300);
    for (int k = 0; k < 5; k++)
        add_slot(k, 'o', 'o', 1100, 1);
    add_whb(1 * NS_PER_S, IPC_SENSOR_CAMERA, 4250, 3120);  /* then never again */
    for (int t = 0; t < 300; t += 60)
        add_whb((int64_t)t * NS_PER_S + 2 * NS_PER_S, IPC_SENSOR_SOIL, 4251, 1480);
    CHECK_EQ(hub_once("hubwk", 60), MONITOR_TERMINATE);  /* stale after 3 x 60 s */
    CHECK_EQ(count(g_log, "2026-12-02T16:59:00 HEARTBEAT seq=1 reason=periodic"), 1);
    CHECK_EQ(count(g_log, "seq=1 reason=periodic"), 1);
    CHECK(strstr(g_log, " camera(pid=4250 rss_kb=3120 age=59s) soil(pid=4251 rss_kb=1480"
                        " age=58s) ") != NULL);
    /* at 180 s the camera's is 179 s old: still shown; at 240 s: NA */
    CHECK(strstr(g_log, " camera(pid=4250 rss_kb=3120 age=179s) ") != NULL);
    CHECK_EQ(field(g_log, "seq=4 reason=periodic", "uptime"), 240);
    const char *p = strstr(g_log, "seq=4 reason=periodic");
    CHECK(p && strstr(p, " camera(pid=NA rss_kb=NA age=NA) soil(pid=4251 rss_kb=1480 age=58s) "));
    /* A reading is still a reading: whb datagrams never counted as malformed. */
    CHECK_EQ(count(g_log, "MALFORMED"), 0);
    CHECK_EQ(hub_whb(IPC_SENSOR_SOIL)->hb.pid, 4251);
}

/* Every counter equals the number of matching lines the pipeline wrote. */
static int g_sync_calls, g_sync_fail_at;
static int failing_sync(int fd)
{
    (void)fd;
    if (++g_sync_calls != g_sync_fail_at)
        return 0;
    errno = EIO;
    return -1;
}

static long long sum_field(const char *text, const char *marker, const char *key)
{
    long long sum = 0;
    for (const char *p = text; (p = strstr(p, marker)) != NULL; p++)
        sum += field(p, marker, key);
    return sum;
}

static int count_events(const char *text)
{
    int n = 0;
    for (const char *line = text; *line; ) {
        const char *sp = strchr(line, ' ');
        const char *eol = strchr(line, '\n');
        if (!eol)
            break;
        if (sp && sp < eol && strncmp(sp + 1, "EVENT ", 6) == 0)
            n++;
        line = eol + 1;
    }
    return n;
}

static void test_counter_consistency(void)
{
    fresh_dir("hubcnt");
    /* The previous run died: RECOVERY at start. */
    CHECK_EQ(system("mkdir -p hubcnt/state hubcnt/logs"), 0);
    struct run_state prev = { .running = true, .last_tick = T0 - 300,
                              .session = "session_20261202_165300.txt" };
    CHECK_EQ(state_save("hubcnt/" STATE_PATH, &prev), 0);

    start_feed(720);
    const char *cam  = "offfooooooo";  /* camera LOST at slot 3, RECOVERED at 4 */
    const char *soil = "offfooooooo";  /* same for soil */
    static const int32_t raw[] = { 1100, 0, 0, 0, 1080, 1900, 1890, 1880, 1870, 1860, 1850 };
    for (int k = 0; k < 11; k++)
        add_slot(k, cam[k], soil[k], raw[k], k < 8 ? 1 : 2);  /* soil worker restarts at 8 */
    add_ev(2 * IVL_NS + 100 * MS, EV_BAD);
    add_ev(2 * IVL_NS + 150 * MS, EV_BAD);
    add_ev(6 * IVL_NS + 100 * MS, EV_BAD);
    add_ev(250 * NS_PER_S, EV_HUP)->conf = "interval_seconds=60\noptimal_light=50\n";
    add_ev(370 * NS_PER_S, EV_HUP)->conf = "interval_seconds=banana\n";
    add_ev(430 * NS_PER_S, EV_JUMP)->jump_s = 3600;  /* NTP step: EVENT clock=STEPPED */
    g_sync_calls = 0;
    g_sync_fail_at = 6;  /* one fsync failure: ERROR fsync failed, counted */
    log_set_sync(failing_sync);
    CHECK_EQ(hub_once("hubcnt", 120), MONITOR_TERMINATE);
    log_set_sync(NULL);
    unlink("hubcnt/plantsense.conf");

    const char *stop = "reason=stop";
    struct { const char *key; long long lines; } want[] = {
        { "ticks", count(g_log, " soil=") },
        { "light_err", count(g_log, "ERROR capture failed") },
        { "soil_err", count(g_log, " soil=ERROR(") },
        { "lost", count(g_log, " state=LOST ") },
        { "recovered", count(g_log, " state=RECOVERED ") },
        { "recovery", count(g_log, " RECOVERY previous run ended uncleanly") },
        { "watering", count(g_log, " EVENT watering detected") },
        { "plant_changes", count(g_log, " EVENT plant=") },
        { "drying_fast", count(g_log, " EVENT drying=FAST") },
        { "config_reloaded", count(g_log, " CONFIG reloaded ") },
        { "config_rejected", count(g_log, " CONFIG reload failed") },
        { "clock_events", count(g_log, " EVENT clock=") },
        { "worker_restarts", count(g_log, " state=RESTARTED ") },
        { "ipc_malformed", sum_field(g_log, "EVENT ipc=MALFORMED", "count") },
        { "fsync_err", count(g_log, " ERROR fsync failed") },
        { "day_summaries", count(g_log, " DAY SUMMARY ") },
        { "events", count_events(g_log) },
        { "log_write_err", 0 },
        { "rss_read_err", 0 },
    };
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        long long got = field(g_log, stop, want[i].key);
        char key[64];
        snprintf(key, sizeof key, "cnt_%s=", want[i].key);
        const char *s = strstr(g_state, key);
        long long saved = s ? strtoll(s + strlen(key), NULL, 10) : -1;
        if (got != want[i].lines || saved != want[i].lines)
            fprintf(stderr, "counter %s: heartbeat %lld, state %lld, log lines %lld\n",
                    want[i].key, got, saved, want[i].lines);
        CHECK_EQ(got, want[i].lines);
        CHECK_EQ(saved, want[i].lines);
    }
    /* The script really produced each of these. */
    /* 11 slots, plus one tick at 670 s with no new reading from either */
    CHECK_EQ(field(g_log, stop, "ticks"), 12);
    CHECK_EQ(field(g_log, stop, "light_err"), 4);
    CHECK_EQ(field(g_log, stop, "soil_err"), 4);
    CHECK_EQ(field(g_log, stop, "lost"), 2);
    CHECK_EQ(field(g_log, stop, "recovered"), 2);
    CHECK_EQ(field(g_log, stop, "recovery"), 1);
    CHECK(field(g_log, stop, "watering") >= 1);
    CHECK(field(g_log, stop, "plant_changes") >= 1);
    CHECK_EQ(field(g_log, stop, "config_reloaded"), 1);
    CHECK_EQ(field(g_log, stop, "config_rejected"), 1);
    CHECK_EQ(field(g_log, stop, "clock_events"), 1);
    CHECK_EQ(field(g_log, stop, "worker_restarts"), 1);
    CHECK_EQ(field(g_log, stop, "ipc_malformed"), 3);
    CHECK_EQ(field(g_log, stop, "fsync_err"), 1);
    CHECK(field(g_log, stop, "events") >= 8);
    CHECK_EQ(count(g_log, "reason=periodic"), 6);  /* 120 ... 720 s */
    CHECK(strstr(g_state, "running=0\n") != NULL);
}

/* Disabled (never enabled, or set back to 0): byte-identical to the old program. */
static void test_disabled_identical(void)
{
    static char a[1 << 17], sa[4096];
    for (int pass = 0; pass < 2; pass++) {
        fresh_dir("hubold");
        start_feed(300);
        for (int k = 0; k < 5; k++)
            add_slot(k, k == 2 ? 'f' : 'o', 'o', 1100 + k, 1);
        add_ev(IVL_NS + 100 * MS, EV_BAD);
        if (pass == 1) {
            monitor_set_heartbeat(30);  /* on, then off again before the run */
            monitor_set_heartbeat(0);
        }
        CHECK_EQ(hub_once("hubold", 0), MONITOR_TERMINATE);
        if (pass == 0) {
            memcpy(a, g_log, sizeof a);
            memcpy(sa, g_state, sizeof sa);
        }
    }
    CHECK_STR(g_log, a);
    CHECK_STR(g_state, sa);
    CHECK(strstr(a, "HEARTBEAT") == NULL);
    CHECK(strstr(sa, "cnt_") == NULL);
    CHECK_EQ(count(a, " level="), 4);
    /* The old one-line-per-tick shape: exactly the lines the old tests expect. */
    /* CLOCK, 5 ticks, MALFORMED, DAY SUMMARY, 2 x EVENT plant: nothing else */
    CHECK_EQ(count(a, "\n"), 10);
}

/* ---- the real in-process loop, scripted ------------------------------------ */

static int64_t g_ip_mono;
static time_t g_ip_wall_base;    /* each run starts an hour later: its own session file */
static int64_t g_ip_cam_ns;      /* how long each capture takes */
static int g_ip_stall_tick;      /* this capture (1-based) takes g_ip_stall_ns instead */
static int64_t g_ip_stall_ns;
static int64_t g_ip_end;
static const char *g_ip_plan;    /* per tick 'o' ok / 'f' fail, for both sensors */
static int g_ip_ticks;
static bool g_ip_saw_running1_at_stop, g_ip_saw_stop;

static int64_t ip_mono(void) { return g_ip_mono; }
static time_t ip_now(void) { return g_ip_wall_base + (time_t)(g_ip_mono / NS_PER_S); }

static char ip_pick(int i)
{
    size_t n = strlen(g_ip_plan);
    return g_ip_plan[(size_t)i < n ? (size_t)i : n - 1];
}

static int ip_camera(fixed4_t *level, int timeout_ms, const volatile sig_atomic_t *abort_flag,
                     char *why, size_t why_len)
{
    (void)timeout_ms;
    (void)abort_flag;
    int i = g_ip_ticks++;
    g_ip_mono += g_ip_ticks == g_ip_stall_tick ? g_ip_stall_ns : g_ip_cam_ns;
    if (ip_pick(i) == 'o') {
        *level = 600000;
        snprintf(why, why_len, "ok");
        return CAM_OK;
    }
    snprintf(why, why_len, "rpicam-still exited with status 1");
    return CAM_E_EXIT;
}

static int ip_soil(bool *id_checked, int32_t dry, int32_t wet, struct soil_i2c_reading *out,
                   char *why, size_t why_len)
{
    (void)dry;
    (void)wet;
    if (ip_pick(g_ip_ticks - 1) == 'o') {
        *id_checked = true;
        *out = (struct soil_i2c_reading){ .raw = 1100, .moisture = 500000, .temp_x10 = 215,
                                          .temp_ok = true };
        return SOIL_I2C_OK;
    }
    snprintf(why, why_len, "no device at 0x36");
    return SOIL_I2C_E_NODEV;
}

static void ip_sleep(int s)
{
    g_ip_mono += (int64_t)s * NS_PER_S;
    if (g_ip_mono >= g_ip_end)
        raise(SIGTERM);
}

/* At each fsync of the session log: is the line just written the stop
 * heartbeat, and what does the state file say at that moment? */
static int order_sync(int fd)
{
    (void)fd;
    char path[LOG_PATH_MAX];
    if (log_find_newest(LOG_DIR, path, sizeof path) != 0)
        return 0;
    const char *log = slurp(path);
    const char *stop = strstr(log, "reason=stop");
    if (stop && !g_ip_saw_stop) {
        g_ip_saw_stop = true;
        g_ip_saw_running1_at_stop = strstr(slurp(STATE_PATH), "running=1\n") != NULL;
    }
    return 0;
}

static enum monitor_result ip_once(const char *dir, int hb_s, int64_t end_s, const char *plan)
{
    CHECK_EQ(chdir(dir), 0);
    g_ip_mono = 0;
    g_ip_ticks = 0;
    g_ip_end = end_s * NS_PER_S;
    g_ip_plan = plan;
    const struct monitor_hooks h = { .camera = ip_camera, .soil_i2c = ip_soil, .now = ip_now,
                                     .sleep_s = ip_sleep, .tmp_dir = "tmpimg" };
    struct monitor_state m;
    struct fusion_config fusion = { true };
    monitor_init(&m);
    monitor_set_fusion(&fusion);
    monitor_attach_dry_model(true);
    monitor_attach_explain(true);
    monitor_set_hooks(&h);
    monitor_set_mono(ip_mono);
    monitor_set_heartbeat(hb_s);
    enum monitor_result r = monitor_run(&m, &CFG, &SOIL, &DAY);
    CHECK_EQ(monitor_close(&m), 0);
    monitor_set_heartbeat(0);
    monitor_set_mono(NULL);
    monitor_set_hooks(NULL);
    read_outputs();
    CHECK_EQ(chdir(".."), 0);
    g_ip_wall_base += 3600;
    return r;
}

/* Long capture interval, both sensors failing: heartbeats every 60 s anyway. */
static void test_inproc_both_failing(void)
{
    g_ip_wall_base = T0;
    static const struct config LONG = { 600, 500000 };
    fresh_dir("ipfail");
    CHECK_EQ(chdir("ipfail"), 0);
    g_ip_mono = 0;
    g_ip_ticks = 0;
    g_ip_cam_ns = 0;
    g_ip_stall_tick = 0;
    g_ip_end = 1800 * NS_PER_S;
    g_ip_plan = "f";
    const struct monitor_hooks h = { .camera = ip_camera, .soil_i2c = ip_soil, .now = ip_now,
                                     .sleep_s = ip_sleep, .tmp_dir = "tmpimg" };
    struct monitor_state m;
    monitor_init(&m);
    monitor_set_hooks(&h);
    monitor_set_mono(ip_mono);
    monitor_set_heartbeat(60);
    CHECK_EQ(monitor_run(&m, &LONG, &SOIL, &DAY), MONITOR_TERMINATE);
    CHECK_EQ(monitor_close(&m), 0);
    monitor_set_heartbeat(0);
    monitor_set_mono(NULL);
    monitor_set_hooks(NULL);
    read_outputs();
    CHECK_EQ(chdir(".."), 0);

    CHECK_EQ(g_ip_ticks, 3);
    CHECK_EQ(count(g_log, "reason=start"), 1);
    CHECK_EQ(count(g_log, "reason=periodic"), 30);  /* 60, 120, ... 1800 s */
    CHECK_EQ(count(g_log, "2026-12-02T16:59:00 HEARTBEAT seq=1 reason=periodic"), 1);
    CHECK_EQ(count(g_log, "2026-12-02T17:28:00 HEARTBEAT seq=30 reason=periodic"), 1);
    CHECK_EQ(count(g_log, "reason=stop"), 1);
    CHECK_EQ(count(g_log, " camera("), 0);  /* in-process: no worker parts */
    CHECK_EQ(count(g_log, "ERROR capture failed"), 3);
    CHECK_EQ(count(g_log, " soil=ERROR("), 3);
    CHECK_EQ(field(g_log, "reason=stop", "light_err"), 3);
    CHECK_EQ(field(g_log, "reason=stop", "lost"), 2);
}

/* No drift, no burst, start/stop, stop before running=0, starts per start. */
static void test_inproc_schedule(void)
{
    /* Captures take 13 s, heartbeat 20 s, ticks every 60 s after a capture.
     * The deadline at 80 s falls inside the capture 73..86 s: that heartbeat
     * comes late (86 s), and the next is still at 100 s, not 106 s. */
    fresh_dir("ipsched");
    g_ip_cam_ns = 13 * NS_PER_S;
    g_ip_stall_tick = 0;
    g_ip_saw_stop = g_ip_saw_running1_at_stop = false;
    log_set_sync(order_sync);
    CHECK_EQ(ip_once("ipsched", 20, 150, "o"), MONITOR_TERMINATE);
    log_set_sync(NULL);
    CHECK_EQ(field(g_log, "seq=0 reason=start", "uptime"), 0);
    CHECK_EQ(field(g_log, "seq=1 reason=periodic", "uptime"), 20);
    CHECK_EQ(field(g_log, "seq=3 reason=periodic", "uptime"), 60);
    CHECK_EQ(field(g_log, "seq=4 reason=periodic", "uptime"), 86);   /* late */
    CHECK_EQ(field(g_log, "seq=5 reason=periodic", "uptime"), 100);  /* no drift */
    CHECK_EQ(field(g_log, "seq=6 reason=periodic", "uptime"), 120);
    CHECK_EQ(field(g_log, "seq=7 reason=periodic", "uptime"), 140);
    /* The sleep that crosses the 150 s end is cut at the 160 s deadline:
     * that periodic heartbeat, then the stop one. */
    CHECK_EQ(field(g_log, "seq=8 reason=periodic", "uptime"), 160);
    CHECK_EQ(count(g_log, "reason=stop"), 1);
    CHECK_EQ(field(g_log, "reason=stop", "uptime"), 160);
    /* Order: start right after start-up, before the CLOCK line and the ticks. */
    const char *start = strstr(g_log, "reason=start");
    const char *clock = strstr(g_log, " CLOCK local=");
    CHECK(start && clock && start < clock);
    CHECK(g_ip_saw_stop);
    CHECK(g_ip_saw_running1_at_stop);  /* the stop heartbeat precedes running=0 */
    CHECK(strstr(g_state, "running=0\n") != NULL);
    CHECK(strstr(g_state, "cnt_starts=1\n") != NULL);
    CHECK_EQ(field(g_log, "reason=start", "starts"), 1);

    /* Same directory, next process start: starts=2, and totals carry on. */
    CHECK_EQ(ip_once("ipsched", 20, 150, "o"), MONITOR_TERMINATE);
    CHECK_EQ(field(g_log, "reason=start", "starts"), 2);
    CHECK_EQ(field(g_log, "reason=start", "ticks"), 3);  /* from the first run */
    CHECK_EQ(field(g_log, "reason=stop", "ticks"), 6);
    CHECK(strstr(g_state, "cnt_starts=2\n") != NULL);
    CHECK(strstr(g_state, "cnt_ticks=6\n") != NULL);

    /* A corrupt state file: zeros, no crash, and this is start 1 again. */
    write_text("ipsched/" STATE_PATH, "cnt_starts=5\ncnt_ticks=");
    CHECK_EQ(ip_once("ipsched", 20, 150, "o"), MONITOR_TERMINATE);
    CHECK_EQ(field(g_log, "reason=start", "starts"), 1);
    CHECK_EQ(field(g_log, "reason=start", "ticks"), 0);

    /* A 200 s stall inside one capture: one heartbeat after it, then on
     * from there; never ten catch-up heartbeats. */
    fresh_dir("ipstall");
    g_ip_cam_ns = 0;
    g_ip_stall_tick = 2;
    g_ip_stall_ns = 200 * NS_PER_S;
    CHECK_EQ(ip_once("ipstall", 20, 300, "o"), MONITOR_TERMINATE);
    g_ip_stall_tick = 0;
    CHECK_EQ(field(g_log, "seq=3 reason=periodic", "uptime"), 60);
    CHECK_EQ(field(g_log, "seq=4 reason=periodic", "uptime"), 260);  /* the stall ends */
    CHECK_EQ(field(g_log, "seq=5 reason=periodic", "uptime"), 280);
    CHECK_EQ(field(g_log, "seq=6 reason=periodic", "uptime"), 300);
    CHECK_EQ(count(g_log, "reason=periodic"), 6);
}

/* ---- supervisor ----------------------------------------------------------- */

static void test_supervisor(void)
{
    unlink("sup.log");
    struct sup_config c;
    memset(&c, 0, sizeof c);
    c.n_children = 3;
    c.policy = (struct sup_policy){ 10, 40, 60000 };
    c.grace_workers_ms = 2000;
    c.grace_hub_ms = 2000;
    c.log_path = "sup.log";
    c.status_path = "sup.txt";
    c.child[0] = (struct sup_child_spec){ "hub", true, "/bin/sh",
                                          { "sh", "-c", "while :; do sleep 0.05; done", NULL } };
    c.child[1] = (struct sup_child_spec){ "camera", false, "/bin/sh",
                                          { "sh", "-c", "while :; do sleep 0.05; done", NULL } };
    c.child[2] = (struct sup_child_spec){ "soil", false, "/bin/sh",
                                          { "sh", "-c", "sleep 0.3; exit 3", NULL } };
    c.run_for_ms = 2500;
    c.heartbeat_s = 1;
    struct sup_report r;
    CHECK_EQ(sup_run(&c, &r), 0);
    const char *log = slurp("sup.log");
    CHECK_EQ(count(log, " HEARTBEAT seq=0 reason=start role=supervisor pid="), 1);
    CHECK_EQ(count(log, " HEARTBEAT seq=1 reason=periodic role=supervisor "), 1);
    CHECK_EQ(count(log, " HEARTBEAT seq=2 reason=periodic role=supervisor "), 1);
    CHECK_EQ(count(log, "reason=periodic"), 2);   /* at 1 s and 2 s */
    CHECK_EQ(count(log, " HEARTBEAT seq=3 reason=stop role=supervisor "), 1);
    CHECK_EQ(field(log, "reason=start", "uptime"), 0);
    CHECK_EQ(field(log, "seq=2 reason=periodic", "uptime"), 2);
    CHECK(field(log, "reason=start", "rss_kb") > 0);
    CHECK(field(log, "reason=start", "hwm_kb") >= field(log, "reason=start", "rss_kb"));
    CHECK(strstr(log, " hub(pid=") != NULL);
    CHECK(strstr(log, "reason=start") && strstr(strstr(log, "reason=start"),
                                                " soil(pid=") != NULL);
    const char *stop = strstr(log, "reason=stop");
    CHECK(stop && strstr(stop, " soil(pid=") && strstr(stop, " restarts=0)"));
    /* The heartbeat precedes stopping the children, and EXIT is after it. */
    const char *exit_line = strstr(log, "supervisor event=EXIT");
    CHECK(stop && exit_line && stop < exit_line);
    CHECK(stop && strstr(stop, "event=STOP signal=TERM") != NULL);
    CHECK(r.child[2].restarts >= 1);

    /* Off (0): no heartbeat lines; every line keeps its mono= suffix. */
    unlink("sup.log");
    c.heartbeat_s = 0;
    c.run_for_ms = 300;
    CHECK_EQ(sup_run(&c, &r), 0);
    log = slurp("sup.log");
    CHECK_EQ(count(log, "HEARTBEAT"), 0);
    CHECK_EQ(count(log, "\n"), count(log, " mono="));
}

int main(void)
{
    setenv("TZ", "UTC", 1);
    tzset();
    if (system("rm -rf " WORK " && mkdir -p " WORK) != 0 || chdir(WORK) != 0)
        return 1;
    if (sig_install() != 0 || sig_install_reload() != 0)
        return 1;
    test_parse_status();
    test_deadline();
    test_golden_lines();
    test_persistence();
    test_whb();
    fflush(stdout);
    int saved_out = dup(STDOUT_FILENO);
    int devnull = open("/dev/null", O_WRONLY);
    if (saved_out < 0 || devnull < 0 || dup2(devnull, STDOUT_FILENO) < 0)
        return 1;
    close(devnull);
    test_hub_schedule();
    test_hub_no_readings();
    test_hub_workers();
    test_counter_consistency();
    test_disabled_identical();
    test_inproc_both_failing();
    test_inproc_schedule();
    test_supervisor();
    fflush(stdout);
    if (dup2(saved_out, STDOUT_FILENO) < 0)
        return 1;
    close(saved_out);
    return test_report("test_heartbeat");
}
