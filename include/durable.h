#ifndef PLANTSENSE_DURABLE_H
#define PLANTSENSE_DURABLE_H

/*
 * Power-loss-safe file replacement. The recipe:
 *   write <path>.tmp (same directory, so rename stays on one filesystem)
 *   -> fsync it -> rename over <path> -> fsync the directory.
 * rename is atomic, so after a power cut the file is either the old
 * complete version or the new complete version, never half of each. The
 * directory fsync makes the rename itself survive the power cut.
 */

#include <stddef.h>
#include <sys/types.h>

/* write(2)-shaped, so a test can fail partway through. */
typedef ssize_t (*durable_write_fn)(int fd, const void *buf, size_t n);

/* NULL restores the real write(2). */
void durable_set_write(durable_write_fn fn);

/* 0 ok; -1 with errno set, <path>.tmp removed, <path> untouched. */
int durable_replace(const char *path, const char *data, size_t len);

/* fsync the directory that holds `path` ("." if it has no slash). */
int durable_fsync_parent(const char *path);

/* fsync a directory by name. */
int durable_fsync_dir(const char *dir);

#endif
