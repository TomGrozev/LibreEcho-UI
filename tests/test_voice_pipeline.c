#define _POSIX_C_SOURCE 200809L

#include "adapter/voice_pipeline.h"
#include "adapter/voice_turn_audio.h"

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
    int audio_called;
    size_t audio_samples;
    uint64_t audio_wake_ms;
    int audio_truncated;
};

static void turn_audio(void *context, const struct le_voice_turn_audio *audio,
                       uint64_t wake_ms)
{
    struct result_state *state = context;

    pthread_mutex_lock(&state->mutex);
    ++state->audio_called;
    state->audio_samples = le_voice_turn_audio_count(audio);
    state->audio_truncated = le_voice_turn_audio_truncated(audio);
    state->audio_wake_ms = wake_ms;
    pthread_mutex_unlock(&state->mutex);
}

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
    /* Keep audio on: every finished turn must hand its captured audio to the
       registered sink; the callback must run on the capture thread. */
    le_voice_pipeline_set_turn_audio_callback(pipeline, turn_audio, &state);
    le_voice_pipeline_set_keep_audio(pipeline, 1);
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
    /* Turn audio is reported when the recognition stream closes, which can
       trail the transcript callback, so wait for both sinks. */
    for (attempt = 0; attempt < 500; ++attempt) {
        int audio_called;

        pthread_mutex_lock(&state.mutex);
        audio_called = state.audio_called;
        pthread_mutex_unlock(&state.mutex);
        if (audio_called >= 2)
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
        float first_cutoff;
        int first_score_reported;
        int first_cutoff_reported;
        int follow_up_score_reported;
        int follow_up_cutoff_reported;
        float follow_up_cutoff;
        float first_vad;
        int first_playback;
        char first_model[LE_VOICE_WAKE_MODEL_MAX];
        int first_begin;

        pthread_mutex_lock(&state.mutex);
        called = state.called;
        begin_wake = state.begin_wake;
        begin_called = state.begin_called;
        first_score = state.first_turn.wake.score;
        first_score_reported = state.first_turn.wake.score_reported;
        first_cutoff = state.first_turn.wake.cutoff;
        first_cutoff_reported = state.first_turn.wake.cutoff_reported;
        follow_up_score_reported = state.turn.wake.score_reported;
        follow_up_cutoff_reported = state.turn.wake.cutoff_reported;
        follow_up_cutoff = state.turn.wake.cutoff;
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
        /* The wake event carries its score and the cutoff in force: both are
           parsed and marked reported on the hook and on the turn. */
        CHECK(begin_wake.score_reported == 1);
        CHECK(begin_wake.cutoff_reported == 1);
        CHECK(begin_wake.cutoff > 0.61f && begin_wake.cutoff < 0.63f);
        CHECK(first_score_reported == 1);
        CHECK(first_cutoff_reported == 1);
        CHECK(first_cutoff > 0.61f && first_cutoff < 0.63f);
        /* A follow-up turn begins without a wake event, so nothing invented
           is reported: the record keeps it null rather than 0. */
        CHECK(!follow_up_score_reported);
        CHECK(!follow_up_cutoff_reported);
        CHECK(follow_up_cutoff == 0.0f);
        CHECK(first_score > 0.79f && first_score < 0.81f);
        CHECK(first_vad > 0.99f);
        CHECK(first_playback == 0);
        CHECK(!strcmp(first_model, "mock"));
        CHECK(first_begin);
        CHECK(state.turn.endpoint_ms >= state.turn.begin_ms);
        /* Both turns (wake and follow-up) reported captured audio; the turn
           records carry the follow-up flag. */
        CHECK(state.audio_called >= 2);
        CHECK(state.audio_samples > 0);
        CHECK(!state.audio_truncated);
    }
    le_voice_pipeline_get_metrics(pipeline, &metrics);
    CHECK(metrics.wake_events == 1);
    CHECK(metrics.follow_up_listens == 1);
    CHECK(metrics.completed_transcripts == 2);
    CHECK(metrics.last_stt_audio_ms >= 200);
    /* The capture ring is bounded: an oversized append keeps the newest
       samples and flags the truncation instead of growing memory. */
    {
        struct le_voice_turn_audio ring;
        int16_t block[400];
        int16_t snapshot[320];
        size_t i;
        size_t copied;

        le_voice_turn_audio_init(&ring);
        CHECK(le_voice_turn_audio_reserve(&ring, 320) == 320);
        for (i = 0; i < 400; ++i)
            block[i] = (int16_t)i;
        CHECK(le_voice_turn_audio_append(&ring, block, 400) == 320);
        CHECK(le_voice_turn_audio_truncated(&ring) == 1);
        CHECK(le_voice_turn_audio_count(&ring) == 320);
        copied = le_voice_turn_audio_snapshot(&ring, snapshot, 320);
        CHECK(copied == 320);
        CHECK(snapshot[0] == 80 && snapshot[319] == 399);
        le_voice_turn_audio_release(&ring);
    }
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
