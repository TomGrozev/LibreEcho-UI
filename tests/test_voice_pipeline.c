#define _POSIX_C_SOURCE 200809L

#include "adapter/voice_pipeline.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

struct result_state {
    pthread_mutex_t mutex;
    struct le_voice_pipeline *pipeline;
    char text[4096];
    struct le_voice_pipeline_turn first_turn;
    struct le_voice_pipeline_turn turn;
    struct le_voice_wake begin_wake;
    int begin_called;
    int called;
    int follow_up_result;
};

static void turn_begin(void *context, const struct le_voice_wake *wake)
{
    struct result_state *state = context;

    pthread_mutex_lock(&state->mutex);
    if (!state->begin_called)
        state->begin_wake = *wake;
    ++state->begin_called;
    pthread_mutex_unlock(&state->mutex);
}

static void transcript(void *context, const char *text,
                       const struct le_voice_pipeline_turn *turn)
{
    struct result_state *state = context;

    pthread_mutex_lock(&state->mutex);
    snprintf(state->text, sizeof(state->text), "%s", text);
    if (!state->called)
        state->first_turn = *turn;
    state->turn = *turn;
    ++state->called;
    if (state->called == 1 && state->pipeline)
        state->follow_up_result =
            le_voice_pipeline_request_follow_up(state->pipeline);
    pthread_mutex_unlock(&state->mutex);
}

int main(void)
{
    char directory[] = "/tmp/libreecho-voice-pipeline-XXXXXX";
    char wake_socket[256];
    char stt_socket[256];
    struct le_voice_pipeline *pipeline = NULL;
    struct le_voice_pipeline_metrics metrics;
    struct result_state state;
    struct timespec delay = {0, 10000000L};
    pid_t stt_child = -1;
    pid_t source_child = -1;
    size_t attempt;
    int result = 0;

    memset(&state, 0, sizeof(state));
    signal(SIGPIPE, SIG_IGN);
    CHECK(setenv("LIBREECHO_STTD_FRAGMENT_TRANSCRIPT", "1", 1) == 0);
    CHECK(pthread_mutex_init(&state.mutex, NULL) == 0);
    CHECK(mkdtemp(directory) != NULL);
    snprintf(wake_socket, sizeof(wake_socket),
             "%s/wake.sock", directory);
    snprintf(stt_socket, sizeof(stt_socket),
             "%s/stt.sock", directory);
    stt_child = fork();
    CHECK(stt_child >= 0);
    if (stt_child == 0) {
        execl("./build/libreecho-sttd", "./build/libreecho-sttd",
              "--socket", stt_socket, "--model-dir", "mock",
              "--threads", "2", (char *)NULL);
        _exit(127);
    }
    for (attempt = 0;
         attempt < 300 && access(stt_socket, F_OK) != 0;
         ++attempt)
        nanosleep(&delay, NULL);
    CHECK(access(stt_socket, F_OK) == 0);
    source_child = fork();
    CHECK(source_child >= 0);
    if (source_child == 0) {
        execl("./build/mock-voice-source",
              "./build/mock-voice-source",
              wake_socket, (char *)NULL);
        _exit(127);
    }
    pipeline = le_voice_pipeline_start(
        wake_socket, stt_socket, transcript, &state);
    CHECK(pipeline != NULL);
    le_voice_pipeline_set_turn_begin_callback(pipeline, turn_begin, &state);
    /* Whisper detection is opt-in. Enabled here, the capture worker must
       still deliver the turns; the mock request is voiced, so no turn may be
       flagged whispered. */
    le_voice_pipeline_set_whisper_detection(pipeline, 1);
    pthread_mutex_lock(&state.mutex);
    state.pipeline = pipeline;
    pthread_mutex_unlock(&state.mutex);
    for (attempt = 0; attempt < 500; ++attempt) {
        int called;

        pthread_mutex_lock(&state.mutex);
        called = state.called;
        pthread_mutex_unlock(&state.mutex);
        if (called >= 2)
            break;
        nanosleep(&delay, NULL);
    }
    {
        int called;
        int endpoint;
        int whispered;
        int first_whispered;
        uint64_t first_detection_sample;
        uint64_t follow_up_detection_sample;
        int follow_up_result;
        int first_follow_up;
        int second_follow_up;
        char text[sizeof(state.text)];
        struct le_voice_wake begin_wake;
        int begin_called;
        float first_score;
        float first_vad;
        int first_playback;
        char first_model[LE_VOICE_WAKE_MODEL_MAX];
        int first_begin;

        pthread_mutex_lock(&state.mutex);
        called = state.called;
        begin_wake = state.begin_wake;
        begin_called = state.begin_called;
        first_score = state.first_turn.wake.score;
        first_vad = state.first_turn.wake.vad_score;
        first_playback = state.first_turn.wake.playback_active;
        snprintf(first_model, sizeof(first_model), "%s",
                 state.first_turn.wake.model);
        first_begin = state.first_turn.begin_ms != 0;
        endpoint = state.turn.endpoint;
        whispered = state.turn.whispered;
        first_whispered = state.first_turn.whispered;
        first_detection_sample = state.first_turn.detection_sample;
        follow_up_detection_sample = state.turn.detection_sample;
        follow_up_result = state.follow_up_result;
        first_follow_up = state.first_turn.follow_up;
        second_follow_up = state.turn.follow_up;
        snprintf(text, sizeof(text), "%s", state.text);
        pthread_mutex_unlock(&state.mutex);
        CHECK(called == 2);
        CHECK(follow_up_result == 0);
        CHECK(!strcmp(text, "mock transcription"));
        CHECK(first_detection_sample == 640);
        CHECK(follow_up_detection_sample > first_detection_sample);
        CHECK(!first_follow_up);
        CHECK(second_follow_up);
        CHECK(endpoint);
        CHECK(!whispered);
        CHECK(!first_whispered);
        /* The wake that opened the turn reaches the hook and the turn. */
        CHECK(begin_called >= 1);
        CHECK(begin_wake.score > 0.79f && begin_wake.score < 0.81f);
        CHECK(begin_wake.vad_score > 0.99f);
        CHECK(begin_wake.playback_active == 0);
        CHECK(!strcmp(begin_wake.model, "mock"));
        CHECK(first_score > 0.79f && first_score < 0.81f);
        CHECK(first_vad > 0.99f);
        CHECK(first_playback == 0);
        CHECK(!strcmp(first_model, "mock"));
        CHECK(first_begin);
        CHECK(state.turn.endpoint_ms >= state.turn.begin_ms);
    }
    le_voice_pipeline_get_metrics(pipeline, &metrics);
    CHECK(metrics.wake_events == 1);
    CHECK(metrics.follow_up_listens == 1);
    CHECK(metrics.completed_transcripts == 2);
    CHECK(metrics.last_stt_audio_ms >= 200);
    puts("voice pipeline: indexed wake audio to streaming STT: ok");

cleanup:
    if (pipeline)
        le_voice_pipeline_stop(pipeline);
    if (source_child > 0) {
        kill(source_child, SIGTERM);
        waitpid(source_child, NULL, 0);
    }
    if (stt_child > 0) {
        kill(stt_child, SIGTERM);
        waitpid(stt_child, NULL, 0);
    }
    unlink(wake_socket);
    unlink(stt_socket);
    rmdir(directory);
    pthread_mutex_destroy(&state.mutex);
    return result;
}
