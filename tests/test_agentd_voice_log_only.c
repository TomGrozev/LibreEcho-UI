/*
 * agentd --voice-log-only: the mode Home Assistant runs it in.
 *
 * The daemon must serve the voice-log control socket with no wake, STT, audio
 * or TTS socket present -- esphomed owns those in Home Assistant mode -- record
 * a turn the satellite reports, serve Keep audio, and refuse a local turn
 * instead of half-running one.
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
        fprintf(stderr, "check failed at %s:%d: %s\n", \
                __FILE__, __LINE__, #condition); \
        result = 1; \
        goto cleanup; \
    } \
} while (0)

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

int main(void)
{
    char directory[] = "/tmp/libreecho-vlo-XXXXXX";
    char socket_path[256], config_path[256], credentials_path[256];
    char wake_socket[256], stt_socket[256], audio_socket[256], tts_socket[256];
    char response[LE_ADAPTER_MSG_MAX];
    char report[1024];
    const struct timespec delay = {0, 10 * 1000 * 1000};
    unsigned long long generation = 0;
    pid_t child = -1;
    int result = 0;
    int i;

    if (!mkdtemp(directory)) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(socket_path, sizeof(socket_path), "%s/agent.sock", directory);
    snprintf(config_path, sizeof(config_path), "%s/agent.json", directory);
    snprintf(credentials_path, sizeof(credentials_path), "%s/creds.json",
             directory);
    /* Nothing listens on these: the whole point of the mode. */
    snprintf(wake_socket, sizeof(wake_socket), "%s/wake.sock", directory);
    snprintf(stt_socket, sizeof(stt_socket), "%s/stt.sock", directory);
    snprintf(audio_socket, sizeof(audio_socket), "%s/audio.sock", directory);
    snprintf(tts_socket, sizeof(tts_socket), "%s/tts.sock", directory);
    CHECK(write_file(config_path,
                     "{\"enabled\":true,\"provider\":\"openai-compatible\","
                     "\"model\":\"fixture\",\"prompt\":\"Be brief.\","
                     "\"base_url\":\"http://127.0.0.1:1/v1\"}\n") == 0);
    child = fork();
    CHECK(child >= 0);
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
    CHECK(access(socket_path, F_OK) == 0);
    CHECK(access(wake_socket, F_OK) != 0 && access(stt_socket, F_OK) != 0 &&
          access(audio_socket, F_OK) != 0 && access(tts_socket, F_OK) != 0);

    CHECK(call(socket_path, "status", NULL, response, sizeof(response)) == 0);
    CHECK(strstr(response, "\"voice_log_only\":true") != NULL);

    /* A local turn cannot be spoken here; it must be refused, not queued. */
    CHECK(call(socket_path, "respond", "{\"text\":\"Say hello.\"}",
               response, sizeof(response)) != 0);
    CHECK(strstr(response, "voice log only") != NULL);

    CHECK(call(socket_path, "voice_log_settings", NULL,
               response, sizeof(response)) == 0);
    CHECK(strstr(response, "\"keep_audio\":false") != NULL);
    CHECK(call(socket_path, "voice_log_settings", "{\"keep_audio\":true}",
               response, sizeof(response)) == 0);
    CHECK(strstr(response, "\"keep_audio\":true") != NULL);

    CHECK(call(socket_path, "voice_history_generation", NULL,
               response, sizeof(response)) == 0);
    CHECK(sscanf(response, "{\"history_generation\":%llu}", &generation) == 1);

    /* The report as esphomed sends it for a clean turn: every value it has
       not got is null, including the text fields. */
    snprintf(report, sizeof(report),
             "{\"generation\":%llu,\"ha_conversation\":\"conversation-1\","
             "\"continued\":0,\"status\":\"completed\","
             "\"transcript\":\"turn on the kitchen light\","
             "\"response\":\"The kitchen light is on.\","
             "\"steps\":{\"wake_ms\":null,\"capture_start_ms\":null,"
             "\"speech_start_ms\":null,\"end_of_speech_ms\":null,"
             "\"transcript_ms\":null,\"assistant_start_ms\":null,"
             "\"assistant_end_ms\":null,\"first_reply_audio_ms\":null,"
             "\"end_of_playback_ms\":null},\"wake_word\":null,"
             "\"wake_score\":null,\"wake_cutoff\":null,"
             "\"playback_active\":0,\"pre_roll_ms\":null,"
             "\"continue_conversation\":0,\"streamed_reply\":0,"
             "\"ha_error_code\":null}", generation);
    CHECK(call(socket_path, "voice_log_report", report,
               response, sizeof(response)) == 0);
    CHECK(strstr(response, "\"id\":") != NULL);
    /* The entry carries the Home Assistant side of the turn; every reading
       the report did not carry stays null, never 0. */
    {
        const char *value = strstr(response, "\"id\":");
        unsigned long long id;
        char entry_args[64];

        CHECK(value != NULL);
        id = strtoull(value + 5, NULL, 10);
        CHECK(id > 0);
        snprintf(entry_args, sizeof(entry_args), "{\"id\":%llu}", id);
        CHECK(call(socket_path, "voice_history_entry", entry_args,
                   response, sizeof(response)) == 0);
        CHECK(strstr(response, "\"path\":\"home_assistant\"") != NULL);
        CHECK(strstr(response,
                     "\"steps\":{\"wake_ms\":null,"
                     "\"capture_start_ms\":null,\"speech_start_ms\":null,"
                     "\"end_of_speech_ms\":null,\"transcript_ms\":null,"
                     "\"assistant_start_ms\":null,\"assistant_end_ms\":null,"
                     "\"first_reply_audio_ms\":null,"
                     "\"end_of_playback_ms\":null}") != NULL);
        CHECK(strstr(response,
                     "\"wake\":{\"word\":null,\"score\":null,"
                     "\"cutoff\":null,\"playback_active\":false,"
                     "\"pre_roll_ms\":null}") != NULL);
        CHECK(strstr(
            response,
            "\"home_assistant\":{\"conversation_id\":\"conversation-1\","
            "\"continue_conversation\":false,\"streamed_reply\":false,"
            "\"error_code\":null}") != NULL);
    }

    CHECK(call(socket_path, "voice_history", NULL,
               response, sizeof(response)) == 0);
    CHECK(strstr(response, "\"total\":1") != NULL);
    CHECK(strstr(response, "\"path\":\"home_assistant\"") != NULL);

    CHECK(call(socket_path, "voice_history_clear", NULL,
               response, sizeof(response)) == 0);

cleanup:
    if (child > 0) {
        kill(child, SIGTERM);
        waitpid(child, NULL, 0);
    }
    unlink(socket_path);
    unlink(config_path);
    unlink(credentials_path);
    rmdir(directory);
    if (result == 0)
        puts("agentd voice-log-only: PASS");
    return result;
}
