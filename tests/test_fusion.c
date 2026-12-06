/*
 * Sensor fusion (spec 3.1): decisions that need BOTH sensors. Pure logic
 * first, then the real monitor loop with fake sensors and a fake clock.
 */
#define _POSIX_C_SOURCE 200809L

#include "camera.h"
#include "config.h"
#include "fusion.h"
#include "log.h"
#include "monitor.h"
#include "sig.h"
#include "soil_i2c.h"
#include "state.h"
#include "test.h"

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define WORK "build/tests/fusion_tmp"
#define NOON ((time_t)1796212800)  /* 2026-12-02T12:00:00 UTC */
#define IVL 60

/* ---- pure: plant status ------------------------------------------------ */

static struct fusion_input in_of(enum fusion_soil soil, enum fusion_light light)
{
    /* The light verdict that naturally goes with each light state. */
    return (struct fusion_input){ .light_ok = true, .light = light,
                                  .light_needs_more = light == FUSION_LIGHT_DIM,
                                  .soil_ok = true, .soil = soil };
}

/* Feed the same input `n` times from a fresh state; return the last status. */
static enum plant_status run_n(struct fusion_input in, int n)
{
    struct fusion_state st;
    fusion_state_init(&st);
    enum plant_status s = PLANT_OK, was;
    bool changed;
    for (int i = 0; i < n; i++)
        s = fusion_step(&st, &in, &changed, &was);
    return s;
}

static void test_matrix(void)
{
    static const struct {
        enum fusion_soil soil;
        enum fusion_light light;
        enum plant_status want;
    } m[] = {
        { FUSION_SOIL_NEEDS_WATER, FUSION_LIGHT_BRIGHT, PLANT_STRESSED },
        { FUSION_SOIL_NEEDS_WATER, FUSION_LIGHT_DIM,    PLANT_NEEDS_WATER },
        { FUSION_SOIL_NEEDS_WATER, FUSION_LIGHT_NIGHT,  PLANT_NEEDS_WATER },
        { FUSION_SOIL_OK,          FUSION_LIGHT_BRIGHT, PLANT_OK },
        { FUSION_SOIL_OK,          FUSION_LIGHT_DIM,    PLANT_OK },
        { FUSION_SOIL_OK,          FUSION_LIGHT_NIGHT,  PLANT_OK },
        { FUSION_SOIL_TOO_WET,     FUSION_LIGHT_BRIGHT, PLANT_TOO_WET },
        { FUSION_SOIL_TOO_WET,     FUSION_LIGHT_DIM,    PLANT_ROT_RISK },  /* NEEDS MORE LIGHT */
        { FUSION_SOIL_TOO_WET,     FUSION_LIGHT_NIGHT,  PLANT_TOO_WET },   /* verdict NIGHT */
    };
    for (size_t i = 0; i < sizeof m / sizeof m[0]; i++)
        CHECK_EQ(run_n(in_of(m[i].soil, m[i].light), STRESS_CONFIRM_TICKS), m[i].want);

    /* Rot follows the light VERDICT, not the light state. */
    struct fusion_input in = in_of(FUSION_SOIL_TOO_WET, FUSION_LIGHT_BRIGHT);
    in.light_needs_more = true;  /* day/night mode: bright now, but goal unreachable */
    CHECK_EQ(run_n(in, ROT_CONFIRM_TICKS), PLANT_ROT_RISK);
    in = in_of(FUSION_SOIL_TOO_WET, FUSION_LIGHT_DIM);
    in.light_needs_more = false;
    CHECK_EQ(run_n(in, ROT_CONFIRM_TICKS), PLANT_TOO_WET);

    /* Failures. */
    in = in_of(FUSION_SOIL_NEEDS_WATER, FUSION_LIGHT_BRIGHT);
    in.light_ok = false;
    CHECK_EQ(run_n(in, 1), PLANT_UNKNOWN_LIGHT);
    in.soil_ok = false;
    CHECK_EQ(run_n(in, 1), PLANT_UNKNOWN_BOTH);
    in.light_ok = true;
    CHECK_EQ(run_n(in, 1), PLANT_UNKNOWN_SOIL);

    CHECK_STR(plant_status_str(PLANT_NEEDS_WATER), "NEEDS WATER");
    CHECK_STR(plant_status_str(PLANT_ROT_RISK), "ROT RISK");
    CHECK_STR(plant_status_str(PLANT_UNKNOWN_BOTH), "UNKNOWN(both)");
}

/* Spec 3.1: one sensor's identical reading means different things
 * depending on the other sensor. */
static void test_fusion_not_stapled_same_soil(void)
{
    enum plant_status bright = run_n(in_of(FUSION_SOIL_NEEDS_WATER, FUSION_LIGHT_BRIGHT), 3);
    enum plant_status dim = run_n(in_of(FUSION_SOIL_NEEDS_WATER, FUSION_LIGHT_DIM), 3);
    CHECK_EQ(bright, PLANT_STRESSED);
    CHECK_EQ(dim, PLANT_NEEDS_WATER);
    CHECK(bright != dim);

    enum plant_status wet_dim = run_n(in_of(FUSION_SOIL_TOO_WET, FUSION_LIGHT_DIM), 3);
    enum plant_status wet_bright = run_n(in_of(FUSION_SOIL_TOO_WET, FUSION_LIGHT_BRIGHT), 3);
    CHECK(wet_dim != wet_bright);
}

static void test_fusion_not_stapled_same_light(void)
{
    enum plant_status dry = run_n(in_of(FUSION_SOIL_NEEDS_WATER, FUSION_LIGHT_BRIGHT), 3);
    enum plant_status ok = run_n(in_of(FUSION_SOIL_OK, FUSION_LIGHT_BRIGHT), 3);
    CHECK_EQ(dry, PLANT_STRESSED);
    CHECK_EQ(ok, PLANT_OK);
    CHECK(dry != ok);
}

static void test_debounce(void)
{
    struct fusion_input dry_b = in_of(FUSION_SOIL_NEEDS_WATER, FUSION_LIGHT_BRIGHT);
    CHECK_EQ(run_n(dry_b, 1), PLANT_NEEDS_WATER);
    CHECK_EQ(run_n(dry_b, 2), PLANT_NEEDS_WATER);
    CHECK_EQ(run_n(dry_b, 3), PLANT_STRESSED);
    CHECK_EQ(run_n(dry_b, 1000), PLANT_STRESSED);  /* counter saturates, no overflow */

    struct fusion_input wet_d = in_of(FUSION_SOIL_TOO_WET, FUSION_LIGHT_DIM);
    CHECK_EQ(run_n(wet_d, 1), PLANT_TOO_WET);
    CHECK_EQ(run_n(wet_d, 2), PLANT_TOO_WET);
    CHECK_EQ(run_n(wet_d, 3), PLANT_ROT_RISK);

    /* A DIM, NIGHT or failed tick between resets the stress counter. */
    struct fusion_input breakers[3] = {
        in_of(FUSION_SOIL_NEEDS_WATER, FUSION_LIGHT_DIM),
        in_of(FUSION_SOIL_NEEDS_WATER, FUSION_LIGHT_NIGHT),
        dry_b,
    };
    breakers[2].light_ok = false;
    for (int b = 0; b < 3; b++) {
        struct fusion_state st;
        fusion_state_init(&st);
        bool changed;
        enum plant_status was;
        fusion_step(&st, &dry_b, &changed, &was);
        fusion_step(&st, &dry_b, &changed, &was);
        fusion_step(&st, &breakers[b], &changed, &was);
        CHECK_EQ(st.stress_ticks, 0);
        CHECK_EQ(fusion_step(&st, &dry_b, &changed, &was), PLANT_NEEDS_WATER);
        CHECK_EQ(fusion_step(&st, &dry_b, &changed, &was), PLANT_NEEDS_WATER);
        CHECK_EQ(fusion_step(&st, &dry_b, &changed, &was), PLANT_STRESSED);
    }

    /* Rot: a tick that is not NEEDS MORE LIGHT, or a failed tick, resets. */
    struct fusion_input wet_ok = in_of(FUSION_SOIL_TOO_WET, FUSION_LIGHT_BRIGHT);
    struct fusion_input wet_fail = wet_d;
    wet_fail.soil_ok = false;
    const struct fusion_input *rot_breakers[2] = { &wet_ok, &wet_fail };
    for (int b = 0; b < 2; b++) {
        struct fusion_state st;
        fusion_state_init(&st);
        bool changed;
        enum plant_status was;
        fusion_step(&st, &wet_d, &changed, &was);
        fusion_step(&st, &wet_d, &changed, &was);
        fusion_step(&st, rot_breakers[b], &changed, &was);
        CHECK_EQ(st.rot_ticks, 0);
        CHECK_EQ(fusion_step(&st, &wet_d, &changed, &was), PLANT_TOO_WET);
    }
}

static void test_changed_flag(void)
{
    struct fusion_state st;
    fusion_state_init(&st);
    struct fusion_input dry_b = in_of(FUSION_SOIL_NEEDS_WATER, FUSION_LIGHT_BRIGHT);
    struct fusion_input ok = in_of(FUSION_SOIL_OK, FUSION_LIGHT_BRIGHT);
    bool changed = true;
    enum plant_status was;
    fusion_step(&st, &dry_b, &changed, &was);
    CHECK(!changed);  /* first status of a run: nothing to compare with */
    fusion_step(&st, &dry_b, &changed, &was);
    CHECK(!changed);
    fusion_step(&st, &dry_b, &changed, &was);
    CHECK(changed);
    CHECK_EQ(was, PLANT_NEEDS_WATER);
    fusion_step(&st, &dry_b, &changed, &was);
    CHECK(!changed);
    fusion_step(&st, &ok, &changed, &was);
    CHECK(changed);
    CHECK_EQ(was, PLANT_STRESSED);
}

static void test_classify(void)
{
    struct daylight_config off = { false, 0, 0, 60 };
    struct daylight_config day = { true, 7 * 60, 17 * 60, 60 };
    /* Optimal 50, band 5: >= 45 is bright. */
    CHECK_EQ(fusion_light_class(450000, 500000, &off, 0), FUSION_LIGHT_BRIGHT);
    CHECK_EQ(fusion_light_class(449999, 500000, &off, 0), FUSION_LIGHT_DIM);
    CHECK_EQ(fusion_light_class(900000, 500000, &off, 23 * 60), FUSION_LIGHT_BRIGHT);  /* no NIGHT */
    CHECK_EQ(fusion_light_class(900000, 500000, &day, 23 * 60), FUSION_LIGHT_NIGHT);
    CHECK_EQ(fusion_light_class(900000, 500000, &day, 12 * 60), FUSION_LIGHT_BRIGHT);
    CHECK_EQ(fusion_light_class(100000, 500000, &day, 12 * 60), FUSION_LIGHT_DIM);

    /* The soil class comes from the existing verdict function. */
    enum fusion_soil s;
    CHECK_EQ(fusion_soil_class(soil_i2c_verdict(200000, 500000, SOIL_I2C_DEADBAND), &s), 0);
    CHECK_EQ(s, FUSION_SOIL_NEEDS_WATER);
    CHECK_EQ(fusion_soil_class(soil_i2c_verdict(800000, 500000, SOIL_I2C_DEADBAND), &s), 0);
    CHECK_EQ(s, FUSION_SOIL_TOO_WET);
    CHECK_EQ(fusion_soil_class(soil_i2c_verdict(500000, 500000, SOIL_I2C_DEADBAND), &s), 0);
    CHECK_EQ(s, FUSION_SOIL_OK);
    CHECK_EQ(fusion_soil_class("SOGGY", &s), -1);
    CHECK_EQ(fusion_soil_class(NULL, &s), -1);
}

/* ---- config ------------------------------------------------------------ */

#define CONF "plantsense.conf"

static void write_conf(const char *text)
{
    FILE *f = fopen(CONF, "w");
    CHECK(f != NULL);
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static void test_config(void)
{
    struct config c;
    struct soil_config s;
    struct daylight_config d;
    struct fusion_config f = { false };
    char why[160];

    unlink(CONF);
    CHECK_EQ(config_load_full(CONF, &c, &s, &d, &f, why, sizeof why), CONFIG_OK);
    CHECK(f.enabled);  /* default on */

    write_conf("interval_seconds=60\n");
    f.enabled = false;
    CHECK_EQ(config_load_full(CONF, &c, &s, &d, &f, why, sizeof why), CONFIG_OK);
    CHECK(f.enabled);  /* key missing: default on */

    write_conf("fusion = off\n");
    CHECK_EQ(config_load_full(CONF, &c, &s, &d, &f, why, sizeof why), CONFIG_OK);
    CHECK(!f.enabled);
    write_conf("fusion=on\n");
    CHECK_EQ(config_load_full(CONF, &c, &s, &d, &f, why, sizeof why), CONFIG_OK);
    CHECK(f.enabled);
    /* The older loader still accepts the key (and discards it). */
    write_conf("fusion=off\n");
    CHECK_EQ(config_load_settings(CONF, &c, &s, &d, why, sizeof why), CONFIG_OK);

    static const char *const bad[] = {
        "fusion=maybe\n", "fusion=\n", "fusion=ON\n", "fusion=on off\n", "fusion=1\n",
        "fusion=offf\n", "fusion=o\n",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        write_conf(bad[i]);
        struct fusion_config keep = { false };
        why[0] = '\0';
        CHECK_EQ(config_load_full(CONF, &c, &s, &d, &keep, why, sizeof why),
                 CONFIG_E_MALFORMED);
        CHECK(!keep.enabled);  /* untouched on error */
        CHECK_STR(why, "line 1: bad value for fusion");
    }

    /* Save round trip; the older saver leaves the key out. */
    config_defaults(&c);
    config_soil_defaults(&s);
    daylight_defaults(&d);
    struct fusion_config off = { false };
    CHECK_EQ(config_save_full(CONF, &c, &s, &d, &off), CONFIG_OK);
    f.enabled = true;
    CHECK_EQ(config_load_full(CONF, &c, &s, &d, &f, why, sizeof why), CONFIG_OK);
    CHECK(!f.enabled);
    CHECK_EQ(config_save_settings(CONF, &c, &s, &d), CONFIG_OK);
    CHECK_EQ(config_load_full(CONF, &c, &s, &d, &f, why, sizeof why), CONFIG_OK);
    CHECK(f.enabled);
    unlink(CONF);
}

/* ---- the real monitor loop --------------------------------------------- */

/*
 * Per-tick plans. Light: 'B' bright (60), 'D' dim (10), 'f' failed.
 * Soil: 'd' dry (20 %), 'o' ok (50 %), 'w' wet (80 %), 'f' failed.
 * Past the end of a plan, its last entry repeats.
 */
static time_t g_now;
static int g_ticks, g_stop_after, g_hup_tick;
static const char *g_cam, *g_soil, *g_new_conf;

static char pick(const char *plan, int i)
{
    size_t n = strlen(plan);
    return plan[(size_t)i < n ? (size_t)i : n - 1];
}

static int fake_camera(fixed4_t *level, int timeout_ms,
                       const volatile sig_atomic_t *abort_flag, char *why, size_t why_len)
{
    (void)timeout_ms;
    (void)abort_flag;
    char c = pick(g_cam, g_ticks++);
    if (c == 'f') {
        snprintf(why, why_len, "rpicam-still exited with status 1");
        return CAM_E_EXIT;
    }
    *level = c == 'B' ? 600000 : 100000;
    return CAM_OK;
}

static int fake_soil(bool *id_checked, int32_t dry, int32_t wet,
                     struct soil_i2c_reading *out, char *why, size_t why_len)
{
    (void)dry;
    (void)wet;
    char c = pick(g_soil, g_ticks - 1);
    if (c == 'f') {
        *id_checked = false;
        snprintf(why, why_len, "no device at 0x36");
        return SOIL_I2C_E_NODEV;
    }
    *id_checked = true;
    fixed4_t m = c == 'd' ? 200000 : c == 'w' ? 800000 : 500000;
    *out = (struct soil_i2c_reading){ .raw = 1100, .moisture = m, .temp_x10 = 215,
                                      .temp_ok = true };
    return SOIL_I2C_OK;
}

static time_t fake_now(void) { return g_now; }

static void fake_sleep(int s)
{
    g_now += s;
    if (g_hup_tick && g_ticks == g_hup_tick) {
        write_conf(g_new_conf);
        raise(SIGHUP);
    }
    if (g_ticks >= g_stop_after)
        raise(SIGTERM);
}

static const struct monitor_hooks HOOKS = { fake_camera, fake_soil, fake_now, fake_sleep,
                                            "tmpimg" };
static const struct config CFG = { IVL, 500000 };
static const struct soil_config SOIL = { SOIL_BACKEND_I2C, 200, 2000, 500000 };
static const struct daylight_config OFF = { false, 0, 0, 60 };

static char g_buf[1 << 16];

static const char *run_log(int ticks, const char *cam, const char *soil,
                           const struct fusion_config *fusion)
{
    CHECK_EQ(system("rm -rf logs state tmpimg && mkdir tmpimg"), 0);
    g_now = NOON;
    g_ticks = 0;
    g_stop_after = ticks;
    g_cam = cam;
    g_soil = soil;
    struct monitor_state m;
    monitor_init(&m);
    if (fusion)
        monitor_set_fusion(fusion);
    CHECK_EQ(monitor_run(&m, &CFG, &SOIL, &OFF), MONITOR_TERMINATE);
    CHECK_EQ(monitor_close(&m), 0);

    char path[LOG_PATH_MAX];
    g_buf[0] = '\0';
    CHECK_EQ(log_find_newest(LOG_DIR, path, sizeof path), 0);
    FILE *f = fopen(path, "r");
    size_t n = f ? fread(g_buf, 1, sizeof g_buf - 1, f) : 0;
    g_buf[n] = '\0';
    if (f)
        fclose(f);
    return g_buf;
}

static int count(const char *hay, const char *needle)
{
    int n = 0;
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p++)
        n++;
    return n;
}

static void test_monitor_events(void)
{
    static const struct fusion_config on = { true };
    /* Dry + bright: NEEDS WATER, NEEDS WATER, STRESSED x2, then watered. */
    const char *log = run_log(6, "B", "ddddoo", &on);
    CHECK_EQ(count(log, " SOIL OK plant=OK\n"), 2);
    CHECK_EQ(count(log, " NEEDS WATER plant=NEEDS WATER\n"), 2);
    CHECK_EQ(count(log, " NEEDS WATER plant=STRESSED\n"), 2);
    CHECK_EQ(count(log, "EVENT plant="), 2);  /* only on change */
    CHECK_EQ(count(log, "2026-12-02T12:02:00 EVENT plant=STRESSED was=NEEDS WATER\n"), 1);
    CHECK_EQ(count(log, "2026-12-02T12:04:00 EVENT plant=OK was=STRESSED\n"), 1);
    CHECK_EQ(count(log, "\n"), 6 + 2);
    /* The EVENT comes right after the tick line that caused it. */
    CHECK(strstr(log, "plant=STRESSED\n2026-12-02T12:02:00 EVENT plant=STRESSED") != NULL);

    /* Sensor failures appear as UNKNOWN, and changes in and out are EVENTs. */
    log = run_log(4, "BfBB", "oofo", &on);
    CHECK_EQ(count(log, "ERROR capture failed: rpicam-still exited with status 1"
                        " soil=50.0000 raw=1100 temp=21.5 SOIL OK plant=UNKNOWN(light)\n"), 1);
    CHECK_EQ(count(log, " soil=ERROR(no device at 0x36) plant=UNKNOWN(soil)\n"), 1);
    CHECK_EQ(count(log, "EVENT plant=UNKNOWN(light) was=OK\n"), 1);
    CHECK_EQ(count(log, "EVENT plant=UNKNOWN(soil) was=UNKNOWN(light)\n"), 1);
    CHECK_EQ(count(log, "EVENT plant=OK was=UNKNOWN(soil)\n"), 1);

    /* Same soil, different light, through the real loop: wet + dim (and the
     * running average NEEDS MORE LIGHT) escalates; wet + bright does not. */
    log = run_log(3, "D", "w", &on);
    CHECK_EQ(count(log, "plant=ROT RISK\n"), 1);
    log = run_log(3, "B", "w", &on);
    CHECK_EQ(count(log, "plant=ROT RISK\n"), 0);
    CHECK_EQ(count(log, "plant=TOO WET\n"), 3);
}

/* fusion=off: every byte exactly as before fusion existed. */
static void test_off_identical(void)
{
    /* What the pre-fusion code (commit 7dd0f89) wrote for this run. */
    const char *want =
        "2026-12-02T12:00:00 level=60.0000 avg=60.0000 NEEDS LESS LIGHT"
        " soil=20.0000 raw=1100 temp=21.5 NEEDS WATER\n"
        "2026-12-02T12:01:00 level=60.0000 avg=60.0000 NEEDS LESS LIGHT"
        " soil=20.0000 raw=1100 temp=21.5 NEEDS WATER\n"
        "2026-12-02T12:02:00 ERROR capture failed: rpicam-still exited with status 1"
        " soil=20.0000 raw=1100 temp=21.5 NEEDS WATER\n"
        "2026-12-02T12:03:00 level=60.0000 avg=60.0000 NEEDS LESS LIGHT"
        " soil=ERROR(no device at 0x36)\n"
        "2026-12-02T12:04:00 level=60.0000 avg=60.0000 NEEDS LESS LIGHT"
        " soil=20.0000 raw=1100 temp=21.5 NEEDS WATER\n"
        "2026-12-02T12:05:00 level=60.0000 avg=60.0000 NEEDS LESS LIGHT"
        " soil=20.0000 raw=1100 temp=21.5 NEEDS WATER\n";
    static const struct fusion_config off = { false };
    CHECK_STR(run_log(6, "BBfB", "dddfd", &off), want);

    /* Switched off by a SIGHUP reload: plant= stops from the next tick. */
    static const struct fusion_config on = { true };
    g_hup_tick = 2;
    g_new_conf = "fusion=off\n";
    const char *log = run_log(4, "B", "d", &on);
    g_hup_tick = 0;
    unlink(CONF);
    CHECK_EQ(count(log, "plant="), 2);
    CHECK_EQ(count(log, "CONFIG reloaded"), 1);
}

int main(void)
{
    setenv("TZ", "UTC", 1);
    tzset();
    if (system("rm -rf " WORK " && mkdir -p " WORK) != 0 || chdir(WORK) != 0)
        return 1;
    if (sig_install() != 0 || sig_install_reload() != 0)
        return 1;

    test_matrix();
    test_fusion_not_stapled_same_soil();
    test_fusion_not_stapled_same_light();
    test_debounce();
    test_changed_flag();
    test_classify();
    test_config();

    fflush(stdout);
    int saved_out = dup(STDOUT_FILENO);
    int devnull = open("/dev/null", O_WRONLY);
    if (saved_out < 0 || devnull < 0 || dup2(devnull, STDOUT_FILENO) < 0)
        return 1;
    close(devnull);
    monitor_set_hooks(&HOOKS);
    test_monitor_events();
    test_off_identical();
    monitor_set_hooks(NULL);
    fflush(stdout);
    if (dup2(saved_out, STDOUT_FILENO) < 0)
        return 1;
    close(saved_out);
    return test_report("test_fusion");
}
