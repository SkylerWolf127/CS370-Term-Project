#define _GNU_SOURCE  /* statfs, getline */

#include "dbench_core.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/utsname.h>
#include <unistd.h>

#include "log.h"

/* ---- sync hook --------------------------------------------------------- */

static struct {
    struct dbench_policy p;
    int (*real)(int fd);
    uint64_t lines;
    uint64_t durable;
} g_hook = { { DB_EACH, 1 }, fsync, 0, 0 };

int dbench_parse_policy(const char *s, struct dbench_policy *p)
{
    if (strcmp(s, "nosync") == 0) {
        *p = (struct dbench_policy){ DB_NOSYNC, 1 };
        return 0;
    }
    if (strcmp(s, "each") == 0) {
        *p = (struct dbench_policy){ DB_EACH, 1 };
        return 0;
    }
    if (strncmp(s, "batch", 5) == 0 && s[5] >= '1' && s[5] <= '9') {
        char *end;
        errno = 0;
        unsigned long n = strtoul(s + 5, &end, 10);
        if (errno || *end || n == 0 || n > 1000000)
            return -1;
        *p = (struct dbench_policy){ DB_BATCH, (unsigned)n };
        return 0;
    }
    return -1;
}

const char *dbench_policy_name(const struct dbench_policy *p, char *buf, size_t len)
{
    switch (p->kind) {
    case DB_NOSYNC: snprintf(buf, len, "nosync"); break;
    case DB_EACH:   snprintf(buf, len, "each"); break;
    case DB_BATCH:  snprintf(buf, len, "batch%u", p->n); break;
    }
    return buf;
}

void dbench_hook_init(const struct dbench_policy *p, int (*real)(int fd))
{
    g_hook.p = *p;
    g_hook.real = real ? real : fsync;
    g_hook.lines = 0;
    g_hook.durable = 0;
}

int dbench_sync_hook(int fd)
{
    g_hook.lines++;
    int rc = 0;
    switch (g_hook.p.kind) {
    case DB_NOSYNC:  /* fflush already happened: that is this policy's "done" */
        g_hook.durable = g_hook.lines;
        break;
    case DB_EACH:
        rc = g_hook.real(fd);
        if (rc == 0)
            g_hook.durable = g_hook.lines;
        break;
    case DB_BATCH:
        if (g_hook.lines % g_hook.p.n == 0) {
            rc = g_hook.real(fd);
            if (rc == 0)
                g_hook.durable = g_hook.lines;
        }
        break;
    }
    return rc;
}

int dbench_hook_close(int fd)
{
    if (g_hook.p.kind != DB_BATCH)
        return 0;
    int rc = g_hook.real(fd);
    if (rc == 0)
        g_hook.durable = g_hook.lines;
    return rc;
}

uint64_t dbench_hook_lines(void)
{
    return g_hook.lines;
}

uint64_t dbench_hook_durable(void)
{
    return g_hook.durable;
}

/* ---- lines ------------------------------------------------------------- */

uint32_t dbench_crc32(const void *data, size_t n)
{
    const unsigned char *p = data;
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return c ^ 0xFFFFFFFFu;
}

#define SEQ_DIGITS 10
#define HEAD_LEN (4 + SEQ_DIGITS + 1)  /* "seq=" digits ' ' */
#define TAIL_LEN 13                    /* " crc=" 8 hex */

int dbench_format_line(char *buf, size_t len, uint64_t seq, size_t size)
{
    if (size < DBENCH_LINE_MIN || size > DBENCH_LINE_MAX || len < size
        || seq > 9999999999ull)
        return -1;
    size_t body = size - 1;  /* log_write_line adds the '\n' */
    snprintf(buf, len, "seq=%0*llu ", SEQ_DIGITS, (unsigned long long)seq);
    size_t pad_end = body - TAIL_LEN;
    for (size_t i = HEAD_LEN; i < pad_end; i++)
        buf[i] = (char)('a' + (seq + i) % 26);
    uint32_t crc = dbench_crc32(buf, pad_end);
    snprintf(buf + pad_end, len - pad_end, " crc=%08x", (unsigned)crc);
    return 0;
}

bool dbench_check_line(const char *s, size_t n, uint64_t *seq)
{
    if (n < HEAD_LEN + TAIL_LEN || memcmp(s, "seq=", 4) != 0 || s[HEAD_LEN - 1] != ' ')
        return false;
    uint64_t v = 0;
    for (size_t i = 4; i < 4 + SEQ_DIGITS; i++) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    const char *t = s + n - TAIL_LEN;
    if (memcmp(t, " crc=", 5) != 0)
        return false;
    uint32_t want = 0;
    for (int i = 5; i < TAIL_LEN; i++) {
        char c = t[i];
        unsigned d;
        if (c >= '0' && c <= '9')
            d = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f')
            d = (unsigned)(c - 'a' + 10);
        else
            return false;
        want = want << 4 | d;
    }
    if (dbench_crc32(s, n - TAIL_LEN) != want)
        return false;
    *seq = v;
    return true;
}

/* ---- verify-log -------------------------------------------------------- */

/* Growable bitmap of seen seqs. */
struct bits {
    unsigned char *b;
    size_t bytes;
};

static int bits_set(struct bits *s, uint64_t i)
{
    size_t need = (size_t)(i / 8 + 1);
    if (i / 8 >= SIZE_MAX / 2) {
        errno = EOVERFLOW;
        return -1;
    }
    if (need > s->bytes) {
        size_t nb = s->bytes ? s->bytes : 1024;
        while (nb < need)
            nb *= 2;
        unsigned char *p = realloc(s->b, nb);
        if (!p) {
            fprintf(stderr, "dbench: out of memory (%zu bytes for the seq bitmap)\n", nb);
            return -1;
        }
        memset(p + s->bytes, 0, nb - s->bytes);
        s->b = p;
        s->bytes = nb;
    }
    s->b[i / 8] |= (unsigned char)(1u << (i % 8));
    return 0;
}

static bool bits_get(const struct bits *s, uint64_t i)
{
    return i / 8 < s->bytes && (s->b[i / 8] >> (i % 8) & 1u);
}

int dbench_verify_log_file(const char *path, struct dbench_log_report *r)
{
    *r = (struct dbench_log_report){ 0 };
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (errno == ENOENT) {
            r->file_missing = true;
            return 0;
        }
        fprintf(stderr, "dbench: cannot open %s: %s\n", path, strerror(errno));
        return -1;
    }
    struct bits seen = { 0 };
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    bool last_bad = false;
    bool any = false;
    int rc = 0;
    errno = 0;
    while ((n = getline(&line, &cap, f)) > 0) {
        any = true;
        bool nl = line[n - 1] == '\n';
        if (nl)
            r->lines++;
        if (last_bad)  /* the previous line was not the last one after all */
            r->bad_checksums++;
        uint64_t seq;
        bool good = nl && dbench_check_line(line, (size_t)n - 1, &seq);
        last_bad = !good;
        if (good) {
            r->present++;
            if (seq > r->present_max)
                r->present_max = seq;
            if (bits_set(&seen, seq) != 0) {
                rc = -1;
                break;
            }
        }
    }
    if (rc == 0 && (ferror(f) || (n < 0 && errno == ENOMEM))) {
        fprintf(stderr, "dbench: reading %s: %s\n", path, strerror(errno ? errno : EIO));
        rc = -1;
    }
    free(line);
    fclose(f);
    r->torn_tail = any && last_bad;
    for (uint64_t s = 1; rc == 0 && s <= r->present_max; s++)
        if (!bits_get(&seen, s))
            r->holes++;
    free(seen.b);
    return rc;
}

int dbench_verify_log_dir(const char *dir, struct dbench_log_report *r)
{
    char path[LOG_PATH_MAX + 64];
    int rc = log_find_newest(dir, path, sizeof path);
    if (rc == 1) {
        *r = (struct dbench_log_report){ .file_missing = true };
        return 0;
    }
    if (rc != 0) {
        fprintf(stderr, "dbench: cannot list %s: %s\n", dir, strerror(errno));
        return -1;
    }
    return dbench_verify_log_file(path, r);
}

void dbench_print_log_report(FILE *out, const struct dbench_log_report *r, int64_t last_ack)
{
    fprintf(out, "present_max=%llu", (unsigned long long)r->present_max);
    if (last_ack >= 0) {
        uint64_t a = (uint64_t)last_ack;
        fprintf(out, " lost_acked=%llu",
                (unsigned long long)(a > r->present_max ? a - r->present_max : 0));
    }
    fprintf(out, " holes=%llu torn_tail=%d bad_checksums=%llu file_missing=%d lines=%llu\n",
            (unsigned long long)r->holes, r->torn_tail ? 1 : 0,
            (unsigned long long)r->bad_checksums, r->file_missing ? 1 : 0,
            (unsigned long long)r->lines);
}

/* ---- state ------------------------------------------------------------- */

int dbench_parse_state_mode(const char *s, enum dbench_state_mode *m)
{
    if (strcmp(s, "atomic") == 0)
        *m = DS_ATOMIC;
    else if (strcmp(s, "naive") == 0)
        *m = DS_NAIVE;
    else
        return -1;
    return 0;
}

void dbench_state_for(int64_t seq, struct run_state *st)
{
    *st = (struct run_state){
        .running = true,
        .last_tick = seq,
        .session = "session_dbench.txt",
        .light_date = 20261205,
        .light_today_s = 3600,
        .started = 1,
    };
}

int dbench_state_format(char *buf, size_t len, int64_t seq)
{
    /* Mirrors src/state.c save() for state_save(): no cnt_ or dry_ keys.
     * tests/test_dbench.c checks it byte-for-byte against state_save. */
    struct run_state st;
    dbench_state_for(seq, &st);
    int n = snprintf(buf, len,
                     "started=%lld\ncamera=%s\nsoil=%s\n"
                     "running=%d\nlast_tick=%lld\nsession=%s\nlight_date=%ld\n"
                     "light_today=%lld\nlight_summary_done=%d\n",
                     (long long)st.started, st.camera_lost ? "LOST" : "OK",
                     st.soil_lost ? "LOST" : "OK", st.running ? 1 : 0,
                     (long long)st.last_tick, st.session, (long)st.light_date,
                     (long long)st.light_today_s, st.light_summary_done ? 1 : 0);
    return n < 0 || (size_t)n >= len ? -1 : n;
}

static int state_path(char *buf, size_t len, const char *dir)
{
    if (snprintf(buf, len, "%s/" DBENCH_STATE_FILE, dir) >= (int)len) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

int dbench_state_write(const char *dir, enum dbench_state_mode mode, int64_t seq)
{
    char path[PATH_MAX];
    if (state_path(path, sizeof path, dir) != 0)
        return -1;
    if (mode == DS_ATOMIC) {  /* the shipped save: temp, fsync, rename, fsync dir */
        struct run_state st;
        dbench_state_for(seq, &st);
        return state_save(path, &st);
    }
    /*
     * ABLATION, harness only, never shipped: truncate in place and write,
     * no temp file, no fsync. This is the "obvious" way to save a file, and
     * the experiment measures what it costs after a power cut.
     */
    char buf[512];
    int n = dbench_state_format(buf, sizeof buf, seq);
    if (n < 0) {
        errno = EOVERFLOW;
        return -1;
    }
    FILE *f = fopen(path, "w");
    if (!f)
        return -1;
    size_t w = fwrite(buf, 1, (size_t)n, f);
    int e = errno;
    if (fclose(f) != 0 || w != (size_t)n) {
        if (w != (size_t)n)
            errno = e;
        return -1;
    }
    return 0;
}

const char *dbench_state_class_name(enum dbench_state_class c)
{
    switch (c) {
    case DSC_OK_LATEST: return "OK_LATEST";
    case DSC_OK_OLD:    return "OK_OLD";
    case DSC_TORN:      return "TORN";
    case DSC_EMPTY:     return "EMPTY";
    case DSC_MISSING:   return "MISSING";
    }
    return "?";
}

int dbench_verify_state(const char *dir, int64_t last_ack, struct dbench_state_report *r)
{
    *r = (struct dbench_state_report){ DSC_MISSING, -1, 0 };
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            size_t n = strlen(e->d_name);
            if (n > 4 && strcmp(e->d_name + n - 4, ".tmp") == 0)
                r->leftover_tmp++;
        }
        closedir(d);
    } else if (errno != ENOENT) {
        fprintf(stderr, "dbench: cannot list %s: %s\n", dir, strerror(errno));
        return -1;
    }

    char path[PATH_MAX];
    if (state_path(path, sizeof path, dir) != 0) {
        fprintf(stderr, "dbench: path too long: %s\n", dir);
        return -1;
    }
    struct stat sb;
    if (stat(path, &sb) != 0) {
        if (errno == ENOENT)
            return 0;  /* MISSING */
        fprintf(stderr, "dbench: stat %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (sb.st_size == 0) {
        r->cls = DSC_EMPTY;
        return 0;
    }
    struct run_state st;
    char why[256] = "";
    switch (state_load(path, &st, why, sizeof why)) {
    case STATE_LOADED:
        r->seq = st.last_tick;
        r->cls = st.last_tick >= last_ack ? DSC_OK_LATEST : DSC_OK_OLD;
        break;
    case STATE_MISSING:
        r->cls = DSC_MISSING;
        break;
    case STATE_CORRUPT:
        r->cls = DSC_TORN;
        break;
    }
    return 0;
}

void dbench_print_state_report(FILE *out, const struct dbench_state_report *r)
{
    fprintf(out, "class=%s seq=%lld leftover_tmp=%d\n", dbench_state_class_name(r->cls),
            (long long)r->seq, r->leftover_tmp);
}

/* ---- environment ------------------------------------------------------- */

#define FS_TMPFS   0x01021994ul
#define FS_OVERLAY 0x794c7630ul

bool dbench_fs_refused(unsigned long f_type)
{
    return f_type == FS_TMPFS || f_type == FS_OVERLAY;
}

const char *dbench_fs_name(unsigned long f_type)
{
    switch (f_type) {
    case 0xEF53ul:     return "ext2/3/4";
    case 0x9123683Eul: return "btrfs";
    case 0x58465342ul: return "xfs";
    case 0xF2F52010ul: return "f2fs";
    case 0x4d44ul:     return "vfat";
    case FS_TMPFS:     return "tmpfs";
    case FS_OVERLAY:   return "overlayfs";
    case 0x858458f6ul: return "ramfs";
    }
    return "other";
}

struct mount_info {
    char point[PATH_MAX];
    char fstype[64];
    char source[PATH_MAX];
    char opts[512];
    char superopts[512];
    unsigned maj, min;
};

/* The /proc/self/mountinfo entry with the longest mount point holding
 * `path` (already canonical). 0 found, -1 not. */
static int find_mount(const char *path, struct mount_info *out)
{
    FILE *f = fopen("/proc/self/mountinfo", "r");
    if (!f)
        return -1;
    char *line = NULL;
    size_t cap = 0;
    size_t best = 0;
    bool found = false;
    while (getline(&line, &cap, f) > 0) {
        char *save = NULL, *field[16] = { 0 };
        int nf = 0, dash = -1;
        for (char *t = strtok_r(line, " \n", &save); t && nf < 16;
             t = strtok_r(NULL, " \n", &save)) {
            if (dash < 0 && strcmp(t, "-") == 0)
                dash = nf;
            field[nf++] = t;
        }
        if (dash < 6 || dash + 3 >= nf)
            continue;
        const char *mp = field[4];
        size_t ml = strlen(mp);
        bool holds = strcmp(mp, "/") == 0
            || (strncmp(path, mp, ml) == 0 && (path[ml] == '/' || path[ml] == '\0'));
        if (!holds || ml < best)
            continue;
        best = ml;
        found = true;
        snprintf(out->point, sizeof out->point, "%s", mp);
        snprintf(out->opts, sizeof out->opts, "%s", field[5]);
        snprintf(out->fstype, sizeof out->fstype, "%s", field[dash + 1]);
        snprintf(out->source, sizeof out->source, "%s", field[dash + 2]);
        snprintf(out->superopts, sizeof out->superopts, "%s", field[dash + 3]);
        if (sscanf(field[2], "%u:%u", &out->maj, &out->min) != 2)
            out->maj = out->min = 0;
    }
    free(line);
    fclose(f);
    return found ? 0 : -1;
}

int dbench_check_dir(const char *dir, FILE *out)
{
    struct statfs sf;
    if (statfs(dir, &sf) != 0) {
        fprintf(stderr, "dbench: statfs %s: %s\n", dir, strerror(errno));
        return -1;
    }
    unsigned long t = (unsigned long)sf.f_type;
    char real[PATH_MAX];
    struct mount_info m;
    bool have = realpath(dir, real) && find_mount(real, &m) == 0;
    fprintf(out, "# dir=%s fs=%s f_type=0x%lx mount=%s source=%s options=%s,%s\n", dir,
            dbench_fs_name(t), t, have ? m.point : "NA", have ? m.source : "NA",
            have ? m.opts : "NA", have ? m.superopts : "NA");
    if (dbench_fs_refused(t)) {
        fprintf(stderr, "dbench: %s is on %s; this experiment is about the SD card. "
                "Use a directory on the real disk.\n", dir, dbench_fs_name(t));
        return 1;
    }
    return 0;
}

/* First line of a small file, newline stripped. false if unreadable. */
static bool read_line(const char *path, char *buf, size_t len)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    bool ok = fgets(buf, (int)len, f) != NULL;
    fclose(f);
    if (ok)
        buf[strcspn(buf, "\n")] = '\0';
    return ok;
}

/* The /sys directory of the block device behind mount `m`, or false. */
static bool sys_block_dir(const struct mount_info *m, char *out, size_t len)
{
    char p[PATH_MAX];
    char real[PATH_MAX];
    if (m->maj != 0) {  /* ext4 and friends: st_dev is the partition */
        snprintf(p, sizeof p, "/sys/dev/block/%u:%u", m->maj, m->min);
        if (realpath(p, real)) {
            snprintf(out, len, "%s", real);
            return true;
        }
    }
    if (strncmp(m->source, "/dev/", 5) == 0) {  /* btrfs: anonymous st_dev */
        const char *base = strrchr(m->source, '/') + 1;
        snprintf(p, sizeof p, "/sys/class/block/%s", base);
        if (realpath(p, real)) {
            snprintf(out, len, "%s", real);
            return true;
        }
    }
    return false;
}

/* <devdir>/device/<attr>, or the parent disk's for a partition. */
static bool card_attr(const char *devdir, const char *attr, char *buf, size_t len)
{
    char p[PATH_MAX + 32];
    snprintf(p, sizeof p, "%s/device/%s", devdir, attr);
    if (read_line(p, buf, len))
        return true;
    snprintf(p, sizeof p, "%s/../device/%s", devdir, attr);
    return read_line(p, buf, len);
}

void dbench_print_env(const char *dir, FILE *out)
{
    struct utsname u;
    if (uname(&u) == 0)
        fprintf(out, "# kernel=%s %s %s\n", u.sysname, u.release, u.machine);
    else
        fprintf(out, "# kernel=NA\n");

    char real[PATH_MAX], devdir[PATH_MAX], v[256];
    struct mount_info m;
    bool have = realpath(dir, real) && find_mount(real, &m) == 0;
    bool dev = have && sys_block_dir(&m, devdir, sizeof devdir);
    fprintf(out, "# card_name=%s\n", dev && card_attr(devdir, "name", v, sizeof v) ? v : "NA");
    fprintf(out, "# card_manfid=%s\n",
            dev && card_attr(devdir, "manfid", v, sizeof v) ? v : "NA");
    if (dev)
        fprintf(out, "# stat_file=%s/stat\n", devdir);
    else
        fprintf(out, "# stat_file=NA\n");

    struct mount_info root;
    if (find_mount("/", &root) == 0)
        fprintf(out, "# root_fs=%s %s options=%s,%s\n", root.fstype, root.source, root.opts,
                root.superopts);
    else
        fprintf(out, "# root_fs=NA\n");
    fprintf(out, "# vm.dirty_expire_centisecs=%s\n",
            read_line("/proc/sys/vm/dirty_expire_centisecs", v, sizeof v) ? v : "NA");
    fprintf(out, "# vm.dirty_writeback_centisecs=%s\n",
            read_line("/proc/sys/vm/dirty_writeback_centisecs", v, sizeof v) ? v : "NA");
}
