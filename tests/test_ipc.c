/*
 * Mechanism E transport, hardware-free: the datagram message (round trip
 * and strict rejects), a real AF_UNIX SOCK_DGRAM path in a temp dir,
 * state/hw.lock's per-device locks, and the workers' next_deadline().
 */
#define _GNU_SOURCE

#include "camera.h"
#include "hwlock.h"
#include "ipc.h"
#include "soil.h"
#include "soil_i2c.h"
#include "test.h"
#include "worker.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define WORK "build/tests/ipc_tmp"
#define SOCK WORK "/hub.sock"

static struct ipc_msg camera_msg(void)
{
    struct ipc_msg m;
    ipc_msg_init(&m, IPC_SENSOR_CAMERA, 3, 7);
    m.t_sched = 60 * NS_PER_S;
    m.t_start = m.t_sched + 1000;
    m.t_done = m.t_start + 2 * NS_PER_S;
    m.light = 612345;
    ipc_set_reason(&m, "ok");
    return m;
}

static struct ipc_msg soil_msg(void)
{
    struct ipc_msg m;
    ipc_msg_init(&m, IPC_SENSOR_SOIL, 1, 42);
    m.t_sched = 60 * NS_PER_S;
    m.t_start = m.t_sched;
    m.t_done = m.t_start + 200 * 1000 * 1000;
    m.soil_kind = IPC_SOIL_I2C;
    m.soil_raw = 1234;
    m.temp_x10 = 215;
    m.temp_valid = 1;
    ipc_set_reason(&m, "ok");
    return m;
}

static enum ipc_check check(const struct ipc_msg *m)
{
    return ipc_validate(m, sizeof *m, NULL);
}

static void test_roundtrip(void)
{
    struct ipc_msg m = camera_msg(), out;
    memset(&out, 0xAB, sizeof out);
    CHECK_EQ(ipc_validate(&m, sizeof m, &out), IPC_VALID);
    CHECK(memcmp(&m, &out, sizeof m) == 0);
    CHECK_EQ(out.light, 612345);
    CHECK_EQ(out.incarnation, 3);
    CHECK_EQ(out.seq, 7);

    m = soil_msg();
    CHECK_EQ(ipc_validate(&m, sizeof m, &out), IPC_VALID);
    CHECK(memcmp(&m, &out, sizeof m) == 0);
    CHECK_EQ(out.soil_raw, 1234);
    CHECK_EQ(out.temp_x10, 215);

    /* GPIO soil: the raw bit. Failed readings of both kinds carry a reason. */
    m = soil_msg();
    m.soil_kind = IPC_SOIL_GPIO;
    m.soil_raw = 1;
    m.temp_x10 = 0;
    m.temp_valid = 0;
    CHECK_EQ(check(&m), IPC_VALID);
    m = soil_msg();
    m.status = SOIL_I2C_E_NODEV;
    m.soil_raw = 0;
    m.temp_x10 = 0;
    m.temp_valid = 0;
    ipc_set_reason(&m, "no device at 0x36");
    CHECK_EQ(ipc_validate(&m, sizeof m, &out), IPC_VALID);
    CHECK_STR(out.reason, "no device at 0x36");
    m = camera_msg();
    m.status = CAM_E_EXIT;
    m.light = 0;
    ipc_set_reason(&m, "rpicam-still exited with status 1");
    CHECK_EQ(check(&m), IPC_VALID);

    /* Reasons are cut to 63 bytes + NUL, never overflow. */
    char lng[200];
    memset(lng, 'r', sizeof lng - 1);
    lng[sizeof lng - 1] = '\0';
    ipc_set_reason(&m, lng);
    CHECK_EQ(strlen(m.reason), IPC_REASON_MAX - 1);
    CHECK_EQ(check(&m), IPC_VALID);
}

static void test_rejects(void)
{
    struct ipc_msg m = camera_msg();
    unsigned char big[sizeof m + 8];
    memset(big, 0, sizeof big);
    memcpy(big, &m, sizeof m);
    CHECK_EQ(ipc_validate(&m, sizeof m - 1, NULL), IPC_E_SIZE);   /* short */
    CHECK_EQ(ipc_validate(big, sizeof m + 1, NULL), IPC_E_SIZE);  /* long */
    CHECK_EQ(ipc_validate(NULL, sizeof m, NULL), IPC_E_SIZE);
    CHECK_EQ(ipc_validate(&m, 0, NULL), IPC_E_SIZE);

    m = camera_msg(); m.magic ^= 1;          CHECK_EQ(check(&m), IPC_E_MAGIC);
    m = camera_msg(); m.version = 2;         CHECK_EQ(check(&m), IPC_E_VERSION);
    m = camera_msg(); m.sensor = 0;          CHECK_EQ(check(&m), IPC_E_SENSOR);
    m = camera_msg(); m.sensor = 3;          CHECK_EQ(check(&m), IPC_E_SENSOR);
    m = camera_msg(); memset(m.reason, 'x', sizeof m.reason);
    CHECK_EQ(check(&m), IPC_E_TEXT);         /* unterminated */

    m = camera_msg(); m.reserved0 = 1;       CHECK_EQ(check(&m), IPC_E_FIELD);
    m = camera_msg(); m.reserved1[5] = 1;    CHECK_EQ(check(&m), IPC_E_FIELD);
    m = camera_msg(); m.incarnation = 0;     CHECK_EQ(check(&m), IPC_E_FIELD);
    m = camera_msg(); m.seq = 0;             CHECK_EQ(check(&m), IPC_E_FIELD);
    m = camera_msg(); m.t_done = m.t_start - 1; CHECK_EQ(check(&m), IPC_E_FIELD);
    m = camera_msg(); m.t_sched = -1;        CHECK_EQ(check(&m), IPC_E_FIELD);
    /* An "aborted" reading would stop the hub's loop: never accepted. */
    m = camera_msg(); m.status = CAM_E_ABORTED; m.light = 0; CHECK_EQ(check(&m), IPC_E_FIELD);
    m = camera_msg(); m.status = 999; m.light = 0;           CHECK_EQ(check(&m), IPC_E_FIELD);
    m = soil_msg(); m.status = SOIL_I2C_E_ABORTED; m.soil_raw = 0; m.temp_valid = 0;
    m.temp_x10 = 0;
    CHECK_EQ(check(&m), IPC_E_FIELD);

    /* Payload ranges. */
    m = camera_msg(); m.light = LIGHT_LEVEL_MAX + 1; CHECK_EQ(check(&m), IPC_E_PAYLOAD);
    m = camera_msg(); m.light = -1;           CHECK_EQ(check(&m), IPC_E_PAYLOAD);
    m = camera_msg(); m.light = LIGHT_LEVEL_MAX; CHECK_EQ(check(&m), IPC_VALID);
    m = camera_msg(); m.soil_raw = 5;         CHECK_EQ(check(&m), IPC_E_PAYLOAD);
    m = camera_msg(); m.status = CAM_E_EXIT;  CHECK_EQ(check(&m), IPC_E_PAYLOAD); /* level on a failure */
    m = soil_msg(); m.soil_raw = SOIL_I2C_RAW_MAX + 1; CHECK_EQ(check(&m), IPC_E_PAYLOAD);
    m = soil_msg(); m.soil_raw = -1;          CHECK_EQ(check(&m), IPC_E_PAYLOAD);
    m = soil_msg(); m.soil_raw = SOIL_I2C_RAW_MAX; CHECK_EQ(check(&m), IPC_VALID);
    m = soil_msg(); m.temp_x10 = 5000;        CHECK_EQ(check(&m), IPC_E_PAYLOAD);
    m = soil_msg(); m.temp_valid = 2;         CHECK_EQ(check(&m), IPC_E_PAYLOAD);
    m = soil_msg(); m.temp_valid = 0;         CHECK_EQ(check(&m), IPC_E_PAYLOAD); /* temp w/o valid */
    m = soil_msg(); m.light = 1;              CHECK_EQ(check(&m), IPC_E_PAYLOAD);
    m = soil_msg(); m.soil_kind = 7;          CHECK_EQ(check(&m), IPC_E_PAYLOAD);
    m = soil_msg(); m.soil_kind = IPC_SOIL_GPIO; m.temp_valid = 0; m.temp_x10 = 0;
    m.soil_raw = 2;
    CHECK_EQ(check(&m), IPC_E_PAYLOAD);
    for (int c = IPC_VALID; c <= IPC_E_PAYLOAD; c++)
        CHECK(strlen(ipc_check_str((enum ipc_check)c)) > 0);
}

static int64_t elapsed_ms(const struct timespec *t0)
{
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (t1.tv_sec - t0->tv_sec) * 1000 + (t1.tv_nsec - t0->tv_nsec) / 1000000;
}

static void test_socket(void)
{
    struct sockaddr_un addr;
    socklen_t alen;
    int hub = -1, a = -1, b = -1;
    CHECK_EQ(ipc_addr(SOCK, &addr, &alen), 0);
    CHECK_EQ(ipc_bind(SOCK, &hub), 0);
    struct stat st;
    CHECK_EQ(stat(SOCK, &st), 0);
    CHECK(S_ISSOCK(st.st_mode));
    CHECK_EQ(st.st_mode & 0777, 0600);
    CHECK((fcntl(hub, F_GETFD) & FD_CLOEXEC) != 0);

    /* Two senders, one hub. */
    CHECK_EQ(ipc_sender_open(&a), 0);
    CHECK_EQ(ipc_sender_open(&b), 0);
    CHECK((fcntl(a, F_GETFD) & FD_CLOEXEC) != 0);
    struct ipc_msg cam = camera_msg(), soil = soil_msg(), out;
    CHECK_EQ(ipc_send(a, &addr, alen, &cam), IPC_SENT);
    CHECK_EQ(ipc_send(b, &addr, alen, &soil), IPC_SENT);
    enum ipc_check bad = IPC_VALID;
    CHECK_EQ(ipc_recv(hub, &out, &bad), 1);
    CHECK(memcmp(&out, &cam, sizeof out) == 0);
    CHECK_EQ(ipc_recv(hub, &out, &bad), 1);
    CHECK(memcmp(&out, &soil, sizeof out) == 0);
    CHECK_EQ(ipc_recv(hub, &out, &bad), 0);  /* empty: returns at once */

    /* Garbage is reported as malformed, never as a message. */
    char junk[10] = "junk";
    CHECK_EQ(sendto(a, junk, sizeof junk, 0, (struct sockaddr *)&addr, alen),
             (ssize_t)sizeof junk);
    CHECK_EQ(ipc_recv(hub, &out, &bad), 2);
    CHECK_EQ(bad, IPC_E_SIZE);
    unsigned char huge[sizeof(struct ipc_msg) + 64];
    memset(huge, 0, sizeof huge);
    memcpy(huge, &cam, sizeof cam);  /* a valid prefix must not pass */
    CHECK_EQ(sendto(a, huge, sizeof huge, 0, (struct sockaddr *)&addr, alen),
             (ssize_t)sizeof huge);
    CHECK_EQ(ipc_recv(hub, &out, &bad), 2);
    CHECK_EQ(bad, IPC_E_SIZE);

    /* A hub that stops reading: the queue fills, senders drop, never block. */
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int sent = 0, dropped = 0;
    for (int i = 0; i < 100000 && dropped == 0; i++) {
        enum ipc_send_result r = ipc_send(a, &addr, alen, &cam);
        sent += r == IPC_SENT;
        dropped += r == IPC_DROPPED;
    }
    CHECK(sent > 0);
    CHECK_EQ(dropped, 1);
    CHECK(elapsed_ms(&t0) < 2000);

    /* Hub dies: the socket file stays (stale) -> ECONNREFUSED -> dropped. */
    close(hub);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    CHECK_EQ(ipc_send(a, &addr, alen, &cam), IPC_DROPPED);
    CHECK(access(SOCK, F_OK) == 0);
    /* A new hub replaces the stale file and works. */
    CHECK_EQ(ipc_bind(SOCK, &hub), 0);
    CHECK_EQ(ipc_send(a, &addr, alen, &cam), IPC_SENT);
    CHECK_EQ(ipc_recv(hub, &out, &bad), 1);
    CHECK_EQ(out.seq, cam.seq);
    /* Hub gone and its file removed -> ENOENT -> dropped. */
    close(hub);
    CHECK_EQ(unlink(SOCK), 0);
    CHECK_EQ(ipc_send(b, &addr, alen, &soil), IPC_DROPPED);
    CHECK(elapsed_ms(&t0) < 500);  /* neither case blocked */

    /* Too long for sun_path: rejected up front, with a clear errno. */
    char lng[sizeof addr.sun_path + 20];
    memset(lng, 'p', sizeof lng - 1);
    lng[sizeof lng - 1] = '\0';
    errno = 0;
    CHECK_EQ(ipc_addr(lng, &addr, &alen), -1);
    CHECK_EQ(errno, ENAMETOOLONG);
    errno = 0;
    CHECK_EQ(ipc_bind(lng, &hub), -1);
    CHECK_EQ(errno, ENAMETOOLONG);
    lng[sizeof addr.sun_path - 1] = '\0';  /* exactly 107 bytes + NUL fits */
    CHECK_EQ(ipc_addr(lng, &addr, &alen), 0);
    close(a);
    close(b);
}

static void test_hwlock(void)
{
    int a = -1, b = -1;
    CHECK_EQ(hwlock_open(WORK "/hw.lock", &a), 0);
    CHECK_EQ(hwlock_open(WORK "/hw.lock", &b), 0);  /* another open file, like another process */
    CHECK((fcntl(a, F_GETFD) & FD_CLOEXEC) != 0);
    CHECK_EQ(hwlock_acquire(a, HW_CAMERA, NULL), 0);
    CHECK_EQ(hwlock_try(b, HW_CAMERA), 1);   /* camera busy */
    CHECK_EQ(hwlock_try(b, HW_SOIL), 0);     /* soil is independent */
    hwlock_release(b, HW_SOIL);
    hwlock_release(a, HW_CAMERA);
    CHECK_EQ(hwlock_try(b, HW_CAMERA), 0);
    CHECK_EQ(hwlock_try(a, HW_CAMERA), 1);
    hwlock_close(&b);                        /* closing drops the lock */
    CHECK_EQ(b, -1);
    CHECK_EQ(hwlock_try(a, HW_CAMERA), 0);
    hwlock_close(&a);
}

static void test_next_deadline(void)
{
    const int64_t P = 10;
    CHECK_EQ(next_deadline(0, 0, P), 10);
    CHECK_EQ(next_deadline(5, 0, P), 10);
    CHECK_EQ(next_deadline(10, 0, P), 20);  /* strictly after now */
    CHECK_EQ(next_deadline(19, 0, P), 20);
    CHECK_EQ(next_deadline(3, 7, P), 7);    /* anchor in the future */
    CHECK_EQ(next_deadline(7, 7, P), 17);
    CHECK_EQ(next_deadline(-13, 0, P), -10);

    /* No drift: reads of varying length never shift the slots. */
    int64_t d = next_deadline(0, 0, P);
    for (int k = 1; k <= 1000; k++) {
        CHECK_EQ(d, k * P);
        d = next_deadline(d + (k % 7), 0, P);  /* read took 0-6 units */
    }

    /* Overrun: a read that took 3.5 periods skips the missed slots... */
    d = next_deadline(10 + 35, 0, P);
    CHECK_EQ(d, 50);
    /* ...and never bursts: the next deadline is always in the future, so
     * there is exactly one read per slot that is still ahead. */
    int64_t now = 45;
    int reads = 0;
    for (int64_t t = now; t < 100; t++) {
        if (t >= d) {
            reads++;
            d = next_deadline(t, 0, P);
        }
        CHECK(d > t);
    }
    CHECK_EQ(reads, 5);  /* 50, 60, 70, 80, 90 */

    /* Workers share anchor 0, so camera and soil slots line up. */
    CHECK_EQ(next_deadline(1234561, 0, 60), next_deadline(1234619, 0, 60));
    CHECK_EQ(next_deadline(5, 0, 0), 5);  /* bad period: no hang, no divide by zero */
}

int main(void)
{
    if (system("rm -rf " WORK " && mkdir -p " WORK) != 0)
        return 1;
    test_roundtrip();
    test_rejects();
    test_socket();
    test_hwlock();
    test_next_deadline();
    return test_report("test_ipc");
}
