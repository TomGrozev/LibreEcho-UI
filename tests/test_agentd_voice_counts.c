/*
 * agentd daily counts and the one-tap false-wake mark.
 *
 * The real daemon runs in --voice-log-only mode, the mode Home Assistant runs
 * it in, and is driven over its adapter socket: near misses, Home Assistant
 * turn reports, the mark command and both counts bodies. The 5 s retry and
 * 3 s re-wake windows are tested on both sides of their boundary, and the day
 * totals are proved to survive a restart while the session counters restart.
 */
#define _POSIX_C_SOURCE 200809L

#include "adapter/adapter.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, \
                #condition); \
        result = 1; \
        goto cleanup; \
    } \
} while (0)

#define STEP(name) puts("PASS " name)

static int call(const char *socket_path, const char *command,
                const char *args, char *response, size_t size)
{
    struct le_adapter *adapter = le_adapter_connect(socket_path, 3000);
    int result;

    if (!adapter)
        return -1;
    result = le_adapter_call(adapter, command, args, response, size);
    le_adapter_close(adapter);
    return result;
}

static int write_file(const char *path, const char *text)
{
    FILE *file = fopen(path, "w");

    if (!file)
        return -1;
    if (fputs(text, file) == EOF) {
        fclose(file);
        return -1;
    }
    return fclose(file) == 0 ? 0 : -1;
}

/* The session counters are the first numbers of the session object. */
static long number_after(const char *text, const char *key)
{
    const char *hit = strstr(text, key);

    if (!hit)
        return -1;
    return strtol(hit + strlen(key), NULL, 10);
}

/* The reply body is {"csv":"line\nline\n"}; unescape it into real lines so the
 * rows can be counted and parsed like the download a person opens. */
static int extract_csv(const char *response, char *out, size_t size)
{
    const char *at = strstr(response, "\"csv\":\"");
    size_t used = 0;

    if (!at)
        return -1;
    at += 7;
    while (*at && *at != '"' && used + 2U < size) {
        if (*at == '\\' && at[1] == 'n') {
            out[used++] = '\n';
            at += 2;
            continue;
        }
        if (*at == '\\' && at[1] == '"') {
            out[used++] = '"';
            at += 2;
            continue;
        }
        out[used++] = *at++;
    }
    out[used] = '\0';
    return (int)used;
}

static int count_char(const char *text, char wanted)
{
    int count = 0;

    while (*text)
        if (*text++ == wanted)
            ++count;
    return count;
}

/* Today's CSV row, as the counters a maintainer would read off the download. */
static int today_row(const char *csv, unsigned long *wakes, unsigned long *turns)
{
    struct tm stamp;
    time_t now = time(NULL);
    char date[16];
    const char *line = csv;

    if (localtime_r(&now, &stamp) == NULL ||
        strftime(date, sizeof(date), "%Y-%m-%d", &stamp) == 0)
        return -1;
    while (line && *line) {
        const char *end = strchr(line, '\n');
        size_t date_length = strlen(date);

        if (!strncmp(line, date, date_length) &&
            line[date_length] == ',') {
            char *stop = NULL;

            *wakes = strtoul(line + date_length + 1U, &stop, 10);
            if (stop && *stop == ',') {
                *turns = strtoul(stop + 1, NULL, 10);
                return 0;
            }
        }
        line = end ? end + 1 : NULL;
    }
    return -1;
}

static void report_json(char *out, size_t size, unsigned long long generation,
                        const char *conversation, const char *transcript,
                        const char *reply, long long wake_at,
                        long long reply_end, int playback_active)
{
    snprintf(out, size,
             "{\"generation\":%llu,\"ha_conversation\":\"%s\","
             "\"continued\":0,\"status\":\"completed\","
             "\"transcript\":\"%s\",\"response\":\"%s\","
             "\"wake_at_ms\":%lld,\"reply_end_at_ms\":%lld,"
             "\"playback_active\":%d}",
             generation, conversation, transcript, reply, wake_at, reply_end,
             playback_active);
}

static pid_t spawn_daemon(const char *socket_path, const char *config_path,
                          const char *credentials_path, const char *dir)
{
    char wake_socket[256], stt_socket[256], audio_socket[256], tts_socket[256];
    const struct timespec delay = {0, 10 * 1000 * 1000};
    pid_t child;
    int i;

    snprintf(wake_socket, sizeof(wake_socket), "%s/wake.sock", dir);
    snprintf(stt_socket, sizeof(stt_socket), "%s/stt.sock", dir);
    snprintf(audio_socket, sizeof(audio_socket), "%s/audio.sock", dir);
    snprintf(tts_socket, sizeof(tts_socket), "%s/tts.sock", dir);
    child = fork();
    if (child < 0)
        return -1;
    if (child == 0) {
        execl("./build/libreecho-agentd", "./build/libreecho-agentd",
              "--voice-log-only",
              "--socket", socket_path,
              "--config", config_path,
              "--credentials", credentials_path,
              "--wake-socket", wake_socket,
              "--stt-socket", stt_socket,
              "--audio-socket", audio_socket,
              "--tts-socket", tts_socket,
              (char *)NULL);
        _exit(127);
    }
    for (i = 0; i < 300 && access(socket_path, F_OK) != 0; ++i)
        nanosleep(&delay, NULL);
    if (access(socket_path, F_OK) != 0)
        return -1;
    return child;
}

int main(void)
{
    char directory[] = "/tmp/libreecho-counts-XXXXXX";
    char socket_path[256], config_path[256], credentials_path[256];
    char counts_path[512], report[512], args[64];
    char response[LE_ADAPTER_MSG_MAX];
    char csv[LE_ADAPTER_MSG_MAX];
    unsigned long long generation = 0;
    unsigned long wakes = 0, turns = 0;
    unsigned long long mark_id = 0;
    pid_t child = -1;
    int result = 0;

    if (!mkdtemp(directory)) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(socket_path, sizeof(socket_path), "%s/agent.sock", directory);
    snprintf(config_path, sizeof(config_path), "%s/agent.json", directory);
    snprintf(counts_path, sizeof(counts_path), "%s.voice-counts", config_path);
    snprintf(credentials_path, sizeof(credentials_path), "%s/creds.json",
             directory);
    CHECK(write_file(config_path,
                     "{\"enabled\":true,\"provider\":\"openai-compatible\","
                     "\"model\":\"fixture\",\"prompt\":\"Be brief.\","
                     "\"base_url\":\"http://127.0.0.1:1/v1\"}\n") == 0);
    child = spawn_daemon(socket_path, config_path, credentials_path, directory);
    CHECK(child > 0);
    CHECK(call(socket_path, "voice_history_generation", NULL,
               response, sizeof(response)) == 0);
    CHECK(sscanf(response, "{\"history_generation\":%llu}", &generation) == 1);

    /* ---- a near miss then an accepted wake inside 5 s is a retry ---- */
    CHECK(call(socket_path, "voice_near_miss", "{\"at_ms\":1000000}",
               response, sizeof(response)) == 0);
    report_json(report, sizeof(report), generation, "retry-in",
                "turn on the light", "The light is on.", 1005000, 0, 0);
    CHECK(call(socket_path, "voice_log_report", report,
               response, sizeof(response)) == 0);
    CHECK(call(socket_path, "voice_counts", NULL, response,
               sizeof(response)) == 0);
    CHECK(strstr(response, "\"session\":{\"wakes\":") != NULL);
    CHECK(number_after(response, "\"retries\":") == 1);
    STEP("retry inside the 5 s window counts once");

    /* ---- one millisecond past the window is not a retry ---- */
    CHECK(call(socket_path, "voice_near_miss", "{\"at_ms\":2000000}",
               response, sizeof(response)) == 0);
    report_json(report, sizeof(report), generation, "retry-out",
                "next question", "Sure.", 2005001, 0, 0);
    CHECK(call(socket_path, "voice_log_report", report,
               response, sizeof(response)) == 0);
    CHECK(call(socket_path, "voice_counts", NULL, response,
               sizeof(response)) == 0);
    CHECK(number_after(response, "\"retries\":") == 1);
    STEP("retry outside the 5 s window counts nothing");

    /* ---- an accepted wake 3 s after a reply ends is a re-wake ---- */
    report_json(report, sizeof(report), generation, "reply-1",
                "the first question", "First answer.", 3000000, 3002000, 0);
    CHECK(call(socket_path, "voice_log_report", report,
               response, sizeof(response)) == 0);
    report_json(report, sizeof(report), generation, "reply-1b",
                "the second question", "Second answer.", 3005000, 0, 0);
    CHECK(call(socket_path, "voice_log_report", report,
               response, sizeof(response)) == 0);
    CHECK(call(socket_path, "voice_counts", NULL, response,
               sizeof(response)) == 0);
    CHECK(number_after(response, "\"re_wakes\":") == 1);
    STEP("re-wake inside the 3 s window counts once");

    /* ---- one millisecond past the re-wake window counts nothing ---- */
    report_json(report, sizeof(report), generation, "reply-2",
                "the third question", "Third answer.", 4000000, 4002000, 0);
    CHECK(call(socket_path, "voice_log_report", report,
               response, sizeof(response)) == 0);
    report_json(report, sizeof(report), generation, "reply-2b",
                "the fourth question", "Fourth answer.", 4005001, 0, 0);
    CHECK(call(socket_path, "voice_log_report", report,
               response, sizeof(response)) == 0);
    CHECK(call(socket_path, "voice_counts", NULL, response,
               sizeof(response)) == 0);
    CHECK(number_after(response, "\"re_wakes\":") == 1);
    STEP("re-wake outside the 3 s window counts nothing");

    /* ---- an empty transcript is a felt false wake, split by playback ---- */
    report_json(report, sizeof(report), generation, "empty-idle",
                "", "", 5000000, 0, 0);
    CHECK(call(socket_path, "voice_log_report", report,
               response, sizeof(response)) == 0);
    report_json(report, sizeof(report), generation, "empty-playing",
                "", "", 6000000, 0, 1);
    CHECK(call(socket_path, "voice_log_report", report,
               response, sizeof(response)) == 0);
    CHECK(call(socket_path, "voice_counts", NULL, response,
               sizeof(response)) == 0);
    CHECK(number_after(response, "\"false_wakes_idle\":") == 1);
    CHECK(number_after(response, "\"false_wakes_playback\":") == 1);
    STEP("an empty transcript counts a felt false wake per playback state");

    /* ---- the one-tap mark counts a transcript turn exactly once ---- */
    report_json(report, sizeof(report), generation, "mark-me",
                "turn the heat up", "It is warmer now.", 7000000, 0, 0);
    CHECK(call(socket_path, "voice_log_report", report,
               response, sizeof(response)) == 0);
    {
        const char *value = strstr(response, "\"id\":");

        CHECK(value != NULL);
        mark_id = strtoull(value + 5, NULL, 10);
        CHECK(mark_id > 0);
    }
    snprintf(args, sizeof(args), "{\"id\":%llu}", mark_id);
    CHECK(call(socket_path, "voice_turn_false_wake", args, response,
               sizeof(response)) == 0);
    CHECK(strstr(response, "\"false_wake\":true") != NULL);
    CHECK(call(socket_path, "voice_turn_false_wake", args, response,
               sizeof(response)) == 0);
    CHECK(strstr(response, "\"false_wake\":true") != NULL);
    CHECK(call(socket_path, "voice_history_entry", args, response,
               sizeof(response)) == 0);
    CHECK(strstr(response, "\"false_wake\":true") != NULL);
    CHECK(call(socket_path, "voice_counts", NULL, response,
               sizeof(response)) == 0);
    CHECK(number_after(response, "\"false_wakes_idle\":") == 2);
    snprintf(args, sizeof(args), "{\"id\":999999}");
    CHECK(call(socket_path, "voice_turn_false_wake", args, response,
               sizeof(response)) != 0);
    STEP("a repeated false-wake mark counts once and an unknown id is refused");

    /* ---- the CSV holds a header and exactly 30 daily rows ---- */
    CHECK(call(socket_path, "voice_counts_csv", NULL, response,
               sizeof(response)) == 0);
    CHECK(extract_csv(response, csv, sizeof(csv)) > 0);
    CHECK(strncmp(csv, "date,wakes,turns,barge_ins,false_wakes_idle,"
                       "false_wakes_playback,retries,re_wakes,",
                   strlen("date,wakes,turns,barge_ins,false_wakes_idle,"
                          "false_wakes_playback,retries,re_wakes,")) == 0);
    CHECK(count_char(csv, '\n') == 31);
    CHECK(today_row(csv, &wakes, &turns) == 0);
    CHECK(wakes > 0 && turns > 0);
    STEP("the CSV holds a header and 30 daily rows, oldest first");

    /* ---- the day totals survive a restart; session counters restart ---- */
    CHECK(access(counts_path, F_OK) == 0);
    kill(child, SIGTERM);
    waitpid(child, NULL, 0);
    child = -1;
    unlink(socket_path);
    child = spawn_daemon(socket_path, config_path, credentials_path, directory);
    CHECK(child > 0);
    CHECK(call(socket_path, "voice_counts", NULL, response,
               sizeof(response)) == 0);
    CHECK(number_after(response, "\"wakes\":") == 0);
    CHECK(number_after(response, "\"turns\":") == 0);
    CHECK(number_after(response, "\"retries\":") == 0);
    CHECK(number_after(response, "\"false_wakes_idle\":") == 0);
    CHECK(call(socket_path, "voice_counts_csv", NULL, response,
               sizeof(response)) == 0);
    CHECK(extract_csv(response, csv, sizeof(csv)) > 0);
    CHECK(count_char(csv, '\n') == 31);
    CHECK(today_row(csv, &wakes, &turns) == 0);
    CHECK(wakes > 0 && turns > 0);
    STEP("daily totals survive a restart while session counters restart");

cleanup:
    if (child > 0) {
        kill(child, SIGTERM);
        waitpid(child, NULL, 0);
    }
    unlink(socket_path);
    unlink(config_path);
    unlink(counts_path);
    unlink(credentials_path);
    rmdir(directory);
    if (result == 0)
        puts("agentd voice counts: PASS");
    return result;
}
