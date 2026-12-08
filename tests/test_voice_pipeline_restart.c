#define _POSIX_C_SOURCE 200809L
#define LE_INIT_AGENTD "build/libreecho-pr152-agentd.init"
#define LE_INIT_STTD "build/libreecho-pr152-sttd.init"
#define LE_INIT_TTSD "build/libreecho-pr152-ttsd.init"
#define LE_INIT_MDNSD "build/test-control-no-mdns.init"
#define LE_INIT_ESPHOMED "build/libreecho-pr152-esphomed.init"
#include "../src/api.c"

#include <assert.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char *const init_paths[] = {
    LE_INIT_AGENTD, LE_INIT_STTD, LE_INIT_TTSD, LE_INIT_ESPHOMED
};

static void write_init_script(const char *path, int status)
{
    FILE *file = fopen(path, "w");

    assert(file != NULL);
    assert(fputs("#!/bin/sh\nsleep 1\nexit ", file) >= 0);
    assert(fprintf(file, "%d\n", status) > 0);
    assert(fclose(file) == 0);
    assert(chmod(path, 0700) == 0);
}

static void write_init_body(const char *path, const char *body)
{
    FILE *file = fopen(path, "w");

    assert(file != NULL);
    assert(fprintf(file, "#!/bin/sh\n%s\n", body) > 0);
    assert(fclose(file) == 0);
    assert(chmod(path, 0700) == 0);
}

/* The web daemon's own disposition (main.c): SIGTERM and SIGINT only clear a
   flag. A worker that kept it would shrug off the tick's SIGTERM. */
static volatile sig_atomic_t daemon_stop_requested;
static void daemon_stop(int signo)
{
    (void)signo;
    daemon_stop_requested = 1;
}

/* Advance without ever escalating, the way a request does, until the worker
   is reaped or `limit_ms` passes. */
static int reap_within(long long limit_ms)
{
    struct timespec delay = {0, 20000000L};
    long long until = le_service_monotonic_ms() + limit_ms;

    while (voice_pipeline_restart_pid > 0 && le_service_monotonic_ms() < until) {
        (void)voice_pipeline_restart_advance(0);
        if (voice_pipeline_restart_pid > 0)
            nanosleep(&delay, NULL);
    }
    return voice_pipeline_restart_pid <= 0;
}

static pid_t read_pid_file(const char *path, long long limit_ms)
{
    struct timespec delay = {0, 20000000L};
    long long until = le_service_monotonic_ms() + limit_ms;

    while (le_service_monotonic_ms() < until) {
        FILE *file = fopen(path, "r");
        long value = 0;

        if (file) {
            int got = fscanf(file, "%ld", &value);

            fclose(file);
            if (got == 1 && value > 0)
                return (pid_t)value;
        }
        nanosleep(&delay, NULL);
    }
    return -1;
}

static int group_gone_within(pid_t pgid, long long limit_ms)
{
    struct timespec delay = {0, 20000000L};
    long long until = le_service_monotonic_ms() + limit_ms;

    while (le_service_group_is_live(pgid)) {
        if (le_service_monotonic_ms() >= until)
            return 0;
        nanosleep(&delay, NULL);
    }
    return 1;
}

static void remove_scripts(void)
{
    size_t i;

    for (i = 0; i < sizeof(init_paths) / sizeof(init_paths[0]); ++i)
        unlink(init_paths[i]);
}

static void wait_for_restart(void)
{
    struct timespec delay = {0, 50000000L};
    unsigned int attempts;

    for (attempts = 0; attempts < 240; ++attempts) {
        if (!voice_pipeline_restart_pending())
            return;
        nanosleep(&delay, NULL);
    }
    assert(!"voice pipeline restart did not finish");
}

int main(void)
{
    size_t i;

    remove_scripts();
    for (i = 0; i < sizeof(init_paths) / sizeof(init_paths[0]); ++i)
        write_init_script(init_paths[i], 0);

    /* One restart is accepted; a second cannot create another worker. */
    assert(apply_voice_pipeline_mode("local") == LE_BUSY);
    assert(apply_voice_pipeline_mode("local") == LE_BUSY);
    wait_for_restart();
    assert(!strcmp(voice_pipeline_restart_state(), "ready"));

    /* A child failure is observable and is returned on the next PUT attempt. */
    write_init_script(LE_INIT_AGENTD, 1);
    assert(apply_voice_pipeline_mode("local") == LE_BUSY);
    wait_for_restart();
    assert(!strcmp(voice_pipeline_restart_state(), "failed"));
    assert(apply_voice_pipeline_mode("local") == LE_IO);

    /*
     * A failed forward transition is reported, but only the tick starts its
     * rollback: a request-path advance must leave the rollback undone and
     * still expose the phase.
     */
    {
        struct api_context c;
        struct timespec delay = {0, 50000000L};
        unsigned int attempts;

        memset(&c, 0, sizeof(c));
        snprintf(c.config_path, sizeof(c.config_path),
                 "/tmp/libreecho-restart-phase-config.json");
        snprintf(c.voice_pipeline_mode, sizeof(c.voice_pipeline_mode),
                 "local");
        unlink(c.config_path);
        write_init_script(LE_INIT_AGENTD, 1);
        voice_transition_capture(&c);
        voice_pipeline_restart_result = LE_OK;
        assert(apply_voice_pipeline_mode("local") == LE_BUSY);
        for (attempts = 0; attempts < 240; ++attempts) {
            (void)voice_pipeline_restart_advance(0);
            if (voice_pipeline_restart_pid <= 0)
                break;
            nanosleep(&delay, NULL);
        }
        assert(voice_pipeline_restart_pid <= 0);
        assert(voice_pipeline_rollback_needed);
        assert(!strcmp(voice_pipeline_restart_state(), "pending"));
        assert(!strcmp(voice_pipeline_restart_phase(), "rolling-back"));
        (void)voice_pipeline_restart_advance(1);   /* the tick starts it */
        wait_for_restart();
        assert(!strcmp(voice_pipeline_restart_state(), "failed"));
        voice_pipeline_restart_result = LE_OK;
        unlink(c.config_path);
    }

    /*
     * A worker wedged past its deadline (it ignores SIGTERM, outside any
     * service command) is escalated by the tick one step at a time. No tick
     * may wait for it: the web daemon's event loop runs api_tick inline.
     */
    {
        struct timespec delay = {0, 20000000L};
        long long started, took;
        unsigned int attempts;
        int ready[2];
        char byte;
        pid_t wedged;

        assert(pipe(ready) == 0);
        wedged = fork();
        assert(wedged >= 0);
        if (wedged == 0) {
            struct timespec nap = {0, 50000000L};

            (void)setpgid(0, 0);
            (void)signal(SIGTERM, SIG_IGN);
            (void)write(ready[1], "r", 1);
            for (;;)
                nanosleep(&nap, NULL);
        }
        (void)setpgid(wedged, wedged);
        close(ready[1]);
        assert(read(ready[0], &byte, 1) == 1);   /* SIGTERM is ignored now */
        close(ready[0]);
        voice_transition.context = NULL;
        voice_pipeline_restart_result = LE_OK;
        voice_pipeline_rollback_failed = 0;
        voice_pipeline_restart_timed_out = 0;
        voice_pipeline_restart_kill_stage = 0;
        voice_pipeline_restart_pid = wedged;
        voice_pipeline_restart_deadline_ms = le_service_monotonic_ms() - 4000;
        voice_pipeline_restart_escalate_ms = le_service_monotonic_ms() - 1;

        /* A request-path advance never escalates. */
        assert(voice_pipeline_restart_advance(0) == LE_BUSY);
        assert(voice_pipeline_restart_kill_stage == 0);

        started = le_service_monotonic_ms();
        assert(voice_pipeline_restart_advance(1) == LE_BUSY);
        took = le_service_monotonic_ms() - started;
        assert(took < 100);
        assert(voice_pipeline_restart_kill_stage == 1);
        assert(!strcmp(voice_pipeline_restart_state(), "pending"));

        /* Within the grace the tick only checks; the worker ignored SIGTERM. */
        started = le_service_monotonic_ms();
        assert(voice_pipeline_restart_advance(1) == LE_BUSY);
        assert(le_service_monotonic_ms() - started < 100);
        assert(voice_pipeline_restart_kill_stage == 1);
        assert(kill(wedged, 0) == 0);

        /* After the grace: SIGKILL, still without waiting. */
        voice_pipeline_restart_escalate_ms = le_service_monotonic_ms() - 1;
        started = le_service_monotonic_ms();
        assert(voice_pipeline_restart_advance(1) == LE_BUSY ||
               voice_pipeline_restart_pid <= 0);
        assert(le_service_monotonic_ms() - started < 100);
        assert(voice_pipeline_restart_kill_stage == 2 ||
               voice_pipeline_restart_pid <= 0);

        /* A later advance reaps it and reports the timeout. */
        for (attempts = 0; attempts < 100 && voice_pipeline_restart_pid > 0;
             ++attempts) {
            (void)voice_pipeline_restart_advance(0);
            if (voice_pipeline_restart_pid > 0)
                nanosleep(&delay, NULL);
        }
        assert(voice_pipeline_restart_pid <= 0);
        assert(voice_pipeline_restart_kill_stage == 0);
        assert(!strcmp(voice_pipeline_restart_state(), "failed"));
        assert(!strcmp(voice_pipeline_restart_error(),
                       "Voice pipeline transition timed out"));
        voice_pipeline_restart_result = LE_OK;
        voice_pipeline_restart_timed_out = 0;
    }

    /*
     * The worker reports a timeout itself, through its exit status: a script
     * that outlives the deadline is stopped inside the worker, and the job is
     * a timeout although the tick never escalated.
     */
    {
        size_t k;

        for (k = 0; k < sizeof(init_paths) / sizeof(init_paths[0]); ++k)
            write_init_body(init_paths[k], "exit 0");
        write_init_body(LE_INIT_AGENTD,
                        "[ \"$1\" = stop ] && exec sleep 30\nexit 0");
        voice_transition.context = NULL;
        voice_pipeline_restart_result = LE_OK;
        voice_pipeline_rollback_failed = 0;
        voice_pipeline_restart_timeout_ms = 500;
        assert(apply_voice_pipeline_mode("local") == LE_BUSY);
        assert(reap_within(5000));
        assert(voice_pipeline_restart_kill_stage == 0);
        assert(!strcmp(voice_pipeline_restart_state(), "failed"));
        assert(!strcmp(voice_pipeline_restart_error(),
                       "Voice pipeline transition timed out"));
        voice_pipeline_restart_result = LE_OK;
        voice_pipeline_restart_timed_out = 0;
    }

    /*
     * A successful switch reaped after its deadline is still a success: the
     * tick reaps up to a second late, so the reap time decides nothing.
     */
    {
        struct timespec late = {1, 0};
        size_t k;

        for (k = 0; k < sizeof(init_paths) / sizeof(init_paths[0]); ++k)
            write_init_body(init_paths[k], "exit 0");
        voice_pipeline_restart_timeout_ms = 700;
        assert(apply_voice_pipeline_mode("local") == LE_BUSY);
        nanosleep(&late, NULL);          /* past the deadline, nothing reaped */
        assert(le_service_monotonic_ms() > voice_pipeline_restart_deadline_ms);
        assert(reap_within(5000));
        assert(!strcmp(voice_pipeline_restart_state(), "ready"));
        assert(!strcmp(voice_pipeline_restart_error(), ""));
    }

    /*
     * Home Assistant mode: the wait for the satellite to report ready is
     * bounded by the job's deadline, not by its own five seconds. (No
     * satellite reports ready on the host.)
     */
    {
        long long started;
        size_t k;

        for (k = 0; k < sizeof(init_paths) / sizeof(init_paths[0]); ++k)
            write_init_body(init_paths[k], "exit 0");
        voice_pipeline_restart_timeout_ms = 800;
        started = le_service_monotonic_ms();
        assert(apply_voice_pipeline_mode("home-assistant") == LE_BUSY);
        assert(reap_within(4000));
        assert(le_service_monotonic_ms() - started < 3000);
        assert(!strcmp(voice_pipeline_restart_state(), "failed"));
        assert(!strcmp(voice_pipeline_restart_error(),
                       "Voice pipeline transition timed out"));
        voice_pipeline_restart_result = LE_OK;
        voice_pipeline_restart_timed_out = 0;
    }

    /*
     * A real worker forked from a process that handles SIGTERM the way the
     * web daemon does (main.c only clears a flag). The worker must not keep
     * that handler: the tick's first step, SIGTERM, has to end it without the
     * SIGKILL step. The init script it was running leads its own process
     * group, which signalling the worker does not reach; it is stopped too.
     */
    {
        struct sigaction handler, previous_term, previous_int;
        const char *pid_file = "build/libreecho-pr152-agentd.pid";
        pid_t script;
        size_t k;

        memset(&handler, 0, sizeof(handler));
        handler.sa_handler = daemon_stop;
        sigemptyset(&handler.sa_mask);
        assert(sigaction(SIGTERM, &handler, &previous_term) == 0);
        assert(sigaction(SIGINT, &handler, &previous_int) == 0);
        unlink(pid_file);
        for (k = 0; k < sizeof(init_paths) / sizeof(init_paths[0]); ++k)
            write_init_body(init_paths[k], "exit 0");
        write_init_body(LE_INIT_AGENTD,
                        "[ \"$1\" = stop ] || exit 0\n"
                        "echo $$ > build/libreecho-pr152-agentd.pid\n"
                        "exec sleep 30");
        voice_pipeline_restart_timeout_ms = LE_VOICE_PIPELINE_RESTART_TIMEOUT_MS;
        voice_pipeline_restart_result = LE_OK;
        voice_pipeline_restart_timed_out = 0;
        assert(apply_voice_pipeline_mode("local") == LE_BUSY);
        script = read_pid_file(pid_file, 5000);
        assert(script > 0);
        /* The worker reports the script's group as soon as it exists. */
        {
            struct timespec delay = {0, 10000000L};
            unsigned int attempts;

            for (attempts = 0; attempts < 200; ++attempts) {
                voice_pipeline_script_poll();
                if (voice_pipeline_script_pgid == script)
                    break;
                nanosleep(&delay, NULL);
            }
            assert(voice_pipeline_script_pgid == script);
        }
        voice_pipeline_restart_escalate_ms = le_service_monotonic_ms() - 1;
        assert(voice_pipeline_restart_advance(1) == LE_BUSY);
        assert(voice_pipeline_restart_kill_stage == 1);
        /* No further tick: SIGTERM alone ends the worker. */
        assert(reap_within(1000));
        assert(!daemon_stop_requested);
        assert(!strcmp(voice_pipeline_restart_state(), "failed"));
        assert(!strcmp(voice_pipeline_restart_error(),
                       "Voice pipeline transition timed out"));
        assert(group_gone_within(script, 2000));
        assert(voice_pipeline_script_fd < 0 && voice_pipeline_script_pgid == 0);
        assert(sigaction(SIGTERM, &previous_term, NULL) == 0);
        assert(sigaction(SIGINT, &previous_int, NULL) == 0);
        unlink(pid_file);
        voice_pipeline_restart_result = LE_OK;
        voice_pipeline_restart_timed_out = 0;
    }

    /*
     * The wake-restart marker asks the API's single waked restart owner to run
     * waked's init "restart" action once; the tick then unlinks it. This stays
     * independent of the voice pipeline state.
     */
    {
        char config_dir[128], config_path[256], script_path[320];
        char record[320], marker[320], body[400], line[64];
        char previous[512];
        const char *saved = getenv("LE_WAKED_INIT");
        int had = saved && saved[0];
        struct timespec delay = {0, 20000000L};
        long long until;
        struct api_context c;
        FILE *file;

        if (had)
            snprintf(previous, sizeof(previous), "%s", saved);
        snprintf(config_dir, sizeof(config_dir),
                 "build/libreecho-wake-restart-%ld", (long)getpid());
        snprintf(config_path, sizeof(config_path), "%s/config.json", config_dir);
        snprintf(script_path, sizeof(script_path), "%s/waked.init", config_dir);
        snprintf(record, sizeof(record), "%s/record", config_dir);
        snprintf(marker, sizeof(marker), "%s/wake-restart-request", config_dir);
        assert(mkdir(config_dir, 0700) == 0);
        snprintf(body, sizeof(body), "echo \"$1\" > %s", record);
        write_init_body(script_path, body);
        file = fopen(marker, "w");
        assert(file != NULL);
        assert(fclose(file) == 0);
        assert(setenv("LE_WAKED_INIT", script_path, 1) == 0);

        memset(&c, 0, sizeof(c));
        snprintf(c.config_path, sizeof(c.config_path), "%s", config_path);
        wake_restart_advance(&c);
        until = le_service_monotonic_ms() + 5000;
        while (c.wake_restart_pid > 0 &&
               le_service_monotonic_ms() < until) {
            (void)wake_restart_advance(&c);
            if (c.wake_restart_pid > 0)
                nanosleep(&delay, NULL);
        }
        assert(c.wake_restart_pid <= 0);

        file = fopen(record, "r");
        assert(file != NULL);
        assert(fgets(line, sizeof(line), file) != NULL);
        assert(fclose(file) == 0);
        assert(strncmp(line, "restart", 7) == 0);
        assert(access(marker, F_OK) != 0);

        if (had)
            assert(setenv("LE_WAKED_INIT", previous, 1) == 0);
        else
            assert(unsetenv("LE_WAKED_INIT") == 0);
        unlink(record);
        unlink(script_path);
        unlink(marker);
        unlink(config_path);
        assert(rmdir(config_dir) == 0);
    }

    /* Home Assistant is rejected before any local daemon is stopped. */
    unlink(LE_INIT_ESPHOMED);
    assert(apply_voice_pipeline_mode("home-assistant") == LE_NOT_SUPPORTED);

    remove_scripts();
    puts("voice pipeline restart: bounded, observable, and capability-gated PASS");
    return 0;
}
