#ifndef PLANTSENSE_HWLOCK_H
#define PLANTSENSE_HWLOCK_H

/*
 * state/hw.lock: who is touching a sensor right now. Separate from
 * state/plantsense.lock (which says who owns logs/ and state/): the menu
 * panel may calibrate while the service runs, and the two must not drive
 * the same device at once, nor may the camera worker's start-up cleanup
 * delete the panel's in-flight temp image.
 *
 * One file, one byte per device, Linux open-file-description (OFD) record
 * locks. So the camera and the soil probe are locked independently (the
 * soil worker never waits for the camera), the lock belongs to the open
 * file and not the process, and the kernel drops it when the holder dies,
 * even by SIGKILL: nothing can be left held.
 *
 * Hold it only around the hardware access itself.
 */

#include <signal.h>

#include "state.h"

#define HW_LOCK_PATH STATE_DIR "/hw.lock"

enum hw_device {
    HW_CAMERA = 0,  /* byte 0: rpicam-still and its temp images */
    HW_SOIL   = 1,  /* byte 1: /dev/i2c-1 or gpioget */
};

/* Open (creating) `path`, O_CLOEXEC. 0 ok, -1 with errno set. */
int hwlock_open(const char *path, int *fd_out);
void hwlock_close(int *fd);

/*
 * Block until `dev` is ours. A signal that sets *abort_flag (may be NULL)
 * gives up: -1 with errno = EINTR. -1 with errno set on other errors.
 */
int hwlock_acquire(int fd, enum hw_device dev, const volatile sig_atomic_t *abort_flag);
/* Non-blocking: 0 got it, 1 someone else holds it, -1 error. */
int hwlock_try(int fd, enum hw_device dev);
void hwlock_release(int fd, enum hw_device dev);

#endif
