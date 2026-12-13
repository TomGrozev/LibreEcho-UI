#ifndef LIBREECHO_VOICE_PIPELINE_H
#define LIBREECHO_VOICE_PIPELINE_H

#include <stdint.h>

#include "voice_history.h"

struct le_voice_pipeline;

#define LE_VOICE_WAKE_MODEL_MAX 48U
/* The first-stage wake that opened a turn, carried to the turn-begin hook and
 * then to the pipeline's transcript/outcome callbacks. */
struct le_voice_wake {
    uint64_t detection_sample;
    /* Monotonic clock at the moment the capture worker accepted the wake.
       Steps the voice log records are measured from here. */
    uint64_t detected_ms;
    float score;
    int score_reported;
    float cutoff;              /* the cutoff in force after sensitivity */
    int cutoff_reported;
    float vad_score;
    int playback_active;
    char model[LE_VOICE_WAKE_MODEL_MAX];
};

struct le_voice_pipeline_turn {
    uint64_t detection_sample;
    struct le_voice_wake wake;
    /* Monotonic ms at the wake that opened this turn, and at its end of
       speech (transcript arrival minus recogniser processing). */
    uint64_t begin_ms;
    uint64_t endpoint_ms;
    uint64_t transcript_received_ms;
    uint64_t stt_audio_ms;
    uint64_t stt_processing_ms;
    uint64_t stt_total_ms;
    int endpoint;
    int follow_up;
    /* Set only when whisper detection is enabled and the request audio
       classified as whispered (see voice_whisper.h). */
    int whispered;
};

struct le_voice_pipeline_metrics {
    int running;
    int wake_connected;
    int audio_connected;
    int recognizing;
    int dispatching;
    int follow_up_pending;
    /* A wake-free "stop" window is requested / currently open. */
    int stop_listen_requested;
    int stop_listening;
    unsigned long wake_events;
    unsigned long follow_up_listens;
    unsigned long completed_transcripts;
    unsigned long dropped_turns;
    /* Turns that ended without a transcript, by terminal class. */
    unsigned long stt_failures;
    unsigned long cancellations;
    unsigned long timeouts;
    uint64_t last_stt_audio_ms;
    uint64_t last_stt_processing_ms;
    uint64_t last_stt_total_ms;
    /* Wake-free stop windows opened, and how many heard a stop. */
    unsigned long stop_windows;
    unsigned long stops_heard;
    int noise_suppression;
};

/*
 * Reported for a turn that ends before a usable transcript exists (or without
 * one at all): a speech recognition failure, a superseded/cancelled wake, or a
 * recognition that exceeded its bounded deadline. The canonical transcript
 * callback reports turns that reach the assistant; this callback exists so
 * those earlier failures do not simply disappear.
 */
struct le_voice_pipeline_outcome {
    int status;
    int follow_up;
    uint64_t detection_sample;
    /* The wake that opened the failed turn, so a failure is logged with the
       same kind and first-stage scores as a completed turn. */
    struct le_voice_wake wake;
    uint64_t stt_audio_ms;
    uint64_t stt_processing_ms;
    uint64_t stt_total_ms;
};

typedef void (*le_voice_pipeline_transcript_fn)(
    void *context, const char *text,
    const struct le_voice_pipeline_turn *turn);

typedef void (*le_voice_pipeline_outcome_fn)(
    void *context, const struct le_voice_pipeline_outcome *outcome);

/*
 * Reported once when a turn's recognition begins, before any terminal callback
 * for that turn (transcript or outcome). The embedder snapshots per-turn
 * context here -- the private voice-history generation in particular -- so it
 * stays stable even if the owner clears the history while the turn is still
 * in flight. Without this a clear during recognition is only observed when the
 * delayed terminal event arrives, and a cleared in-flight turn reappears.
 */
typedef void (*le_voice_pipeline_turn_begin_fn)(
    void *context, const struct le_voice_wake *wake);

struct le_voice_turn_audio;

/* Reports the captured audio of a finished turn when Keep audio is on. The
 * audio covers the pre-wake window through the end of the command; wake_ms is
 * the wake that opened the turn. The pointer is only valid for the duration of
 * the callback. */
typedef void (*le_voice_pipeline_turn_audio_fn)(
    void *context, const struct le_voice_turn_audio *audio, uint64_t wake_ms);

/* A wake attempt waked published on its wake stream that reached the near-miss
 * floor with speech present but stayed under the accept cutoff. It is not a
 * turn and never starts one; the voice log counts a retry from it. */
struct le_voice_pipeline_near_miss {
    uint64_t detected_ms;
    int playback_active;
};

typedef void (*le_voice_pipeline_near_miss_fn)(
    void *context, const struct le_voice_pipeline_near_miss *miss);

struct le_voice_pipeline *le_voice_pipeline_start(
    const char *wake_socket, const char *stt_socket,
    le_voice_pipeline_transcript_fn transcript, void *context);

/* Register the pre-transcript failure sink. Safe to call before any wake;
 * NULL disables reporting. */
void le_voice_pipeline_set_outcome_callback(
    struct le_voice_pipeline *pipeline,
    le_voice_pipeline_outcome_fn outcome, void *context);

/* Register the turn-begin hook. Safe to call before any wake; NULL disables
 * it. It is invoked once per turn attempt, before recognition can fail. */
void le_voice_pipeline_set_turn_begin_callback(
    struct le_voice_pipeline *pipeline,
    le_voice_pipeline_turn_begin_fn turn_begin, void *context);

/*
 * Stop without the wake word. While the embedder holds stop listening on (a
 * timer or alarm is ringing, a reply is playing), the pipeline keeps a short,
 * wake-free recognition open. Its final transcript is never a turn: it goes
 * only to the stop callback, which returns 1 when the text was a stop command
 * it acted on and 0 to discard it. Nothing else is kept. A wake word, or a
 * requested follow-up, closes the window at once and takes the recogniser.
 * The callback runs on the capture thread and must not block.
 */
typedef int (*le_voice_pipeline_stop_fn)(void *context, const char *text);

void le_voice_pipeline_set_stop_callback(
    struct le_voice_pipeline *pipeline,
    le_voice_pipeline_stop_fn stop, void *context);

void le_voice_pipeline_set_stop_listen(
    struct le_voice_pipeline *pipeline, int active);

/* Run the noise suppressor (voice_ns.h) on the audio sent to speech
 * recognition. Off by default; safe to call at any time. */
void le_voice_pipeline_set_noise_suppression(
    struct le_voice_pipeline *pipeline, int enabled);

/* Keep the audio of each turn. Off by default and allocation-free until
 * enabled; the capture buffer is released only when the pipeline stops.
 * Enabling after a turn started applies to the next turn. */
void le_voice_pipeline_set_keep_audio(
    struct le_voice_pipeline *pipeline, int enabled);

/* Register the finished-turn audio sink. Safe before any wake; NULL disables
 * reporting. */
void le_voice_pipeline_set_turn_audio_callback(
    struct le_voice_pipeline *pipeline,
    le_voice_pipeline_turn_audio_fn callback, void *context);

/* Register the near-miss sink. Safe before any wake; NULL disables reporting.
 * The hook runs on the capture worker outside the pipeline mutex. */
void le_voice_pipeline_set_near_miss_callback(
    struct le_voice_pipeline *pipeline,
    le_voice_pipeline_near_miss_fn callback, void *context);

/* Enable or disable per-turn whisper classification. Off by default; the
 * classification runs on the capture worker over the request audio. */
void le_voice_pipeline_set_whisper_detection(
    struct le_voice_pipeline *pipeline, int enabled);

int le_voice_pipeline_request_follow_up(
    struct le_voice_pipeline *pipeline);

void le_voice_pipeline_get_metrics(
    struct le_voice_pipeline *pipeline,
    struct le_voice_pipeline_metrics *metrics);

void le_voice_pipeline_stop(struct le_voice_pipeline *pipeline);

#endif
