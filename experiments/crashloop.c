/*
 * experiments/e4_crashloop.sh: the supervisor's real code and production
 * restart policy (1, 2, 4, 8, 16, 30 s), with stub children: the camera
 * worker exits at once, every time; the hub and soil stubs just run.
 * Usage: crashloop SECONDS RESULT_FILE (supervisor.log goes to the cwd).
 */
#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <time.h>

#include "supervisor.h"
#include "worker.h"

#define RUNNER "trap 'exit 0' TERM; while :; do sleep 1; done"

static double secs(struct timeval tv) { return (double)tv.tv_sec + (double)tv.tv_usec / 1e6; }

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: crashloop SECONDS RESULT_FILE\n");
        return 2;
    }
    int run = atoi(argv[1]);
    struct sup_config c;
    sup_config_defaults(&c);  /* production policy and stop grace */
    c.child[0] = (struct sup_child_spec){ "hub", true, "/bin/sh", { "sh", "-c", RUNNER, NULL } };
    c.child[1] = (struct sup_child_spec){ "camera", false, "/bin/sh",
                                          { "sh", "-c", "exit 1", NULL } };
    c.child[2] = (struct sup_child_spec){ "soil", false, "/bin/sh", { "sh", "-c", RUNNER, NULL } };
    c.log_path = "supervisor.log";
    c.status_path = NULL;
    c.run_for_ms = (int64_t)run * 1000;

    int64_t start = mono_ns();
    struct sup_report r;
    int code = sup_run(&c, &r);
    int64_t end = mono_ns();
    struct rusage self, kids;
    getrusage(RUSAGE_SELF, &self);
    getrusage(RUSAGE_CHILDREN, &kids);

    FILE *f = fopen(argv[2], "w");
    if (!f) {
        perror(argv[2]);
        return 1;
    }
    fprintf(f, "exit_code=%d\nstart_mono=%lld\nrun_seconds=%.3f\n", code, (long long)start,
            (double)(end - start) / 1e9);
    fprintf(f, "hub_restarts=%d\ncamera_restarts=%d\nsoil_restarts=%d\n", r.child[0].restarts,
            r.child[1].restarts, r.child[2].restarts);
    fprintf(f, "cpu_user_s=%.3f\ncpu_sys_s=%.3f\n", secs(self.ru_utime), secs(self.ru_stime));
    fprintf(f, "children_cpu_user_s=%.3f\nchildren_cpu_sys_s=%.3f\n", secs(kids.ru_utime),
            secs(kids.ru_stime));
    fclose(f);
    return 0;
}
