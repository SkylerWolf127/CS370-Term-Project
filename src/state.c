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
    char buf[512];
    int n = snprintf(buf, sizeof buf,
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
    if (n < 0 || (size_t)n >= sizeof buf) {
        errno = EOVERFLOW;
        return -1;
    }
    return durable_replace(path, buf, (size_t)n);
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
