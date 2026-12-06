#ifndef PLANTSENSE_IPC_H
#define PLANTSENSE_IPC_H

/*
 * Mechanism E: sensor workers -> hub, one datagram per reading.
 *
 * Why AF_UNIX SOCK_DGRAM, and not a pipe, a stream socket or shared memory:
 *   - Message framing for free: one send() is one reading, never half of
 *     one and never two glued together, so there is no parser to get wrong.
 *   - Decoupled lifetimes: either side can die and restart and the other
 *     notices nothing but a dropped reading (ENOENT / ECONNREFUSED on the
 *     sender, silence on the hub). No connect handshake, no fd passing
 *     from the supervisor, no reconnect logic.
 *   - No shared lock: a ring buffer in shared memory needs a mutex or a
 *     careful lock-free protocol, and a writer SIGKILLed while holding the
 *     mutex leaves it held. The kernel's socket queue has no such state.
 *
 * The wire format is the C struct itself: both ends are the same binary on
 * the same machine, so there is no endianness or ABI question. It is
 * fixed-size, pointer-free and explicit-width, with no implicit padding.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "state.h"

/* Bound by the hub, relative to the working directory (made absolute at run time). */
#define IPC_SOCK_PATH STATE_DIR "/hub.sock"

#define IPC_MAGIC      0x31535350u  /* "PSS1" in memory on little-endian */
#define IPC_VERSION    1
#define IPC_REASON_MAX 64           /* including the terminating NUL */

enum ipc_sensor {
    IPC_SENSOR_CAMERA = 1,
    IPC_SENSOR_SOIL   = 2,
};
#define IPC_SENSOR_COUNT 2  /* ids are 1..IPC_SENSOR_COUNT */

/* Which soil driver produced a soil reading (the hub must agree). */
enum ipc_soil_kind {
    IPC_SOIL_I2C  = 0,  /* raw = seesaw count 0..4095 */
    IPC_SOIL_GPIO = 1,  /* raw = the polarity-applied bit, 0 or 1 */
};

/* Plausible chip temperature range, tenths of a degree C. */
#define IPC_TEMP_MIN_X10 (-400)
#define IPC_TEMP_MAX_X10 1250

struct ipc_msg {
    uint32_t magic;        /*   0 IPC_MAGIC */
    uint16_t version;      /*   4 IPC_VERSION */
    uint16_t sensor;       /*   6 enum ipc_sensor */
    uint32_t incarnation;  /*   8 from the supervisor, +1 per restart, >= 1 */
    uint32_t seq;          /*  12 per incarnation, from 1 */
    int32_t status;        /*  16 0 OK, else the driver's cam_status / soil status */
    uint32_t reserved0;    /*  20 must be 0 */
    int64_t t_sched;       /*  24 CLOCK_MONOTONIC ns: the slot this read belongs to */
    int64_t t_start;       /*  32 read started */
    int64_t t_done;        /*  40 read finished */
    int64_t light;         /*  48 camera: fixed4_t 0..LIGHT_LEVEL_MAX; soil: 0 */
    int32_t soil_raw;      /*  56 soil: raw count (see ipc_soil_kind); camera: 0 */
    int32_t temp_x10;      /*  60 soil: chip temp, tenths of a degree; 0 if !temp_valid */
    uint8_t temp_valid;    /*  64 0 or 1 */
    uint8_t soil_kind;     /*  65 enum ipc_soil_kind; camera: 0 */
    uint8_t reserved1[6];  /*  66 must be 0 */
    char reason[IPC_REASON_MAX]; /* 72 NUL-terminated; "ok" or the driver's `why` */
};
static_assert(sizeof(struct ipc_msg) == 136, "ipc_msg is a wire format: keep it 136 bytes");
static_assert(offsetof(struct ipc_msg, t_sched) == 24, "ipc_msg layout");
static_assert(offsetof(struct ipc_msg, reason) == 72, "ipc_msg layout");

/* Why a datagram was rejected. */
enum ipc_check {
    IPC_VALID = 0,
    IPC_E_SIZE,       /* not exactly sizeof(struct ipc_msg) */
    IPC_E_MAGIC,
    IPC_E_VERSION,
    IPC_E_SENSOR,     /* id out of range */
    IPC_E_TEXT,       /* reason not NUL-terminated */
    IPC_E_FIELD,      /* reserved bytes, incarnation, seq, times or status bad */
    IPC_E_PAYLOAD,    /* payload out of range for that sensor */
};

/* Zeroed message with magic, version, sensor and ids filled in. */
void ipc_msg_init(struct ipc_msg *m, enum ipc_sensor sensor, uint32_t incarnation,
                  uint32_t seq);
/* Copy `why` into m->reason, truncated to IPC_REASON_MAX - 1 bytes. */
void ipc_set_reason(struct ipc_msg *m, const char *why);

/*
 * Strict check of a received datagram. Never reads past `len`. On
 * IPC_VALID the message is copied into *out (which may be NULL).
 */
enum ipc_check ipc_validate(const void *buf, size_t len, struct ipc_msg *out);
const char *ipc_check_str(enum ipc_check c);

/*
 * `path` -> sockaddr_un. -1 with errno = ENAMETOOLONG when it does not fit
 * in sun_path (with its NUL): the caller reports it and exits
 * PS_EXIT_SOCKPATH.
 */
int ipc_addr(const char *path, struct sockaddr_un *addr, socklen_t *addr_len);

/* getcwd() + "/" + IPC_SOCK_PATH. -1 with errno set if it does not fit. */
int ipc_default_path(char *out, size_t len);

/*
 * Hub side: AF_UNIX SOCK_DGRAM, non-blocking, close-on-exec, bound to
 * `path` with mode 0600. A stale socket file at `path` is unlinked first:
 * the caller must already know no other hub can own it (the supervisor
 * holds state/plantsense.lock). 0 ok (*fd_out set), -1 with errno set.
 */
int ipc_bind(const char *path, int *fd_out);

/* Worker side: unbound AF_UNIX SOCK_DGRAM, close-on-exec. */
int ipc_sender_open(int *fd_out);

enum ipc_send_result {
    IPC_SENT = 0,
    IPC_DROPPED,   /* hub down or restarting (ENOENT, ECONNREFUSED) or its
                    * queue is full (EAGAIN): this reading is lost, carry on */
    IPC_SEND_ERROR /* anything else; errno set */
};
/* sendto with MSG_DONTWAIT: never blocks. */
enum ipc_send_result ipc_send(int fd, const struct sockaddr_un *addr, socklen_t addr_len,
                              const struct ipc_msg *m);

/*
 * Hub side, non-blocking: 1 a valid message in *out, 0 nothing queued,
 * 2 a datagram arrived but was rejected (*why_bad says why), -1 error.
 */
int ipc_recv(int fd, struct ipc_msg *out, enum ipc_check *why_bad);

/*
 * Worker heartbeat: a SEPARATE small datagram, every WORKER_HB_S seconds
 * (heartbeat.h), with the worker's own VmRSS. Its own magic, so the hub
 * tells it from a reading by the first four bytes; the reading message and
 * its checks above are unchanged.
 */
#define IPC_WHB_MAGIC   0x31425750u  /* "PWB1" in memory on little-endian */
#define IPC_WHB_VERSION 1

struct ipc_whb {
    uint32_t magic;        /*  0 IPC_WHB_MAGIC */
    uint16_t version;      /*  4 IPC_WHB_VERSION */
    uint16_t sensor;       /*  6 enum ipc_sensor */
    uint32_t incarnation;  /*  8 >= 1 */
    int32_t pid;           /* 12 > 0 */
    int64_t rss_kb;        /* 16 >= 0, or -1: the worker could not read its own */
    int64_t t_sent;        /* 24 CLOCK_MONOTONIC ns, >= 0 */
};
static_assert(sizeof(struct ipc_whb) == 32, "ipc_whb is a wire format: keep it 32 bytes");

void ipc_whb_init(struct ipc_whb *h, enum ipc_sensor sensor, uint32_t incarnation,
                  int32_t pid, int64_t rss_kb, int64_t t_sent);
/* Strict check, like ipc_validate. On IPC_VALID copies into *out (may be NULL). */
enum ipc_check ipc_whb_validate(const void *buf, size_t len, struct ipc_whb *out);
/* sendto with MSG_DONTWAIT, like ipc_send. */
enum ipc_send_result ipc_send_whb(int fd, const struct sockaddr_un *addr, socklen_t addr_len,
                                  const struct ipc_whb *h);
/*
 * ipc_recv, dispatching on magic: 1 a reading in *out, 3 a worker heartbeat
 * in *hb, 0 nothing queued, 2 rejected (any other magic included), -1 error.
 */
int ipc_recv_any(int fd, struct ipc_msg *out, struct ipc_whb *hb, enum ipc_check *why_bad);

#endif
