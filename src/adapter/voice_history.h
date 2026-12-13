#ifndef LIBREECHO_VOICE_HISTORY_H
#define LIBREECHO_VOICE_HISTORY_H

/*
 * Canonical, private recent voice-turn history.
 *
 * This unit is the single bounded store for recent voice turns shown by the
 * control centre: local wake/follow-up turns and turns reported by the Home
 * Assistant satellite.  It is deliberately RAM-only: the transcript and the
 * final human-facing reply live here and are never written through the
 * existing persisted latency history file.  Records carry a stable numeric id,
 * a conversation id and a stable ISO-8601 timestamp assigned once at insertion
 * time.
 *
 * Fifty turns are kept, grouped by conversation.  Only the newest ten retain
 * their text: older records keep their metadata (ids, status, steps, wake) but
 * their transcript and response are scrubbed as soon as they leave that
 * window.
 *
 * The status vocabulary is shared with the voice pipeline so a turn reported
 * by either layer is expressed the same way.
 */

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define LE_VOICE_HISTORY_CAPACITY 50U
/* Only the newest turns keep their text; older metadata survives the scrub. */
#define LE_VOICE_HISTORY_TEXT_WINDOW 10U
/* A step or a value that was never measured; serialized as null. */
#define LE_VOICE_STEP_EMPTY INT32_MIN
/* Canonical bounded text: matches the live pipeline's user/reply limits. */
#define LE_VOICE_HISTORY_TRANSCRIPT_MAX 768U
#define LE_VOICE_HISTORY_RESPONSE_MAX 1536U
#define LE_VOICE_HISTORY_TIMESTAMP_MAX 40U
#define LE_VOICE_HISTORY_REQUEST_ID_MAX 64U
#define LE_VOICE_HISTORY_REASON_MAX 48U
/* The waked model id that fired, and Home Assistant's own identifiers. */
#define LE_VOICE_HISTORY_WAKE_WORD_MAX 48U
#define LE_VOICE_HISTORY_HA_CONVERSATION_MAX 64U
#define LE_VOICE_HISTORY_HA_ERROR_CODE_MAX 48U
/*
 * Wire budget.  A page of full canonical text cannot fit a 4096-byte adapter
 * message, so the collection route exposes a bounded preview of each text and
 * the per-record route returns the full bounded text one record at a time.
 *
 * The detail entry is the widest reply: with every string at its bound and
 * every preview/detail byte escaped the way the writer assumes (two bytes per
 * byte), its worst case is 4491 bytes at a 1024-byte reply limit, which does
 * not fit the 4045-byte payload left by the adapter envelope
 * ({"v":1,"id":<19>,"ok":true,"data":<payload>}\n inside 4096).  The reply
 * limit is therefore 768, keeping the worst case inside the envelope; the
 * test pins that it stays there.
 */
#define LE_VOICE_HISTORY_PREVIEW_CHARS 120U
#define LE_VOICE_HISTORY_DETAIL_TRANSCRIPT_CHARS 512U
#define LE_VOICE_HISTORY_DETAIL_RESPONSE_CHARS 768U

enum le_voice_turn_status {
    LE_VOICE_TURN_NONE = 0,
    LE_VOICE_TURN_COMPLETED,
    LE_VOICE_TURN_STT_FAILED,
    LE_VOICE_TURN_ASSISTANT_FAILED,
    LE_VOICE_TURN_TTS_FAILED,
    LE_VOICE_TURN_CANCELLED,
    LE_VOICE_TURN_TIMED_OUT,
    LE_VOICE_TURN_REJECTED,
    LE_VOICE_TURN_SELF_WAKE
};

enum le_voice_turn_kind {
    LE_VOICE_TURN_WAKE = 0,
    LE_VOICE_TURN_FOLLOW_UP,
    LE_VOICE_TURN_BARGE_IN
};

enum le_voice_log_path {
    LE_VOICE_PATH_LOCAL = 0,
    LE_VOICE_PATH_HOME_ASSISTANT
};

/* Named stages so callers do not index le_voice_log_steps directly.  Every
 * value is milliseconds after the wake and never negative. */
enum le_voice_log_step {
    LE_VOICE_STEP_WAKE = 0,
    LE_VOICE_STEP_CAPTURE_START,
    LE_VOICE_STEP_SPEECH_START,
    LE_VOICE_STEP_END_OF_SPEECH,
    LE_VOICE_STEP_TRANSCRIPT,
    LE_VOICE_STEP_ASSISTANT_START,
    LE_VOICE_STEP_ASSISTANT_END,
    LE_VOICE_STEP_FIRST_REPLY_AUDIO,
    LE_VOICE_STEP_END_OF_PLAYBACK
};

struct le_voice_log_steps {
    int32_t wake_ms;              /* 0 for a turn that started at the wake */
    int32_t capture_start_ms;     /* when command audio really began */
    int32_t speech_start_ms;
    int32_t end_of_speech_ms;
    int32_t transcript_ms;
    int32_t assistant_start_ms;
    int32_t assistant_end_ms;
    int32_t first_reply_audio_ms;
    int32_t end_of_playback_ms;
};

/*
 * The wake that opened the turn.  A reading the device never reported keeps
 * its *_reported flag clear and is serialized as null, never as zero: the
 * Home Assistant path reports no score, and a follow-up turn has no wake.
 */
struct le_voice_log_wake {
    char word[LE_VOICE_HISTORY_WAKE_WORD_MAX + 1U];
    int score_reported;
    float score;
    int cutoff_reported;
    float cutoff;
    int playback_active;          /* the wake fired while a reply played */
    int32_t pre_roll_ms;          /* command audio before the wake; EMPTY=null */
};

/* Home Assistant's side of the turn.  Only meaningful for path
 * home_assistant; the detail entry is null for a local turn. */
struct le_voice_log_home_assistant {
    char conversation_id[LE_VOICE_HISTORY_HA_CONVERSATION_MAX + 1U];
    int continue_conversation;
    int streamed_reply;
    /* HA's fixed error code, sanitized to [A-Za-z0-9_.-]; its free text is
     * never stored. */
    char error_code[LE_VOICE_HISTORY_HA_ERROR_CODE_MAX + 1U];
};

struct le_voice_turn_record {
    uint64_t id;                                   /* stable, assigned on add */
    uint64_t conversation_id;                      /* groups a wake and its follow-ups */
    uint32_t turn_index;                           /* 0 for the wake turn */
    int kind;                                      /* enum le_voice_turn_kind */
    int path;                                      /* enum le_voice_log_path */
    int status;
    char reason[LE_VOICE_HISTORY_REASON_MAX];      /* safe fixed text only */
    char request_id[LE_VOICE_HISTORY_REQUEST_ID_MAX]; /* local request or HA run id */
    char timestamp[LE_VOICE_HISTORY_TIMESTAMP_MAX]; /* stable, ISO-8601 */
    struct le_voice_log_steps steps;
    struct le_voice_log_wake wake;
    struct le_voice_log_home_assistant home_assistant;
    char transcript[LE_VOICE_HISTORY_TRANSCRIPT_MAX];
    char response[LE_VOICE_HISTORY_RESPONSE_MAX];
    int transcript_truncated;
    int response_truncated;
    /* The one-tap "false wake" mark, or an empty transcript that counts as a
     * felt false wake by itself. Set once; a repeat mark changes nothing. */
    int false_wake;
};

struct le_voice_history {
    struct le_voice_turn_record records[LE_VOICE_HISTORY_CAPACITY];
    unsigned next;                 /* write cursor */
    unsigned count;                /* 0..capacity */
    uint64_t next_id;              /* next stable id */
    uint64_t next_conversation_id; /* next conversation id */
    unsigned long long generation; /* bumped by clear */
};

/* Lifecycle. */
void le_voice_history_init(struct le_voice_history *history);

/* Current clear generation.  A turn captures this before it starts and passes
 * it back to le_voice_history_add() so a completion that lands after a clear
 * cannot resurrect the scrubbed turn. */
unsigned long long le_voice_history_generation(
    const struct le_voice_history *history);

/* Scrub every record immediately and bump the generation.  Idempotent. */
void le_voice_history_clear(struct le_voice_history *history);

/* Allocate a new conversation id. */
uint64_t le_voice_history_new_conversation(struct le_voice_history *history);

/* Append a terminal turn.
 * Returns 1 when stored, 0 when 'generation' is stale (the turn predates the
 * most recent clear), -1 on an invalid status or malformed record.  The record
 * id is assigned here; the caller's id field is ignored.  Timestamp is taken
 * from the record when set, otherwise stamped from the wall clock.  The turn
 * that leaves the newest ten loses its text.  The Home Assistant error code is
 * sanitized here, so no other layer has to trust it. */
int le_voice_history_add(struct le_voice_history *history,
                         unsigned long long generation,
                         const struct le_voice_turn_record *record);

/* Upgrade the status of an already-stored record exactly once (e.g. a reply
 * that was later reported as a speech failure).  Only id/timestamp are
 * immutable. Returns 1 when updated, 0 when the id is unknown or stale. */
int le_voice_history_set_status(struct le_voice_history *history,
                                unsigned long long generation, uint64_t id,
                                int status, const char *reason);

/* Mark a stored turn as a felt false wake. Returns 1 when this call newly set
 * the flag, 0 when the id is unknown, the generation is stale or the turn was
 * already marked, so a repeated one-tap mark counts once. */
int le_voice_history_set_false_wake(struct le_voice_history *history,
                                    unsigned long long generation, uint64_t id);

/* Set one step on a stored record. Returns 1 when updated, 0 when the id is
 * unknown or the generation is stale. */
int le_voice_history_set_step(struct le_voice_history *history,
                              unsigned long long generation, uint64_t id,
                              int step, int32_t ms);

unsigned le_voice_history_count(const struct le_voice_history *history);

/* Newest-first access: index 0 is the most recent record, NULL if absent. */
const struct le_voice_turn_record *le_voice_history_at(
    const struct le_voice_history *history, unsigned newest_index);
const struct le_voice_turn_record *le_voice_history_find(
    const struct le_voice_history *history, uint64_t id);

/* Text helpers (bounded, control-character safe). */
void le_voice_history_copy_text(char *destination, size_t size,
                                const char *source, int *truncated);
void le_voice_history_timestamp(char *out, size_t size, time_t when);

/* Status vocabulary. */
const char *le_voice_turn_status_name(int status);
/* Fixed, human-safe reason for a failed status, or NULL for completed/none.
 * Never carries provider diagnostics. */
const char *le_voice_turn_status_reason(int status);
int le_voice_turn_status_valid(int status);

/* Filter for the paged collection. path and status are an enum value or -1
 * for "any". An explicit status always wins; otherwise wakes_all selects
 * whether rejected wakes and self-wakes are included (they are hidden by
 * default). */
struct le_voice_history_filter {
    int path;      /* enum le_voice_log_path, or -1 */
    int status;    /* enum le_voice_turn_status, or -1 */
    int wakes_all;
};

/* Paged collection, newest first. offset is the number of newest matching
 * records already returned. Fills whole summary records (metadata plus the
 * bounded transcript and reply previews) until the next one would not fit;
 * *next_offset is 0 when the last matching record was returned. Returns the
 * body length or -1 when even one record cannot fit. A NULL filter keeps every
 * record, matching the unfiltered page. */
int le_voice_history_serialize_page(const struct le_voice_history *history,
                                    unsigned offset, char *out, size_t size,
                                    unsigned *next_offset);
int le_voice_history_serialize_filtered_page(
    const struct le_voice_history *history, unsigned offset,
    const struct le_voice_history_filter *filter, char *out, size_t size,
    unsigned *next_offset);
/* -1 when the id is unknown, -2 when the buffer cannot hold the bounded
 * record. */
int le_voice_history_serialize_entry(const struct le_voice_history *history,
                                     uint64_t id, char *out, size_t size);
/* Detail entry plus "audio":true|false; audio < 0 omits the field. */
int le_voice_history_serialize_entry_audio(const struct le_voice_history *history,
                                           uint64_t id, int audio, char *out,
                                           size_t size);

#endif
