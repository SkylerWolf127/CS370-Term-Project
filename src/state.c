#define _POSIX_C_SOURCE 200809L

#include "state.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#include "durable.h"

/* Non-negative decimal up to max, nothing else. */
static bool parse_u64(const char *s, int64_t max, int64_t *out)
{
    if (!isdigit((unsigned char)*s))
        return false;
    int64_t v = 0;
    for (; isdigit((unsigned char)*s); s++) {
        int d = *s - '0';
        if (v > max / 10 || v * 10 > max - d)  /* v * 10 + d > max, no overflow */
            return false;
        v = v * 10 + (*s - '0');
    }
    if (*s != '\0')
        return false;
    *out = v;
    return true;
}

/* Optional '-', then as parse_u64, within [-max, max]. */
static bool parse_i64(const char *s, int64_t max, int64_t *out)
{
    bool neg = *s == '-';
    int64_t v;
    if (!parse_u64(s + neg, max, &v))
        return false;
    *out = neg ? -v : v;
    return true;
}

/* A bare session file name: no slashes, no dot-dot, printable. */
static bool valid_session(const char *s)
{
    size_t n = strlen(s);
    if (n == 0 || n >= STATE_SESSION_MAX || strstr(s, ".."))
        return false;
    for (; *s; s++)
        if (*s == '/' || !isgraph((unsigned char)*s))
            return false;
    return true;
}

enum state_load_result state_load(const char *path, struct run_state *st,
                                  char *why, size_t why_len)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        if (errno == ENOENT)
            return STATE_MISSING;
        snprintf(why, why_len, "cannot open %s: %s", path, strerror(errno));
        return STATE_CORRUPT;
    }

    struct run_state tmp = { 0 };
    enum { K_RUNNING = 1, K_TICK = 2, K_SESSION = 4, K_DATE = 8, K_TODAY = 16, K_SUM = 32 };
    const int all = K_RUNNING | K_TICK | K_SESSION | K_DATE | K_TODAY | K_SUM;
    int seen = 0;
    char line[256];
    int lineno = 0;
    enum state_load_result rc = STATE_LOADED;
    while (rc == STATE_LOADED && fgets(line, sizeof line, f)) {
        lineno++;
        char *nl = strchr(line, '\n');
        if (!nl) {  /* overlong, or the last line was cut off mid-write */
            snprintf(why, why_len, "%s line %d: truncated", path, lineno);
            rc = STATE_CORRUPT;
            break;
        }
        *nl = '\0';
        char *eq = strchr(line, '=');
        if (!eq) {
            snprintf(why, why_len, "%s line %d: expected key=value", path, lineno);
            rc = STATE_CORRUPT;
            break;
        }
        *eq = '\0';
        const char *key = line, *val = eq + 1;
        int64_t v = 0;
        bool ok = true;
        if (strcmp(key, "running") == 0) {
            ok = parse_u64(val, 1, &v);
            tmp.running = v == 1;
            seen |= K_RUNNING;
        } else if (strcmp(key, "last_tick") == 0) {
            ok = parse_u64(val, INT64_MAX, &tmp.last_tick);
            seen |= K_TICK;
        } else if (strcmp(key, "session") == 0) {
            ok = valid_session(val);
            if (ok)
                snprintf(tmp.session, sizeof tmp.session, "%s", val);
            seen |= K_SESSION;
        } else if (strcmp(key, "light_date") == 0) {
            ok = parse_u64(val, 99991231, &v);
            tmp.light_date = (int32_t)v;
            seen |= K_DATE;
        } else if (strcmp(key, "light_today") == 0) {
            ok = parse_u64(val, 86400, &tmp.light_today_s);
            seen |= K_TODAY;
        } else if (strcmp(key, "light_summary_done") == 0) {
            ok = parse_u64(val, 1, &v);
            tmp.light_summary_done = v == 1;
            seen |= K_SUM;
        } else if (strcmp(key, "started") == 0) {
            ok = parse_u64(val, INT64_MAX, &tmp.started);
        } else if (strcmp(key, "camera") == 0 || strcmp(key, "soil") == 0) {
            ok = strcmp(val, "OK") == 0 || strcmp(val, "LOST") == 0;
            bool lost = strcmp(val, "LOST") == 0;
            if (key[0] == 'c')
                tmp.camera_lost = lost;
            else
                tmp.soil_lost = lost;
        }
        /* Unknown keys are ignored, so a newer version's file still loads. */
        if (!ok) {
            snprintf(why, why_len, "%s line %d: bad value for %s", path, lineno, key);
            rc = STATE_CORRUPT;
        }
    }
    if (rc == STATE_LOADED && ferror(f)) {
        snprintf(why, why_len, "%s: read error", path);
        rc = STATE_CORRUPT;
    }
    if (rc == STATE_LOADED && seen != all) {
        snprintf(why, why_len, "%s: missing keys (truncated?)", path);
        rc = STATE_CORRUPT;
    }
    fclose(f);
    if (rc == STATE_LOADED)
        *st = tmp;
    return rc;
}

int state_save(const char *path, const struct run_state *st)
{
    return state_save_full(path, st, NULL);
}

/* cnt_ keys (none when `c` is NULL), then the drying model, then the rest. */
static int save(const char *path, const struct run_state *st, const struct dry_state *dry,
                const struct hb_counters *c, uint64_t starts)
{
    char buf[2048];
    int d = 0;
    if (c) {
        d = snprintf(buf, sizeof buf, "cnt_starts=%llu\n", (unsigned long long)starts);
        for (size_t k = 0; k < HB_COUNTER_N && d > 0 && (size_t)d < sizeof buf; k++) {
            uint64_t v;
            memcpy(&v, (const char *)c + HB_COUNTER_DESC[k].offset, sizeof v);
            int n = snprintf(buf + d, sizeof buf - (size_t)d, "cnt_%s=%llu\n",
                             HB_COUNTER_DESC[k].name, (unsigned long long)v);
            d = n < 0 ? -1 : d + n;
        }
    }
    if (d < 0 || (size_t)d >= sizeof buf) {
        errno = EOVERFLOW;
        return -1;
    }
    if (dry) {
        int n = snprintf(buf + d, sizeof buf - (size_t)d,
                     "dry_b_drop=%lld\ndry_b_s=%lld\ndry_o_drop=%lld\ndry_o_s=%lld\n"
                     "dry_prev=%d\ndry_prev_m=%lld\ndry_prev_t=%lld\ndry_prev_light=%d\n"
                     "dry_settle=%lld\ndry_seen=%lld\ndry_seen_date=%ld\n",
                     (long long)dry->bucket[DRY_BRIGHT].sum_drop,
                     (long long)dry->bucket[DRY_BRIGHT].sum_s,
                     (long long)dry->bucket[DRY_OTHER].sum_drop,
                     (long long)dry->bucket[DRY_OTHER].sum_s, dry->have_prev ? 1 : 0,
                     (long long)dry->prev_moisture, (long long)dry->prev_t,
                     (int)dry->prev_light, (long long)dry->settle_until,
                     (long long)dry->seen_today_s, (long)dry->seen_date);
        d = n < 0 ? -1 : d + n;
    }
    if (d < 0 || (size_t)d >= sizeof buf) {
        errno = EOVERFLOW;
        return -1;
    }
    int n = snprintf(buf + d, sizeof buf - (size_t)d,
                     /* Optional keys first: then any truncation of this file
                      * loses a required key or the final newline, so a cut
                      * file can never load as complete. */
                     "started=%lld\ncamera=%s\nsoil=%s\n"
                     "running=%d\nlast_tick=%lld\nsession=%s\nlight_date=%ld\n"
                     "light_today=%lld\nlight_summary_done=%d\n",
                     (long long)st->started, st->camera_lost ? "LOST" : "OK",
                     st->soil_lost ? "LOST" : "OK",
                     st->running ? 1 : 0, (long long)st->last_tick, st->session,
                     (long)st->light_date, (long long)st->light_today_s,
                     st->light_summary_done ? 1 : 0);
    if (n < 0 || (size_t)n >= sizeof buf - (size_t)d) {
        errno = EOVERFLOW;
        return -1;
    }
    return durable_replace(path, buf, (size_t)(d + n));
}

int state_save_full(const char *path, const struct run_state *st,
                    const struct dry_state *dry)
{
    return save(path, st, dry, NULL, 0);
}

int state_save_counters(const char *path, const struct run_state *st,
                        const struct dry_state *dry, const struct hb_counters *c,
                        uint64_t starts)
{
    return save(path, st, dry, c, starts);
}

bool state_load_counters(const char *path, struct hb_counters *c, uint64_t *starts)
{
    memset(c, 0, sizeof *c);
    *starts = 0;
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    struct hb_counters tmp = { 0 };
    uint64_t st = 0;
    size_t loaded = 0;
    bool whole = true;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *nl = strchr(line, '\n');
        char *eq = strchr(line, '=');
        if (!nl || !eq) {  /* cut off mid-write, or garbage: trust none of it */
            whole = false;
            break;
        }
        *nl = '\0';
        *eq = '\0';
        if (strncmp(line, "cnt_", 4) != 0)
            continue;
        int64_t v;
        if (!parse_u64(eq + 1, INT64_MAX, &v))
            continue;  /* bad value: that counter stays zero */
        if (strcmp(line + 4, "starts") == 0) {
            st = (uint64_t)v;
            loaded++;
            continue;
        }
        for (size_t k = 0; k < HB_COUNTER_N; k++)
            if (strcmp(line + 4, HB_COUNTER_DESC[k].name) == 0) {
                uint64_t u = (uint64_t)v;
                memcpy((char *)&tmp + HB_COUNTER_DESC[k].offset, &u, sizeof u);
                loaded++;
                break;
            }  /* unknown cnt_ key: ignored */
    }
    whole = whole && !ferror(f);
    fclose(f);
    if (!whole)
        return false;
    *c = tmp;
    *starts = st;
    return loaded == HB_COUNTER_N + 1;
}

/* Generous bound on |sum_drop|: 100 points every second for a whole window. */
#define DRY_DROP_MAX ((int64_t)LIGHT_LEVEL_MAX * RATE_WINDOW_S)

bool state_load_dry(const char *path, struct dry_state *dry)
{
    struct dry_state tmp;
    dry_state_init(&tmp);
    dry_state_init(dry);
    FILE *f = fopen(path, "r");
    if (!f)
        return false;

    static const char *const keys[] = {
        "dry_b_drop", "dry_b_s", "dry_o_drop", "dry_o_s", "dry_prev", "dry_prev_m",
        "dry_prev_t", "dry_prev_light", "dry_settle", "dry_seen", "dry_seen_date",
    };
    enum { NKEYS = sizeof keys / sizeof keys[0] };
    static_assert(NKEYS < 31, "seen is an int bit set");
    int seen = 0;
    bool ok = true;
    char line[256];
    while (ok && fgets(line, sizeof line, f)) {
        char *nl = strchr(line, '\n');
        char *eq = strchr(line, '=');
        if (!nl || !eq) {  /* cut off mid-write, or garbage */
            ok = false;
            break;
        }
        *nl = '\0';
        *eq = '\0';
        const char *val = eq + 1;
        int k = 0;
        while (k < NKEYS && strcmp(line, keys[k]) != 0)
            k++;
        if (k == NKEYS)
            continue;  /* run_state's keys, or a newer version's */
        int64_t v = 0;
        switch (k) {
        case 0: ok = parse_i64(val, DRY_DROP_MAX, &tmp.bucket[DRY_BRIGHT].sum_drop); break;
        case 1: ok = parse_u64(val, RATE_WINDOW_S, &tmp.bucket[DRY_BRIGHT].sum_s); break;
        case 2: ok = parse_i64(val, DRY_DROP_MAX, &tmp.bucket[DRY_OTHER].sum_drop); break;
        case 3: ok = parse_u64(val, RATE_WINDOW_S, &tmp.bucket[DRY_OTHER].sum_s); break;
        case 4: ok = parse_u64(val, 1, &v); tmp.have_prev = v == 1; break;
        case 5: ok = parse_u64(val, LIGHT_LEVEL_MAX, &tmp.prev_moisture); break;
        case 6: ok = parse_u64(val, INT64_MAX, &tmp.prev_t); break;
        case 7: ok = parse_u64(val, DRY_END_UNKNOWN, &v); tmp.prev_light = (enum dry_end)v; break;
        case 8: ok = parse_u64(val, INT64_MAX, &tmp.settle_until); break;
        case 9: ok = parse_u64(val, 86400, &tmp.seen_today_s); break;
        case 10: ok = parse_u64(val, 99991231, &v); tmp.seen_date = (int32_t)v; break;
        }
        seen |= 1 << k;
    }
    ok = ok && !ferror(f) && seen == (1 << NKEYS) - 1;
    fclose(f);
    if (ok)
        *dry = tmp;
    return ok;
}

int state_lock(const char *path, int *fd_out)
{
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return e == EWOULDBLOCK ? 1 : -1;
    }
    *fd_out = fd;
    return 0;
}

void state_unlock(int *fd)
{
    if (*fd >= 0)
        close(*fd);  /* closing the last fd releases the flock */
    *fd = -1;
}

int state_lock_held(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    int held = flock(fd, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;
    close(fd);  /* drops our shared lock, if we got it */
    return held;
}

int state_ends_with_newline(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int rc = -1;
    char c;
    if (lseek(fd, -1, SEEK_END) >= 0 && read(fd, &c, 1) == 1)
        rc = c == '\n';
    close(fd);
    return rc;
}
