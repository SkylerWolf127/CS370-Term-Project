#ifndef DBENCH_CORE_H
#define DBENCH_CORE_H

/*
 * Mechanism D storage experiment harness (experiments/d_storage/README.md).
 * Not part of plantsense: built by `make experiments` (and by `make test`,
 * whose tests/test_dbench*.c link it).
 *
 * It drives the SHIPPING storage code: log_open / log_write_line / log_close
 * (src/log.c) through the injectable sync hook log_set_sync, and state_save
 * (src/state.c -> durable_replace). The only re-implemented writer is the
 * "naive" state arm, a deliberate ablation.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "state.h"

/* ---- log sync policies ------------------------------------------------- */

enum dbench_policy_kind {
    DB_NOSYNC,  /* hook is a no-op: fflush only */
    DB_EACH,    /* the shipped policy: fsync after every line */
    DB_BATCH,   /* ablation: fsync every Nth line, and once at close */
};

struct dbench_policy {
    enum dbench_policy_kind kind;
    unsigned n;  /* DB_BATCH only, >= 1 */
};

/* "nosync", "each", "batchN" (N >= 1). 0 ok, -1 bad name. */
int dbench_parse_policy(const char *s, struct dbench_policy *p);
/* "nosync", "each", "batch5" ... into buf. */
const char *dbench_policy_name(const struct dbench_policy *p, char *buf, size_t len);

/*
 * Arm the sync hook for `p`. `real` is what the hook calls when the policy
 * syncs (NULL: fsync; a test passes a counting stub). Install it in the
 * production writer with log_set_sync(dbench_sync_hook).
 */
void dbench_hook_init(const struct dbench_policy *p, int (*real)(int fd));
/* The log_sync_fn. One call per log_write_line, i.e. per line. */
int dbench_sync_hook(int fd);
/* Batch: fsync once more (call before log_close). Others: no-op. 0 ok. */
int dbench_hook_close(int fd);
/* Lines the hook has seen. */
uint64_t dbench_hook_lines(void);
/* Highest line number the POLICY treats as durable: every line for nosync
 * (after fflush) and each; the last synced line for batch. */
uint64_t dbench_hook_durable(void);

/* ---- self-checking log lines ------------------------------------------- */

#define DBENCH_LINE_MIN 32
#define DBENCH_LINE_MAX 4096
#define DBENCH_LINE_DEFAULT 200

/* CRC-32 (IEEE, reflected, as zlib). */
uint32_t dbench_crc32(const void *data, size_t n);

/*
 * The line for `seq`, `size` bytes once log_write_line adds its '\n':
 *   "seq=0000000042 <pad> crc=1a2b3c4d"
 * The pad depends on seq; the crc covers everything before " crc=".
 * `buf` needs size bytes. 0 ok, -1 if size is out of range.
 */
int dbench_format_line(char *buf, size_t len, uint64_t seq, size_t size);
/* One line WITHOUT its newline. true if well-formed with a good crc. */
bool dbench_check_line(const char *s, size_t n, uint64_t *seq);

struct dbench_log_report {
    bool file_missing;
    uint64_t lines;          /* newline-terminated lines read */
    uint64_t present_max;    /* highest seq on a good line, 0 if none */
    uint64_t present;        /* good lines */
    uint64_t holes;          /* seqs in 1..present_max with no good line */
    uint64_t bad_checksums;  /* bad lines before the last one */
    bool torn_tail;          /* last line lacks '\n' or fails its crc */
};

/* Check one file. 0 ok (a missing file is reported, not an error),
 * -1 on a read or allocation error (reported on stderr). */
int dbench_verify_log_file(const char *path, struct dbench_log_report *r);
/* The newest session_*.txt in `dir` (log_find_newest). */
int dbench_verify_log_dir(const char *dir, struct dbench_log_report *r);
/* "present_max=.. lost_acked=.. holes=.. torn_tail=0 bad_checksums=..
 *  file_missing=0 lines=.." (lost_acked only when last_ack >= 0). */
void dbench_print_log_report(FILE *out, const struct dbench_log_report *r, int64_t last_ack);

/* ---- state file arms --------------------------------------------------- */

#define DBENCH_STATE_FILE "state.txt"

enum dbench_state_mode { DS_ATOMIC, DS_NAIVE };

/* "atomic" / "naive". 0 ok, -1 bad name. */
int dbench_parse_state_mode(const char *s, enum dbench_state_mode *m);

/* The run_state written for `seq`: last_tick = seq. */
void dbench_state_for(int64_t seq, struct run_state *st);
/* Write seq to <dir>/state.txt with `mode`. 0 ok, -1 with errno set. */
int dbench_state_write(const char *dir, enum dbench_state_mode mode, int64_t seq);
/* The exact bytes state_save writes for dbench_state_for(seq): what the
 * naive arm writes. Returns the length, or -1 if it does not fit. */
int dbench_state_format(char *buf, size_t len, int64_t seq);

enum dbench_state_class { DSC_OK_LATEST, DSC_OK_OLD, DSC_TORN, DSC_EMPTY, DSC_MISSING };
const char *dbench_state_class_name(enum dbench_state_class c);

struct dbench_state_report {
    enum dbench_state_class cls;
    int64_t seq;           /* -1 unless the file parsed */
    int leftover_tmp;      /* *.tmp files left in dir */
};

/* 0 ok, -1 on error (reported on stderr). */
int dbench_verify_state(const char *dir, int64_t last_ack, struct dbench_state_report *r);
void dbench_print_state_report(FILE *out, const struct dbench_state_report *r);

/* ---- environment ------------------------------------------------------- */

/* tmpfs or overlayfs: the experiment is about the SD card, so refuse. */
bool dbench_fs_refused(unsigned long f_type);
const char *dbench_fs_name(unsigned long f_type);

/*
 * statfs `dir` and print "# fs=... mount=... source=... options=..." to out.
 * 0 ok, 1 refused (tmpfs/overlayfs, message on stderr), -1 error.
 */
int dbench_check_dir(const char *dir, FILE *out);

/* "# key=value" lines: kernel, card name and manfid, root fs mount options,
 * vm.dirty_*_centisecs, and stat_file= (the /sys stat file of the block
 * device holding `dir`, NA if unknown). */
void dbench_print_env(const char *dir, FILE *out);

#endif
