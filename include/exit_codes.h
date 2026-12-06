#ifndef PLANTSENSE_EXIT_CODES_H
#define PLANTSENSE_EXIT_CODES_H

/*
 * Process exit codes, for supervisors (systemd, scripts) to act on.
 * 1 is deliberately unused so it never collides with a generic failure.
 * deploy/plantsense.service.in lists CONFIG, USAGE, LOCKED and SOCKPATH in
 * RestartPreventExitStatus: restarting cannot fix any of them. The
 * supervisor (src/supervisor.c) uses the same set: a child exiting with one
 * of them stops every child, and the supervisor exits with that code.
 */
enum plantsense_exit {
    PS_EXIT_OK     = 0,  /* menu Exit, EOF on stdin, Ctrl-C at the menu, SIGTERM,
                          * and SIGINT/SIGTERM under --monitor */
    PS_EXIT_CONFIG = 2,  /* plantsense.conf unreadable or malformed */
    PS_EXIT_CAMERA = 3,  /* Reserved: nothing returns this anymore. The monitor
                          * used to give up after 5 failed captures in a row;
                          * now the camera is marked LOST and the loop keeps
                          * going, because a restart cannot reconnect a cable
                          * and under systemd it would only cause a restart
                          * loop. Kept so the number is never reused. */
    PS_EXIT_IO     = 4,  /* session log write failed, signal setup failed, or
                          * state/ or its lock file could not be created */
    PS_EXIT_SOIL   = 5,  /* soil sensor / GPIO (gpioget) error. Reserved: soil
                          * failures are logged per tick and never stop the
                          * loop, so nothing returns this yet. */
    PS_EXIT_I2C    = 6,  /* soil sensor I2C bus error (/dev/i2c-1, seesaw at
                          * 0x36). Reserved for the same reason as
                          * PS_EXIT_SOIL: I2C failures are logged per tick
                          * as soil=ERROR(<reason>) and the loop continues. */
    PS_EXIT_USAGE  = 7,  /* unknown command-line arguments; usage printed */
    PS_EXIT_LOCKED = 8,  /* another plantsense holds state/plantsense.lock
                          * ("plantsense is already running") */
    PS_EXIT_SOCKPATH = 9, /* <WorkingDirectory>/state/hub.sock does not fit in
                          * sockaddr_un.sun_path (107 bytes on Linux): move
                          * the repo to a shorter path. Restarting cannot help. */
};

#endif
