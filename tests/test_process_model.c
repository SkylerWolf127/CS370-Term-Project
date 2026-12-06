/*
 * process_model=multi|inproc: parsing, defaults, and that adding the key
 * changed nothing for files and callers that do not use it.
 */
#define _POSIX_C_SOURCE 200809L

#include "config.h"
#include "test.h"

#include <stdlib.h>
#include <unistd.h>

#define WORK "build/tests/process_model_tmp"
#define CONF WORK "/plantsense.conf"

static void write_file(const char *text)
{
    FILE *f = fopen(CONF, "w");
    CHECK(f != NULL);
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static void test_parse(void)
{
    enum process_model m = PROCESS_INPROC;
    CHECK_EQ(config_parse_process_model("multi", &m), 0);
    CHECK_EQ(m, PROCESS_MULTI);
    CHECK_EQ(config_parse_process_model("  inproc \n", &m), 0);
    CHECK_EQ(m, PROCESS_INPROC);
    CHECK_EQ(config_parse_process_model("Multi", &m), -1);
    CHECK_EQ(config_parse_process_model("multiple", &m), -1);
    CHECK_EQ(config_parse_process_model("", &m), -1);
    CHECK_EQ(config_parse_process_model(NULL, &m), -1);
    struct process_config p = { PROCESS_INPROC };
    config_process_defaults(&p);
    CHECK_EQ(p.model, PROCESS_MULTI);
}

static void test_load_save(void)
{
    char why[160] = "";
    struct process_config p = { PROCESS_INPROC };
    unlink(CONF);
    CHECK_EQ(config_load_process(CONF, &p, why, sizeof why), CONFIG_OK);  /* no file */
    CHECK_EQ(p.model, PROCESS_MULTI);

    write_file("interval_seconds=20\nprocess_model=inproc\n");
    CHECK_EQ(config_load_process(CONF, &p, why, sizeof why), CONFIG_OK);
    CHECK_EQ(p.model, PROCESS_INPROC);
    /* Every older loader accepts the key too. */
    struct config c;
    CHECK_EQ(config_load_full(CONF, &c, NULL, NULL, NULL, why, sizeof why), CONFIG_OK);
    CHECK_EQ(c.interval_s, 20);
    CHECK_EQ(config_load_settings(CONF, &c, NULL, NULL, why, sizeof why), CONFIG_OK);

    write_file("process_model=threads\n");
    p.model = PROCESS_INPROC;
    CHECK_EQ(config_load_process(CONF, &p, why, sizeof why), CONFIG_E_MALFORMED);
    CHECK_STR(why, "line 1: bad value for process_model");
    CHECK_EQ(p.model, PROCESS_INPROC);  /* untouched on error */
    CHECK_EQ(config_load_full(CONF, &c, NULL, NULL, NULL, why, sizeof why), CONFIG_E_MALFORMED);

    /* The menu's saver keeps the key; the old saver's output is unchanged. */
    struct soil_config s;
    struct daylight_config d;
    struct fusion_config f = { true };
    config_defaults(&c);
    config_soil_defaults(&s);
    daylight_defaults(&d);
    p.model = PROCESS_INPROC;
    CHECK_EQ(config_save_with_process(CONF, &c, &s, &d, &f, &p), CONFIG_OK);
    p.model = PROCESS_MULTI;
    CHECK_EQ(config_load_process(CONF, &p, why, sizeof why), CONFIG_OK);
    CHECK_EQ(p.model, PROCESS_INPROC);
    char text[1024];
    FILE *fp = fopen(CONF, "r");
    size_t n = fp ? fread(text, 1, sizeof text - 1, fp) : 0;
    text[n] = '\0';
    if (fp)
        fclose(fp);
    CHECK(strstr(text, "process_model=inproc\n") != NULL);
    CHECK_EQ(config_save_full(CONF, &c, &s, &d, &f), CONFIG_OK);
    fp = fopen(CONF, "r");
    n = fp ? fread(text, 1, sizeof text - 1, fp) : 0;
    text[n] = '\0';
    if (fp)
        fclose(fp);
    CHECK(strstr(text, "process_model") == NULL);
}

int main(void)
{
    if (system("rm -rf " WORK " && mkdir -p " WORK) != 0)
        return 1;
    test_parse();
    test_load_save();
    return test_report("test_process_model");
}
