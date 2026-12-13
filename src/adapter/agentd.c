#define _POSIX_C_SOURCE 200809L

#include "adapter.h"
#include "spoken_time.h"
#include "llm_http.h"
#include "llm_provider.h"
#include "llm_store.h"
#include "voice_pipeline.h"
#include "voice_history.h"
#include "voice_counts.h"
#include "voice_turn_audio.h"
#include "voice_playback.h"
#include "voice_whisper.h"
#include "timer_intent.h"
#include "timer_schedule.h"
#include "stop_intent.h"
#include "voice_reply.h"
#include "../config_store.h"
#include "../json.h"
#include "../log.h"
#include "../timezone.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <semaphore.h>
#include <time.h>
#include <unistd.h>


/* Twelve records fit the bounded adapter response with worst-case timestamps. */
#define LE_AGENT_TURN_HISTORY 12
#define LE_AGENT_CLIENT_WORKERS 4

#define DEFAULT_AGENT_SOCKET LE_ADAPTER_AGENT_SOCK
#define DEFAULT_AGENT_CONFIG "/data/libreecho/config/agent.json"
#define DEFAULT_AGENT_CREDENTIALS \
    "/data/libreecho/secrets/openai-codex.json"
#define DEFAULT_CURL "/usr/local/libexec/libreecho-curl"
#define DEFAULT_MODEL "gpt-5.4"
#define DEFAULT_AUDIO_SOCKET LE_ADAPTER_AUDIO_SOCK
#define DEFAULT_RADIO_SOCKET LE_ADAPTER_RADIO_SOCK
#define DEFAULT_MEDIA_STATUS "/run/libreecho-audio/status.json"
/* Owned by libreecho-web; agentd only reads the optional "room" from it. */
#define DEFAULT_WEB_CONFIG "/data/libreecho/config/web-config.json"
#define DEFAULT_TIMER_SOCKET "/run/libreecho/timer.sock"
#define DEFAULT_TTS_SOCKET LE_ADAPTER_TTS_SOCK
#define DEFAULT_WAKE_SOCKET LE_ADAPTER_WAKEWORD_SOCK
#define DEFAULT_STT_SOCKET LE_ADAPTER_STT_SOCK
#define DEFAULT_TTS_FIRST_PCM_FILE "/run/libreecho/tts-first-pcm"
#define FOLLOW_UP_PLAYBACK_WAIT_MS 60000U
#define FOLLOW_UP_MAX_DEPTH 2U
/* HA conversation ids remembered for follow-up grouping. */
#define HA_CONVERSATIONS 4U
/* How often the stop watcher re-reads whether something is ringing or a
   reply is playing, and so whether a wake-free stop window should be open. */
#define STOP_WATCH_INTERVAL_MS 300U
/* How long a check that sttd is the on-device recogniser stays trusted, and
   how soon a failed check (sttd busy with a turn, or absent) is retried. */
#define STOP_ENGINE_RECHECK_MS 30000U
#define STOP_ENGINE_RETRY_MS 3000U
/* timerd answers status between ring cues, and a cue waits up to a second
   for audiod, so a shorter timeout misses a ringing timer entirely. */
#define STOP_TIMER_STATUS_TIMEOUT_MS 1500

enum auth_state {
    AUTH_SIGNED_OUT,
    AUTH_WAITING,
    AUTH_SIGNED_IN,
    AUTH_ERROR
};

struct agent_config {
    int enabled;
    char provider[64];
    char model[96];
    char prompt[2048];
    /*
     * Where the device is.  Without this the assistant has no way to
     * resolve "outside" and correctly refuses to answer weather questions;
     * it is stored here rather than in web-config.json because agentd is
     * the only consumer and already owns a persisted config.
     */
    char home_location[96];
    char latitude[16];
    char longitude[16];
    char weather_provider[24];
    /*
     * The clock the device speaks in, "12" or "24". Stored here with the other
     * spoken-output settings because agentd is what says the time out loud.
     */
    char clock_format[4];
    /*
     * Stop without the wake word: while a timer or alarm rings or a reply is
     * playing, a bare "stop" ends it. Off until the owner turns it on, because
     * it transcribes room audio (on the device, discarded unless it is a stop)
     * without the wake word having been said.
     */
    int stop_without_wake;
    /*
     * Keep audio for the voice log: the opt-in debug setting that keeps the
     * audio of a turn from the pre-wake window to the end of the command in
     * RAM only. Off by default; enabling allocates the capture ring once.
     */
    int keep_audio;
};

struct agent_state {
    const struct le_llm_provider *provider;
    struct le_llm_auth_session auth;
    struct le_llm_credentials credentials;
    struct agent_config config;
    /*
     * --voice-log-only: serve the voice-log control socket without the local
     * turn path. Home Assistant mode runs agentd this way so esphomed keeps
     * the wake, microphone and playback sockets, and the voice log still has
     * one owner for both modes.
     */
    int voice_log_only;
    enum auth_state auth_state;
    char auth_error[256];
    char socket_path[256];
    char config_path[384];
    char history_generation_path[384];
  char voice_counts_path[384];
    unsigned long long history_generation;
    char weather_text[160];
    time_t weather_fetched;
    char credentials_path[384];
    char curl_path[384];
    char audio_socket[256];
    char tts_socket[256];
    char timer_socket[256];
    char radio_socket[256];
    char media_status[256];
    char web_config_path[384];
    char wake_socket[256];
    char stt_socket[256];
    char tts_first_pcm_file[384];
    time_t next_auth_poll;
    unsigned int poll_minimum;
    struct le_voice_playback playback;
    struct le_voice_pipeline *voice_pipeline;
    pthread_mutex_t control_mutex;
    pthread_mutex_t metrics_mutex;
    uint64_t turn_started_ms;
    uint64_t first_text_ms;
    uint64_t first_announce_ms;
    uint64_t first_pcm_ms;
    /*
     * Per-turn timings, kept here rather than in the browser.
     *
     * The simulation page used to hold this in localStorage, which is scoped
     * per origin -- and this device takes a new DHCP lease on most boots
     * because the Wi-Fi driver generates a fresh MAC, so every reboot moved
     * the UI to a new origin and the history started empty. It also recorded
     * what the browser observed across a network hop rather than what the
     * device measured. These are the numbers agentd already computes.
     */
    struct turn_record {
        uint64_t at_ms;
        uint64_t stt_audio_ms, stt_processing_ms, stt_total_ms;
        uint64_t first_text_ms, first_announce_ms, first_pcm_ms;
        char request_id[64];
        int follow_up;
    } turn_history[LE_AGENT_TURN_HISTORY];
    unsigned turn_history_next, turn_history_count;
    /*
     * Canonical private voice-turn history: the ten most recent turns with the
     * recognised transcript and the final human-facing reply. RAM only; the
     * transcript text is never written through the persisted latency history
     * above. Guarded by metrics_mutex.
     */
    struct le_voice_history voice_history;
  /*
   * Voice-log counts: counters since boot and the newest 30 local days,
   * persisted as numbers only. Guarded by metrics_mutex like the history,
   * because the counts unit is not thread-safe.
   */
  struct le_voice_counts voice_counts;
  int voice_counts_warned; /* one WARN per failing write, not per turn */
    unsigned long long turn_history_generation;   /* captured at turn start */
    uint64_t turn_history_id;                     /* current record id, 0 none */
    /*
     * The wake that opened the in-flight local turn, kept from the turn-begin
     * hook so the record carries the same kind and first-stage scores as the
     * wake that caused it. Also keeps the monotonic wake time the positive
     * steps are measured from. Guarded by metrics_mutex.
     */
    struct le_voice_wake turn_wake;
    uint64_t turn_wake_ms;
    int turn_wake_valid;
  /* The turn-begin hook counted this turn's wake.  A wake the pipeline drops
   * because it is busy never reaches that hook, so its outcome counts the wake
   * instead; the flag keeps the two from counting one wake twice. */
  int turn_wake_counted;
    /* An end-of-playback step measured before the turn's record was stored;
     * record_voice_turn() puts it in the record instead. */
    uint64_t turn_end_of_playback_ms;
    int turn_playback_end_recorded;
    /* Absolute monotonic stamps around the assistant request, measured from
     * the wake when the turn's record is stored. */
    uint64_t turn_assistant_start_ms;
    uint64_t turn_assistant_end_ms;
    /* Group a wake and its follow-ups into one conversation.  The build
       advances turn_index per turn and reuses the id for a follow-up. */
    uint64_t current_conversation_id;
    uint32_t current_turn_index;
    /* Home Assistant turns are grouped by the conversation id esphomed
       reports. Four entries cover a wake and its follow-ups; the next
       allocation overwrites the oldest. */
    struct {
        char ha[64];
        uint64_t id;
        uint32_t next_index;
    } ha_conversations[HA_CONVERSATIONS];
    unsigned ha_conversation_next;
    int turn_tts_failed;
    unsigned long latency_violations;
    char turn_request_id[64];
    unsigned long completed_turns;
    char previous_voice_user[768];
    char previous_voice_reply[1536];
    unsigned int follow_up_depth;
    int follow_up_armed;
    /* Stop without the wake word. The capture thread posts a heard stop here
       and the watcher thread acts on it, so no adapter call blocks capture. */
    pthread_t stop_thread;
    pthread_mutex_t stop_mutex;
    pthread_cond_t stop_ready;
    int stop_thread_started;
    int stop_thread_exit;
    int stop_pending;
    char stop_text[128];
    int stop_engine_on_device;
    uint64_t stop_engine_checked_ms;
    /*
     * The audio of the turn that just closed, held until its record id exists.
     * The pipeline callback runs on the capture thread and can beat the
     * dispatch thread that stores the record, so the samples are copied into
     * this fixed buffer and written when either side learns the other.
     * Allocated once when Keep audio is enabled, never per turn.
     */
    pthread_mutex_t turn_audio_mutex;
    int16_t *pending_turn_audio;
    size_t pending_turn_audio_samples;
    uint64_t pending_turn_audio_wake_ms;
    uint64_t pending_turn_audio_record_id;
    uint64_t pending_turn_audio_record_wake_ms;
};

static volatile sig_atomic_t running = 1;

static void stop_handler(int signal_number)
{
    (void)signal_number;
    running = 0;
}

static uint64_t monotonic_milliseconds(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return 0;
    return (uint64_t)now.tv_sec * 1000ULL +
           (uint64_t)now.tv_nsec / 1000000ULL;
}

static uint64_t wall_clock_milliseconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) < 0)
        return 0;
    return (uint64_t)now.tv_sec * 1000ULL +
           (uint64_t)now.tv_nsec / 1000000ULL;
}

/* Local calendar date, "YYYY-MM-DD".  The counts store buckets by local day. */
static void voice_counts_today(char *out, size_t size) {
  struct tm stamp;
  time_t now = time(NULL);

  out[0] = '\0';
  if (size < LE_VOICE_COUNTS_DATE_MAX || !localtime_r(&now, &stamp) ||
      strftime(out, size, "%Y-%m-%d", &stamp) == 0)
    snprintf(out, size, "1970-01-01");
}

/* Persist the day buckets after every mutation.  Called with metrics_mutex
 * held; a write failure is logged once per change and never breaks the turn. */
static void save_voice_counts(struct agent_state *state) {
  if (le_voice_counts_save(&state->voice_counts, state->voice_counts_path) ==
      0) {
    state->voice_counts_warned = 0;
    return;
  }
  if (!state->voice_counts_warned) {
    state->voice_counts_warned = 1;
    le_log_warn("agentd: voice counts could not be persisted");
  }
}

/* Wake-to-transcript and wake-to-reply latencies of a stored record, per
 * path.  An empty step was never measured, so it is not a sample. */
static void
note_voice_counts_latencies(struct agent_state *state, const char *today,
                            const struct le_voice_turn_record *record) {
  int path = record->path == LE_VOICE_PATH_HOME_ASSISTANT
                 ? LE_VOICE_COUNTS_HOME_ASSISTANT
                 : LE_VOICE_COUNTS_LOCAL;

  if (record->steps.transcript_ms != LE_VOICE_STEP_EMPTY &&
      record->steps.transcript_ms >= 0)
    le_voice_counts_latency(&state->voice_counts, today, path,
                            LE_VOICE_COUNTS_WAKE_TO_TRANSCRIPT,
                            (uint32_t)record->steps.transcript_ms);
  if (record->steps.first_reply_audio_ms != LE_VOICE_STEP_EMPTY &&
      record->steps.first_reply_audio_ms >= 0)
    le_voice_counts_latency(&state->voice_counts, today, path,
                            LE_VOICE_COUNTS_WAKE_TO_REPLY_AUDIO,
                            (uint32_t)record->steps.first_reply_audio_ms);
}

/* Count one stored record: the turn, its felt false wake and its latencies.
 * The store marks exactly the turns a wake opened with no transcript, so the
 * counters and the record cannot disagree about what a false wake is.
 * Metrics-mutex held. */
static void
note_voice_counts_record(struct agent_state *state,
                         const struct le_voice_turn_record *record) {
  char today[LE_VOICE_COUNTS_DATE_MAX];

  voice_counts_today(today, sizeof(today));
  le_voice_counts_turn(&state->voice_counts, today, !record->false_wake,
                       record->wake.playback_active);
  note_voice_counts_latencies(state, today, record);
  save_voice_counts(state);
}

static int write_all(int fd, const void *buffer, size_t size)
{
    const unsigned char *position = buffer;

    while (size) {
        ssize_t count = write(fd, position, size);

        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return -1;
        position += count;
        size -= (size_t)count;
    }
    return 0;
}

static int read_line(int fd, char *buffer, size_t size)
{
    size_t used = 0;

    while (used + 1 < size) {
        ssize_t count = read(fd, buffer + used, 1);

        if (count < 0 && errno == EINTR)
            continue;
        if (count != 1)
            return -1;
        if (buffer[used++] == '\n') {
            buffer[used - 1] = '\0';
            return 0;
        }
    }
    return -1;
}

static int respond(int fd, unsigned long id, int ok, const char *payload)
{
    char response[LE_ADAPTER_MSG_MAX];
    int length = ok
        ? le_adapter_respond_ok(response, sizeof(response), id, payload)
        : le_adapter_respond_err(response, sizeof(response), id, payload);

    return length < 0 ? -1 :
        write_all(fd, response, (size_t)length);
}

static const char *auth_state_name(enum auth_state state)
{
    switch (state) {
    case AUTH_WAITING: return "waiting";
    case AUTH_SIGNED_IN: return "signed_in";
    case AUTH_ERROR: return "error";
    default: return "signed_out";
    }
}

static void build_turn_prompt(struct agent_state *state, char *out,
                              size_t size);
static void clear_turn_audio(struct agent_state *state);
static int agent_apply_keep_audio(struct agent_state *state, int enabled);
static int voice_status_from_name(const char *name);
static int save_history_state(const struct agent_state *state,
                              unsigned long long generation,
                              const struct turn_record *records,
                              unsigned next, unsigned count);

static void config_defaults(struct agent_config *config)
{
    memset(config, 0, sizeof(*config));
    config->enabled = 0;
    strcpy(config->provider, "openai-codex");
    strcpy(config->model, DEFAULT_MODEL);
    snprintf(config->prompt, sizeof(config->prompt), "%s",
             le_llm_default_voice_prompt());
    strcpy(config->weather_provider, "open-meteo");
    strcpy(config->clock_format, LE_CLOCK_FORMAT_DEFAULT);
}

/*
 * Coordinates arrive as strings so they can be handed straight to the
 * weather query without reformatting a double.  Validate the text rather
 * than trusting it: it ends up in a URL, so anything that is not a plain
 * signed decimal is rejected outright.
 */
static int coordinate_valid(const char *text, double limit)
{
    char *end;
    double value;

    if (!text || !text[0] || strlen(text) > 15)
        return 0;
    errno = 0;
    value = strtod(text, &end);
    if (errno || *end || value < -limit || value > limit)
        return 0;
    return 1;
}

static int endpoint_valid(const char *url)
{
    const unsigned char *p = (const unsigned char *)url;

    if (!url || (strncmp(url, "http://", 7) &&
                 strncmp(url, "https://", 8)))
        return 0;
    for (; *p; ++p)
        if (*p <= 0x20U || *p == '"' || *p == '\\')
            return 0;
    return 1;
}

static int escape_json(char *output, size_t size, const char *input)
{
    size_t used = 0;

    while (input && *input) {
        unsigned char c = (unsigned char)*input++;

        if (c == '"' || c == '\\' || c == '\n' ||
            c == '\r' || c == '\t') {
            if (used + 2 >= size)
                return -1;
            output[used++] = '\\';
            output[used++] = c == '\n' ? 'n' :
                             c == '\r' ? 'r' :
                             c == '\t' ? 't' : (char)c;
        } else if (c < 0x20U) {
            return -1;
        } else {
            if (used + 1 >= size)
                return -1;
            output[used++] = (char)c;
        }
    }
    output[used] = '\0';
    return 0;
}

static int save_config(const struct agent_state *state)
{
    char prompt[sizeof(state->config.prompt) * 2U];
    char model[sizeof(state->config.model) * 2U];
    char location[sizeof(state->config.home_location) * 2U];
    char json[sizeof(prompt) + 512U];
    int length;

    if (escape_json(prompt, sizeof(prompt), state->config.prompt) < 0 ||
        escape_json(model, sizeof(model), state->config.model) < 0 ||
        escape_json(location, sizeof(location),
                    state->config.home_location) < 0)
        return -1;
  length = snprintf(json, sizeof(json),
        "{\"version\":1,\"enabled\":%s,"
        "\"provider\":\"%s\",\"model\":\"%s\","
        "\"prompt\":\"%s\","
        "\"home_location\":\"%s\","
        "\"latitude\":\"%s\",\"longitude\":\"%s\","
        "\"weather_provider\":\"%s\","
        "\"clock_format\":\"%s\","
        "\"stop_without_wake\":%s,\"keep_audio\":%s}\n",
        state->config.enabled ? "true" : "false", state->config.provider,
        model, prompt, location, state->config.latitude,
        state->config.longitude, state->config.weather_provider,
        state->config.clock_format,
        state->config.stop_without_wake ? "true" : "false",
        state->config.keep_audio ? "true" : "false");
    return length > 0 && length < (int)sizeof(json)
        ? config_write_atomic(state->config_path, json, (size_t)length)
        : -1;
}

static void load_config(struct agent_state *state)
{
    char json[8192];
    int enabled;

    config_defaults(&state->config);
    if (config_read(state->config_path, json, sizeof(json)) < 0)
        return;
    (void)json_get_string(json, "provider", state->config.provider,
                          sizeof(state->config.provider));
    if (json_get_bool(json, "enabled", &enabled) > 0)
        state->config.enabled = enabled;
    if (json_get_bool(json, "stop_without_wake", &enabled) > 0)
        state->config.stop_without_wake = enabled;
    if (json_get_bool(json, "keep_audio", &enabled) > 0)
        state->config.keep_audio = enabled;
    (void)json_get_string(json, "model", state->config.model,
                          sizeof(state->config.model));
    (void)json_get_string(json, "prompt", state->config.prompt,
                          sizeof(state->config.prompt));
    (void)json_get_string(json, "home_location", state->config.home_location,
                          sizeof(state->config.home_location));
    (void)json_get_string(json, "latitude", state->config.latitude,
                          sizeof(state->config.latitude));
    (void)json_get_string(json, "longitude", state->config.longitude,
                          sizeof(state->config.longitude));
    (void)json_get_string(json, "weather_provider",
                          state->config.weather_provider,
                          sizeof(state->config.weather_provider));
    (void)json_get_string(json, "clock_format",
                          state->config.clock_format,
                          sizeof(state->config.clock_format));
    /*
     * A device that never chose gets the 12-hour default; one that did keeps
     * its choice across the upgrade.
     */
    if (!le_clock_format_valid(state->config.clock_format))
        strcpy(state->config.clock_format, LE_CLOCK_FORMAT_DEFAULT);
    if (!state->config.weather_provider[0])
        strcpy(state->config.weather_provider, "open-meteo");
    if (!state->config.model[0])
        strcpy(state->config.model, DEFAULT_MODEL);
    if (!state->config.prompt[0])
        snprintf(state->config.prompt, sizeof(state->config.prompt),
                 "%s", le_llm_default_voice_prompt());
}

static int http_call(struct agent_state *state,
                     const struct le_llm_http_request *request,
                     struct le_llm_http_response *response)
{
    return le_llm_http_execute(state->curl_path, request,
                               NULL, NULL, response);
}

static int adapter_call(const char *socket_path, int timeout_ms,
                        const char *command, const char *args,
                        char *response, size_t response_size)
{
    struct le_adapter *adapter =
        le_adapter_connect(socket_path, timeout_ms);
    int result;

    if (!adapter)
        return -1;
    result = le_adapter_call(adapter, command, args,
                             response, response_size);
    le_adapter_close(adapter);
    return result;
}

/*
 * A count from timerd's status. Only the outer object counts: each timer in
 * the "timers" array carries "state":"ringing", and a plain key search finds
 * that string first and reads no count at all, so a ringing timer looked
 * silent.
 */
static int timer_status_count(const char *response, const char *key)
{
    long long count = 0;

    if (json_get_int64_top_level(response, key, &count) != 1 || count < 0)
        return 0;
    return count > INT_MAX ? INT_MAX : (int)count;
}

/*
 * The local speech path failed for the turn currently being answered. Mark the
 * turn so its canonical history record is classified tts_failed, and upgrade a
 * record that has already been stored. The stored generation is checked by the
 * history unit, so a failure that races a clear cannot revive a scrubbed turn.
 * Playback is single-flight, so this always belongs to the in-flight turn.
 */
static void note_tts_failure(struct agent_state *state)
{
    pthread_mutex_lock(&state->metrics_mutex);
    state->turn_tts_failed = 1;
    if (state->turn_history_id)
        (void)le_voice_history_set_status(
            &state->voice_history, state->turn_history_generation,
            state->turn_history_id, LE_VOICE_TURN_TTS_FAILED, NULL);
    pthread_mutex_unlock(&state->metrics_mutex);
}

static int32_t step_from_u64(uint64_t ms);

/*
 * Playback of the in-flight turn ended. Record the step once, against the
 * turn whose wake opened it. If the turn's record is not stored yet, keep the
 * value for record_voice_turn(). Called on the playback thread with no lock
 * held; takes only metrics_mutex.
 */
static void finish_turn_playback(struct agent_state *state, uint64_t turn_ms)
{
    uint64_t elapsed;

    pthread_mutex_lock(&state->metrics_mutex);
    if (state->turn_wake_valid && state->turn_wake_ms == turn_ms &&
        !state->turn_playback_end_recorded) {
        uint64_t now = monotonic_milliseconds();

        elapsed = now > turn_ms ? now - turn_ms : 0;
        state->turn_playback_end_recorded = 1;
        state->turn_end_of_playback_ms = elapsed;
    /* A wake inside the re-wake window of this reply is a missed barge-in.
     * The stamp is session state, so it needs no save. */
    le_voice_counts_reply_end(&state->voice_counts, now);
        if (state->turn_history_id)
            (void)le_voice_history_set_step(
                &state->voice_history, state->turn_history_generation,
                state->turn_history_id, LE_VOICE_STEP_END_OF_PLAYBACK,
                step_from_u64(elapsed));
    }
    pthread_mutex_unlock(&state->metrics_mutex);
}

static int play_sentence_internal(void *context, const char *text, int queued)
{
    struct agent_state *state = context;
    char escaped[LE_VOICE_REPLY_SEGMENT_MAX * 2U];
    char args[sizeof(escaped) + 128U];
    char request_id[sizeof(state->turn_request_id)];
    char response[LE_ADAPTER_MSG_MAX];
    struct timespec delay = {0, 50000000L};
    uint64_t playback_turn_ms;
    int length, speaking;
    unsigned int attempt;

    if (queued && le_voice_playback_cancelled(&state->playback))
        return 0;
    if (escape_json(escaped, sizeof(escaped), text) < 0) {
        note_tts_failure(state);
        return -1;
    }
    pthread_mutex_lock(&state->metrics_mutex);
    snprintf(request_id, sizeof(request_id), "%s",
             state->turn_request_id);
    playback_turn_ms = state->turn_wake_ms;
    pthread_mutex_unlock(&state->metrics_mutex);
  length =
      snprintf(args, sizeof(args),
        "{\"text\":\"%s\",\"request_id\":\"%s\"}",
        escaped, request_id);
    if (length <= 0 || length >= (int)sizeof(args) ||
        adapter_call(state->audio_socket, 1000, "speak", args,
                     response, sizeof(response)) != LE_ADAPTER_OK) {
        note_tts_failure(state);
        return -1;
    }
    pthread_mutex_lock(&state->metrics_mutex);
    if (!state->first_announce_ms)
        state->first_announce_ms =
            monotonic_milliseconds() - state->turn_started_ms;
    pthread_mutex_unlock(&state->metrics_mutex);

    /*
     * ttsd acknowledges before synthesis. It is intentionally single-flight,
     * so wait until its status endpoint becomes responsive and idle before
     * dequeuing another sentence. During in-process synthesis the status call
     * times out; this keeps the provider stream unblocked in its own thread.
     */
    /* Cancellation can race the initial speak request. Check again after
       acknowledgement, so a late speak cannot restart a cancelled turn. */
    if (queued && le_voice_playback_cancelled(&state->playback)) {
        finish_turn_playback(state, playback_turn_ms);
        return adapter_call(state->audio_socket, 1000, "stop_speech", NULL,
                            response, sizeof(response));
    }
    if (access(state->tts_socket, F_OK) != 0)
        return 0;
    for (attempt = 0; attempt < 600 && running; ++attempt) {
        if (queued && le_voice_playback_cancelled(&state->playback)) {
            finish_turn_playback(state, playback_turn_ms);
            return adapter_call(state->audio_socket, 1000, "stop_speech", NULL,
                                response, sizeof(response));
        }
        FILE *marker = fopen(state->tts_first_pcm_file, "r");

        if (marker) {
            char marker_id[64];
            unsigned long long marker_ms;

            if (fscanf(marker, "%63s %llu",
                       marker_id, &marker_ms) == 2 &&
                !strcmp(marker_id, request_id)) {
                pthread_mutex_lock(&state->metrics_mutex);
                if (!state->first_pcm_ms &&
                    marker_ms >= state->turn_started_ms) {
                    unsigned history_i;
                    int history_updated = 0;
                    state->first_pcm_ms =
                        marker_ms - state->turn_started_ms;
                    if (state->first_pcm_ms > 3000)
                        ++state->latency_violations;
                    for (history_i = 0;
                         history_i < state->turn_history_count;
                         ++history_i) {
                        unsigned idx = (state->turn_history_next
                                        + LE_AGENT_TURN_HISTORY - 1
                                        - history_i)
                                       % LE_AGENT_TURN_HISTORY;
                        if (!strcmp(state->turn_history[idx].request_id,
                                    request_id)) {
                            state->turn_history[idx].first_pcm_ms =
                                state->first_pcm_ms;
                            history_updated = 1;
                            break;
                        }
                    }
                    if (history_updated &&
                        save_history_state(state, state->history_generation,
                                           state->turn_history,
                                           state->turn_history_next,
                                           state->turn_history_count) != 0)
            le_log_warn(
                "agentd: late turn history update could not be persisted");
                    /*
                     * The record was stored at transcript time, before the
                     * first PCM existed. The marker is the only proof audio
                     * started, so it supplies the first-reply step then.
                     */
                    if (state->turn_history_id && state->turn_wake_valid &&
                        state->turn_wake_ms == playback_turn_ms &&
                        state->turn_started_ms >= state->turn_wake_ms)
                        (void)le_voice_history_set_step(
                            &state->voice_history,
                            state->turn_history_generation,
                            state->turn_history_id,
                            LE_VOICE_STEP_FIRST_REPLY_AUDIO,
                step_from_u64(state->first_pcm_ms +
                                (state->turn_started_ms -
                                 state->turn_wake_ms)));
                }
                pthread_mutex_unlock(&state->metrics_mutex);
            }
            fclose(marker);
        }
        if (adapter_call(state->tts_socket, 250, "status", NULL,
                         response, sizeof(response)) == LE_ADAPTER_OK &&
            json_get_bool(response, "speaking", &speaking) == 1 && !speaking) {
            finish_turn_playback(state, playback_turn_ms);
            return 0;
        }
        nanosleep(&delay, NULL);
    }
    note_tts_failure(state);
    return -1;
}

/*
 * The per-turn latency history. Its own command rather than extra fields on
 * status: status is polled often and must stay well inside the 4096-byte
 * adapter message, while this is read only when the page is open.
 */
static int command_history(struct agent_state *state, int client_fd,
                           unsigned long id)
{
    char body[LE_ADAPTER_MSG_MAX];
    size_t used = 0;
    unsigned i, n;
    int wrote;
    const size_t body_limit = LE_ADAPTER_MSG_MAX - 256;

    pthread_mutex_lock(&state->metrics_mutex);
    wrote = snprintf(body, body_limit,
                     "{\"history_generation\":%llu,\"turns\":[",
                     state->history_generation);
    if (wrote < 0 || (size_t)wrote >= body_limit) {
        pthread_mutex_unlock(&state->metrics_mutex);
        return respond(client_fd, id, 0, "history too large");
    }
    used = (size_t)wrote;

    n = state->turn_history_count;
    for (i = 0; i < n; ++i) {
        /* newest first: walk back from the write cursor */
        unsigned idx = (state->turn_history_next + LE_AGENT_TURN_HISTORY
                        - 1 - i) % LE_AGENT_TURN_HISTORY;
        const struct turn_record *r = &state->turn_history[idx];
        wrote = snprintf(body + used, body_limit - used,
                         "%s{\"at_ms\":%llu,\"stt_audio_ms\":%llu,"
                         "\"stt_processing_ms\":%llu,\"stt_total_ms\":%llu,"
                         "\"first_text_ms\":%llu,\"first_announce_ms\":%llu,"
                         "\"first_pcm_ms\":%llu,\"follow_up\":%s}",
                         i ? "," : "",
                         (unsigned long long)r->at_ms,
                         (unsigned long long)r->stt_audio_ms,
                         (unsigned long long)r->stt_processing_ms,
                         (unsigned long long)r->stt_total_ms,
                         (unsigned long long)r->first_text_ms,
                         (unsigned long long)r->first_announce_ms,
                         (unsigned long long)r->first_pcm_ms,
                         r->follow_up ? "true" : "false");
        if (wrote < 0 || (size_t)wrote >= body_limit - used) {
            pthread_mutex_unlock(&state->metrics_mutex);
            return respond(client_fd, id, 0, "history too large");
        }
        used += (size_t)wrote;
    }
    pthread_mutex_unlock(&state->metrics_mutex);

    wrote = snprintf(body + used, body_limit - used, "]}");
    if (wrote < 0 || (size_t)wrote >= body_limit - used)
        return respond(client_fd, id, 0, "history too large");
    return respond(client_fd, id, 1, body);
}

static int sync_history_directory(const char *path)
{
    char directory[384];
    char *slash;
    int fd, rc;

    snprintf(directory, sizeof(directory), "%s", path);
    slash = strrchr(directory, '/');
    if (!slash)
        return -1;
    if (slash == directory)
        slash[1] = '\0';
    else
        *slash = '\0';
    fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    rc = fsync(fd);
    close(fd);
    return rc;
}

static int json_get_u64(const char *json, const char *key, uint64_t *out)
{
    char needle[64];
    const char *p;
    char *end;
    unsigned long long value;

    if (snprintf(needle, sizeof(needle), "\"%s\"", key) >=
        (int)sizeof(needle))
        return -1;
    p = strstr(json, needle);
    if (!p)
        return 0;
    p += strlen(needle);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' ||
           *p == ':')
        ++p;
    if (*p < '0' || *p > '9')
        return -1;
    errno = 0;
    value = strtoull(p, &end, 10);
    if (errno || end == p ||
        (*end && *end != ',' && *end != '}' && *end != ']' &&
         *end != ' ' && *end != '\t' && *end != '\r' && *end != '\n'))
        return -1;
    *out = (uint64_t)value;
    return 1;
}

static int write_history_file(const char *path, const char *json,
                              size_t length)
{
    char temporary[400];
    char backup[389];
    int fd;
    FILE *file;

    if (snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", path) >=
        (int)sizeof(temporary) ||
        snprintf(backup, sizeof(backup), "%s.bak", path) >=
        (int)sizeof(backup))
        return -1;
    fd = mkstemp(temporary);
    if (fd < 0 || fchmod(fd, 0600) != 0) {
        if (fd >= 0)
            close(fd);
        unlink(temporary);
        return -1;
    }
    file = fdopen(fd, "w");
    if (!file || fwrite(json, 1, length, file) != length ||
        fflush(file) != 0 || fsync(fileno(file)) != 0) {
        if (file)
            fclose(file);
        else
            close(fd);
        unlink(temporary);
        return -1;
    }
    if (fclose(file) != 0) {
        unlink(temporary);
        return -1;
    }
    if (rename(path, backup) != 0 &&
        errno != ENOENT) {
        unlink(temporary);
        return -1;
    }
    if (rename(temporary, path) != 0) {
        rename(backup, path);
        unlink(temporary);
        return -1;
    }
    if (sync_history_directory(path) != 0)
        return -1;
    return 0;
}

static int save_history_state(const struct agent_state *state,
                              unsigned long long generation,
                              const struct turn_record *records,
                              unsigned next, unsigned count)
{
    char json[LE_ADAPTER_MSG_MAX];
    size_t used = 0;
    unsigned i, start;
    int wrote;

    if (count > LE_AGENT_TURN_HISTORY)
        return -1;
    wrote = snprintf(json, sizeof(json),
                     "{\"version\":1,\"history_generation\":%llu,"
                     "\"turns\":[",
                     generation);
    if (wrote < 0 || (size_t)wrote >= sizeof(json))
        return -1;
    used = (size_t)wrote;
    start = (next + LE_AGENT_TURN_HISTORY - count) % LE_AGENT_TURN_HISTORY;
    for (i = 0; i < count; ++i) {
        const struct turn_record *record = &records[(start + i) %
                                                     LE_AGENT_TURN_HISTORY];
        char request_id[sizeof(record->request_id) * 2U];

        if (escape_json(request_id, sizeof(request_id),
                        record->request_id) < 0)
            return -1;
    wrote = snprintf(json + used, sizeof(json) - used,
            "%s{\"at_ms\":%llu,\"stt_audio_ms\":%llu,"
            "\"stt_processing_ms\":%llu,\"stt_total_ms\":%llu,"
            "\"first_text_ms\":%llu,\"first_announce_ms\":%llu,"
            "\"first_pcm_ms\":%llu,\"follow_up\":%s,"
            "\"request_id\":\"%s\"}",
            i ? "," : "", (unsigned long long)record->at_ms,
            (unsigned long long)record->stt_audio_ms,
            (unsigned long long)record->stt_processing_ms,
            (unsigned long long)record->stt_total_ms,
            (unsigned long long)record->first_text_ms,
            (unsigned long long)record->first_announce_ms,
            (unsigned long long)record->first_pcm_ms,
            record->follow_up ? "true" : "false", request_id);
        if (wrote < 0 || (size_t)wrote >= sizeof(json) - used)
            return -1;
        used += (size_t)wrote;
    }
    wrote = snprintf(json + used, sizeof(json) - used, "]}\n");
    if (wrote < 0 || (size_t)wrote >= sizeof(json) - used)
        return -1;
    return write_history_file(state->history_generation_path, json,
                              used + (size_t)wrote);
}

static void append_history_record(struct agent_state *state,
                                   const struct turn_record *record)
{
    state->turn_history[state->turn_history_next] = *record;
    state->turn_history_next =
        (state->turn_history_next + 1) % LE_AGENT_TURN_HISTORY;
    if (state->turn_history_count < LE_AGENT_TURN_HISTORY)
        ++state->turn_history_count;
}

static int load_history_file(struct agent_state *state, const char *path)
{
    char json[LE_ADAPTER_MSG_MAX];
    char object[1024];
    struct turn_record records[LE_AGENT_TURN_HISTORY];
    const char *array;
    const char *at;
    uint64_t generation;
    unsigned next = 0;
    unsigned count = 0;
    unsigned long long loaded_generation = state->history_generation;

    memset(records, 0, sizeof(records));
    if (config_read(path, json, sizeof(json)) < 0 ||
        !json_valid_object(json, strlen(json)))
        return -1;
    if (json_get_u64(json, "history_generation", &generation) > 0 &&
        generation)
        loaded_generation = (unsigned long long)generation;
    array = strstr(json, "\"turns\"");
    array = array ? strchr(array, '[') : NULL;
    if (array) {
        at = array + 1;
        for (;;) {
            const char *end;
            size_t length;
            struct turn_record record;
            int follow_up;

            while (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n' ||
                   *at == ',')
                ++at;
            if (*at == ']')
                break;
            if (*at != '{')
                return -1;
            end = strchr(at, '}');
            if (!end)
                return -1;
            length = (size_t)(end - at + 1);
            if (length >= sizeof(object))
                return -1;
            memcpy(object, at, length);
            object[length] = '\0';
            memset(&record, 0, sizeof(record));
            if (json_get_u64(object, "at_ms", &record.at_ms) < 1 ||
                json_get_u64(object, "stt_audio_ms", &record.stt_audio_ms) < 1 ||
                json_get_u64(object, "stt_processing_ms",
                             &record.stt_processing_ms) < 1 ||
                json_get_u64(object, "stt_total_ms", &record.stt_total_ms) < 1 ||
                json_get_u64(object, "first_text_ms", &record.first_text_ms) < 1 ||
                json_get_u64(object, "first_announce_ms",
                             &record.first_announce_ms) < 1 ||
                json_get_u64(object, "first_pcm_ms", &record.first_pcm_ms) < 1 ||
                json_get_bool(object, "follow_up", &follow_up) < 1)
                return -1;
            record.follow_up = follow_up;
            if (json_get_string(object, "request_id", record.request_id,
                                sizeof(record.request_id)) < 0)
                return -1;
            records[next] = record;
            next = (next + 1) % LE_AGENT_TURN_HISTORY;
            if (count < LE_AGENT_TURN_HISTORY)
                ++count;
            at = end + 1;
            if (*at == ']')
                break;
            if (*at != ',')
                return -1;
            ++at;
        }
    }
    state->history_generation = loaded_generation;
    memcpy(state->turn_history, records, sizeof(records));
    state->turn_history_next = next;
    state->turn_history_count = count;
    return 0;
}

static int load_history(struct agent_state *state)
{
    return load_history_file(state, state->history_generation_path);
}

static int command_history_clear(struct agent_state *state, int client_fd,
                                 unsigned long id)
{
    unsigned long long next;

    pthread_mutex_lock(&state->metrics_mutex);
    next = state->history_generation + 1;
    if (!next)
        next = 1;
    if (save_history_state(state, next, NULL, 0, 0) != 0) {
        pthread_mutex_unlock(&state->metrics_mutex);
        return respond(client_fd, id, 0,
                       "history clear could not be persisted");
    }
    state->history_generation = next;
    state->turn_history_next = 0;
    state->turn_history_count = 0;
    /* The same clear action scrubs the private canonical transcript ring
     * immediately; the generation bump makes any in-flight completion stale. */
    le_voice_history_clear(&state->voice_history);
    state->turn_history_id = 0;
    pthread_mutex_unlock(&state->metrics_mutex);
    /* A reboot-clear removes the kept WAVs too, and any turn still in flight
       cannot write them back. */
    clear_turn_audio(state);
    return respond(client_fd, id, 1, "{}");
}

/*
 * Canonical private voice history, one page at a time, newest first.  offset
 * is the number of newest records already returned; the page fills whole
 * records until the next one would not fit. Read-only, so it only takes
 * metrics_mutex; the full bounded text of one record is returned by
 * voice_history_entry.
 */
static int command_voice_history(struct agent_state *state, const char *args,
                                 int client_fd, unsigned long id)
{
  struct le_voice_history_filter filter = {-1, -1, 0};
    char body[LE_ADAPTER_MSG_MAX];
    char value[32];
    long long requested = 0;
    unsigned offset = 0;
    unsigned next_offset = 0;
    int parsed;
    int length;

    if (args) {
        parsed = json_get_string(args, "path", value, sizeof(value));
        if (parsed < 0)
            return respond(client_fd, id, 0, "path must be a string");
        if (parsed > 0) {
            if (!strcmp(value, "local"))
                filter.path = LE_VOICE_PATH_LOCAL;
            else if (!strcmp(value, "home_assistant"))
                filter.path = LE_VOICE_PATH_HOME_ASSISTANT;
            else
                return respond(client_fd, id, 0,
                               "path must be local or home_assistant");
        }
        parsed = json_get_string(args, "status", value, sizeof(value));
        if (parsed < 0)
            return respond(client_fd, id, 0, "status must be a string");
        if (parsed > 0) {
            filter.status = voice_status_from_name(value);
            if (filter.status < 0)
                return respond(client_fd, id, 0,
                               "status is not a known turn status");
        }
        parsed = json_get_string(args, "wakes", value, sizeof(value));
        if (parsed < 0)
            return respond(client_fd, id, 0, "wakes must be a string");
        if (parsed > 0) {
            if (strcmp(value, "all"))
                return respond(client_fd, id, 0, "wakes must be all");
            filter.wakes_all = 1;
        }
        if (json_get_int64(args, "offset", &requested) > 0) {
            if (requested < 0 || (unsigned long long)requested > UINT_MAX)
                return respond(client_fd, id, 0, "offset is out of range");
            offset = (unsigned)requested;
        }
    }
    pthread_mutex_lock(&state->metrics_mutex);
    length = le_voice_history_serialize_filtered_page(
        &state->voice_history, offset, &filter, body,
        sizeof(body) - 128U, &next_offset);
    pthread_mutex_unlock(&state->metrics_mutex);
    if (length < 0)
        return respond(client_fd, id, 0, "voice history page too large");
    return respond(client_fd, id, 1, body);
}

/*
 * Steps arrive as numbers or null. null and an absent key both mean "not
 * measured"; anything else must parse as an integer, clamped to int32.
 */
static int report_step(const char *args, const char *key, int32_t *out)
{
    long long value;
    int result = json_get_int64(args, key, &value);

    *out = LE_VOICE_STEP_EMPTY;
    if (result == 0)
        return 0;
    if (result < 0) {
        static const char steps_key[] = "\"steps\":{";
        char needle[64];
        const char *p;

        snprintf(needle, sizeof(needle), "\"%s\"", key);
        /* Only a key inside the steps object describes a step; the same text
         * may also occur in the transcript or reply. */
        p = strstr(args, steps_key);
        if (p)
            p = strstr(p + sizeof(steps_key) - 1U, needle);
        if (p && (p = strchr(p + strlen(needle), ':')) != NULL) {
            ++p;
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
                ++p;
            if (!strncmp(p, "null", 4))
                return 0;
        }
        return -1;
    }
    /* INT32_MIN is the empty-step sentinel, so a real value stops above it. */
    if (value < (long long)INT32_MIN + 1)
        value = (long long)INT32_MIN + 1;
    if (value > INT32_MAX)
        value = INT32_MAX;
    *out = (int32_t)value;
    return 0;
}

/*
 * An optional numeric reading.  Only a key that carries a number counts as
 * reported; absent, null or a string leaves the caller's flag clear, and the
 * detail entry then says null instead of a fabricated zero.  The first hit is
 * the wire key: strings are JSON-escaped, so a key name cannot hide inside
 * one.
 */
static int report_number(const char *args, const char *key, float *out)
{
    char needle[64];
    const char *p;
    char *end;
    double value;

    if (snprintf(needle, sizeof(needle), "\"%s\"", key) >=
        (int)sizeof(needle))
        return 0;
    for (p = strstr(args, needle); p; p = strstr(p + 1, needle)) {
        /* A quote preceded by a backslash lives inside transcript or reply
         * text, not in the argument object. */
        if (p > args && p[-1] == '\\')
            continue;
        p += strlen(needle);
        while (*p == ' ' || *p == '\t' || *p == ':')
            ++p;
        if (*p == '"' || *p == 'n')
            continue;
        errno = 0;
        value = strtod(p, &end);
        if (errno || end == p || value != value)
            continue;
        *out = (float)value;
        return 1;
    }
    return 0;
}

/* An optional 0/1 flag: absent or null leaves it clear. */
static void report_flag(const char *args, const char *key, int *out)
{
    long long value;

    *out = 0;
    if (json_get_int64(args, key, &value) == 1 && value != 0)
        *out = 1;
}

/* An optional text value.  esphomed sends null for one it has not got
 * (wake_word on a follow-up, ha_error_code on a clean turn), so null reads as
 * absent; only a value that is neither a string nor null is malformed.  An
 * absent or null key leaves out as the caller set it. */
static int report_text(const char *args, const char *key, char *out,
                       size_t size)
{
    char needle[64];
    const char *p;

    if (json_get_string(args, key, out, size) >= 0)
        return 0;
    out[0] = '\0';
    if (snprintf(needle, sizeof(needle), "\"%s\"", key) >=
        (int)sizeof(needle))
        return -1;
    p = strstr(args, needle);
    if (p && (p = strchr(p + strlen(needle), ':')) != NULL) {
        ++p;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
            ++p;
        if (!strncmp(p, "null", 4))
            return 0;
    }
    return -1;
}

static int ha_voice_status(const char *name)
{
    if (!strcmp(name, "completed"))
        return LE_VOICE_TURN_COMPLETED;
    if (!strcmp(name, "cancelled"))
        return LE_VOICE_TURN_CANCELLED;
    if (!strcmp(name, "timed_out"))
        return LE_VOICE_TURN_TIMED_OUT;
    if (!strcmp(name, "assistant_failed"))
        return LE_VOICE_TURN_ASSISTANT_FAILED;
    if (!strcmp(name, "tts_failed"))
        return LE_VOICE_TURN_TTS_FAILED;
    return LE_VOICE_TURN_NONE;
}

/* The whole published status vocabulary, for the collection filter. The enum
 * is contiguous from COMPLETED to SELF_WAKE; a new status must join that span
 * or this loop misses it. */
static int voice_status_from_name(const char *name)
{
    int status;

    for (status = LE_VOICE_TURN_COMPLETED;
         status <= LE_VOICE_TURN_SELF_WAKE; ++status)
        if (!strcmp(le_voice_turn_status_name(status), name))
            return status;
    return -1;
}

/*
 * One Home Assistant turn reported by esphomed: its wake, capture start, run
 * id (the HA conversation id), STT and reply text, status and steps. The
 * record is grouped with the HA follow-ups that name the same conversation.
 */
static int command_voice_log_report(struct agent_state *state, const char *args,
                                    int client_fd, unsigned long id)
{
    struct le_voice_turn_record record;
    struct le_voice_log_steps steps;
    char ha[64], status_name[24], error[LE_VOICE_HISTORY_REASON_MAX * 2U];
    char word[LE_ADAPTER_MSG_MAX], ha_code[LE_ADAPTER_MSG_MAX];
    char transcript[LE_ADAPTER_MSG_MAX], response[LE_ADAPTER_MSG_MAX];
    char body[64];
    uint64_t generation;
  long long continued = 0, pre_roll = 0, wake_at = 0, reply_end_at = 0;
    unsigned long long added_id = 0;
    int status, entry = -1, added;

    if (!args || json_get_u64(args, "generation", &generation) != 1)
        return respond(client_fd, id, 0, "generation is required");
    if (json_get_string(args, "ha_conversation", ha, sizeof(ha)) != 1)
        return respond(client_fd, id, 0, "ha_conversation is required");
    if (json_get_int64(args, "continued", &continued) != 1 ||
        (continued != 0 && continued != 1))
        return respond(client_fd, id, 0, "continued must be 0 or 1");
    /* A wake turn may arrive before HA names a conversation; a follow-up
     * without one has nothing to attach to. */
    if (!ha[0] && continued)
        return respond(client_fd, id, 0, "ha_conversation is required");
    if (json_get_string(args, "status", status_name,
                        sizeof(status_name)) != 1)
        return respond(client_fd, id, 0, "status is required");
    status = ha_voice_status(status_name);
    if (!le_voice_turn_status_valid(status))
        return respond(client_fd, id, 0, "status is not a known turn status");
    error[0] = '\0';
    word[0] = '\0';
    ha_code[0] = '\0';
    transcript[0] = '\0';
    response[0] = '\0';
    if (report_text(args, "error", error, sizeof(error)) ||
        report_text(args, "wake_word", word, sizeof(word)) ||
        report_text(args, "ha_error_code", ha_code, sizeof(ha_code)) ||
        report_text(args, "transcript", transcript, sizeof(transcript)) ||
        report_text(args, "response", response, sizeof(response)))
        return respond(client_fd, id, 0, "voice log report text is malformed");
    if (report_step(args, "wake_ms", &steps.wake_ms) ||
        report_step(args, "capture_start_ms", &steps.capture_start_ms) ||
        report_step(args, "speech_start_ms", &steps.speech_start_ms) ||
        report_step(args, "end_of_speech_ms", &steps.end_of_speech_ms) ||
        report_step(args, "transcript_ms", &steps.transcript_ms) ||
        report_step(args, "assistant_start_ms", &steps.assistant_start_ms) ||
        report_step(args, "assistant_end_ms", &steps.assistant_end_ms) ||
        report_step(args, "first_reply_audio_ms",
                    &steps.first_reply_audio_ms) ||
        report_step(args, "end_of_playback_ms",
                    &steps.end_of_playback_ms))
        return respond(client_fd, id, 0, "voice log report steps are malformed");

    memset(&record, 0, sizeof(record));
    record.steps = steps;
    record.wake.pre_roll_ms = LE_VOICE_STEP_EMPTY;
  /* Absolute monotonic stamps for the counts windows; both are optional. */
  (void)json_get_int64(args, "wake_at_ms", &wake_at);
  (void)json_get_int64(args, "reply_end_at_ms", &reply_end_at);
    if (json_get_int64(args, "pre_roll_ms", &pre_roll) == 1) {
        if (pre_roll < 0)
            pre_roll = 0;
        if (pre_roll > INT32_MAX)
            pre_roll = INT32_MAX;
        record.wake.pre_roll_ms = (int32_t)pre_roll;
    }
    record.wake.score_reported =
        report_number(args, "wake_score", &record.wake.score);
    record.wake.cutoff_reported =
        report_number(args, "wake_cutoff", &record.wake.cutoff);
    report_flag(args, "playback_active", &record.wake.playback_active);
    le_voice_history_copy_text(record.wake.word, sizeof(record.wake.word),
                               word, NULL);
    le_voice_history_copy_text(record.home_assistant.conversation_id,
                               sizeof(record.home_assistant.conversation_id),
                               ha, NULL);
    le_voice_history_copy_text(record.home_assistant.error_code,
                               sizeof(record.home_assistant.error_code),
                               ha_code, NULL);
    report_flag(args, "continue_conversation",
                &record.home_assistant.continue_conversation);
    report_flag(args, "streamed_reply",
                &record.home_assistant.streamed_reply);
    record.path = LE_VOICE_PATH_HOME_ASSISTANT;
    record.kind = continued ? LE_VOICE_TURN_FOLLOW_UP : LE_VOICE_TURN_WAKE;
    record.status = status;
    snprintf(record.request_id, sizeof(record.request_id), "%s", ha);
    snprintf(record.reason, sizeof(record.reason), "%s", error);
    snprintf(record.transcript, sizeof(record.transcript), "%s", transcript);
    if (strlen(transcript) >= sizeof(record.transcript))
        record.transcript_truncated = 1;
    snprintf(record.response, sizeof(record.response), "%s", response);
    if (strlen(response) >= sizeof(record.response))
        record.response_truncated = 1;
  /* A wake turn with no transcript is a felt false wake; a follow-up report
   * carries no wake of its own and is never one. */
  record.false_wake = !continued && record.transcript[0] == '\0';

    pthread_mutex_lock(&state->metrics_mutex);
    if (generation != le_voice_history_generation(&state->voice_history)) {
        pthread_mutex_unlock(&state->metrics_mutex);
        return respond(client_fd, id, 0, "voice log generation is stale");
    }
    if (continued) {
        unsigned i;

        for (i = 0; i < HA_CONVERSATIONS; ++i) {
            if (state->ha_conversations[i].id &&
                !strcmp(state->ha_conversations[i].ha, ha)) {
                entry = (int)i;
                break;
            }
        }
    }
    if (entry >= 0) {
        record.conversation_id = state->ha_conversations[entry].id;
        record.turn_index = ++state->ha_conversations[entry].next_index;
    } else {
        /* A new conversation overwrites the oldest of the four entries. */
        unsigned slot = state->ha_conversation_next % HA_CONVERSATIONS;

        record.conversation_id =
            le_voice_history_new_conversation(&state->voice_history);
        /* An unnamed conversation is a conversation of one: there is no key
         * to attach follow-ups to, so it must not displace a named entry. */
        if (ha[0]) {
            snprintf(state->ha_conversations[slot].ha,
                     sizeof(state->ha_conversations[slot].ha), "%s", ha);
            state->ha_conversations[slot].id = record.conversation_id;
            state->ha_conversations[slot].next_index = 0;
            state->ha_conversation_next = (slot + 1U) % HA_CONVERSATIONS;
        }
        record.turn_index = 0;
    }
    added = le_voice_history_add(&state->voice_history, generation, &record);
    if (added == 1)
  {
    char today[LE_VOICE_COUNTS_DATE_MAX];

    added_id =
        (unsigned long long)le_voice_history_at(&state->voice_history, 0)->id;
    voice_counts_today(today, sizeof(today));
    /* The satellite reports absolute monotonic stamps: the wake opens the
     * retry/re-wake windows, the reply end closes one.  A follow-up has no
     * wake of its own, so it only completes a window. */
    if (!continued)
      le_voice_counts_wake(&state->voice_counts, today,
                           wake_at > 0 ? (uint64_t)wake_at
                                       : monotonic_milliseconds(),
                           record.wake.playback_active);
    if (reply_end_at > 0)
      le_voice_counts_reply_end(&state->voice_counts, (uint64_t)reply_end_at);
    note_voice_counts_record(state, &record);
  }
    pthread_mutex_unlock(&state->metrics_mutex);
    if (added != 1)
        return respond(client_fd, id, 0, "voice log report was not stored");
    snprintf(body, sizeof(body), "{\"id\":%llu}", added_id);
  return respond(client_fd, id, 1, body);
}

/* Daily counts: the counters since boot and the 30 day buckets, and the CSV
 * download. The bodies come from the counts unit, which owns the shapes.
 * Read-only, so only metrics_mutex is taken. */
static int command_voice_counts(struct agent_state *state, int client_fd,
                                unsigned long id) {
  char body[LE_ADAPTER_MSG_MAX];
  int length;

  pthread_mutex_lock(&state->metrics_mutex);
  length = le_voice_counts_serialize(&state->voice_counts, body,
                                     sizeof(body) - 256U);
  pthread_mutex_unlock(&state->metrics_mutex);
  if (length < 0)
    return respond(client_fd, id, 0, "voice counts too large");
  return respond(client_fd, id, 1, body);
}

static int command_voice_counts_csv(struct agent_state *state, int client_fd,
                                    unsigned long id) {
  char csv[LE_ADAPTER_MSG_MAX];
  char escaped[LE_ADAPTER_MSG_MAX];
  char body[LE_ADAPTER_MSG_MAX];
  int length, written;

  pthread_mutex_lock(&state->metrics_mutex);
  length = le_voice_counts_serialize_csv(&state->voice_counts, time(NULL), csv,
                                         sizeof(csv) - 1U);
  pthread_mutex_unlock(&state->metrics_mutex);
  if (length < 0 || escape_json(escaped, sizeof(escaped), csv) < 0)
    return respond(client_fd, id, 0, "voice counts csv too large");
  written = snprintf(body, sizeof(body), "{\"csv\":\"%s\"}", escaped);
  if (written < 0 || (size_t)written >= sizeof(body) - 64U)
    return respond(client_fd, id, 0, "voice counts csv too large");
  return respond(client_fd, id, 1, body);
}

/* esphomed reports a near miss on the Home Assistant path; the local pipeline
 * reports its own through the near-miss callback.  A near miss counts nothing
 * until an accepted wake lands inside the retry window. */
static int command_voice_near_miss(struct agent_state *state, const char *args,
                                   int client_fd, unsigned long id) {
  long long at = 0;

  if (args && json_get_int64(args, "at_ms", &at) < 0)
    return respond(client_fd, id, 0, "at_ms must be an integer");
  pthread_mutex_lock(&state->metrics_mutex);
  le_voice_counts_near_miss(&state->voice_counts,
                            at > 0 ? (uint64_t)at : monotonic_milliseconds());
  pthread_mutex_unlock(&state->metrics_mutex);
  return respond(client_fd, id, 1, "{}");
}

/* The one-tap "false wake" mark on a stored turn.  It counts a felt false wake
 * once, split by whether a reply was playing when the wake fired; a repeat
 * mark returns the same body without counting again. */
static int command_voice_turn_false_wake(struct agent_state *state,
                                         const char *args, int client_fd,
                                         unsigned long id) {
  char body[64];
  char today[LE_VOICE_COUNTS_DATE_MAX];
  const struct le_voice_turn_record *record;
  long long requested;

  if (!args || json_get_int64(args, "id", &requested) < 1 || requested <= 0)
    return respond(client_fd, id, 0, "id is required");
  voice_counts_today(today, sizeof(today));
  pthread_mutex_lock(&state->metrics_mutex);
  record = le_voice_history_find(&state->voice_history, (uint64_t)requested);
  if (!record) {
    pthread_mutex_unlock(&state->metrics_mutex);
    return respond(client_fd, id, 0, "history entry not found");
  }
  if (le_voice_history_set_false_wake(
          &state->voice_history,
          le_voice_history_generation(&state->voice_history),
          (uint64_t)requested) == 1) {
    le_voice_counts_false_wake_mark(&state->voice_counts, today,
                                    record->wake.playback_active);
    save_voice_counts(state);
  }
  pthread_mutex_unlock(&state->metrics_mutex);
  snprintf(body, sizeof(body), "{\"id\":%lld,\"false_wake\":true}", requested);
    return respond(client_fd, id, 1, body);
}

static int command_voice_history_entry(struct agent_state *state,
                                       const char *args, int client_fd,
                                       unsigned long id)
{
    char body[LE_ADAPTER_MSG_MAX];
    long long requested;
    int audio;
    int length;

    if (!args || json_get_int64(args, "id", &requested) < 1 || requested <= 0)
        return respond(client_fd, id, 0, "id is required");
    /* The kept WAV is the truth: a cleared or pruned file reports no audio. */
    audio = le_voice_turn_audio_exists(le_voice_turn_audio_directory(),
                                       (uint64_t)requested) ? 1 : 0;
    pthread_mutex_lock(&state->metrics_mutex);
    length = le_voice_history_serialize_entry_audio(
        &state->voice_history, (uint64_t)requested, audio, body, sizeof(body));
    pthread_mutex_unlock(&state->metrics_mutex);
    if (length == -1)
        return respond(client_fd, id, 0, "history entry not found");
    if (length < 0)
        return respond(client_fd, id, 0, "history entry too large");
    return respond(client_fd, id, 1, body);
}

/* Remove kept turn audio and whatever the handshake still holds. Serialised
 * on turn_audio_mutex so a completing turn cannot write behind the clear. */
static void clear_turn_audio(struct agent_state *state)
{
    pthread_mutex_lock(&state->turn_audio_mutex);
    state->pending_turn_audio_samples = 0;
    state->pending_turn_audio_wake_ms = 0;
    state->pending_turn_audio_record_id = 0;
    state->pending_turn_audio_record_wake_ms = 0;
    (void)le_voice_turn_audio_clear(le_voice_turn_audio_directory());
    pthread_mutex_unlock(&state->turn_audio_mutex);
}

/* Voice-log settings: no args reads, {"keep_audio":bool} persists and applies
 * to the running pipeline. The stats are the kept files, not the setting. */
static int command_voice_log_settings(struct agent_state *state,
                                      const char *args, int client_fd,
                                      unsigned long id)
{
    struct le_voice_turn_audio_stats stats;
    char body[256];
    int boolean;
    int parsed;
    int length;

    parsed = json_get_bool(args, "keep_audio", &boolean);
    if (parsed < 0)
        return respond(client_fd, id, 0, "keep_audio must be a boolean");
    if (parsed > 0) {
        if (agent_apply_keep_audio(state, boolean) < 0)
            return respond(client_fd, id, 0, "unable to enable keep audio");
        if (save_config(state) < 0)
            return respond(client_fd, id, 0,
                           "unable to save agent configuration");
    }
    if (le_voice_turn_audio_stats(le_voice_turn_audio_directory(),
                                  &stats) < 0)
        return respond(client_fd, id, 0, "unable to read kept turn audio");
    length = snprintf(
        body, sizeof(body),
        "{\"keep_audio\":%s,\"audio_count\":%u,\"audio_bytes\":%llu,"
        "\"max_count\":%u,\"max_bytes\":%u,\"max_samples\":%u,"
        "\"sample_rate\":%u}",
        state->config.keep_audio ? "true" : "false", stats.count,
        stats.bytes, LE_VOICE_TURN_AUDIO_MAX_COUNT,
        LE_VOICE_TURN_AUDIO_MAX_BYTES, LE_VOICE_TURN_AUDIO_MAX_SAMPLES,
        LE_VOICE_TURN_AUDIO_SAMPLE_RATE);
    if (length <= 0 || length >= (int)sizeof(body))
        return respond(client_fd, id, 0, "voice log settings too large");
    return respond(client_fd, id, 1, body);
}

static int command_voice_history_clear(struct agent_state *state, int client_fd,
                                       unsigned long id)
{
    pthread_mutex_lock(&state->metrics_mutex);
    le_voice_history_clear(&state->voice_history);
    state->turn_history_id = 0;
    pthread_mutex_unlock(&state->metrics_mutex);
    clear_turn_audio(state);
    return respond(client_fd, id, 1, "{}");
}

/*
 * Voice-history clear generation only (#398). The ESPHome last-turn sensors
 * poll this and clear when it changes; every clear of the canonical ring
 * (web DELETE or history_clear) bumps it. Read-only, metrics_mutex only.
 */
static int command_voice_history_generation(struct agent_state *state,
                                            int client_fd, unsigned long id)
{
    char body[64];
    unsigned long long generation;

    pthread_mutex_lock(&state->metrics_mutex);
    generation = le_voice_history_generation(&state->voice_history);
    pthread_mutex_unlock(&state->metrics_mutex);
    if (snprintf(body, sizeof(body), "{\"history_generation\":%llu}",
                 generation) >= (int)sizeof(body))
        return respond(client_fd, id, 0, "history generation too large");
    return respond(client_fd, id, 1, body);
}

static int command_status(struct agent_state *state, int fd,
                          unsigned long id)
{
    struct le_voice_pipeline_metrics voice_metrics;
    char prompt[sizeof(state->config.prompt) * 2U];
    char model[sizeof(state->config.model) * 2U];
    char base_url[sizeof(state->credentials.base_url) * 2U];
    char location[sizeof(state->config.home_location) * 2U];
    char code[sizeof(state->auth.user_code) * 2U];
    char url[sizeof(state->auth.verification_url) * 2U];
    char error[sizeof(state->auth_error) * 2U];
    char payload[LE_ADAPTER_MSG_MAX];
    uint64_t first_text_ms;
    uint64_t first_announce_ms;
    uint64_t first_pcm_ms;
    unsigned long completed_turns;
    unsigned long latency_violations;

    memset(&voice_metrics, 0, sizeof(voice_metrics));
  le_voice_pipeline_get_metrics(state->voice_pipeline, &voice_metrics);
    pthread_mutex_lock(&state->metrics_mutex);
    first_text_ms = state->first_text_ms;
    first_announce_ms = state->first_announce_ms;
    first_pcm_ms = state->first_pcm_ms;
    completed_turns = state->completed_turns;
    latency_violations = state->latency_violations;
    pthread_mutex_unlock(&state->metrics_mutex);

    if (escape_json(prompt, sizeof(prompt), state->config.prompt) < 0 ||
        escape_json(model, sizeof(model), state->config.model) < 0 ||
        escape_json(base_url, sizeof(base_url), state->credentials.base_url) < 0 ||
        escape_json(code, sizeof(code), state->auth.user_code) < 0 ||
        escape_json(url, sizeof(url), state->auth.verification_url) < 0 ||
        escape_json(error, sizeof(error), state->auth_error) < 0 ||
        escape_json(location, sizeof(location),
                    state->config.home_location) < 0 ||
      snprintf(payload, sizeof(payload),
            "{\"ready\":true,\"enabled\":%s,"
            "\"provider\":\"%s\",\"provider_name\":\"%s\","
            "\"subscription_auth\":%s,\"authenticated\":%s,"
            "\"auth_state\":\"%s\",\"user_code\":\"%s\","
            "\"verification_url\":\"%s\",\"auth_error\":\"%s\","
            "\"model\":\"%s\",\"prompt\":\"%s\","
            "\"home_location\":\"%s\","
            "\"latitude\":\"%s\",\"longitude\":\"%s\","
            "\"weather_provider\":\"%s\","
            "\"clock_format\":\"%s\","
            "\"stop_without_wake\":%s,\"stop_listening\":%s,"
            "\"stop_windows\":%lu,\"stops_heard\":%lu,"
            "\"base_url\":\"%s\",\"api_key_configured\":%s,"
            "\"voice_pipeline\":true,\"text_streaming\":true,"
            "\"wake_connected\":%s,\"audio_connected\":%s,"
            "\"recognizing\":%s,\"dispatching\":%s,"
            "\"follow_up_pending\":%s,"
            "\"wake_events\":%lu,\"follow_up_listens\":%lu,"
            "\"completed_transcripts\":%lu,"
            "\"dropped_voice_turns\":%lu,"
            "\"last_stt_audio_ms\":%llu,"
            "\"last_stt_processing_ms\":%llu,"
            "\"last_stt_total_ms\":%llu,"
            "\"latency_target_ms\":3000,\"completed_turns\":%lu,"
            "\"last_first_text_ms\":%llu,"
            "\"last_first_announce_dispatch_ms\":%llu,"
            "\"last_speech_end_to_first_pcm_ms\":%llu,"
            "\"latency_target_met\":%s,"
            "\"latency_violations\":%lu,"
            "\"voice_log_only\":%s}",
            state->config.enabled ? "true" : "false",
            state->provider->id, state->provider->name,
            state->provider->subscription_auth ? "true" : "false",
            state->auth_state == AUTH_SIGNED_IN ? "true" : "false",
            auth_state_name(state->auth_state), code, url, error,
            model, prompt, location, state->config.latitude,
            state->config.longitude, state->config.weather_provider,
            state->config.clock_format,
            state->config.stop_without_wake ? "true" : "false",
            voice_metrics.stop_listening ? "true" : "false",
            voice_metrics.stop_windows, voice_metrics.stops_heard,
            base_url,
            state->credentials.api_key[0] ? "true" : "false",
            voice_metrics.wake_connected ? "true" : "false",
            voice_metrics.audio_connected ? "true" : "false",
            voice_metrics.recognizing ? "true" : "false",
            voice_metrics.dispatching ? "true" : "false",
            voice_metrics.follow_up_pending ? "true" : "false",
            voice_metrics.wake_events,
            voice_metrics.follow_up_listens,
            voice_metrics.completed_transcripts,
            voice_metrics.dropped_turns,
            (unsigned long long)voice_metrics.last_stt_audio_ms,
            (unsigned long long)voice_metrics.last_stt_processing_ms,
            (unsigned long long)voice_metrics.last_stt_total_ms,
            completed_turns,
            (unsigned long long)first_text_ms,
            (unsigned long long)first_announce_ms,
            (unsigned long long)first_pcm_ms,
            first_pcm_ms && first_pcm_ms <= 3000
                ? "true" : "false",
            latency_violations,
            state->voice_log_only ? "true" : "false") >=
            (int)sizeof(payload))
        return respond(fd, id, 0, "status response too large");
    return respond(fd, id, 1, payload);
}

static int refresh_credentials(struct agent_state *state, int force)
{
    struct le_llm_http_request request;
    struct le_llm_http_response response;
    time_t now = time(NULL);

    if (!state->provider->subscription_auth)
        return 0;
    if (!force && state->credentials.expires_at > now + 120)
        return 0;
  if (state->provider->refresh_request(&state->credentials, &request) < 0 ||
        http_call(state, &request, &response) < 0 ||
      state->provider->token_response(response.status, response.body,
            &state->credentials) < 0 ||
      le_llm_credentials_save(state->credentials_path, &state->credentials) < 0)
        return -1;
    return 0;
}

struct response_stream {
    struct agent_state *state;
    struct le_voice_reply reply;
    char full_text[LE_LLM_TEXT_MAX];
    char tts_text[LE_LLM_TEXT_MAX];
    size_t used;
    size_t tts_used;
    int aggregate_tts;
    int complete;
};

static int enqueue_segment(void *context, const char *text)
{
    struct response_stream *stream = context;

    if (stream->aggregate_tts) {
        size_t length = strlen(text);
        if (stream->tts_used + length + 1 >= sizeof(stream->tts_text))
            return -1;
        if (stream->tts_used)
            stream->tts_text[stream->tts_used++] = ' ';
        memcpy(stream->tts_text + stream->tts_used, text, length + 1);
        stream->tts_used += length;
        return 0;
    }

  return le_voice_playback_enqueue(&stream->state->playback, text);
}

static int flush_aggregated_tts(struct response_stream *stream)
{
    if (!stream->aggregate_tts || !stream->tts_used)
        return 0;
    stream->tts_text[stream->tts_used] = '\0';
    return le_voice_playback_enqueue(&stream->state->playback,
                                     stream->tts_text);
}

static int response_event(void *context, const char *data)
{
    struct response_stream *stream = context;
    char delta[1024];
  int result =
      stream->state->provider->stream_event(data, delta, sizeof(delta));

    if (result == LE_LLM_STREAM_IGNORED)
        return 0;
    if (result == LE_LLM_STREAM_ERROR)
        return -1;
    if (result == LE_LLM_STREAM_COMPLETE) {
        stream->complete = 1;
        return le_voice_reply_finish(&stream->reply);
    }
    pthread_mutex_lock(&stream->state->metrics_mutex);
    if (!stream->state->first_text_ms)
        stream->state->first_text_ms =
            monotonic_milliseconds() -
            stream->state->turn_started_ms;
    pthread_mutex_unlock(&stream->state->metrics_mutex);
    if (stream->used + strlen(delta) >= sizeof(stream->full_text))
        return -1;
    memcpy(stream->full_text + stream->used,
           delta, strlen(delta) + 1);
    stream->used += strlen(delta);
    return le_voice_reply_feed(&stream->reply, delta);
}

/* --------------------------- Timer requests ----------------------------- */

static int play_sentence(void *context, const char *text)
{
    return play_sentence_internal(context, text, 0);
}

static int play_queued_sentence(void *context, const char *text)
{
    return play_sentence_internal(context, text, 1);
}

/*
 * Timers are handled here rather than by the language model, which can
 * describe a timer but cannot start one. Matching locally also means the
 * common case answers in microseconds instead of a network round trip, and
 * keeps working with no internet at all.
 *
 * Returns 1 when the request was handled and nothing else should run, 0 to
 * pass the transcript on unchanged, -1 if a ringing dismissal failed.
 */
static int handle_timer_intent(struct agent_state *state,
                               const char *transcript, char *spoken,
                               size_t spoken_size)
{
    struct le_timer_intent intent;
    char response[LE_ADAPTER_MSG_MAX];
    char args[256];
    char speech[LE_TIMER_INTENT_SPEECH_MAX];
    /* Alarm-only cancels must never reach a countdown: the daemon filters. */
    const char *alarm_filter = "{\"kind\":\"alarm\"}";
    const char *reminder_filter = "{\"kind\":\"reminder\"}";
    const char *filter = "{}";
    int ringing = 0;
    int count = 0;
    int remaining = 0;
    int timer_id = 0;

    if (le_timer_intent_parse(transcript, &intent) == LE_TIMER_INTENT_NONE &&
        !le_stop_intent_matches(transcript))
        return 0;
    if (le_stop_intent_matches(transcript))
        intent.kind = LE_TIMER_INTENT_DISMISS;

    if (adapter_call(state->timer_socket, 1000, "status", "{}", response,
                     sizeof(response)) != LE_ADAPTER_OK) {
        /* No timer daemon: say nothing about timers and let the model answer
           as it did before this existed. */
        return 0;
    }
    ringing = timer_status_count(response, "ringing");
    if (intent.kind == LE_TIMER_INTENT_CANCEL && intent.alarm_only)
        filter = alarm_filter;
    if (intent.kind == LE_TIMER_INTENT_CANCEL && intent.reminder_only)
        filter = reminder_filter;

    switch (intent.kind) {
    case LE_TIMER_INTENT_DISMISS:
        if (!le_stop_intent_matches(transcript))
            return 0;
        /* "Stop" means a dozen things. It only means the timer while one is
           actually ringing; otherwise this is not our request to answer. */
        if (!ringing && !timer_status_count(response, "remote_ringing"))
            return 0;
        if (adapter_call(state->timer_socket, 1000, "dismiss", "{}",
                         response, sizeof(response)) != LE_ADAPTER_OK) {
            snprintf(spoken, spoken_size, "Timer dismissal could not be confirmed.");
            le_log_warn("agentd: timer dismissal could not be confirmed");
            return -1;
        }
        /* Silence is the confirmation. */
        spoken[0] = '\0';
        return 1;

    case LE_TIMER_INTENT_SET:
        if (intent.seconds <= 0)
            break;
        {
            char label[LE_TIMER_INTENT_LABEL_MAX * 2];

            json_escape(label, sizeof(label), intent.label);
            snprintf(args, sizeof(args),
                     "{\"seconds\":%lld,\"label\":\"%s\"}",
                     intent.seconds, label);
        }
        if (adapter_call(state->timer_socket, 1000, "add", args, response,
                         sizeof(response)) != LE_ADAPTER_OK) {
            snprintf(speech, sizeof(speech),
                     "I could not set that timer.");
            snprintf(spoken, spoken_size, "%s", speech);
            (void)play_sentence(state, speech);
            return 1;
        }
        break;

    case LE_TIMER_INTENT_ALARM: {
        char label[LE_TIMER_INTENT_LABEL_MAX * 2];
        long long due = 0;
        time_t now = time(NULL);

        if (intent.alarm_hour < 0)
            break;
        if (intent.alarm_days) {
            /* A weekly alarm: the daemon owns the next-occurrence rule. */
            json_escape(label, sizeof(label), intent.label);
            snprintf(args, sizeof(args),
                     "{\"hour\":%d,\"minute\":%d,\"days\":%u,\"label\":\"%s\"}",
                     intent.alarm_hour, intent.alarm_minute, intent.alarm_days,
                     label);
            if (adapter_call(state->timer_socket, 1000, "add_repeat", args,
                             response, sizeof(response)) != LE_ADAPTER_OK) {
                snprintf(speech, sizeof(speech), "I could not set that alarm.");
                snprintf(spoken, spoken_size, "%s", speech);
                (void)play_sentence(state, speech);
                return 1;
            }
            break;
        }
        if (le_timer_next_alarm_epoch((long long)now, intent.alarm_hour,
                                      intent.alarm_minute, &due) != LE_TIMER_OK) {
            /* No credible clock yet: say so rather than ring at a wrong time. */
            snprintf(speech, sizeof(speech), "I cannot set an alarm until the clock is set.");
            snprintf(spoken, spoken_size, "%s", speech);
            (void)play_sentence(state, speech);
            return 1;
        }
        json_escape(label, sizeof(label), intent.label);
        snprintf(args, sizeof(args), "{\"epoch\":%lld,\"label\":\"%s\"}",
                 due, label);
        if (adapter_call(state->timer_socket, 1000, "add_alarm", args, response,
                         sizeof(response)) != LE_ADAPTER_OK) {
            snprintf(speech, sizeof(speech), "I could not set that alarm.");
            snprintf(spoken, spoken_size, "%s", speech);
            (void)play_sentence(state, speech);
            return 1;
        }
        break;
    }

    case LE_TIMER_INTENT_REMINDER: {
        char label[LE_TIMER_INTENT_LABEL_MAX * 2];

        /* A reminder with no usable am or pm is asked about, not guessed. */
        if (intent.alarm_hour < 0)
            break;
        json_escape(label, sizeof(label), intent.label);
        snprintf(args, sizeof(args),
                 "{\"hour\":%d,\"minute\":%d,\"days\":%u,\"label\":\"%s\"}",
                 intent.alarm_hour, intent.alarm_minute, intent.alarm_days,
                 label);
        if (adapter_call(state->timer_socket, 1000, "add_reminder", args,
                         response, sizeof(response)) != LE_ADAPTER_OK) {
            snprintf(speech, sizeof(speech), "I could not set that reminder.");
            snprintf(spoken, spoken_size, "%s", speech);
            (void)play_sentence(state, speech);
            return 1;
        }
        break;
    }

    case LE_TIMER_INTENT_CANCEL:
        if (intent.cancel_all) {
            if (adapter_call(state->timer_socket, 1000, "cancel_all", filter,
                             response, sizeof(response)) != LE_ADAPTER_OK)
                return 0;
            (void)json_get_int(response, "cancelled", &count);
            break;
        }
        if (intent.label[0]) {
            char label[LE_TIMER_INTENT_LABEL_MAX * 2];

            json_escape(label, sizeof(label), intent.label);
            snprintf(args, sizeof(args), "{\"label\":\"%s\"}", label);
            if (adapter_call(state->timer_socket, 1000, "cancel", args,
                             response, sizeof(response)) != LE_ADAPTER_OK) {
                if (!strcmp(response, "timer label is ambiguous"))
                    snprintf(spoken, spoken_size,
                             "Which timer should I cancel?");
                else
                    snprintf(spoken, spoken_size,
                             "I could not find that timer.");
                (void)play_sentence(state, spoken);
                return 1;
            }
            count = 1;
            break;
        }
        if (adapter_call(state->timer_socket, 1000, "next", filter, response,
                         sizeof(response)) != LE_ADAPTER_OK)
            return 0;
        (void)json_get_int(response, "count", &count);
        if (intent.cancel_count > 0 && count != intent.cancel_count) {
            count = -1;
            break;
        }
        if (count > 1) {
            count = -1;
            break;
        }
        if (count == 1) {
            if (json_get_int(response, "id", &timer_id) != 1)
                return 0;
            snprintf(args, sizeof(args), "{\"id\":%d}", timer_id);
            if (adapter_call(state->timer_socket, 1000, "cancel", args,
                             response, sizeof(response)) != LE_ADAPTER_OK)
                return 0;
        }
        break;

    case LE_TIMER_INTENT_QUERY:
        if (adapter_call(state->timer_socket, 1000, "next", "{}", response,
                         sizeof(response)) != LE_ADAPTER_OK)
            return 0;
        (void)json_get_int(response, "count", &count);
        (void)json_get_int(response, "seconds_remaining", &remaining);
        break;

    case LE_TIMER_INTENT_SNOOZE:
        /* Only an alarm that is ringing can be snoozed. Anything else is not
           ours to answer, so the model gets the request as it always did. */
        if (ringing <= 0)
            return 0;
        if (adapter_call(state->timer_socket, 1000, "snooze", "{}", response,
                         sizeof(response)) != LE_ADAPTER_OK)
            return 0;
        (void)json_get_int(response, "snoozed", &count);
        if (count <= 0)
            return 0;
        break;

    default:
        return 0;
    }

    le_timer_intent_speech(&intent, count, remaining, speech, sizeof(speech));
    snprintf(spoken, spoken_size, "%s", speech);
    if (speech[0])
        (void)play_sentence(state, speech);
    return 1;
}

static int generate_response(struct agent_state *state,
                             const char *transcript,
                             uint64_t latency_start_ms,
                             char *full_text, size_t full_text_size,
                             char *error, size_t error_size)
{
    char turn_prompt[sizeof(state->config.prompt) + 512U];
    struct le_llm_http_request request;
    struct le_llm_http_response response;
    struct response_stream stream;
    if (state->auth_state != AUTH_SIGNED_IN) {
        snprintf(error, error_size, "%s",
                 "LLM provider is not configured");
        return -1;
    }
    if (le_voice_playback_begin_turn(&state->playback) < 0) {
        snprintf(error, error_size, "%s",
                 "a voice response is already playing");
        return -1;
    }
    if (refresh_credentials(state, 0) < 0) {
        state->auth_state = AUTH_ERROR;
        strcpy(state->auth_error, "LLM credentials refresh failed");
        snprintf(error, error_size, "%s", state->auth_error);
        return -1;
    }
    memset(&stream, 0, sizeof(stream));
    stream.state = state;
    stream.aggregate_tts = getenv("LE_AGENT_TTS_AGGREGATE") &&
                           !strcmp(getenv("LE_AGENT_TTS_AGGREGATE"), "1");
    le_voice_reply_init(&stream.reply, enqueue_segment, &stream);
    pthread_mutex_lock(&state->metrics_mutex);
    state->turn_started_ms = latency_start_ms
        ? latency_start_ms : monotonic_milliseconds();
    state->first_text_ms = 0;
    state->first_announce_ms = 0;
    state->first_pcm_ms = 0;
    /* The request starts now; the record measures it from the wake. This is
       not turn_started_ms: that is the latency baseline, which a caller may
       set before the wake to attribute recognition work to the turn. */
    state->turn_assistant_start_ms = monotonic_milliseconds();
    snprintf(state->turn_request_id,
             sizeof(state->turn_request_id), "%llu",
             (unsigned long long)state->turn_assistant_start_ms);
    pthread_mutex_unlock(&state->metrics_mutex);
    (void)unlink(state->tts_first_pcm_file);
    memset(&response, 0, sizeof(response));
    build_turn_prompt(state, turn_prompt, sizeof(turn_prompt));
  if (state->provider->response_request(&state->credentials,
                                        state->config.model,
            turn_prompt, transcript, &request) < 0 ||
      le_llm_http_execute(state->curl_path, &request, response_event,
            &stream, &response) < 0 ||
        response.status != 200) {
        if (response.status == 401 &&
            refresh_credentials(state, 1) == 0 &&
        state->provider->response_request(&state->credentials,
                                          state->config.model,
                turn_prompt, transcript, &request) == 0) {
            memset(&stream, 0, sizeof(stream));
            stream.state = state;
            stream.aggregate_tts = getenv("LE_AGENT_TTS_AGGREGATE") &&
                                   !strcmp(getenv("LE_AGENT_TTS_AGGREGATE"), "1");
            le_voice_reply_init(&stream.reply, enqueue_segment, &stream);
      if (le_llm_http_execute(state->curl_path, &request, response_event,
                    &stream, &response) < 0 ||
                response.status != 200) {
                snprintf(error, error_size, "%s",
                         "ChatGPT response failed after refresh");
                return -1;
            }
        } else {
            snprintf(error, error_size, "%s",
                     "ChatGPT response failed");
            return -1;
        }
    }
    if (!stream.complete &&
        le_voice_reply_finish(&stream.reply) < 0) {
        snprintf(error, error_size, "%s",
                 "reply playback queue is full");
        return -1;
    }
    if (flush_aggregated_tts(&stream) < 0) {
        snprintf(error, error_size, "%s", "reply playback queue is full");
        return -1;
    }
    if (stream.used + 1 > full_text_size) {
        snprintf(error, error_size, "%s",
                 "response text is too large");
        return -1;
    }
    memcpy(full_text, stream.full_text, stream.used + 1);
    pthread_mutex_lock(&state->metrics_mutex);
    state->turn_assistant_end_ms = monotonic_milliseconds();
    ++state->completed_turns;
    pthread_mutex_unlock(&state->metrics_mutex);
    return 0;
}

/* ------------------------- Situational context -------------------------- */

/*
 * The assistant knows nothing about where or when it is, so it correctly
 * refuses location-dependent questions: asked for the weather it answers
 * that it cannot check without a weather location service.  Give it the
 * two facts it is missing -- the configured place and the current
 * conditions there -- as a short line appended to the system prompt.
 *
 * open-meteo is used because it needs no account and no API key, so the
 * device does not have to hold a credential tied to an identity in order
 * to answer "what is it like outside".  Only coarse coordinates leave the
 * device, and only when a location has actually been configured: with no
 * location set nothing is sent and the prompt is unchanged.
 */
#define WEATHER_REFRESH_SECONDS 600

/*
 * The shared JSON helpers expose int, bool and string but not a real
 * number, and these readings are fractional and nested under "current".
 * Scan for the key and parse the literal that follows it.
 */
static int json_number(const char *json, const char *key, double *out)
{
    char needle[64];
    const char *at;
    char *end;
    double value;

    if (!json || !key || !out ||
        (size_t)snprintf(needle, sizeof(needle), "\"%s\"", key) >=
            sizeof(needle))
        return 0;
    /*
     * Every key also appears in the response's "current_units" object with
     * a string value such as "\u00b0F", and that copy comes first.  Scope the
     * search to the readings, and skip any match whose value is a string
     * rather than a number, so a units block can never be parsed as one.
     */
    at = strstr(json, "\"current\":{");
    if (at)
        json = at;
    for (at = strstr(json, needle); at; at = strstr(at + 1, needle)) {
        const char *p = at + strlen(needle);

        while (*p == ' ' || *p == ':' || *p == '\t')
            ++p;
        if (*p == '"')
            continue;
        errno = 0;
        value = strtod(p, &end);
        if (errno || end == p)
            continue;
        *out = value;
        return 1;
    }
    return 0;
}

static const char *weather_description(int code)
{
    /* WMO codes, collapsed to what is worth saying out loud. */
    if (code == 0) return "clear";
    if (code <= 2) return "partly cloudy";
    if (code == 3) return "overcast";
    if (code <= 48) return "foggy";
    if (code <= 57) return "drizzling";
    if (code <= 67) return "raining";
    if (code <= 77) return "snowing";
    if (code <= 82) return "rain showers";
    if (code <= 86) return "snow showers";
    return "thunderstorms";
}

/* MET Norway reports Celsius and metres per second. */
static int fetch_met_no(struct agent_state *state, char *out, size_t size)
{
    /*
     * These two structures carry a 16 KiB body each.  Declaring them on the
     * stack costs about 32 KiB per call, and this runs on a pthread whose
     * default stack under musl is 128 KiB rather than the 8 MiB a glibc
     * main thread would give it.  That overflowed the thread stack and took
     * agentd down mid-turn: the fetch logged its reading and the process
     * died before the reply was generated.  Keep them on the heap.
     */
    struct le_llm_http_request *request;
    struct le_llm_http_response *response;
    int outcome = 0;
    char symbol[64] = "";
    double celsius = 0.0, mps = 0.0;
    size_t i;

    request = calloc(1, sizeof(*request));
    response = calloc(1, sizeof(*response));
    if (!request || !response)
        goto done;
    (void)snprintf(request->method, sizeof(request->method), "GET");
    if (snprintf(request->url, sizeof(request->url),
                 "https://api.met.no/weatherapi/locationforecast/2.0/compact"
                 "?lat=%s&lon=%s",
                 state->config.latitude,
                 state->config.longitude) >= (int)sizeof(request->url))
        goto done;
    if (le_llm_http_execute(state->curl_path, request, NULL, NULL,
                            response) < 0 || response->status != 200)
        goto done;
    if (!json_number(response->body, "air_temperature", &celsius))
        goto done;
    (void)json_number(response->body, "wind_speed", &mps);
    (void)json_get_string(response->body, "symbol_code", symbol,
                          sizeof(symbol));
    /* "partlycloudy_day" reads badly aloud; make it speakable. */
    for (i = 0; symbol[i]; ++i) {
        if (symbol[i] == '_')
            symbol[i] = ' ';
    }
    (void)snprintf(out, size,
                   "%d degrees Fahrenheit%s%s, wind %d miles per hour",
                   (int)(celsius * 9.0 / 5.0 + 32.0 + 0.5),
                   symbol[0] ? " and " : "", symbol,
                   (int)(mps * 2.23694 + 0.5));
    outcome = 1;
done:
    free(request);
    free(response);
    return outcome;
}

static int fetch_open_meteo(struct agent_state *state, char *out, size_t size)
{
    /*
     * These two structures carry a 16 KiB body each.  Declaring them on the
     * stack costs about 32 KiB per call, and this runs on a pthread whose
     * default stack under musl is 128 KiB rather than the 8 MiB a glibc
     * main thread would give it.  That overflowed the thread stack and took
     * agentd down mid-turn: the fetch logged its reading and the process
     * died before the reply was generated.  Keep them on the heap.
     */
    struct le_llm_http_request *request;
    struct le_llm_http_response *response;
    int outcome = 0;
    double temperature = 0.0, wind = 0.0, coded = 0.0;
    const char *model;

    request = calloc(1, sizeof(*request));
    response = calloc(1, sizeof(*response));
    if (!request || !response)
        goto done;
    /*
     * The UK Met Office models are served from this same keyless endpoint, so
     * a UK owner can be answered from the Met Office without an account, a
     * key or a second transport.  ukmo_seamless is deliberate rather than the
     * 2 km UK model alone: the 2 km model has no data outside its UK domain
     * and answers HTTP 400 there, while the seamless blend falls back to the
     * global UKMO model elsewhere, so a location that leaves the UK keeps
     * working instead of losing its weather.
     */
    model = !strcmp(state->config.weather_provider, "ukmo")
        ? "&models=ukmo_seamless" : "";
    (void)snprintf(request->method, sizeof(request->method), "GET");
    if (snprintf(request->url, sizeof(request->url),
                 "https://api.open-meteo.com/v1/forecast"
                 "?latitude=%s&longitude=%s"
                 "&current=temperature_2m,weather_code,wind_speed_10m"
                 "&temperature_unit=fahrenheit&wind_speed_unit=mph%s",
                 state->config.latitude,
                 state->config.longitude,
                 model) >= (int)sizeof(request->url))
        goto done;
    if (le_llm_http_execute(state->curl_path, request, NULL, NULL,
                            response) < 0 || response->status != 200)
        goto done;
    if (!json_number(response->body, "temperature_2m", &temperature) ||
        !json_number(response->body, "weather_code", &coded))
        goto done;
    (void)json_number(response->body, "wind_speed_10m", &wind);
    (void)snprintf(out, size,
                   "%d degrees Fahrenheit and %s, wind %d miles per hour",
                   (int)(temperature + (temperature < 0 ? -0.5 : 0.5)),
                   weather_description((int)coded),
                   (int)(wind + 0.5));
    outcome = 1;
done:
    free(request);
    free(response);
    return outcome;
}

static void refresh_weather(struct agent_state *state)
{
    char reading[sizeof(state->weather_text)];
    time_t now = time(NULL);
    int ok;

    if (!strcmp(state->config.weather_provider, "off"))
        return;
    if (!state->config.latitude[0] || !state->config.longitude[0])
        return;
    if (state->weather_text[0] &&
        now - state->weather_fetched < WEATHER_REFRESH_SECONDS)
        return;
    reading[0] = '\0';
    ok = !strcmp(state->config.weather_provider, "met-no")
        ? fetch_met_no(state, reading, sizeof(reading))
        : fetch_open_meteo(state, reading, sizeof(reading));
    if (!ok) {
        le_log_warn("agentd: %s weather lookup failed",
                    state->config.weather_provider);
        /*
         * Keep whatever was last known rather than clearing it.  A stale
         * reading a few minutes old answers the question far better than
         * refusing it, and the retry is only ten minutes away.
         */
        state->weather_fetched = now;
        return;
    }
    (void)snprintf(state->weather_text, sizeof(state->weather_text),
                   "%s", reading);
    state->weather_fetched = now;
    le_log_info("agentd: weather via %s for %s: %s",
                state->config.weather_provider,
                state->config.home_location[0]
                    ? state->config.home_location : "the configured location",
                state->weather_text);
}

/*
 * Build the prompt actually sent for this turn: the operator's prompt plus
 * whatever situational facts are known.  The base prompt is left untouched
 * in the config so this never accumulates across turns.
 */
/*
 * The room is set on the web UI's Device page and stored in web-config.json
 * (#64), which libreecho-web owns; it is read per turn so a change applies to
 * the next question without restarting agentd. Anything that is not a short
 * single line is ignored rather than spoken into the prompt.
 */
static void read_room(const struct agent_state *state, char *room, size_t size)
{
    char json[16384];
    size_t i;

    room[0] = '\0';
    if (!state->web_config_path[0] ||
        config_read(state->web_config_path, json, sizeof(json)) <= 0 ||
        json_get_string_top_level(json, "room", room, size) != 1 ||
        strlen(room) > 48) {
        room[0] = '\0';
        return;
    }
    for (i = 0; room[i]; ++i)
        if ((unsigned char)room[i] < 0x20 || room[i] == 0x7f ||
            room[i] == '"' || room[i] == '\\') {
            room[0] = '\0';
            return;
        }
}

/*
 * Turns run on client worker threads, so the follow check (its own state and
 * the in-place TZ rewrite) is serialised here. main() makes the first call
 * before any worker exists, which is when the TZ buffer is installed.
 */
static pthread_mutex_t agent_timezone_mutex = PTHREAD_MUTEX_INITIALIZER;
static void agent_timezone_follow(const char *web_config_path)
{
    pthread_mutex_lock(&agent_timezone_mutex);
    (void)le_timezone_follow(web_config_path);
    pthread_mutex_unlock(&agent_timezone_mutex);
}

/*
 * Noise suppression on the speech sent to recognition (#401), set from the
 * web API as voice_noise_suppression. Read once at start: the API restarts
 * agentd whenever it changes a voice pipeline setting. Off unless true.
 */
static int read_noise_suppression(const struct agent_state *state)
{
    char json[16384];
    int length, enabled = 0;

    if (!state->web_config_path[0])
        return 0;
    length = config_read(state->web_config_path, json, sizeof(json));
    if (length <= 0 ||
        json_get_top_level_bool(json, (size_t)length,
                                "voice_noise_suppression", &enabled) != 1)
        return 0;
    return enabled ? 1 : 0;
}

static void build_turn_prompt(struct agent_state *state, char *out,
                              size_t size)
{
    char when[64] = "";
    time_t now = time(NULL);
    struct tm tm;

    (void)snprintf(out, size, "%s", state->config.prompt);
    agent_timezone_follow(state->web_config_path);
    if (localtime_r(&now, &tm))
        le_spoken_time(when, sizeof(when), &tm,
                       le_clock_format_twelve_hour(state->config.clock_format));
    if (when[0])
        (void)snprintf(out + strlen(out), size - strlen(out),
                       " The current local date and time is %s.", when);
    if (state->config.home_location[0])
        (void)snprintf(out + strlen(out), size - strlen(out),
                       " The device is located in %s.",
                       state->config.home_location);
    {
        char room[64];

        read_room(state, room, sizeof(room));
        if (room[0])
            (void)snprintf(out + strlen(out), size - strlen(out),
                           " The device is in the %s.", room);
    }
    refresh_weather(state);
    if (state->weather_text[0])
        (void)snprintf(out + strlen(out), size - strlen(out),
                       " The current weather there is %s. Answer weather "
                       "questions from this reading rather than declining.",
                       state->weather_text);
}

static int response_asks_question(const char *text)
{
    size_t length;

    if (!text)
        return 0;
    length = strlen(text);
    while (length &&
           (text[length - 1] == ' ' || text[length - 1] == '\t' ||
            text[length - 1] == '\r' || text[length - 1] == '\n' ||
            text[length - 1] == '"' || text[length - 1] == '\'' ||
            text[length - 1] == ')' || text[length - 1] == ']' ||
            text[length - 1] == '}'))
        --length;
    return length && text[length - 1] == '?';
}

/* Local stop is handled before authentication and never opens a follow-up.
 * Adapted from the behaviour proposed in #192, retaining the speech worker. */
static int playback_status(const char *socket, const char *key, int *known)
{
    char response[LE_ADAPTER_MSG_MAX];
    int value = 0;
    if (adapter_call(socket, 250, "status", NULL, response, sizeof(response)) ==
            LE_ADAPTER_OK && json_get_bool(response, key, &value) == 1)
        ++*known;
    return value;
}

static int handle_stop_intent(struct agent_state *state, const char *text,
                             char *spoken, size_t spoken_size)
{
    char response[LE_ADAPTER_MSG_MAX], media[768], source[32];
    int known = 0, radio, speech, noise, external = 0, failed = 0;
    if (!le_stop_intent_matches(text))
        return 0;
    spoken[0] = '\0';
    state->follow_up_armed = 0;
    state->follow_up_depth = 0;
    state->previous_voice_user[0] = '\0';
    state->previous_voice_reply[0] = '\0';
    radio = playback_status(state->radio_socket, "playing", &known);
    speech = playback_status(state->tts_socket, "speaking", &known);
    noise = playback_status(state->audio_socket, "noise_active", &known);
    speech |= le_voice_playback_pending(&state->playback);
    if (config_read(state->media_status, media, sizeof(media)) > 0 &&
        json_get_string_top_level(media, "active", source, sizeof(source)) == 1)
        external = !strcmp(source, "airplay2") || !strcmp(source, "bluetooth");
    le_voice_playback_cancel(&state->playback);
    if (radio && adapter_call(state->radio_socket, 1000, "stop", NULL,
                              response, sizeof(response)) != LE_ADAPTER_OK)
        failed = 1;
    if (noise && adapter_call(state->audio_socket, 1000, "noise_stop", NULL,
                              response, sizeof(response)) != LE_ADAPTER_OK)
        failed = 1;
    if (speech && adapter_call(state->audio_socket, 1000, "stop_speech", NULL,
                               response, sizeof(response)) != LE_ADAPTER_OK)
        failed = 1;
    if (failed || (!known && !external)) {
        snprintf(spoken, spoken_size, "Playback control is unavailable.");
        le_log_warn("agentd: local stop could not be confirmed");
        return -1;
    }
    if (external) {
        snprintf(spoken, spoken_size,
                 "Phone playback must be stopped on your phone.");
        (void)play_sentence(state, spoken);
    }
    /* An idle/repeated stop is still consumed, not sent to the model. */
    state->follow_up_armed = 0;
    state->follow_up_depth = 0;
    state->previous_voice_user[0] = '\0';
    state->previous_voice_reply[0] = '\0';
    return 1;
}

static int command_respond(struct agent_state *state, const char *args,
                           int fd, unsigned long id)
{
    char transcript[LE_LLM_TEXT_MAX];
    char full_text[LE_LLM_TEXT_MAX];
    char escaped[LE_LLM_TEXT_MAX * 2U];
    char error[256];
    char payload[LE_ADAPTER_MSG_MAX];
    uint64_t first_text_ms;
    int length;

    /* A local turn would need the wake/STT/audio/TTS sockets the local
       pipeline owns; in Home Assistant mode esphomed has them. Refuse it
       outright rather than half-running a turn that cannot be spoken. */
    if (state->voice_log_only)
        return respond(fd, id, 0,
                       "voice log only: local turns run in Home Assistant mode");
    if (json_get_string(args, "text", transcript,
                        sizeof(transcript)) < 1 ||
        !transcript[0])
        return respond(fd, id, 0, "text is required");
    /* Timers are answered here rather than by the model, which cannot start
       one. Anything not a timer request falls straight through. */
    int timer_result = handle_timer_intent(state, transcript, full_text,
                                           sizeof(full_text));
    if (timer_result < 0)
        return respond(fd, id, 0, full_text);
    if (timer_result) {
        if (escape_json(escaped, sizeof(escaped), full_text) < 0)
            return respond(fd, id, 0, "response text is too large");
        length = snprintf(payload, sizeof(payload),
                          "{\"queued\":true,\"text\":\"%s\","
                          "\"first_text_ms\":0}", escaped);
        return length > 0 && length < (int)sizeof(payload)
            ? respond(fd, id, 1, payload)
            : respond(fd, id, 0, "response text is too large");
    }
    {
        int stopped = handle_stop_intent(state, transcript, full_text, sizeof(full_text));
        if (stopped < 0)
            return respond(fd, id, 0, full_text);
        if (stopped > 0) {
            if (escape_json(escaped, sizeof(escaped), full_text) < 0)
                return respond(fd, id, 0, "response text is too large");
            length = snprintf(payload, sizeof(payload),
                     "{\"queued\":true,\"text\":\"%s\",\"first_text_ms\":0}", escaped);
            return length > 0 && length < (int)sizeof(payload)
                ? respond(fd, id, 1, payload)
                : respond(fd, id, 0, "response text is too large");
        }
    }
  if (generate_response(state, transcript, 0, full_text, sizeof(full_text),
            error, sizeof(error)) < 0)
        return respond(fd, id, 0, error);
    if (escape_json(escaped, sizeof(escaped), full_text) < 0)
        return respond(fd, id, 0, "response text is too large");
    pthread_mutex_lock(&state->metrics_mutex);
    first_text_ms = state->first_text_ms;
    pthread_mutex_unlock(&state->metrics_mutex);
  length = snprintf(payload, sizeof(payload),
        "{\"queued\":true,\"text\":\"%s\","
        "\"first_text_ms\":%llu}",
        escaped, (unsigned long long)first_text_ms);
    return length > 0 && length < (int)sizeof(payload)
        ? respond(fd, id, 1, payload)
        : respond(fd, id, 0, "response is too large");
}

static void empty_steps(struct le_voice_log_steps *steps)
{
    steps->wake_ms = LE_VOICE_STEP_EMPTY;
    steps->capture_start_ms = LE_VOICE_STEP_EMPTY;
    steps->speech_start_ms = LE_VOICE_STEP_EMPTY;
    steps->end_of_speech_ms = LE_VOICE_STEP_EMPTY;
    steps->transcript_ms = LE_VOICE_STEP_EMPTY;
    steps->assistant_start_ms = LE_VOICE_STEP_EMPTY;
    steps->assistant_end_ms = LE_VOICE_STEP_EMPTY;
    steps->first_reply_audio_ms = LE_VOICE_STEP_EMPTY;
    steps->end_of_playback_ms = LE_VOICE_STEP_EMPTY;
}

/* Copy the local wake into its history form.  Readings waked did not report
 * keep their flag clear so the detail entry says null, never zero. */
static void record_wake(struct le_voice_log_wake *log,
                        const struct le_voice_wake *wake)
{
    snprintf(log->word, sizeof(log->word), "%s", wake->model);
    log->score_reported = wake->score_reported;
    log->score = wake->score;
    log->cutoff_reported = wake->cutoff_reported;
    log->cutoff = wake->cutoff;
    log->playback_active = wake->playback_active;
    /* Local capture starts at the wake, so no pre-roll is carried. */
    log->pre_roll_ms = 0;
}

static int32_t step_from_u64(uint64_t ms)
{
    return ms > (uint64_t)INT32_MAX ? INT32_MAX : (int32_t)ms;
}

/*
 * Pending turn audio. The pipeline reports a turn's audio on the capture
 * thread at the same moment the dispatch thread stores the record, so either
 * side can arrive first. The samples are held in a fixed buffer allocated once
 * with Keep audio and handed over by whichever side completes the pair.
 * turn_audio_mutex may nest inside metrics_mutex, never the reverse.
 */
/* Caller holds turn_audio_mutex. */
static void turn_audio_reset_pending(struct agent_state *state)
{
    state->pending_turn_audio_samples = 0;
    state->pending_turn_audio_wake_ms = 0;
    state->pending_turn_audio_record_id = 0;
    state->pending_turn_audio_record_wake_ms = 0;
}

static void turn_audio_discard_pending(struct agent_state *state)
{
    pthread_mutex_lock(&state->turn_audio_mutex);
    turn_audio_reset_pending(state);
    pthread_mutex_unlock(&state->turn_audio_mutex);
}

/* A record is stored: attach audio already waiting for it, otherwise leave the
 * id for the pipeline callback. wake_ms keeps a late record from adopting the
 * audio of a newer turn. */
static void turn_audio_attach_record(struct agent_state *state,
                                     uint64_t record_id, uint64_t wake_ms)
{
    if (!record_id)
        return;
    pthread_mutex_lock(&state->turn_audio_mutex);
    if (state->pending_turn_audio_samples && state->pending_turn_audio &&
        !(state->pending_turn_audio_wake_ms && wake_ms &&
          state->pending_turn_audio_wake_ms > wake_ms)) {
        (void)le_voice_turn_audio_store_samples(
            le_voice_turn_audio_directory(), record_id,
            state->pending_turn_audio, state->pending_turn_audio_samples);
        turn_audio_reset_pending(state);
    } else {
        state->pending_turn_audio_record_id = record_id;
        state->pending_turn_audio_record_wake_ms = wake_ms;
    }
    pthread_mutex_unlock(&state->turn_audio_mutex);
}

/* Finished-turn audio from the pipeline. Runs on the capture thread. */
static void voice_turn_audio(void *context,
                             const struct le_voice_turn_audio *audio,
                             uint64_t wake_ms)
{
    struct agent_state *state = context;
    uint64_t record_id;
    int store_now;
    size_t copied = 0;

    if (!audio)
        return;
    pthread_mutex_lock(&state->turn_audio_mutex);
    if (!state->pending_turn_audio) {
        pthread_mutex_unlock(&state->turn_audio_mutex);
        return;
    }
    record_id = state->pending_turn_audio_record_id;
    /* A record older than this audio belongs to an earlier turn: do not let
     * its id claim the newer samples. */
    store_now = record_id &&
        !(state->pending_turn_audio_record_wake_ms && wake_ms &&
          state->pending_turn_audio_record_wake_ms > wake_ms);
    if (store_now) {
        (void)le_voice_turn_audio_store(audio, record_id);
        state->pending_turn_audio_samples = 0;
        state->pending_turn_audio_wake_ms = 0;
    } else {
    copied = le_voice_turn_audio_snapshot(audio, state->pending_turn_audio,
                                          LE_VOICE_TURN_AUDIO_MAX_SAMPLES);
        state->pending_turn_audio_samples = copied;
        state->pending_turn_audio_wake_ms = copied ? wake_ms : 0;
    }
    state->pending_turn_audio_record_id = 0;
    state->pending_turn_audio_record_wake_ms = 0;
    pthread_mutex_unlock(&state->turn_audio_mutex);
}

/* Enable or disable Keep audio on the running pipeline and reserve the
 * handover buffer. Off allocates and writes nothing. In voice-log-only mode
 * nothing here captures audio: the setting is still persisted and served (the
 * satellite reads it), but no buffer is reserved and no pipeline is touched. */
static int agent_apply_keep_audio(struct agent_state *state, int enabled)
{
    if (!state->voice_log_only) {
        if (enabled) {
            if (!state->pending_turn_audio) {
        int16_t *buffer =
            malloc(sizeof(*buffer) * (size_t)LE_VOICE_TURN_AUDIO_MAX_SAMPLES);

                if (!buffer)
                    return -1;
                pthread_mutex_lock(&state->turn_audio_mutex);
                if (!state->pending_turn_audio) {
                    state->pending_turn_audio = buffer;
                    buffer = NULL;
                }
                pthread_mutex_unlock(&state->turn_audio_mutex);
                free(buffer);
            }
            le_voice_pipeline_set_keep_audio(state->voice_pipeline, 1);
        } else {
            le_voice_pipeline_set_keep_audio(state->voice_pipeline, 0);
            pthread_mutex_lock(&state->turn_audio_mutex);
            free(state->pending_turn_audio);
            state->pending_turn_audio = NULL;
            turn_audio_reset_pending(state);
            pthread_mutex_unlock(&state->turn_audio_mutex);
        }
    }
    state->config.keep_audio = enabled ? 1 : 0;
    return 0;
}

/* A wake opens a conversation; its follow-ups reuse the id and advance the
 * index.  The id guard means a follow-up only reuses the conversation after
 * a wake opened one, so a stray follow-up still stands alone. */
static void assign_conversation(struct agent_state *state,
                                struct le_voice_turn_record *record,
                                int follow_up)
{
    if (follow_up && state->current_conversation_id) {
        record->conversation_id = state->current_conversation_id;
        record->turn_index = ++state->current_turn_index;
        return;
    }
    record->conversation_id =
        le_voice_history_new_conversation(&state->voice_history);
    state->current_conversation_id = record->conversation_id;
    state->current_turn_index = 0;
    record->turn_index = 0;
}

/*
 * Store one canonical voice turn. Called with metrics_mutex held. The caller's
 * generation is the value captured before the turn started, so a clear that
 * lands mid-turn makes this completion stale and it is dropped instead of
 * repopulating a scrubbed ring. Only human-facing text is stored: the
 * recognised transcript and the final reply, never the augmented prompt.
 */
static void record_voice_turn(struct agent_state *state, int status,
                              unsigned long long generation, const char *text,
                              const char *reply,
                              const struct le_voice_pipeline_turn *turn)
{
    struct le_voice_turn_record record;
    int follow_up = turn && turn->follow_up;
    uint64_t begin_ms = 0;
    int added;

    if (turn)
        begin_ms = turn->begin_ms ? turn->begin_ms : turn->wake.detected_ms;
    memset(&record, 0, sizeof(record));
    empty_steps(&record.steps);
    assign_conversation(state, &record, follow_up);
    record.kind = follow_up
        ? LE_VOICE_TURN_FOLLOW_UP
        : (state->turn_wake_valid && state->turn_wake.playback_active
               ? LE_VOICE_TURN_BARGE_IN : LE_VOICE_TURN_WAKE);
    record.path = LE_VOICE_PATH_LOCAL;
    /* A local wake arms the capture, so its own zero is the wake instant. */
    record.steps.wake_ms = 0;
    record.steps.capture_start_ms = 0;
    if (state->turn_wake_valid)
        record_wake(&record.wake, &state->turn_wake);
    /* Every positive step is measured from the turn's wake. */
    if (state->turn_assistant_start_ms && begin_ms &&
        state->turn_assistant_start_ms >= begin_ms)
        record.steps.assistant_start_ms =
            step_from_u64(state->turn_assistant_start_ms - begin_ms);
    if (state->turn_assistant_end_ms && begin_ms &&
        state->turn_assistant_end_ms >= begin_ms)
        record.steps.assistant_end_ms =
            step_from_u64(state->turn_assistant_end_ms - begin_ms);
    if (turn && turn->endpoint_ms && begin_ms &&
        turn->endpoint_ms >= begin_ms)
        record.steps.end_of_speech_ms =
            step_from_u64(turn->endpoint_ms - begin_ms);
    if (turn && turn->transcript_received_ms && begin_ms &&
        turn->transcript_received_ms >= begin_ms)
        record.steps.transcript_ms =
            step_from_u64(turn->transcript_received_ms - begin_ms);
    else if (turn)
        record.steps.transcript_ms = step_from_u64(turn->stt_total_ms);
    if (state->first_announce_ms) {
        uint64_t since_wake = state->first_announce_ms;

        if (state->turn_wake_valid &&
            state->turn_started_ms >= state->turn_wake_ms)
            since_wake += state->turn_started_ms - state->turn_wake_ms;
        record.steps.first_reply_audio_ms = step_from_u64(since_wake);
    }
    if (state->turn_playback_end_recorded)
        record.steps.end_of_playback_ms =
            step_from_u64(state->turn_end_of_playback_ms);
    snprintf(record.request_id, sizeof(record.request_id), "%s",
             state->turn_request_id);
    record.status = status;
    if (text && text[0]) {
        snprintf(record.transcript, sizeof(record.transcript), "%s", text);
        if (strlen(text) >= sizeof(record.transcript))
            record.transcript_truncated = 1;
    }
    if (reply && reply[0]) {
        snprintf(record.response, sizeof(record.response), "%s", reply);
        if (strlen(reply) >= sizeof(record.response))
            record.response_truncated = 1;
    }
  /* A wake turn with an empty transcript is a felt false wake by itself, so
   * the one-tap mark on the same turn cannot count it twice.  A follow-up
   * turn has no wake of its own and is never one. */
  record.false_wake = !follow_up && record.transcript[0] == '\0';
    added = le_voice_history_add(&state->voice_history, generation, &record);
    state->turn_history_generation = generation;
    if (added == 1) {
        uint64_t record_id =
            le_voice_history_at(&state->voice_history, 0)->id;

        state->turn_history_id = record_id;
        turn_audio_attach_record(state, record_id, state->turn_wake_ms);
    note_voice_counts_record(state, &record);
    } else {
        state->turn_history_id = 0;
    }
    /* The turn ends here unless a reply plays, in which case the playback
       thread sets the remaining steps and clears it; the next wake also
       replaces turn_wake_ms, so a turn whose reply never plays is harmless. */
    if (state->turn_playback_end_recorded)
        state->turn_wake_valid = 0;
  state->turn_wake_counted = 0;
    if (added != 1)
        le_log_warn("agentd: voice history turn dropped (stale generation)");
}

/*
 * A wake the second-stage check did not accept.  It counts nothing by itself;
 * an accepted wake inside the retry window turns it into a retry.  Runs on the
 * capture thread, so it takes metrics_mutex like every other counts writer.
 */
static void voice_near_miss(void *context,
                            const struct le_voice_pipeline_near_miss *miss) {
  struct agent_state *state = context;

  if (!miss)
    return;
  pthread_mutex_lock(&state->metrics_mutex);
  le_voice_counts_near_miss(&state->voice_counts, miss->detected_ms);
  pthread_mutex_unlock(&state->metrics_mutex);
}

/*
 * Turn-begin sink. Recognition started for a turn, so snapshot the voice
 * history generation now. A clear that lands while the turn is still in
 * flight bumps the generation, which makes the eventual transcript or
 * pre-transcript failure stale: it is dropped instead of repopulating the
 * scrubbed ring. Capturing only at the terminal event (or when the transcript
 * callback starts) let a cleared in-flight turn reappear, which is a privacy
 * bug. Playback is single-flight, so one captured value covers the turn.
 */
static void voice_turn_begin(void *context, const struct le_voice_wake *wake)
{
    struct agent_state *state = context;

    pthread_mutex_lock(&state->metrics_mutex);
  state->turn_wake_counted = 0;
    if (wake) {
    char today[LE_VOICE_COUNTS_DATE_MAX];

        state->turn_wake = *wake;
        state->turn_wake_ms = wake->detected_ms
            ? wake->detected_ms : monotonic_milliseconds();
    /* An accepted wake is a retry or a re-wake if it lands inside either
     * window; the counts unit decides from the pending stamps. */
    voice_counts_today(today, sizeof(today));
    le_voice_counts_wake(&state->voice_counts, today, state->turn_wake_ms,
                         wake->playback_active);
    state->turn_wake_counted = 1;
    save_voice_counts(state);
    } else {
        memset(&state->turn_wake, 0, sizeof(state->turn_wake));
        state->turn_wake_ms = monotonic_milliseconds();
    }
    state->turn_wake_valid = 1;
    state->turn_end_of_playback_ms = 0;
    state->turn_playback_end_recorded = 0;
    state->turn_assistant_start_ms = 0;
    state->turn_assistant_end_ms = 0;
    /* A new turn owns fresh audio and a fresh record: whatever was still
     * waiting belongs to a turn that never completed. */
    turn_audio_discard_pending(state);
    state->turn_history_generation =
        le_voice_history_generation(&state->voice_history);
    state->turn_history_id = 0;
    pthread_mutex_unlock(&state->metrics_mutex);
}

/*
 * Pre-transcript outcome sink. A recognition failure, a superseded wake or a
 * recognition deadline now leaves a bounded record instead of disappearing.
 * Transcript-bearing turns arrive through voice_transcript.
 */
static void voice_outcome(void *context,
                          const struct le_voice_pipeline_outcome *outcome)
{
    struct agent_state *state = context;
    struct le_voice_turn_record record;
    int added;

    memset(&record, 0, sizeof(record));
    empty_steps(&record.steps);
    record.status = outcome->status;
    record.kind = outcome->follow_up
        ? LE_VOICE_TURN_FOLLOW_UP
        : (outcome->wake.playback_active ? LE_VOICE_TURN_BARGE_IN
                                         : LE_VOICE_TURN_WAKE);
    record.path = LE_VOICE_PATH_LOCAL;
    record.steps.wake_ms = 0;
    record.steps.capture_start_ms = 0;
    record.steps.transcript_ms = step_from_u64(outcome->stt_total_ms);
    /* A failed wake still shows the wake word, score and cutoff that opened
     * it; a reading the device did not report stays null. */
    record_wake(&record.wake, &outcome->wake);
  /* A wake that never carried a transcript is a felt false wake; a follow-up
   * turn has no wake of its own, so it never is one. */
  record.false_wake = !outcome->follow_up && record.transcript[0] == '\0';
    pthread_mutex_lock(&state->metrics_mutex);
  if (!outcome->follow_up && !state->turn_wake_counted) {
    /* The pipeline dropped this accepted wake before starting a turn, so the
     * turn-begin hook never counted it.  Count it here, before the turn, so
     * the retry and re-wake windows see it like any other wake. */
    char today[LE_VOICE_COUNTS_DATE_MAX];
    uint64_t at_ms = outcome->wake.detected_ms ? outcome->wake.detected_ms
                                               : monotonic_milliseconds();

    voice_counts_today(today, sizeof(today));
    le_voice_counts_wake(&state->voice_counts, today, at_ms,
                         outcome->wake.playback_active);
    save_voice_counts(state);
  }
  state->turn_wake_counted = 0;
    assign_conversation(state, &record, outcome->follow_up);
    /*
     * The generation captured at turn start, never the live value: a clear
     * that landed while the turn was in flight must keep its failure out of
     * the freshly cleared ring.
     */
  added = le_voice_history_add(&state->voice_history,
        state->turn_history_generation, &record);
    if (added == 1) {
        uint64_t record_id =
            le_voice_history_at(&state->voice_history, 0)->id;

        state->turn_history_id = record_id;
        turn_audio_attach_record(state, record_id, state->turn_wake_ms);
    note_voice_counts_record(state, &record);
    } else {
        state->turn_history_id = 0;
    }
    state->turn_wake_valid = 0;
    pthread_mutex_unlock(&state->metrics_mutex);
    le_log_info("agentd: voice turn %s before transcript follow_up=%s "
                "audio_ms=%llu processing_ms=%llu total_ms=%llu",
                le_voice_turn_status_name(outcome->status),
                outcome->follow_up ? "true" : "false",
                (unsigned long long)outcome->stt_audio_ms,
                (unsigned long long)outcome->stt_processing_ms,
                (unsigned long long)outcome->stt_total_ms);
}

static void voice_transcript(void *context, const char *text,
    const struct le_voice_pipeline_turn *turn)
{
    struct agent_state *state = context;
    char input[LE_LLM_TEXT_MAX];
    char reply[LE_LLM_TEXT_MAX];
    char error[256];
    unsigned long long generation;
    int continuation;
    int generated = 0;

    pthread_mutex_lock(&state->control_mutex);
    pthread_mutex_lock(&state->metrics_mutex);
    /*
     * The generation captured when recognition began, not the live value: a
     * clear that landed after this turn's recognition started but before the
     * transcript arrived must drop this record rather than let the cleared
     * transcript reappear.
     */
    generation = state->turn_history_generation;
    state->turn_history_id = 0;
    state->turn_tts_failed = 0;
    pthread_mutex_unlock(&state->metrics_mutex);
    /*
     * Timers are handled before the sign-in gate below, deliberately. They
     * need no language model, so a device with no LLM configured -- or no
     * internet -- can still set, cancel and silence one. Gating them behind
     * the model would make the one thing that works offline stop working.
     */
    int timer_result = handle_timer_intent(state, text, reply, sizeof(reply));
    if (timer_result) {
        state->follow_up_armed = 0;
        state->follow_up_depth = 0;
        pthread_mutex_lock(&state->metrics_mutex);
        /*
         * handle_timer_intent() speaks its own confirmation through
         * play_sentence(); a failed playback calls note_tts_failure(). Reflect
         * that in the recorded turn instead of always claiming completion, so
         * a timer reply that never reached the speaker is visible as tts_failed.
         */
        record_voice_turn(state,
                          timer_result < 0 ? LE_VOICE_TURN_ASSISTANT_FAILED :
                          state->turn_tts_failed ? LE_VOICE_TURN_TTS_FAILED
                                                 : LE_VOICE_TURN_COMPLETED,
                          generation, text, timer_result < 0 ? "" : reply,
                          turn);
        pthread_mutex_unlock(&state->metrics_mutex);
        pthread_mutex_unlock(&state->control_mutex);
        return;
    }
    {
        int stopped = handle_stop_intent(state, text, reply, sizeof(reply));
        if (stopped) {
            state->follow_up_armed = 0;
            state->follow_up_depth = 0;
            if (stopped < 0)
                (void)play_sentence(state, reply);
            pthread_mutex_lock(&state->metrics_mutex);
      record_voice_turn(state,
                stopped < 0 ? LE_VOICE_TURN_ASSISTANT_FAILED
                            : LE_VOICE_TURN_COMPLETED,
                generation, text, stopped < 0 ? "" : reply, turn);
            pthread_mutex_unlock(&state->metrics_mutex);
            pthread_mutex_unlock(&state->control_mutex);
            return;
        }
    }
    if (state->config.enabled &&
        state->auth_state == AUTH_SIGNED_IN) {
        continuation = turn->follow_up && state->follow_up_armed;
        state->follow_up_armed = 0;
        if (!continuation) {
            state->follow_up_depth = 0;
            state->previous_voice_user[0] = '\0';
            state->previous_voice_reply[0] = '\0';
        }
        if (continuation &&
        snprintf(input, sizeof(input),
                "Previous user: %s\nPrevious assistant: %s\n"
                "User follow-up: %s",
                state->previous_voice_user,
                state->previous_voice_reply, text) >=
                (int)sizeof(input))
            continuation = 0;
        if (!continuation)
            snprintf(input, sizeof(input), "%s", text);
        if (turn->whispered) {
            /* Whisper detection is opt-in. A whispered request is marked for
               the agent so the reply can match its quiet register. */
            char hinted[LE_LLM_TEXT_MAX];

            if (snprintf(hinted, sizeof(hinted),
                         "[The user whispered this request; answer briefly "
                         "and quietly.]\n%s", input) < (int)sizeof(hinted))
                snprintf(input, sizeof(input), "%s", hinted);
        }
        le_log_info(
            "agentd: transcript follow_up=%s whispered=%s "
            "detection_sample=%llu audio_ms=%llu processing_ms=%llu "
            "total_ms=%llu text_chars=%lu",
            turn->follow_up ? "true" : "false",
            turn->whispered ? "true" : "false",
            (unsigned long long)turn->detection_sample,
            (unsigned long long)turn->stt_audio_ms,
            (unsigned long long)turn->stt_processing_ms,
            (unsigned long long)turn->stt_total_ms,
            (unsigned long)strlen(text));
    if (generate_response(state, input,
                turn->endpoint && turn->transcript_received_ms >= 500
                    ? turn->transcript_received_ms - 500 : 0,
                reply, sizeof(reply),
                error, sizeof(error)) < 0) {
            /* A reply stopped while the model was still streaming fails to
               queue its next sentence; that is the owner's stop, not a fault. */
            if (le_voice_playback_cancelled(&state->playback))
                generated = -1;
            else
                le_log_warn("agentd: voice response failed: %s", error);
        } else {
            generated = 1;
        }
        /* Metrics are final here: STT is done and the response has been
           generated and dispatched. Keep successful turns so the UI can show
           a history that survives a reboot. */
        if (generated > 0) {
        pthread_mutex_lock(&state->metrics_mutex);
        {
            struct turn_record record;
            memset(&record, 0, sizeof(record));
            record.at_ms = wall_clock_milliseconds();
            snprintf(record.request_id, sizeof(record.request_id), "%s",
                     state->turn_request_id);
            record.stt_audio_ms = turn->stt_audio_ms;
            record.stt_processing_ms = turn->stt_processing_ms;
            record.stt_total_ms = turn->stt_total_ms;
            record.first_text_ms = state->first_text_ms;
            record.first_announce_ms = state->first_announce_ms;
            record.first_pcm_ms = state->first_pcm_ms;
            record.follow_up = turn->follow_up ? 1 : 0;
            append_history_record(state, &record);
            if (save_history_state(state, state->history_generation,
                                   state->turn_history,
                                   state->turn_history_next,
                                   state->turn_history_count) != 0)
                le_log_warn("agentd: turn history could not be persisted");
        }
        pthread_mutex_unlock(&state->metrics_mutex);
        }
        /*
         * Canonical private record. The transcript is what was recognised and
         * the response is the final reply actually spoken/displayed -- never
         * the augmented prompt or a raw provider error. A failed local speech
         * path is reported as tts_failed, an abandoned reply as cancelled, and
         * a response that could not be generated as assistant_failed.
         */
        pthread_mutex_lock(&state->metrics_mutex);
        if (generated < 0) {
            record_voice_turn(state, LE_VOICE_TURN_CANCELLED, generation,
                              text, "", turn);
        } else if (generated) {
            int status = state->turn_tts_failed
                ? LE_VOICE_TURN_TTS_FAILED
                : (le_voice_playback_cancelled(&state->playback)
                       ? LE_VOICE_TURN_CANCELLED : LE_VOICE_TURN_COMPLETED);

            record_voice_turn(state, status, generation, text, reply, turn);
        } else {
            record_voice_turn(state, LE_VOICE_TURN_ASSISTANT_FAILED, generation,
                              text, "", turn);
        }
        pthread_mutex_unlock(&state->metrics_mutex);
        if (generated > 0) {
            snprintf(state->previous_voice_user,
                     sizeof(state->previous_voice_user), "%.*s",
                     (int)sizeof(state->previous_voice_user) - 1, text);
            snprintf(state->previous_voice_reply,
                     sizeof(state->previous_voice_reply), "%.*s",
                     (int)sizeof(state->previous_voice_reply) - 1, reply);
            /* A reply the owner stopped is not waiting for an answer. */
            if (response_asks_question(reply) &&
                state->follow_up_depth < FOLLOW_UP_MAX_DEPTH &&
          le_voice_playback_wait_idle(&state->playback,
                    FOLLOW_UP_PLAYBACK_WAIT_MS) == 0 &&
                !le_voice_playback_cancelled(&state->playback)) {
                ++state->follow_up_depth;
                state->follow_up_armed = 1;
        if (le_voice_pipeline_request_follow_up(state->voice_pipeline) < 0)
                    state->follow_up_armed = 0;
            } else {
                state->follow_up_armed = 0;
                state->follow_up_depth = 0;
            }
        }
    }
    pthread_mutex_unlock(&state->control_mutex);
}

/* ---------------------- Stop without the wake word ---------------------- */

/*
 * Capture-thread callback for a stop window's final transcript. Only the
 * conservative local stop phrases count; anything else was room audio and is
 * dropped here without being logged, kept or sent anywhere.
 */
static int stop_window_heard(void *context, const char *text)
{
    struct agent_state *state = context;

    if (!le_stop_intent_matches(text))
        return 0;
    pthread_mutex_lock(&state->stop_mutex);
    snprintf(state->stop_text, sizeof(state->stop_text), "%s", text);
    state->stop_pending = 1;
    pthread_cond_signal(&state->stop_ready);
    pthread_mutex_unlock(&state->stop_mutex);
    return 1;
}

static int timer_ringing(struct agent_state *state, int *known)
{
    char response[LE_ADAPTER_MSG_MAX];
    int ringing = 0, remote = 0;

    *known = 0;
    if (adapter_call(state->timer_socket, STOP_TIMER_STATUS_TIMEOUT_MS,
                     "status", "{}", response,
                     sizeof(response)) != LE_ADAPTER_OK)
        return 0;
    *known = 1;
    ringing = timer_status_count(response, "ringing");
    remote = timer_status_count(response, "remote_ringing");
    return ringing + remote > 0;
}

/*
 * Stop windows only ever use the on-device recogniser. With a Wyoming
 * endpoint configured sttd would forward every window to another machine,
 * which is room audio leaving the device without the wake word: never.
 */
static int stop_engine_on_device(struct agent_state *state, int listening)
{
    char response[LE_ADAPTER_MSG_MAX], engine[48];
    uint64_t now = monotonic_milliseconds();

    /* sttd serves one client at a time: while a stop window is open it is
       busy with that window and cannot answer, so keep the verdict that
       opened it. A positive check is trusted for a while; a failed one (sttd
       busy with a wake turn, or not running) is retried soon. */
    if (listening)
        return state->stop_engine_on_device;
    if (state->stop_engine_checked_ms &&
        now - state->stop_engine_checked_ms <
            (state->stop_engine_on_device ? STOP_ENGINE_RECHECK_MS
                                          : STOP_ENGINE_RETRY_MS))
        return state->stop_engine_on_device;
    state->stop_engine_checked_ms = now;
    state->stop_engine_on_device =
        adapter_call(state->stt_socket, 1000, "status", NULL, response,
                     sizeof(response)) == LE_ADAPTER_OK &&
        json_get_string(response, "engine", engine, sizeof(engine)) == 1 &&
        (!strcmp(engine, "sherpa-onnx-zipformer") || !strcmp(engine, "mock"));
    return state->stop_engine_on_device;
}

/* "Stop" means: make the noise stop. Silence a ringing timer or alarm and
   end a reply that is playing; leave music and pending timers alone, as the
   wake-word stop does while something is ringing. */
static void act_on_heard_stop(struct agent_state *state, const char *text)
{
    char response[LE_ADAPTER_MSG_MAX];
    struct le_voice_turn_record record;
    int known, rang, replying, dismissed = 0, silenced = 0;

    rang = timer_ringing(state, &known);
    if (rang && adapter_call(state->timer_socket, 1000, "dismiss", "{}",
                             response, sizeof(response)) == LE_ADAPTER_OK)
        dismissed = 1;
    replying = le_voice_playback_pending(&state->playback);
    if (replying) {
        le_voice_playback_cancel(&state->playback);
        silenced = adapter_call(state->audio_socket, 1000, "stop_speech",
                                NULL, response, sizeof(response)) ==
                   LE_ADAPTER_OK;
    }
    le_log_info("agentd: stop without wake word: timer=%s reply=%s",
                rang ? (dismissed ? "dismissed" : "failed") : "none",
                replying ? (silenced ? "stopped" : "failed") : "none");
    if (!dismissed && !silenced)
        return;
    /* A stop that acted is a turn the owner should be able to see. It is
       added without touching the in-flight turn's own history slot. */
    memset(&record, 0, sizeof(record));
    record.status = LE_VOICE_TURN_COMPLETED;
    snprintf(record.transcript, sizeof(record.transcript), "%s", text);
    pthread_mutex_lock(&state->metrics_mutex);
  (void)le_voice_history_add(&state->voice_history,
        le_voice_history_generation(&state->voice_history), &record);
    pthread_mutex_unlock(&state->metrics_mutex);
}

static void *stop_watch_worker(void *argument)
{
    struct agent_state *state = argument;
    int listening = 0;

    for (;;) {
        struct timespec deadline;
        char text[sizeof(state->stop_text)];
        int pending, exiting, known, wanted = 0;

        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += (long)STOP_WATCH_INTERVAL_MS * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            ++deadline.tv_sec;
            deadline.tv_nsec -= 1000000000L;
        }
        pthread_mutex_lock(&state->stop_mutex);
        if (!state->stop_pending && !state->stop_thread_exit)
            (void)pthread_cond_timedwait(&state->stop_ready,
                                         &state->stop_mutex, &deadline);
        pending = state->stop_pending;
        state->stop_pending = 0;
        exiting = state->stop_thread_exit;
        snprintf(text, sizeof(text), "%s", state->stop_text);
        pthread_mutex_unlock(&state->stop_mutex);
        if (exiting)
            break;
        if (pending)
            act_on_heard_stop(state, text);
        if (state->config.stop_without_wake &&
            (le_voice_playback_pending(&state->playback) ||
             timer_ringing(state, &known)))
            wanted = stop_engine_on_device(state, listening);
        if (wanted != listening) {
            le_voice_pipeline_set_stop_listen(state->voice_pipeline, wanted);
            listening = wanted;
        }
    }
    le_voice_pipeline_set_stop_listen(state->voice_pipeline, 0);
    return NULL;
}

static int command_auth_start(struct agent_state *state, int fd,
                              unsigned long id)
{
    struct le_llm_http_request request;
    struct le_llm_http_response response;

    if (!state->provider->subscription_auth ||
        !state->provider->auth_start_request)
        return respond(fd, id, 0, "provider does not use device login");

    memset(&state->auth, 0, sizeof(state->auth));
    state->auth_error[0] = '\0';
    if (state->provider->auth_start_request(&request) < 0 ||
        http_call(state, &request, &response) < 0 ||
      state->provider->auth_start_response(response.status, response.body,
                                           &state->auth) < 0) {
        state->auth_state = AUTH_ERROR;
        strcpy(state->auth_error, "Unable to start ChatGPT device login");
        return respond(fd, id, 0, state->auth_error);
    }
    state->auth_state = AUTH_WAITING;
    state->next_auth_poll =
        time(NULL) + (time_t)state->poll_minimum;
    return command_status(state, fd, id);
}

static int command_auth_poll(struct agent_state *state, int fd,
                             unsigned long id)
{
    struct le_llm_http_request request;
    struct le_llm_http_response response;
    time_t now = time(NULL);
    int poll_result;

    if (!state->provider->subscription_auth ||
        !state->provider->auth_poll_request)
        return respond(fd, id, 0, "provider does not use device login");

    if (state->auth_state != AUTH_WAITING)
        return command_status(state, fd, id);
    if (now >= state->auth.expires_at) {
        state->auth_state = AUTH_ERROR;
        strcpy(state->auth_error, "Device login code expired");
        return command_status(state, fd, id);
    }
    if (now < state->next_auth_poll)
        return command_status(state, fd, id);
    state->next_auth_poll = now +
        (time_t)(state->auth.interval_seconds > state->poll_minimum
            ? state->auth.interval_seconds : state->poll_minimum);
    if (state->provider->auth_poll_request(&state->auth, &request) < 0 ||
        http_call(state, &request, &response) < 0) {
        state->auth_state = AUTH_ERROR;
        strcpy(state->auth_error, "ChatGPT login polling failed");
        return command_status(state, fd, id);
    }
    poll_result = state->provider->auth_poll_response(
        response.status, response.body, &state->auth);
    if (poll_result == 0)
        return command_status(state, fd, id);
    if (poll_result < 0 ||
      state->provider->token_exchange_request(&state->auth, &request) < 0 ||
        http_call(state, &request, &response) < 0 ||
      state->provider->token_response(response.status, response.body,
                                      &state->credentials) < 0 ||
      le_llm_credentials_save(state->credentials_path, &state->credentials) <
          0) {
        state->auth_state = AUTH_ERROR;
        strcpy(state->auth_error, "ChatGPT token exchange failed");
        return command_status(state, fd, id);
    }
    memset(&state->auth, 0, sizeof(state->auth));
    state->auth_state = AUTH_SIGNED_IN;
    state->auth_error[0] = '\0';
    return command_status(state, fd, id);
}

static int command_logout(struct agent_state *state, int fd,
                          unsigned long id)
{
    if (le_llm_credentials_remove(state->credentials_path) < 0)
        return respond(fd, id, 0, "Unable to remove credentials");
    le_llm_credentials_clear(&state->credentials);
    memset(&state->auth, 0, sizeof(state->auth));
    state->auth_state = AUTH_SIGNED_OUT;
    state->auth_error[0] = '\0';
    return command_status(state, fd, id);
}

static int command_configure(struct agent_state *state, const char *args,
                             int fd, unsigned long id)
{
    struct agent_config updated = state->config;
    char value[2048];
    int boolean;
    int parsed;
    int weather_changed = 0;

    parsed = json_get_bool(args, "enabled", &boolean);
    if (parsed < 0)
        return respond(fd, id, 0, "enabled must be a boolean");
    if (parsed > 0)
        updated.enabled = boolean;
    parsed = json_get_string(args, "provider", value, sizeof(value));
    if (parsed < 0 || (parsed > 0 &&
        strcmp(value, "openai-codex") && strcmp(value, "openai-compatible")))
        return respond(fd, id, 0, "unsupported provider");
    if (parsed > 0)
        strcpy(updated.provider, value);
    parsed = json_get_string(args, "model", value, sizeof(value));
    if (parsed < 0 || (parsed > 0 && (!value[0] || strlen(value) >=
                                     sizeof(updated.model))))
        return respond(fd, id, 0, "invalid model");
    if (parsed > 0)
        strcpy(updated.model, value);
    parsed = json_get_string(args, "prompt", value, sizeof(value));
    if (parsed < 0 || (parsed > 0 && (!value[0] || strlen(value) >=
                                     sizeof(updated.prompt))))
        return respond(fd, id, 0, "invalid prompt");
    if (parsed > 0)
        strcpy(updated.prompt, value);
    parsed = json_get_string(args, "home_location", value, sizeof(value));
    if (parsed < 0 || (parsed > 0 && strlen(value) >=
                       sizeof(updated.home_location)))
        return respond(fd, id, 0, "invalid home_location");
    if (parsed > 0)
        strcpy(updated.home_location, value);
    parsed = json_get_string(args, "latitude", value, sizeof(value));
    if (parsed < 0 || (parsed > 0 && !coordinate_valid(value, 90.0)))
        return respond(fd, id, 0, "latitude must be between -90 and 90");
    if (parsed > 0) {
        if (strcmp(updated.latitude, value))
            weather_changed = 1;
        strcpy(updated.latitude, value);
    }
    parsed = json_get_string(args, "longitude", value, sizeof(value));
    if (parsed < 0 || (parsed > 0 && !coordinate_valid(value, 180.0)))
        return respond(fd, id, 0, "longitude must be between -180 and 180");
    if (parsed > 0) {
        if (strcmp(updated.longitude, value))
            weather_changed = 1;
        strcpy(updated.longitude, value);
    }
    parsed = json_get_string(args, "weather_provider", value, sizeof(value));
    if (parsed < 0 || (parsed > 0 && strcmp(value, "open-meteo") &&
                       strcmp(value, "ukmo") && strcmp(value, "met-no") &&
                       strcmp(value, "off")))
        return respond(fd, id, 0,
                       "weather_provider must be open-meteo, ukmo, met-no or off");
    if (parsed > 0) {
        if (strcmp(updated.weather_provider, value))
            weather_changed = 1;
        strcpy(updated.weather_provider, value);
    }
    parsed = json_get_string(args, "clock_format", value, sizeof(value));
    if (parsed < 0 || (parsed > 0 && !le_clock_format_valid(value)))
        return respond(fd, id, 0, "clock_format must be 12 or 24");
    if (parsed > 0)
        strcpy(updated.clock_format, value);
    parsed = json_get_bool(args, "stop_without_wake", &boolean);
    if (parsed < 0)
        return respond(fd, id, 0, "stop_without_wake must be a boolean");
    if (parsed > 0)
        updated.stop_without_wake = boolean;
    parsed = json_get_string(args, "base_url", value, sizeof(value));
    if (parsed < 0 || (parsed > 0 &&
        (!endpoint_valid(value) || strlen(value) >= sizeof(state->credentials.base_url))))
        return respond(fd, id, 0, "invalid base_url");
    if (parsed > 0)
        strcpy(state->credentials.base_url, value);
    parsed = json_get_string(args, "api_key", value, sizeof(value));
    if (parsed < 0 || (parsed > 0 && strlen(value) >= sizeof(state->credentials.api_key)))
        return respond(fd, id, 0, "invalid api_key");
    if (parsed > 0) {
        memset(state->credentials.api_key, 0,
               sizeof(state->credentials.api_key));
        strcpy(state->credentials.api_key, value);
    }
    state->config = updated;
    state->provider = le_llm_provider_by_id(state->config.provider);
    if (!state->provider)
        return respond(fd, id, 0, "unsupported provider");
    /*
     * A reading already fetched belongs to the previous provider and location,
     * and refresh_weather() serves it for ten minutes. Without dropping it, a
     * provider change would answer from the old source while status already
     * reports the new one -- the reading is only correct for what it was
     * fetched for.
     */
    if (weather_changed) {
        state->weather_text[0] = '\0';
        state->weather_fetched = 0;
    }
    if (save_config(state) < 0)
        return respond(fd, id, 0, "unable to save agent configuration");
    if (!strcmp(state->config.provider, "openai-compatible")) {
        if (state->credentials.base_url[0] &&
            le_llm_credentials_save(state->credentials_path,
                                     &state->credentials) < 0)
            return respond(fd, id, 0, "unable to save local LLM credentials");
        state->auth_state = state->credentials.base_url[0]
            ? AUTH_SIGNED_IN : AUTH_SIGNED_OUT;
    } else {
        state->auth_state = state->credentials.access_token[0]
            ? AUTH_SIGNED_IN : AUTH_SIGNED_OUT;
    }
    return command_status(state, fd, id);
}

static void handle_client(struct agent_state *state, int client_fd)
{
    char message[LE_ADAPTER_MSG_MAX];
    char command[64];
    char *args = NULL;
    unsigned long id = 0;

    if (read_line(client_fd, message, sizeof(message)) < 0 ||
        le_adapter_parse_request(message, command, sizeof(command),
                                 &args, &id) < 0) {
        (void)respond(client_fd, id, 0, "malformed request");
        return;
    }
    /* History only takes metrics_mutex. Do not make a read-only history poll
       wait behind an in-flight provider request holding control_mutex. */
    if (!strcmp(command, "history") || !strcmp(command, "history_clear")) {
        if (!strcmp(command, "history_clear"))
            (void)command_history_clear(state, client_fd, id);
        else
            (void)command_history(state, client_fd, id);
        return;
    }
    if (!strcmp(command, "voice_history") ||
        !strcmp(command, "voice_history_entry") ||
        !strcmp(command, "voice_history_clear") ||
        !strcmp(command, "voice_history_generation") ||
      !strcmp(command, "voice_log_report") ||
      !strcmp(command, "voice_counts") ||
      !strcmp(command, "voice_counts_csv") ||
      !strcmp(command, "voice_near_miss") ||
      !strcmp(command, "voice_turn_false_wake")) {
        if (!strcmp(command, "voice_history_generation"))
            (void)command_voice_history_generation(state, client_fd, id);
        else if (!strcmp(command, "voice_history_clear"))
            (void)command_voice_history_clear(state, client_fd, id);
        else if (!strcmp(command, "voice_history_entry"))
            (void)command_voice_history_entry(state, args, client_fd, id);
        else if (!strcmp(command, "voice_log_report"))
      (void)command_voice_log_report(state, args, client_fd, id);
    else if (!strcmp(command, "voice_counts"))
      (void)command_voice_counts(state, client_fd, id);
    else if (!strcmp(command, "voice_counts_csv"))
      (void)command_voice_counts_csv(state, client_fd, id);
    else if (!strcmp(command, "voice_near_miss"))
      (void)command_voice_near_miss(state, args, client_fd, id);
    else if (!strcmp(command, "voice_turn_false_wake"))
      (void)command_voice_turn_false_wake(state, args, client_fd, id);
        else
            (void)command_voice_history(state, args, client_fd, id);
        return;
    }
    pthread_mutex_lock(&state->control_mutex);
    if (!strcmp(command, "status"))
        (void)command_status(state, client_fd, id);
    else if (!strcmp(command, "auth_start"))
        (void)command_auth_start(state, client_fd, id);
    else if (!strcmp(command, "auth_poll"))
        (void)command_auth_poll(state, client_fd, id);
    else if (!strcmp(command, "logout"))
        (void)command_logout(state, client_fd, id);
    else if (!strcmp(command, "configure"))
        (void)command_configure(state, args, client_fd, id);
    else if (!strcmp(command, "voice_log_settings"))
        (void)command_voice_log_settings(state, args, client_fd, id);
    else if (!strcmp(command, "respond"))
        (void)command_respond(state, args, client_fd, id);
    else
        (void)respond(client_fd, id, 0, "unknown command");
    pthread_mutex_unlock(&state->control_mutex);
}

struct agent_client_job {
    struct agent_state *state;
    int client_fd;
    sem_t *slots;
    pthread_mutex_t *mutex;
    int *done;
    int slot;
};

static void *agent_client_worker(void *argument)
{
    struct agent_client_job *job = argument;

    handle_client(job->state, job->client_fd);
    close(job->client_fd);
    pthread_mutex_lock(job->mutex);
    job->done[job->slot] = 1;
    pthread_mutex_unlock(job->mutex);
    sem_post(job->slots);
    free(job);
    return NULL;
}

/*
 * The local turn path: playback, the wake/STT pipeline, the stop watcher and
 * keep-audio capture. Every socket it opens belongs to the local voice owner,
 * so --voice-log-only skips the whole block: esphomed owns those sockets in
 * Home Assistant mode and two capture paths would answer one utterance twice.
 * Cleans up what it started and returns -1 when the pipeline cannot run.
 */
static int start_local_pipeline(struct agent_state *state)
{
  if (le_voice_playback_start(&state->playback, play_queued_sentence, state) <
      0)
        return -1;
    state->voice_pipeline = le_voice_pipeline_start(
        state->wake_socket, state->stt_socket, voice_transcript, state);
    if (!state->voice_pipeline) {
        le_voice_playback_stop(&state->playback);
        return -1;
    }
  le_voice_pipeline_set_outcome_callback(state->voice_pipeline, voice_outcome,
                                         state);
  le_voice_pipeline_set_turn_begin_callback(state->voice_pipeline,
                                            voice_turn_begin, state);
  le_voice_pipeline_set_near_miss_callback(state->voice_pipeline,
                                           voice_near_miss, state);
    /* Register the sink before enabling capture so no finished turn is lost. */
  le_voice_pipeline_set_turn_audio_callback(state->voice_pipeline,
                                            voice_turn_audio, state);
    if (agent_apply_keep_audio(state, state->config.keep_audio) < 0) {
        le_log_warn("agentd: keep audio unavailable (out of memory)");
        state->config.keep_audio = 0;
    }
    if (state->config.keep_audio)
        le_log_info("agentd: voice log keeps turn audio");
    if (pthread_mutex_init(&state->stop_mutex, NULL) == 0) {
        if (pthread_cond_init(&state->stop_ready, NULL) == 0) {
            if (pthread_create(&state->stop_thread, NULL,
                               stop_watch_worker, state) == 0)
                state->stop_thread_started = 1;
            else
                pthread_cond_destroy(&state->stop_ready);
        }
        if (!state->stop_thread_started)
            pthread_mutex_destroy(&state->stop_mutex);
    }
    /* Without the watcher no stop window ever opens; the wake-word stop is
       unaffected, so this degrades rather than failing the assistant. */
    if (state->stop_thread_started)
    le_voice_pipeline_set_stop_callback(state->voice_pipeline,
                                        stop_window_heard, state);
    else
        le_log_warn("agentd: stop without wake word unavailable");
    if (read_noise_suppression(state)) {
        le_voice_pipeline_set_noise_suppression(state->voice_pipeline, 1);
        le_log_info("agentd: noise suppression on");
    }
    le_voice_pipeline_set_whisper_detection(
        state->voice_pipeline,
        getenv("LE_VOICE_WHISPER_DETECT") &&
            !strcmp(getenv("LE_VOICE_WHISPER_DETECT"), "1"));
    return 0;
}

int main(int argc, char **argv)
{
    struct agent_state state;
    const char *poll_minimum;
    int listener;
    int i;
    pthread_t client_threads[LE_AGENT_CLIENT_WORKERS];
    int client_in_use[LE_AGENT_CLIENT_WORKERS] = {0};
    int client_done[LE_AGENT_CLIENT_WORKERS] = {0};
    pthread_mutex_t client_mutex;
    sem_t client_slots;

    memset(&state, 0, sizeof(state));
    le_voice_history_init(&state.voice_history);
  le_voice_counts_init(&state.voice_counts);
    strcpy(state.socket_path, DEFAULT_AGENT_SOCKET);
    strcpy(state.config_path, DEFAULT_AGENT_CONFIG);
    strcpy(state.credentials_path, DEFAULT_AGENT_CREDENTIALS);
    strcpy(state.curl_path, DEFAULT_CURL);
    strcpy(state.audio_socket, DEFAULT_AUDIO_SOCKET);
    strcpy(state.timer_socket, DEFAULT_TIMER_SOCKET);
    strcpy(state.radio_socket, DEFAULT_RADIO_SOCKET);
    strcpy(state.media_status, DEFAULT_MEDIA_STATUS);
    strcpy(state.web_config_path, DEFAULT_WEB_CONFIG);
    strcpy(state.tts_socket, DEFAULT_TTS_SOCKET);
    strcpy(state.wake_socket, DEFAULT_WAKE_SOCKET);
    strcpy(state.stt_socket, DEFAULT_STT_SOCKET);
    strcpy(state.tts_first_pcm_file, DEFAULT_TTS_FIRST_PCM_FILE);
    state.poll_minimum = 3;
    for (i = 1; i < argc; ++i) {
        const char *value = i + 1 < argc ? argv[i + 1] : NULL;

        if (!strcmp(argv[i], "--socket") && value) {
            snprintf(state.socket_path, sizeof(state.socket_path),
                     "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--config") && value) {
            snprintf(state.config_path, sizeof(state.config_path),
                     "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--web-config") && value) {
            snprintf(state.web_config_path, sizeof(state.web_config_path),
                     "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--credentials") && value) {
            snprintf(state.credentials_path,
                     sizeof(state.credentials_path), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--curl") && value) {
            snprintf(state.curl_path, sizeof(state.curl_path),
                     "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--audio-socket") && value) {
            snprintf(state.audio_socket, sizeof(state.audio_socket),
                     "%s", argv[++i]);
        } else if ((!strcmp(argv[i], "--radio-socket") ||
                    !strcmp(argv[i], "--media-status")) && value) {
            char *target = !strcmp(argv[i], "--radio-socket")
                ? state.radio_socket : state.media_status;
            if (strlen(value) >= sizeof(state.radio_socket))
                return 2;
            strcpy(target, argv[++i]);
        } else if (!strcmp(argv[i], "--timer-socket") && value) {
            snprintf(state.timer_socket, sizeof(state.timer_socket),
                     "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--tts-socket") && value) {
            snprintf(state.tts_socket, sizeof(state.tts_socket),
                     "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--wake-socket") && value) {
            snprintf(state.wake_socket, sizeof(state.wake_socket),
                     "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--stt-socket") && value) {
            snprintf(state.stt_socket, sizeof(state.stt_socket),
                     "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--tts-first-pcm-file") && value) {
            snprintf(state.tts_first_pcm_file,
                     sizeof(state.tts_first_pcm_file),
                     "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--voice-log-only")) {
            state.voice_log_only = 1;
        } else {
            fprintf(stderr,
                    "usage: %s [--socket PATH] [--config PATH] "
                    "[--credentials PATH] [--curl PATH] "
                    "[--audio-socket PATH] [--tts-socket PATH] "
                    "[--wake-socket PATH] [--stt-socket PATH] "
                    "[--timer-socket PATH] [--radio-socket PATH] "
                    "[--media-status PATH] "
                    "[--tts-first-pcm-file PATH] [--voice-log-only]\n",
                    argv[0]);
            return 2;
        }
    }
    le_log_init("agentd", argc, argv);
    poll_minimum = getenv("LE_AGENT_AUTH_POLL_MIN_SECONDS");
    if (poll_minimum) {
        char *end;
        unsigned long value = strtoul(poll_minimum, &end, 10);

        if (!*end && value <= 30)
            state.poll_minimum = (unsigned int)value;
    }
    if (snprintf(state.history_generation_path,
                 sizeof(state.history_generation_path), "%s.history-generation",
                 state.config_path) >=
        (int)sizeof(state.history_generation_path))
        return 1;
  if (snprintf(state.voice_counts_path, sizeof(state.voice_counts_path),
               "%s.voice-counts",
               state.config_path) >= (int)sizeof(state.voice_counts_path))
    return 1;
  /*
   * The daily totals survive a restart; the session counters do not, because
   * the counts unit never persists them.  A missing or corrupt file is a log
   * line, never a fatal start: the assistant must still answer.
   */
  {
    int loaded =
        le_voice_counts_load(&state.voice_counts, state.voice_counts_path);

    if (loaded < 0)
      le_log_warn("agentd: voice counts file is unreadable; starting empty");
    else if (loaded == 0)
      le_log_info("agentd: no voice counts yet");
  }
    state.history_generation = 1;
    if (load_history(&state) < 0) {
        char backup[sizeof(state.history_generation_path) + 5];
        FILE *file;
        unsigned long long saved;
        int loaded = 0;

        snprintf(backup, sizeof(backup), "%s.bak",
                 state.history_generation_path);
        /* A JSON backup contains the recoverable turn ring, not just a counter. */
        if (load_history_file(&state, backup) == 0)
            loaded = 1;
        if (!loaded) {
            file = fopen(state.history_generation_path, "r");
            if (file) {
                if (fscanf(file, "%llu", &saved) == 1 && saved) {
                    state.history_generation = saved;
                    loaded = 1;
                }
                fclose(file);
            }
        }
        if (!loaded) {
            file = fopen(backup, "r");
            if (file) {
                if (fscanf(file, "%llu", &saved) == 1 && saved)
                    state.history_generation = saved;
                fclose(file);
            }
        }
    }
    load_config(&state);
    state.provider = le_llm_provider_by_id(state.config.provider);
    if (!state.provider)
        return 1;
    if (le_llm_credentials_load(state.credentials_path,
                                &state.credentials) == 0)
        state.auth_state = AUTH_SIGNED_IN;
    else
        state.auth_state = AUTH_SIGNED_OUT;
    signal(SIGINT, stop_handler);
    signal(SIGTERM, stop_handler);
    signal(SIGPIPE, SIG_IGN);
    /* Before any worker thread: installs the TZ buffer the turns update. */
    agent_timezone_follow(state.web_config_path);
    if (pthread_mutex_init(&state.control_mutex, NULL) != 0)
        return 1;
    if (pthread_mutex_init(&state.metrics_mutex, NULL) != 0) {
        pthread_mutex_destroy(&state.control_mutex);
        return 1;
    }
    if (pthread_mutex_init(&state.turn_audio_mutex, NULL) != 0) {
        pthread_mutex_destroy(&state.metrics_mutex);
        pthread_mutex_destroy(&state.control_mutex);
        return 1;
    }
    if (pthread_mutex_init(&client_mutex, NULL) != 0) {
        pthread_mutex_destroy(&state.turn_audio_mutex);
        pthread_mutex_destroy(&state.metrics_mutex);
        pthread_mutex_destroy(&state.control_mutex);
        return 1;
    }
    if (sem_init(&client_slots, 0, LE_AGENT_CLIENT_WORKERS) != 0) {
        pthread_mutex_destroy(&client_mutex);
        pthread_mutex_destroy(&state.turn_audio_mutex);
        pthread_mutex_destroy(&state.metrics_mutex);
        pthread_mutex_destroy(&state.control_mutex);
        return 1;
    }
    listener = le_adapter_listen(state.socket_path);
    if (listener < 0) {
        le_log_perr("agentd: listen");
        goto fail_mutex;
    }
    if (!state.voice_log_only && start_local_pipeline(&state) < 0) {
        close(listener);
        unlink(state.socket_path);
        goto fail_mutex;
    }
    le_log_info("agentd: ready socket=%s provider=%s%s",
                state.socket_path, state.provider->id,
                state.voice_log_only ? " voice-log-only" : "");
    while (running) {
        int client_fd = le_adapter_accept(listener);
        int slot = -1;

        if (client_fd < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        {
            int slot_wait;
            do
                slot_wait = sem_wait(&client_slots);
            while (slot_wait < 0 && errno == EINTR && running);
            if (slot_wait < 0 || !running) {
                close(client_fd);
                break;
            }
        }
        pthread_mutex_lock(&client_mutex);
        for (i = 0; i < LE_AGENT_CLIENT_WORKERS; ++i) {
            if (client_in_use[i] && client_done[i]) {
                pthread_t completed = client_threads[i];
                client_in_use[i] = 0;
                client_done[i] = 0;
                pthread_mutex_unlock(&client_mutex);
                pthread_join(completed, NULL);
                pthread_mutex_lock(&client_mutex);
            }
        }
        for (i = 0; i < LE_AGENT_CLIENT_WORKERS; ++i) {
            if (!client_in_use[i]) {
                slot = i;
                client_in_use[i] = 1;
                client_done[i] = 0;
                break;
            }
        }
        pthread_mutex_unlock(&client_mutex);
        if (slot < 0) {
            close(client_fd);
            sem_post(&client_slots);
            continue;
        }
        {
            struct agent_client_job *job = calloc(1, sizeof(*job));
            if (!job) {
                pthread_mutex_lock(&client_mutex);
                client_in_use[slot] = 0;
                pthread_mutex_unlock(&client_mutex);
                close(client_fd);
                sem_post(&client_slots);
                continue;
            }
            job->state = &state;
            job->client_fd = client_fd;
            job->slots = &client_slots;
            job->mutex = &client_mutex;
            job->done = client_done;
            job->slot = slot;
            if (pthread_create(&client_threads[slot], NULL,
                               agent_client_worker, job) != 0) {
                free(job);
                pthread_mutex_lock(&client_mutex);
                client_in_use[slot] = 0;
                pthread_mutex_unlock(&client_mutex);
                close(client_fd);
                sem_post(&client_slots);
            }
        }
    }
    close(listener);
    unlink(state.socket_path);
    for (i = 0; i < LE_AGENT_CLIENT_WORKERS; ++i)
        if (client_in_use[i])
            pthread_join(client_threads[i], NULL);
    sem_destroy(&client_slots);
    pthread_mutex_destroy(&client_mutex);
    if (state.stop_thread_started) {
        pthread_mutex_lock(&state.stop_mutex);
        state.stop_thread_exit = 1;
        pthread_cond_signal(&state.stop_ready);
        pthread_mutex_unlock(&state.stop_mutex);
        pthread_join(state.stop_thread, NULL);
        pthread_cond_destroy(&state.stop_ready);
        pthread_mutex_destroy(&state.stop_mutex);
    }
    le_voice_pipeline_stop(state.voice_pipeline);
    /* Both are NULL-safe, but they destroy their synchronisation only when
       they were started, so voice-log-only mode must not touch playback. */
    if (!state.voice_log_only)
        le_voice_playback_stop(&state.playback);
    le_llm_credentials_clear(&state.credentials);
    memset(&state.auth, 0, sizeof(state.auth));
    free(state.pending_turn_audio);
    state.pending_turn_audio = NULL;
    pthread_mutex_destroy(&state.turn_audio_mutex);
    pthread_mutex_destroy(&state.metrics_mutex);
    pthread_mutex_destroy(&state.control_mutex);
    return running ? 1 : 0;

fail_mutex:
    sem_destroy(&client_slots);
    pthread_mutex_destroy(&client_mutex);
    free(state.pending_turn_audio);
    pthread_mutex_destroy(&state.turn_audio_mutex);
    pthread_mutex_destroy(&state.metrics_mutex);
    pthread_mutex_destroy(&state.control_mutex);
    return 1;
}
