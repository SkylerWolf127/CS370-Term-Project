/*
 * The menu's systemctl --user wrapper, against a fake systemctl first on
 * PATH (tests/fake_bin). Never touches the real systemd.
 */
#define _POSIX_C_SOURCE 200809L

#include "service.h"
#include "test.h"

#include <stdlib.h>
#include <unistd.h>

#define WORK   "build/tests/service_tmp"
#define RECORD WORK "/calls.txt"

static void test_parse(void)
{
    CHECK_EQ(svc_parse_show("LoadState=loaded\nActiveState=active\n"), SVC_RUNNING);
    CHECK_EQ(svc_parse_show("ActiveState=reloading\nLoadState=loaded\n"), SVC_RUNNING);
    CHECK_EQ(svc_parse_show("LoadState=loaded\nActiveState=activating\n"), SVC_STARTING);
    CHECK_EQ(svc_parse_show("LoadState=loaded\nActiveState=failed\n"), SVC_FAILED);
    CHECK_EQ(svc_parse_show("LoadState=loaded\nActiveState=inactive\n"), SVC_STOPPED);
    CHECK_EQ(svc_parse_show("LoadState=loaded\nActiveState=deactivating\n"), SVC_STOPPED);
    CHECK_EQ(svc_parse_show("LoadState=not-found\nActiveState=inactive\n"), SVC_UNAVAILABLE);
    CHECK_EQ(svc_parse_show("LoadState=loaded\n"), SVC_UNAVAILABLE);
    CHECK_EQ(svc_parse_show(""), SVC_UNAVAILABLE);
    CHECK_EQ(svc_parse_show(NULL), SVC_UNAVAILABLE);
    /* A key must start a line: "XLoadState" is not LoadState. */
    CHECK_EQ(svc_parse_show("XLoadState=loaded\nActiveState=active\n"), SVC_UNAVAILABLE);
    CHECK_EQ(svc_parse_show("LoadState=loaded\nActiveState=activeX\n"), SVC_STOPPED);
}

static void test_calls(void)
{
    char why[160];
    unlink(RECORD);
    setenv("PS_FAKE_SVC_RECORD", RECORD, 1);

    setenv("PS_FAKE_SVC_ACTIVE", "inactive", 1);
    CHECK_EQ(svc_status(), SVC_STOPPED);
    setenv("PS_FAKE_SVC_ACTIVE", "active", 1);
    CHECK_EQ(svc_status(), SVC_RUNNING);
    setenv("PS_FAKE_SVC_LOAD", "not-found", 1);
    CHECK_EQ(svc_status(), SVC_UNAVAILABLE);
    unsetenv("PS_FAKE_SVC_LOAD");

    CHECK_EQ(svc_start(why, sizeof why), 0);
    CHECK_EQ(svc_reload(why, sizeof why), 0);
    CHECK_EQ(svc_stop(why, sizeof why), 0);
    setenv("PS_FAKE_SVC_FAIL", "1", 1);
    why[0] = '\0';
    CHECK_EQ(svc_stop(why, sizeof why), -1);
    CHECK(why[0] != '\0');
    unsetenv("PS_FAKE_SVC_FAIL");

    char got[1024] = "";
    FILE *f = fopen(RECORD, "r");
    if (f) {
        got[fread(got, 1, sizeof got - 1, f)] = '\0';
        fclose(f);
    }
    CHECK_STR(got,
              "--user show -p LoadState -p ActiveState plantsense.service\n"
              "--user show -p LoadState -p ActiveState plantsense.service\n"
              "--user show -p LoadState -p ActiveState plantsense.service\n"
              "--user enable --now plantsense.service\n"
              "--user reload plantsense.service\n"
              "--user disable --now plantsense.service\n"
              "--user disable --now plantsense.service\n");
    unsetenv("PS_FAKE_SVC_RECORD");
}

static void test_missing(void)
{
    char why[160];
    const char *old = getenv("PATH");
    char saved[4096];
    snprintf(saved, sizeof saved, "%s", old ? old : "");
    setenv("PATH", WORK, 1);  /* no systemctl here */
    CHECK_EQ(svc_status(), SVC_UNAVAILABLE);
    CHECK_EQ(svc_start(why, sizeof why), -1);
    setenv("PATH", saved, 1);
}

int main(void)
{
    if (system("rm -rf " WORK " && mkdir -p " WORK) != 0)
        return 1;
    const char *old = getenv("PATH");
    char path[4096];
    snprintf(path, sizeof path, "tests/fake_bin:%s", old ? old : "");
    setenv("PATH", path, 1);

    test_parse();
    test_calls();
    test_missing();
    return test_report("test_service");
}
