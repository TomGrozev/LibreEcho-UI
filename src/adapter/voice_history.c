#define _POSIX_C_SOURCE 200809L

#include "voice_history.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static uint64_t now_seconds(void)
{
    return (uint64_t)time(NULL);
}

void le_voice_history_init(struct le_voice_history *history)
{
    if (!history)
        return;
    memset(history, 0, sizeof(*history));
    history->next_id = 1;
    history->next_conversation_id = 1;
    history->generation = 1;
}

uint64_t le_voice_history_new_conversation(struct le_voice_history *history)
{
    uint64_t id;

    if (!history)
        return 0;
    /* Zero is never a conversation id; clear leaves the counter alone so a
     * conversation that survives a clear cannot collide with a later one. */
    id = history->next_conversation_id ? history->next_conversation_id : 1U;
    history->next_conversation_id = id + 1U;
    if (history->next_conversation_id == 0)
        history->next_conversation_id = 1U;
    return id;
}

unsigned long long le_voice_history_generation(
    const struct le_voice_history *history)
{
    return history ? history->generation : 0;
}

void le_voice_history_clear(struct le_voice_history *history)
{
    unsigned long long next;

    if (!history)
        return;
    memset(history->records, 0, sizeof(history->records));
    history->next = 0;
    history->count = 0;
    next = history->generation + 1;
    if (!next)
        next = 1;
    history->generation = next;
}

unsigned le_voice_history_count(const struct le_voice_history *history)
{
    return history ? history->count : 0;
}

const struct le_voice_turn_record *le_voice_history_at(
    const struct le_voice_history *history, unsigned newest_index)
{
    unsigned index;

    if (!history || newest_index >= history->count)
        return NULL;
    index = (history->next + LE_VOICE_HISTORY_CAPACITY - 1U - newest_index) %
            LE_VOICE_HISTORY_CAPACITY;
    return &history->records[index];
}

const struct le_voice_turn_record *le_voice_history_find(
    const struct le_voice_history *history, uint64_t id)
{
    unsigned i;

    for (i = 0; i < le_voice_history_count(history); ++i) {
        const struct le_voice_turn_record *record =
            le_voice_history_at(history, i);

        if (record && record->id == id)
            return record;
    }
    return NULL;
}

int le_voice_turn_status_valid(int status)
{
    return status >= LE_VOICE_TURN_COMPLETED &&
           status <= LE_VOICE_TURN_SELF_WAKE;
}

const char *le_voice_turn_status_name(int status)
{
    switch (status) {
    case LE_VOICE_TURN_COMPLETED: return "completed";
    case LE_VOICE_TURN_STT_FAILED: return "stt_failed";
    case LE_VOICE_TURN_ASSISTANT_FAILED: return "assistant_failed";
    case LE_VOICE_TURN_TTS_FAILED: return "tts_failed";
    case LE_VOICE_TURN_CANCELLED: return "cancelled";
    case LE_VOICE_TURN_TIMED_OUT: return "timed_out";
    case LE_VOICE_TURN_REJECTED: return "rejected";
    case LE_VOICE_TURN_SELF_WAKE: return "self_wake";
    default: return "unknown";
    }
}

const char *le_voice_turn_status_reason(int status)
{
    switch (status) {
    case LE_VOICE_TURN_STT_FAILED: return "speech not recognised";
    case LE_VOICE_TURN_ASSISTANT_FAILED: return "assistant failed";
    case LE_VOICE_TURN_TTS_FAILED: return "speech playback failed";
    case LE_VOICE_TURN_CANCELLED: return "cancelled";
    case LE_VOICE_TURN_TIMED_OUT: return "timed out";
    case LE_VOICE_TURN_REJECTED: return "wake not confirmed";
    case LE_VOICE_TURN_SELF_WAKE: return "own reply";
    default: return NULL;
    }
}

/*
 * Length of the valid UTF-8 sequence starting at 'bytes' (a NUL-terminated
 * buffer), or 0 when the lead byte is invalid, a continuation byte is missing,
 * or the sequence is cut short by the end of the string. Overlong, surrogate
 * and out-of-range encodings are rejected so a decoded length is always safe.
 */
static size_t utf8_sequence_length(const unsigned char *bytes)
{
    unsigned char lead = bytes[0];
    unsigned int codepoint, minimum;
    size_t length, i;

    if (lead < 0x80U)
        return 1U;
    if (lead >= 0xC2U && lead <= 0xDFU) {
        length = 2U; codepoint = lead & 0x1FU; minimum = 0x80U;
    } else if (lead >= 0xE0U && lead <= 0xEFU) {
        length = 3U; codepoint = lead & 0x0FU; minimum = 0x800U;
    } else if (lead >= 0xF0U && lead <= 0xF4U) {
        length = 4U; codepoint = lead & 0x07U; minimum = 0x10000U;
    } else {
        return 0U;
    }
    for (i = 1U; i < length; ++i) {
        unsigned char continuation = bytes[i];

        if ((continuation & 0xC0U) != 0x80U)
            return 0U;
        codepoint = (codepoint << 6) | (continuation & 0x3FU);
    }
    if (codepoint < minimum ||
        (codepoint >= 0xD800U && codepoint <= 0xDFFFU) ||
        codepoint > 0x10FFFFU)
        return 0U;
    return length;
}

void le_voice_history_copy_text(char *destination, size_t size,
                                const char *source, int *truncated)
{
    size_t in = 0;
    size_t out = 0;

    if (truncated)
        *truncated = 0;
    if (!destination || size == 0)
        return;
    destination[0] = '\0';
    if (!source)
        return;
    while (source[in]) {
        unsigned char c = (unsigned char)source[in];
        size_t length;

        if (c < 0x80U) {
            if (out + 1U >= size) {
                if (truncated)
                    *truncated = 1;
                break;
            }
            /* Human text only: fold stray control characters to a space so the
             * JSON writer only ever has to double quotes, backslashes and the
             * three escapes it names. */
            destination[out++] =
                (c < 0x20U && c != '\n' && c != '\r' && c != '\t')
                    ? ' ' : (char)c;
            ++in;
            continue;
        }
        length = utf8_sequence_length((const unsigned char *)source + in);
        if (length == 0U) {
            /* Invalid input policy: a malformed byte is replaced so the stored
             * text is always valid UTF-8, never a split JSON string. */
            if (out + 1U >= size) {
                if (truncated)
                    *truncated = 1;
                break;
            }
            destination[out++] = '?';
            ++in;
            continue;
        }
        if (out + length >= size) {
            /* The whole codepoint cannot fit: drop it rather than emit a
             * partial (invalid) sequence. */
            if (truncated)
                *truncated = 1;
            break;
        }
        memcpy(destination + out, source + in, length);
        out += length;
        in += length;
    }
    destination[out] = '\0';
}

void le_voice_history_timestamp(char *out, size_t size, time_t when)
{
    struct tm tm;
    char buffer[LE_VOICE_HISTORY_TIMESTAMP_MAX + 8U];
    char offset[8];
    size_t length;

    if (!out || size == 0)
        return;
    out[0] = '\0';
    if (size < 21U)
        return;
    if (when == (time_t)0)
        when = (time_t)now_seconds();
    if (!localtime_r(&when, &tm)) {
        snprintf(out, size, "1970-01-01T00:00:00+00:00");
        return;
    }
    offset[0] = '\0';
    if (strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%S%z", &tm) == 0) {
        snprintf(out, size, "1970-01-01T00:00:00+00:00");
        return;
    }
    length = strlen(buffer);
    if (length >= 5U &&
        (buffer[length - 5U] == '+' || buffer[length - 5U] == '-')) {
        /* %z is +HHMM; present it as +HH:MM. */
        snprintf(offset, sizeof(offset), "%c%.2s:%.2s",
                 buffer[length - 5U], buffer + length - 4U,
                 buffer + length - 2U);
        buffer[length - 5U] = '\0';
        if (snprintf(out, size, "%s%s", buffer, offset) < 0)
            out[0] = '\0';
    } else {
        snprintf(out, size, "%s+00:00", buffer);
    }
}

/*
 * A Home Assistant error code is a fixed token, not prose: keep only
 * [A-Za-z0-9_.-], drop anything else and stop at the bound.  HA's free-text
 * message never reaches this store.
 */
static void sanitize_code(char *destination, size_t size, const char *source)
{
    size_t out = 0;

    if (!destination || size == 0U)
        return;
    destination[0] = '\0';
    if (!source)
        return;
    while (*source && out + 1U < size) {
        unsigned char c = (unsigned char)*source++;

        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-')
            destination[out++] = (char)c;
    }
    destination[out] = '\0';
}

int le_voice_history_add(struct le_voice_history *history,
                         unsigned long long generation,
                         const struct le_voice_turn_record *record)
{
    struct le_voice_turn_record *slot;

    if (!history || !record || !le_voice_turn_status_valid(record->status))
        return -1;
    /* A completion that predates the most recent clear must not resurrect a
     * scrubbed turn into the freshly emptied ring. */
    if (generation != history->generation)
        return 0;
    slot = &history->records[history->next];
    memset(slot, 0, sizeof(*slot));
    slot->id = history->next_id;
    if (++history->next_id == 0)
        history->next_id = 1;
    slot->conversation_id = record->conversation_id;
    slot->turn_index = record->turn_index;
    slot->kind = record->kind;
    slot->path = record->path;
    /* Steps start empty; the caller fills each stage it measured. */
    slot->steps = record->steps;
    slot->wake = record->wake;
    /* A non-finite reading is not a reading. */
    if (!isfinite(slot->wake.score))
        slot->wake.score_reported = 0;
    if (!isfinite(slot->wake.cutoff))
        slot->wake.cutoff_reported = 0;
    le_voice_history_copy_text(slot->wake.word, sizeof(slot->wake.word),
                               record->wake.word, NULL);
    slot->home_assistant = record->home_assistant;
    le_voice_history_copy_text(slot->home_assistant.conversation_id,
                               sizeof(slot->home_assistant.conversation_id),
                               record->home_assistant.conversation_id, NULL);
    sanitize_code(slot->home_assistant.error_code,
                  sizeof(slot->home_assistant.error_code),
                  record->home_assistant.error_code);
    snprintf(slot->request_id, sizeof(slot->request_id), "%s",
             record->request_id);
    if (record->timestamp[0])
        snprintf(slot->timestamp, sizeof(slot->timestamp), "%s",
                 record->timestamp);
    else
        le_voice_history_timestamp(slot->timestamp, sizeof(slot->timestamp),
                                   (time_t)0);
    le_voice_history_copy_text(slot->transcript, sizeof(slot->transcript),
                               record->transcript,
                               &slot->transcript_truncated);
    /* A caller that already knows the canonical text exceeded the storage
     * bound (for example a longer STT utterance) marks the record itself. */
    slot->transcript_truncated |= record->transcript_truncated ? 1 : 0;
    le_voice_history_copy_text(slot->response, sizeof(slot->response),
                               record->response, &slot->response_truncated);
    slot->response_truncated |= record->response_truncated ? 1 : 0;
    slot->false_wake = record->false_wake ? 1 : 0;
    slot->status = record->status;
    if (record->reason[0])
        snprintf(slot->reason, sizeof(slot->reason), "%s", record->reason);
    else {
        const char *reason = le_voice_turn_status_reason(slot->status);

        if (reason)
            snprintf(slot->reason, sizeof(slot->reason), "%s", reason);
    }
    history->next = (history->next + 1U) % LE_VOICE_HISTORY_CAPACITY;
    if (history->count < LE_VOICE_HISTORY_CAPACITY)
        ++history->count;
    /* Only the newest ten turns keep text; anything older keeps metadata. */
    {
        unsigned i;

        for (i = LE_VOICE_HISTORY_TEXT_WINDOW; i < history->count; ++i) {
            struct le_voice_turn_record *old =
                &history->records[(history->next + LE_VOICE_HISTORY_CAPACITY -
                                   1U - i) % LE_VOICE_HISTORY_CAPACITY];

            memset(old->transcript, 0, sizeof(old->transcript));
            memset(old->response, 0, sizeof(old->response));
            /* Empty text is not truncated text. */
            old->transcript_truncated = 0;
            old->response_truncated = 0;
        }
    }
    return 1;
}

int le_voice_history_set_step(struct le_voice_history *history,
                              unsigned long long generation, uint64_t id,
                              int step, int32_t ms)
{
    unsigned i;

    if (!history || generation != history->generation)
        return 0;
    if (step < LE_VOICE_STEP_WAKE || step > LE_VOICE_STEP_END_OF_PLAYBACK)
        return 0;
    for (i = 0; i < history->count; ++i) {
        struct le_voice_turn_record *record =
            &history->records[(history->next + LE_VOICE_HISTORY_CAPACITY - 1U -
                               i) % LE_VOICE_HISTORY_CAPACITY];

        if (record->id != id)
            continue;
        switch (step) {
        case LE_VOICE_STEP_WAKE:
            record->steps.wake_ms = ms;
            break;
        case LE_VOICE_STEP_CAPTURE_START:
            record->steps.capture_start_ms = ms;
            break;
        case LE_VOICE_STEP_SPEECH_START:
            record->steps.speech_start_ms = ms;
            break;
        case LE_VOICE_STEP_END_OF_SPEECH:
            record->steps.end_of_speech_ms = ms;
            break;
        case LE_VOICE_STEP_TRANSCRIPT:
            record->steps.transcript_ms = ms;
            break;
        case LE_VOICE_STEP_ASSISTANT_START:
            record->steps.assistant_start_ms = ms;
            break;
        case LE_VOICE_STEP_ASSISTANT_END:
            record->steps.assistant_end_ms = ms;
            break;
        case LE_VOICE_STEP_FIRST_REPLY_AUDIO:
            record->steps.first_reply_audio_ms = ms;
            break;
        case LE_VOICE_STEP_END_OF_PLAYBACK:
            record->steps.end_of_playback_ms = ms;
            break;
        default:
            return 0;
        }
        return 1;
    }
    return 0;
}

int le_voice_history_set_status(struct le_voice_history *history,
                                unsigned long long generation, uint64_t id,
                                int status, const char *reason)
{
    unsigned i;

    if (!history || !le_voice_turn_status_valid(status))
        return -1;
    if (generation != history->generation)
        return 0;
    for (i = 0; i < history->count; ++i) {
        struct le_voice_turn_record *record =
            &history->records[(history->next + LE_VOICE_HISTORY_CAPACITY - 1U -
                               i) % LE_VOICE_HISTORY_CAPACITY];

        if (record->id != id)
            continue;
        /* Upgrade a completed turn at most once; id/timestamp never move. */
        if (record->status != LE_VOICE_TURN_COMPLETED ||
            status == LE_VOICE_TURN_COMPLETED)
            return 0;
        record->status = status;
        memset(record->reason, 0, sizeof(record->reason));
        if (reason && reason[0])
            snprintf(record->reason, sizeof(record->reason), "%s", reason);
        else {
            const char *fixed = le_voice_turn_status_reason(status);

            if (fixed)
                snprintf(record->reason, sizeof(record->reason), "%s", fixed);
        }
        return 1;
    }
    return 0;
}

int le_voice_history_set_false_wake(struct le_voice_history *history,
                                    unsigned long long generation, uint64_t id)
{
    unsigned i;

    if (!history || generation != history->generation)
        return 0;
    for (i = 0; i < history->count; ++i) {
        struct le_voice_turn_record *record =
            &history->records[(history->next + LE_VOICE_HISTORY_CAPACITY - 1U -
                               i) % LE_VOICE_HISTORY_CAPACITY];

        if (record->id != id)
            continue;
        if (record->false_wake)
            return 0;
        record->false_wake = 1;
        return 1;
    }
    return 0;
}

/* Escape at most 'max_input' bytes of source (0 means all), writing into the
 * tail of out at *used. Returns -1 when out cannot hold the result. The input
 * bound is backed off to the last complete UTF-8 sequence so a bounded preview
 * or detail field never ends on a split codepoint. */
static int append_escaped(char *out, size_t out_size, size_t *used,
                          const char *source, size_t max_input)
{
    size_t limit = 0;
    size_t i;

    while (source[limit] && (max_input == 0U || limit < max_input)) {
        unsigned char c = (unsigned char)source[limit];
        size_t length;

        if (c < 0x80U) {
            ++limit;
            continue;
        }
        length = utf8_sequence_length((const unsigned char *)source + limit);
        if (length == 0U) {
            ++limit;   /* malformed byte: copied raw, one byte at a time */
            continue;
        }
        if (max_input != 0U && limit + length > max_input)
            break;
        limit += length;
    }
    for (i = 0; i < limit; ++i) {
        unsigned char c = (unsigned char)source[i];

        if (c == '"' || c == '\\') {
            if (*used + 2U >= out_size)
                return -1;
            out[(*used)++] = '\\';
            out[(*used)++] = (char)c;
        } else if (c == '\n' || c == '\r' || c == '\t') {
            if (*used + 2U >= out_size)
                return -1;
            out[(*used)++] = '\\';
            out[(*used)++] = c == '\n' ? 'n' : c == '\r' ? 'r' : 't';
        } else if (c < 0x20U) {
            int written;

            if (*used + 6U >= out_size)
                return -1;
            written = snprintf(out + *used, out_size - *used,
                               "\\u%04x", c);
            if (written != 6)
                return -1;
            *used += (size_t)written;
        } else {
            if (*used + 1U >= out_size)
                return -1;
            out[(*used)++] = (char)c;
        }
    }
    out[*used] = '\0';
    return (int)*used;
}

static int escape_into(char *destination, size_t size, const char *source,
                       size_t max_input)
{
    size_t used = 0;

    return append_escaped(destination, size, &used, source, max_input);
}

static const char *turn_kind_name(int kind)
{
    switch (kind) {
    case LE_VOICE_TURN_FOLLOW_UP: return "follow_up";
    case LE_VOICE_TURN_BARGE_IN: return "barge_in";
    default: return "wake";
    }
}

static const char *turn_path_name(int path)
{
    return path == LE_VOICE_PATH_HOME_ASSISTANT ? "home_assistant" : "local";
}

/* "null" for a stage that was never measured, otherwise its millisecond value. */
static void format_step(char *out, size_t size, int32_t ms)
{
    if (ms == LE_VOICE_STEP_EMPTY)
        snprintf(out, size, "null");
    else
        snprintf(out, size, "%d", (int)ms);
}

/* A reading the device reported, or null when it did not. */
static void format_score(char *out, size_t size, int reported, float value)
{
    if (reported)
        snprintf(out, size, "%.3f", (double)value);
    else
        snprintf(out, size, "null");
}

/* One turn object.  The detail form carries every step, the wake readings and
 * Home Assistant's side of the turn; the page form is the summary record with
 * previews and none of those.  Text is bounded by the caller's limits, and the
 * truncation flags reflect both the stored flag and any cut this serialization
 * makes.  Returns the would-be length, which may exceed 'size' (the caller
 * decides whether it fits), or -1 when a value could not be escaped. */
static int append_turn_object(char *out, size_t size,
                              const struct le_voice_turn_record *record,
                              unsigned long long generation, int detail,
                              size_t transcript_limit,
                              size_t response_limit, int audio)
{
    char stamp[LE_VOICE_HISTORY_TIMESTAMP_MAX * 2U + 1U];
    char request_id[LE_VOICE_HISTORY_REQUEST_ID_MAX * 2U + 1U];
    char wake_word[LE_VOICE_HISTORY_WAKE_WORD_MAX * 2U + 3U];
    char ha_conversation[LE_VOICE_HISTORY_HA_CONVERSATION_MAX * 2U + 1U];
    char ha_error[LE_VOICE_HISTORY_HA_ERROR_CODE_MAX * 2U + 3U];
    char ha_object[LE_VOICE_HISTORY_HA_CONVERSATION_MAX * 2U +
                   LE_VOICE_HISTORY_HA_ERROR_CODE_MAX * 2U + 160U];
    char transcript[LE_VOICE_HISTORY_DETAIL_TRANSCRIPT_CHARS * 2U + 1U];
    char response[LE_VOICE_HISTORY_DETAIL_RESPONSE_CHARS * 2U + 1U];
    char wake_ms[16], capture_start_ms[16], speech_start_ms[16];
    char end_of_speech_ms[16], transcript_ms[16];
    char assistant_start_ms[16], assistant_end_ms[16];
    char first_reply_audio_ms[16], end_of_playback_ms[16];
    char score[16], cutoff[16], pre_roll_ms[16];
    const char *reason;
    char error[LE_VOICE_HISTORY_REASON_MAX * 2U + 2U];
    int transcript_truncated;
    int response_truncated;
    int written;

    if (!record)
        return -1;
    if (escape_into(stamp, sizeof(stamp), record->timestamp, 0) < 0 ||
        escape_into(request_id, sizeof(request_id), record->request_id, 0) < 0 ||
        escape_into(transcript, sizeof(transcript), record->transcript,
                    transcript_limit) < 0 ||
        escape_into(response, sizeof(response), record->response,
                    response_limit) < 0)
        return -1;
    format_step(wake_ms, sizeof(wake_ms), record->steps.wake_ms);
    format_step(capture_start_ms, sizeof(capture_start_ms),
                record->steps.capture_start_ms);
    format_step(speech_start_ms, sizeof(speech_start_ms),
                record->steps.speech_start_ms);
    format_step(end_of_speech_ms, sizeof(end_of_speech_ms),
                record->steps.end_of_speech_ms);
    format_step(transcript_ms, sizeof(transcript_ms),
                record->steps.transcript_ms);
    format_step(assistant_start_ms, sizeof(assistant_start_ms),
                record->steps.assistant_start_ms);
    format_step(assistant_end_ms, sizeof(assistant_end_ms),
                record->steps.assistant_end_ms);
    format_step(first_reply_audio_ms, sizeof(first_reply_audio_ms),
                record->steps.first_reply_audio_ms);
    format_step(end_of_playback_ms, sizeof(end_of_playback_ms),
                record->steps.end_of_playback_ms);
    format_score(score, sizeof(score), record->wake.score_reported,
                 record->wake.score);
    format_score(cutoff, sizeof(cutoff), record->wake.cutoff_reported,
                 record->wake.cutoff);
    format_step(pre_roll_ms, sizeof(pre_roll_ms), record->wake.pre_roll_ms);
    if (record->wake.word[0]) {
        if (escape_into(wake_word + 1, sizeof(wake_word) - 2U,
                        record->wake.word, 0) < 0)
            return -1;
        wake_word[0] = '\"';
        strcat(wake_word, "\"");
    } else {
        snprintf(wake_word, sizeof(wake_word), "null");
    }
    if (record->path == LE_VOICE_PATH_HOME_ASSISTANT) {
        if (escape_into(ha_conversation, sizeof(ha_conversation),
                        record->home_assistant.conversation_id, 0) < 0)
            return -1;
        if (record->home_assistant.error_code[0]) {
            if (escape_into(ha_error + 1, sizeof(ha_error) - 2U,
                            record->home_assistant.error_code, 0) < 0)
                return -1;
            ha_error[0] = '\"';
            strcat(ha_error, "\"");
        } else {
            snprintf(ha_error, sizeof(ha_error), "null");
        }
        if (snprintf(ha_object, sizeof(ha_object),
                     "{\"conversation_id\":\"%s\","
                     "\"continue_conversation\":%s,\"streamed_reply\":%s,"
                     "\"error_code\":%s}",
                     ha_conversation,
                     record->home_assistant.continue_conversation
                         ? "true" : "false",
                     record->home_assistant.streamed_reply
                         ? "true" : "false",
                     ha_error) >= (int)sizeof(ha_object))
            return -1;
    } else {
        snprintf(ha_object, sizeof(ha_object), "null");
    }
    transcript_truncated = record->transcript_truncated ||
        strlen(record->transcript) > transcript_limit;
    response_truncated = record->response_truncated ||
        strlen(record->response) > response_limit;
    reason = record->status == LE_VOICE_TURN_COMPLETED
        ? NULL : le_voice_turn_status_reason(record->status);
    if (reason) {
        if (escape_into(error + 1, sizeof(error) - 1U, reason, 0) < 0)
            return -1;
        error[0] = '\"';
        strcat(error, "\"");
    } else {
        snprintf(error, sizeof(error), "null");
    }
    if (detail) {
        written = snprintf(
            out, size,
            "{\"id\":%llu,\"conversation_id\":%llu,\"turn_index\":%u,"
            "\"kind\":\"%s\",\"path\":\"%s\",\"request_id\":\"%s\","
            "\"timestamp\":\"%s\",\"status\":\"%s\","
            "\"false_wake\":%s,"
            "\"transcript\":\"%s\",\"response\":\"%s\","
            "\"transcript_truncated\":%s,\"response_truncated\":%s,"
            "\"transcript_length\":%u,\"response_length\":%u,"
            "\"steps\":{\"wake_ms\":%s,\"capture_start_ms\":%s,"
            "\"speech_start_ms\":%s,\"end_of_speech_ms\":%s,"
            "\"transcript_ms\":%s,\"assistant_start_ms\":%s,"
            "\"assistant_end_ms\":%s,\"first_reply_audio_ms\":%s,"
            "\"end_of_playback_ms\":%s},"
            "\"wake\":{\"word\":%s,\"score\":%s,\"cutoff\":%s,"
            "\"playback_active\":%s,\"pre_roll_ms\":%s},"
            "\"home_assistant\":%s,"
            "\"error\":%s%s,\"history_generation\":%llu}",
            (unsigned long long)record->id,
            (unsigned long long)record->conversation_id, record->turn_index,
            turn_kind_name(record->kind), turn_path_name(record->path),
            request_id, stamp, le_voice_turn_status_name(record->status),
            record->false_wake ? "true" : "false",
            transcript, response,
            transcript_truncated ? "true" : "false",
            response_truncated ? "true" : "false",
            (unsigned)strlen(record->transcript),
            (unsigned)strlen(record->response),
            wake_ms, capture_start_ms, speech_start_ms, end_of_speech_ms,
            transcript_ms, assistant_start_ms, assistant_end_ms,
            first_reply_audio_ms, end_of_playback_ms,
            wake_word, score, cutoff,
            record->wake.playback_active ? "true" : "false", pre_roll_ms,
            ha_object, error,
            audio < 0 ? "" : (audio ? ",\"audio\":true" : ",\"audio\":false"),
            generation);
    } else {
        written = snprintf(
            out, size,
            "{\"id\":%llu,\"conversation_id\":%llu,\"turn_index\":%u,"
            "\"kind\":\"%s\",\"path\":\"%s\",\"request_id\":\"%s\","
            "\"timestamp\":\"%s\",\"status\":\"%s\","
            "\"false_wake\":%s,"
            "\"transcript_preview\":\"%s\",\"response_preview\":\"%s\","
            "\"transcript_truncated\":%s,\"response_truncated\":%s,"
            "\"transcript_length\":%u,\"response_length\":%u,"
            "\"error\":%s,\"history_generation\":%llu}",
            (unsigned long long)record->id,
            (unsigned long long)record->conversation_id, record->turn_index,
            turn_kind_name(record->kind), turn_path_name(record->path),
            request_id, stamp, le_voice_turn_status_name(record->status),
            record->false_wake ? "true" : "false",
            transcript, response,
            transcript_truncated ? "true" : "false",
            response_truncated ? "true" : "false",
            (unsigned)strlen(record->transcript),
            (unsigned)strlen(record->response),
            error, generation);
    }
    return written;
}

int le_voice_history_serialize_entry(const struct le_voice_history *history,
                                     uint64_t id, char *out, size_t size)
{
    return le_voice_history_serialize_entry_audio(history, id, -1, out, size);
}

int le_voice_history_serialize_entry_audio(const struct le_voice_history *history,
                                           uint64_t id, int audio, char *out,
                                           size_t size)
{
    const struct le_voice_turn_record *record;
    int written;

    if (!history || !out || size == 0U)
        return -2;
    record = le_voice_history_find(history, id);
    if (!record)
        return -1;
    written = append_turn_object(out, size, record, history->generation, 1,
                                 LE_VOICE_HISTORY_DETAIL_TRANSCRIPT_CHARS,
                                 LE_VOICE_HISTORY_DETAIL_RESPONSE_CHARS,
                                 audio < 0 ? -1 : (audio ? 1 : 0));
    if (written < 0 || (size_t)written >= size)
        return -2;
    return written;
}

static unsigned decimal_digits(unsigned value)
{
    unsigned digits = 1;

    while (value >= 10U) {
        value /= 10U;
        ++digits;
    }
    return digits;
}

static int format_page_header(char *out, size_t size, unsigned total,
                              unsigned offset, unsigned next_offset,
                              unsigned long long generation)
{
    return snprintf(
        out, size,
        "{\"capacity\":%u,\"text_window\":%u,\"total\":%u,\"offset\":%u,"
        "\"next_offset\":%u,\"history_generation\":%llu,\"turns\":[",
        LE_VOICE_HISTORY_CAPACITY, LE_VOICE_HISTORY_TEXT_WINDOW, total, offset,
        next_offset, generation);
}

/* How many whole turns, with the given serialized lengths, fit after a header
 * of 'available' bytes (which must also hold the closing "]}" ). */
static unsigned page_fit(const int *lengths, unsigned count, size_t available)
{
    unsigned fit = 0;
    size_t used = 0;

    while (fit < count) {
        size_t need = (fit ? 1U : 0U) + (size_t)lengths[fit];

        if (used + need + 2U > available)
            break;
        used += need;
        ++fit;
    }
    return fit;
}

static int record_selected(const struct le_voice_turn_record *record,
                           const struct le_voice_history_filter *filter)
{
    if (!filter)
        return 1;
    if (filter->status >= 0) {
        if (record->status != filter->status)
            return 0;
    } else if (!filter->wakes_all &&
               (record->status == LE_VOICE_TURN_REJECTED ||
                record->status == LE_VOICE_TURN_SELF_WAKE)) {
        return 0;
    }
    if (filter->path >= 0 && record->path != filter->path)
        return 0;
    return 1;
}

int le_voice_history_serialize_filtered_page(
    const struct le_voice_history *history, unsigned offset,
    const struct le_voice_history_filter *filter, char *out, size_t size,
    unsigned *next_offset)
{
    const struct le_voice_turn_record *matches[LE_VOICE_HISTORY_CAPACITY];
    int lengths[LE_VOICE_HISTORY_CAPACITY];
    unsigned total = 0;
    unsigned count;
    unsigned emitted = 0;
    unsigned next = 0;
    unsigned width;
    unsigned i;
    int header_len;
    size_t pos;

    if (!history || !out || !next_offset || size == 0U)
        return -1;
    /* Filter before paging: offset is an index into the matching records and
     * total is their count, so next_offset never skips hidden records. */
    for (i = 0; i < history->count; ++i) {
        const struct le_voice_turn_record *record =
            le_voice_history_at(history, i);

        if (record && record_selected(record, filter) &&
            total < LE_VOICE_HISTORY_CAPACITY)
            matches[total++] = record;
    }
    count = total > offset ? total - offset : 0;
    /* The tightest header is a one-digit next_offset; if that cannot fit the
     * page is impossible for every other width too. */
    header_len = format_page_header(NULL, 0, total, offset, 0,
                                    history->generation);
    if (header_len < 0 || (size_t)header_len + 2U > size - 1U)
        return -1;
    for (i = 0; i < count; ++i) {
        int len = append_turn_object(
            NULL, 0, matches[offset + i],
            history->generation, 0, LE_VOICE_HISTORY_PREVIEW_CHARS,
            LE_VOICE_HISTORY_PREVIEW_CHARS, -1);

        if (len < 0)
            return -1;
        lengths[i] = len;
    }
    /* When every remaining turn fits under the shortest header, next_offset is
     * 0 and that page is already maximal. */
    if (page_fit(lengths, count,
                 size - 1U - (size_t)header_len) == count) {
        emitted = count;
        next = 0;
    }
    /* next_offset never exceeds the capacity, so only the digit widths of
     * LE_VOICE_HISTORY_CAPACITY need a look.  Pick the width that yields the
     * largest self-consistent page. */
    for (width = 1; width <= decimal_digits(LE_VOICE_HISTORY_CAPACITY);
         ++width) {
        unsigned long long limit = 1;
        unsigned long long cap;
        unsigned fit;
        unsigned candidate;
        size_t available;
        unsigned d;

        for (d = 0; d < width; ++d)
            limit *= 10U;
        header_len = format_page_header(NULL, 0, total, offset,
                                        (unsigned)(limit / 10U),
                                        history->generation);
        if (header_len < 0 || (size_t)header_len + 2U > size - 1U)
            continue;
        available = size - 1U - (size_t)header_len;
        fit = page_fit(lengths, count, available);
        /* A candidate next_offset must stay inside this width. */
        cap = limit - 1U;
        if ((unsigned long long)offset > cap)
            continue;
        cap -= offset;
        candidate = fit;
        if ((unsigned long long)candidate > cap)
            candidate = (unsigned)cap;
        if (candidate > emitted) {
            emitted = candidate;
            next = offset + candidate < total ? offset + candidate : 0;
        }
    }
    if (emitted == 0 && offset < total)
        return -1;
    header_len = format_page_header(out, size, total, offset, next,
                                    history->generation);
    if (header_len < 0 || (size_t)header_len >= size)
        return -1;
    pos = (size_t)header_len;
    for (i = 0; i < emitted; ++i) {
        int len;

        if (i)
            out[pos++] = ',';
        len = append_turn_object(out + pos, size - pos,
                                 matches[offset + i],
                                 history->generation, 0,
                                 LE_VOICE_HISTORY_PREVIEW_CHARS,
                                 LE_VOICE_HISTORY_PREVIEW_CHARS, -1);
        if (len < 0 || (size_t)len >= size - pos)
            return -1;
        pos += (size_t)len;
    }
    out[pos++] = ']';
    out[pos++] = '}';
    out[pos] = '\0';
    *next_offset = next;
    return (int)pos;
}

int le_voice_history_serialize_page(const struct le_voice_history *history,
                                    unsigned offset, char *out, size_t size,
                                    unsigned *next_offset)
{
    return le_voice_history_serialize_filtered_page(
        history, offset, NULL, out, size, next_offset);
}
