#define _POSIX_C_SOURCE 200809L

/*
 * Focused harness for the canonical private voice history unit.
 *
 * Compile with:
 *   cc -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror \
 *      -Isrc tests/test_voice_history.c src/adapter/voice_history.c -o build/test-voice-history
 * Run:
 *   ./build/test-voice-history
 *
 * The harness drives the production ring, serialization and clear paths; it
 * never edits the shared Makefile or tests/run_tests.sh.
 */

#include "adapter/voice_history.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "check failed at %s:%d: %s\n", \
                __FILE__, __LINE__, #condition); \
        result = 1; \
        goto cleanup; \
    } \
} while (0)

#define SERIAL_BUFFER 4096U

static struct le_voice_turn_record make_record(
    const char *request_id, int status, const char *transcript,
    const char *response)
{
    struct le_voice_turn_record record;

    memset(&record, 0, sizeof(record));
    snprintf(record.request_id, sizeof(record.request_id), "%s", request_id);
    record.status = status;
    snprintf(record.transcript, sizeof(record.transcript), "%s", transcript);
    snprintf(record.response, sizeof(record.response), "%s", response);
    return record;
}

static unsigned count_occurrences(const char *text, const char *needle)
{
    size_t length = strlen(needle);
    unsigned count = 0;

    while ((text = strstr(text, needle)) != NULL) {
        ++count;
        text += length;
    }
    return count;
}

/* Strict UTF-8 validity for a whole NUL-terminated buffer: rejects overlong
 * encodings, surrogates, out-of-range codepoints and truncated sequences. */
static int utf8_valid(const char *text)
{
    const unsigned char *s = (const unsigned char *)text;

    while (*s) {
        unsigned char c = *s;
        unsigned int codepoint;
        size_t need;

        if (c < 0x80U) {
            ++s;
            continue;
        } else if (c >= 0xC2U && c <= 0xDFU) {
            need = 1U; codepoint = c & 0x1FU;
        } else if (c >= 0xE0U && c <= 0xEFU) {
            need = 2U; codepoint = c & 0x0FU;
        } else if (c >= 0xF0U && c <= 0xF4U) {
            need = 3U; codepoint = c & 0x07U;
        } else {
            return 0;
        }
        ++s;
        while (need--) {
            if ((*s & 0xC0U) != 0x80U)
                return 0;
            codepoint = (codepoint << 6) | (*s & 0x3FU);
            ++s;
        }
        if (codepoint < 0x80U ||
            (codepoint >= 0xD800U && codepoint <= 0xDFFFU) ||
            codepoint > 0x10FFFFU)
            return 0;
    }
    return 1;
}

int main(void)
{
    struct le_voice_history history;
    char buffer[SERIAL_BUFFER];
    unsigned long long generation;
    unsigned next = 0;
    int length;
    int result = 0;

    /* ---- empty collection and empty page ---- */
    le_voice_history_init(&history);
    generation = le_voice_history_generation(&history);
    CHECK(generation == 1);
    CHECK(le_voice_history_count(&history) == 0);
    length = le_voice_history_serialize_page(&history, 0, buffer,
                                             sizeof(buffer), &next);
    CHECK(length > 0 && (size_t)length < sizeof(buffer));
    CHECK((size_t)length == strlen(buffer));
    CHECK(next == 0);
    CHECK(strstr(buffer, "\"capacity\":50") != NULL);
    CHECK(strstr(buffer, "\"text_window\":10") != NULL);
    CHECK(strstr(buffer, "\"total\":0") != NULL);
    CHECK(strstr(buffer, "\"offset\":0") != NULL);
    CHECK(strstr(buffer, "\"next_offset\":0") != NULL);
    CHECK(strstr(buffer, "\"history_generation\":1") != NULL);
    CHECK(strstr(buffer, "\"turns\":[]") != NULL);
    CHECK(buffer[length - 2] == ']' && buffer[length - 1] == '}');

    /* ---- status vocabulary: rejected and self-wake are first-class ---- */
    CHECK(le_voice_turn_status_valid(LE_VOICE_TURN_REJECTED));
    CHECK(le_voice_turn_status_valid(LE_VOICE_TURN_SELF_WAKE));
    CHECK(!le_voice_turn_status_valid(LE_VOICE_TURN_NONE));
    CHECK(!le_voice_turn_status_valid(LE_VOICE_TURN_SELF_WAKE + 1));
    CHECK(!strcmp(le_voice_turn_status_name(LE_VOICE_TURN_REJECTED),
                  "rejected"));
    CHECK(!strcmp(le_voice_turn_status_name(LE_VOICE_TURN_SELF_WAKE),
                  "self_wake"));
    CHECK(!strcmp(le_voice_turn_status_reason(LE_VOICE_TURN_REJECTED),
                  "wake not confirmed"));
    CHECK(!strcmp(le_voice_turn_status_reason(LE_VOICE_TURN_SELF_WAKE),
                  "own reply"));

    /* ---- conversation ids: 1, 2, 3, ..., never 0, unchanged by clear ---- */
    {
        uint64_t first = le_voice_history_new_conversation(&history);
        uint64_t second = le_voice_history_new_conversation(&history);
        uint64_t third = le_voice_history_new_conversation(&history);

        CHECK(first == 1 && second == 2 && third == 3);
        le_voice_history_clear(&history);
        generation = le_voice_history_generation(&history);
        CHECK(le_voice_history_new_conversation(&history) == 4);
        CHECK(le_voice_history_count(&history) == 0);
    }

    /* ---- set_step: every stage, stale generation, unknown id, bad step ---- */
    {
        struct le_voice_turn_record record =
            make_record("set-step", LE_VOICE_TURN_COMPLETED, "", "");
        const struct le_voice_turn_record *stored;
        uint64_t id;

        CHECK(le_voice_history_add(&history, generation, &record) == 1);
        stored = le_voice_history_at(&history, 0);
        CHECK(stored != NULL);
        id = stored->id;
        CHECK(le_voice_history_set_step(&history, generation, id,
                                        LE_VOICE_STEP_WAKE, 0) == 1);
        CHECK(le_voice_history_set_step(&history, generation, id,
                                        LE_VOICE_STEP_CAPTURE_START,
                                        -12) == 1);
        CHECK(le_voice_history_set_step(&history, generation, id,
                                        LE_VOICE_STEP_SECOND_STAGE,
                                        180) == 1);
        CHECK(le_voice_history_set_step(&history, generation, id,
                                        LE_VOICE_STEP_END_OF_SPEECH,
                                        1450) == 1);
        CHECK(le_voice_history_set_step(&history, generation, id,
                                        LE_VOICE_STEP_TRANSCRIPT,
                                        1700) == 1);
        CHECK(le_voice_history_set_step(&history, generation, id,
                                        LE_VOICE_STEP_FIRST_REPLY_AUDIO,
                                        2300) == 1);
        CHECK(le_voice_history_set_step(&history, generation, id,
                                        LE_VOICE_STEP_END_OF_PLAYBACK,
                                        4800) == 1);
        stored = le_voice_history_find(&history, id);
        CHECK(stored != NULL);
        CHECK(stored->steps.wake_ms == 0);
        CHECK(stored->steps.capture_start_ms == -12);
        CHECK(stored->steps.second_stage_ms == 180);
        CHECK(stored->steps.end_of_speech_ms == 1450);
        CHECK(stored->steps.transcript_ms == 1700);
        CHECK(stored->steps.first_reply_audio_ms == 2300);
        CHECK(stored->steps.end_of_playback_ms == 4800);
        /* The step below the first and above the last are refused. */
        CHECK(le_voice_history_set_step(&history, generation, id,
                                        LE_VOICE_STEP_WAKE - 1,
                                        10) == 0);
        CHECK(le_voice_history_set_step(&history, generation, id,
                                        LE_VOICE_STEP_END_OF_PLAYBACK + 1,
                                        10) == 0);
        /* Unknown id and a stale generation change nothing. */
        CHECK(le_voice_history_set_step(&history, generation, 987654,
                                        LE_VOICE_STEP_WAKE, 10) == 0);
        CHECK(le_voice_history_set_step(&history, generation + 1, id,
                                        LE_VOICE_STEP_WAKE, 10) == 0);
        stored = le_voice_history_find(&history, id);
        CHECK(stored != NULL && stored->steps.wake_ms == 0);
    }

    /* ---- a turn that measured no step serializes each stage as null ---- */
    {
        struct le_voice_turn_record record =
            make_record("no-steps", LE_VOICE_TURN_COMPLETED,
                        "hello", "hi");
        const struct le_voice_turn_record *stored;

        record.steps.wake_ms = LE_VOICE_STEP_EMPTY;
        record.steps.capture_start_ms = LE_VOICE_STEP_EMPTY;
        record.steps.second_stage_ms = LE_VOICE_STEP_EMPTY;
        record.steps.end_of_speech_ms = LE_VOICE_STEP_EMPTY;
        record.steps.transcript_ms = LE_VOICE_STEP_EMPTY;
        record.steps.first_reply_audio_ms = LE_VOICE_STEP_EMPTY;
        record.steps.end_of_playback_ms = LE_VOICE_STEP_EMPTY;
        CHECK(le_voice_history_add(&history, generation, &record) == 1);
        stored = le_voice_history_at(&history, 0);
        CHECK(stored != NULL);
        length = le_voice_history_serialize_entry(&history, stored->id,
                                                  buffer, sizeof(buffer));
        CHECK(length > 0 && (size_t)length < sizeof(buffer));
        CHECK(strstr(buffer,
                     "\"steps\":{\"wake_ms\":null,"
                     "\"capture_start_ms\":null,\"second_stage_ms\":null,"
                     "\"end_of_speech_ms\":null,\"transcript_ms\":null,"
                     "\"first_reply_audio_ms\":null,"
                     "\"end_of_playback_ms\":null}") != NULL);
    }

    /* ---- rejected and self-wake turns carry their fixed reasons ---- */
    {
        struct le_voice_turn_record rejected =
            make_record("wake-rejected", LE_VOICE_TURN_REJECTED, "", "");
        struct le_voice_turn_record self_wake =
            make_record("wake-self", LE_VOICE_TURN_SELF_WAKE, "",
                        "the reply");
        const struct le_voice_turn_record *stored;

        CHECK(le_voice_history_add(&history, generation, &rejected) > 0);
        stored = le_voice_history_at(&history, 0);
        CHECK(stored != NULL);
        length = le_voice_history_serialize_entry(&history, stored->id,
                                                  buffer, sizeof(buffer));
        CHECK(length > 0);
        CHECK(strstr(buffer, "\"status\":\"rejected\"") != NULL);
        CHECK(strstr(buffer, "\"error\":\"wake not confirmed\"") != NULL);

        CHECK(le_voice_history_add(&history, generation, &self_wake) > 0);
        stored = le_voice_history_at(&history, 0);
        CHECK(stored != NULL);
        length = le_voice_history_serialize_entry(&history, stored->id,
                                                  buffer, sizeof(buffer));
        CHECK(length > 0);
        CHECK(strstr(buffer, "\"status\":\"self_wake\"") != NULL);
        CHECK(strstr(buffer, "\"error\":\"own reply\"") != NULL);
        length = le_voice_history_serialize_page(&history, 0, buffer,
                                                 sizeof(buffer), &next);
        CHECK(length > 0);
        CHECK(next == 0);
        CHECK(strstr(buffer, "\"status\":\"self_wake\"") != NULL);
        CHECK(strstr(buffer, "\"status\":\"rejected\"") != NULL);
    }

    /* ---- entry keeps bounded detail text; a page previews 24 bytes ---- */
    {
        struct le_voice_history limits;
        struct le_voice_turn_record record;
        const struct le_voice_turn_record *stored;
        char text[601];
        char reply[1101];
        char detail[1025];
        char preview[25];
        char expected[2200];

        le_voice_history_init(&limits);
        generation = le_voice_history_generation(&limits);
        memset(text, 'a', sizeof(text) - 1U);
        text[sizeof(text) - 1U] = '\0';
        memset(reply, 'b', sizeof(reply) - 1U);
        reply[sizeof(reply) - 1U] = '\0';
        record = make_record("limits", LE_VOICE_TURN_COMPLETED, text, reply);
        CHECK(le_voice_history_add(&limits, generation, &record) == 1);
        stored = le_voice_history_at(&limits, 0);
        CHECK(stored != NULL);

        memset(detail, 'a', 512);
        detail[512] = '\0';
        snprintf(expected, sizeof(expected), "\"transcript\":\"%s\"", detail);
        length = le_voice_history_serialize_entry(&limits, stored->id, buffer,
                                                  sizeof(buffer));
        CHECK(length > 0 && (size_t)length < sizeof(buffer));
        CHECK(strstr(buffer, expected) != NULL);
        CHECK(strstr(buffer, "\"transcript_truncated\":true") != NULL);
        CHECK(strstr(buffer, "\"transcript_length\":600") != NULL);
        memset(detail, 'b', 1024);
        detail[1024] = '\0';
        snprintf(expected, sizeof(expected), "\"response\":\"%s\"", detail);
        CHECK(strstr(buffer, expected) != NULL);
        CHECK(strstr(buffer, "\"response_truncated\":true") != NULL);
        CHECK(strstr(buffer, "\"response_length\":1100") != NULL);

        memset(preview, 'a', 24);
        preview[24] = '\0';
        snprintf(expected, sizeof(expected), "\"transcript_preview\":\"%s\"",
                 preview);
        length = le_voice_history_serialize_page(&limits, 0, buffer,
                                                 sizeof(buffer), &next);
        CHECK(length > 0 && (size_t)length < sizeof(buffer));
        CHECK(next == 0);
        CHECK(strstr(buffer, expected) != NULL);
        memset(preview, 'b', 24);
        preview[24] = '\0';
        snprintf(expected, sizeof(expected), "\"response_preview\":\"%s\"",
                 preview);
        CHECK(strstr(buffer, expected) != NULL);
        CHECK(strstr(buffer, "\"transcript_truncated\":true") != NULL);
        CHECK(strstr(buffer, "\"transcript_length\":600") != NULL);
        CHECK(strstr(buffer, "\"response_length\":1100") != NULL);
        /* Only the two text keys differ; the rest match the detail entry. */
        CHECK(strstr(buffer, "\"id\":") != NULL);
        CHECK(strstr(buffer, "\"conversation_id\":") != NULL);
        CHECK(strstr(buffer, "\"turn_index\":") != NULL);
        CHECK(strstr(buffer, "\"kind\":\"wake\"") != NULL);
        CHECK(strstr(buffer, "\"path\":\"local\"") != NULL);
        CHECK(strstr(buffer, "\"request_id\":\"limits\"") != NULL);
        CHECK(strstr(buffer, "\"timestamp\":\"") != NULL);
        CHECK(strstr(buffer, "\"steps\":{\"wake_ms\":") != NULL);
        CHECK(strstr(buffer, "\"scores\":{\"first_stage\":") != NULL);
        CHECK(strstr(buffer, "\"error\":null") != NULL);
        CHECK(strstr(buffer, "\"history_generation\":") != NULL);
    }

    /* ---- a preview never splits a UTF-8 codepoint ---- */
    {
        const char euro[] = "\xE2\x82\xAC"; /* U+20AC, three bytes */
        struct le_voice_history utf8_history;
        struct le_voice_turn_record record;
        unsigned long long utf8_generation;
        char text[27];
        char preview[25];
        char expected[64];

        le_voice_history_init(&utf8_history);
        utf8_generation = le_voice_history_generation(&utf8_history);
        memset(text, 'a', 23);
        memcpy(text + 23, euro, 3);
        text[26] = '\0';
        record = make_record("utf8", LE_VOICE_TURN_COMPLETED, text, "");
        CHECK(le_voice_history_add(&utf8_history, utf8_generation,
                                   &record) == 1);
        length = le_voice_history_serialize_page(&utf8_history, 0, buffer,
                                                 sizeof(buffer), &next);
        CHECK(length > 0 && (size_t)length < sizeof(buffer));
        CHECK(utf8_valid(buffer));
        memset(preview, 'a', 23);
        preview[23] = '\0';
        snprintf(expected, sizeof(expected), "\"transcript_preview\":\"%s\"",
                 preview);
        CHECK(strstr(buffer, expected) != NULL);
        CHECK(strstr(buffer, "\"transcript_truncated\":true") != NULL);
    }

    /* ---- 50-record cap and the newest-10 text window ---- */
    {
        struct le_voice_history ring;
        unsigned long long ring_generation;
        unsigned j;

        le_voice_history_init(&ring);
        ring_generation = le_voice_history_generation(&ring);
        for (j = 0; j < 51; ++j) {
            struct le_voice_turn_record record;
            char request_id[32];
            char transcript[32];
            char response[32];

            snprintf(request_id, sizeof(request_id), "turn-%u", j);
            snprintf(transcript, sizeof(transcript), "transcript-%u", j);
            snprintf(response, sizeof(response), "response-%u", j);
            record = make_record(request_id, LE_VOICE_TURN_COMPLETED,
                                 transcript, response);
            CHECK(le_voice_history_add(&ring, ring_generation,
                                       &record) == 1);
        }
        CHECK(le_voice_history_count(&ring) == LE_VOICE_HISTORY_CAPACITY);
        CHECK(!strcmp(le_voice_history_at(&ring, 0)->request_id, "turn-50"));
        CHECK(!strcmp(le_voice_history_at(&ring, 49)->request_id, "turn-1"));
        /* The turn that left the ring is gone, metadata included. */
        CHECK(le_voice_history_find(&ring, 1) == NULL);
        for (j = 0; j < LE_VOICE_HISTORY_TEXT_WINDOW; ++j) {
            const struct le_voice_turn_record *record =
                le_voice_history_at(&ring, j);

            CHECK(record != NULL);
            CHECK(record->transcript[0] != '\0');
            CHECK(record->response[0] != '\0');
        }
        for (j = LE_VOICE_HISTORY_TEXT_WINDOW; j < 50; ++j) {
            const struct le_voice_turn_record *record =
                le_voice_history_at(&ring, j);

            CHECK(record != NULL);
            CHECK(record->transcript[0] == '\0');
            CHECK(record->response[0] == '\0');
            CHECK(record->request_id[0] != '\0');
        }
        /* Exactly into the window boundary: index 9 keeps text, 10 does not. */
        CHECK(le_voice_history_at(&ring, 9)->transcript[0] != '\0');
        CHECK(le_voice_history_at(&ring, 10)->transcript[0] == '\0');
        CHECK(!strcmp(le_voice_history_at(&ring, 10)->request_id, "turn-40"));
    }

    /* ---- text scrubbed by the window is empty, not "truncated" ---- */
    {
        struct le_voice_history scrub;
        struct le_voice_turn_record record;
        unsigned long long scrub_generation;
        char long_text[801];
        unsigned j;

        le_voice_history_init(&scrub);
        scrub_generation = le_voice_history_generation(&scrub);
        memset(long_text, 'c', 800);
        long_text[800] = '\0';
        for (j = 0; j < 11; ++j) {
            char request_id[32];

            snprintf(request_id, sizeof(request_id), "scrub-%u", j);
            record = make_record(request_id, LE_VOICE_TURN_COMPLETED,
                                 long_text, long_text);
            record.transcript_truncated = 1;
            record.response_truncated = 1;
            CHECK(le_voice_history_add(&scrub, scrub_generation,
                                       &record) == 1);
        }
        CHECK(le_voice_history_count(&scrub) == 11);
        /* The newest record kept its (bounded, flagged) text. */
        CHECK(le_voice_history_at(&scrub, 0)->transcript_truncated == 1);
        /* The one that left the window lost the text and the flag. */
        length = le_voice_history_serialize_entry(
            &scrub, le_voice_history_at(&scrub, 10)->id, buffer,
            sizeof(buffer));
        CHECK(length > 0);
        CHECK(strstr(buffer, "\"transcript\":\"\"") != NULL);
        CHECK(strstr(buffer, "\"transcript_truncated\":false") != NULL);
        CHECK(strstr(buffer, "\"transcript_length\":0") != NULL);
    }

    /* ---- a 4096-byte page fits fewer than 50 turns, previews are full ---- */
    {
        struct le_voice_history paged;
        unsigned long long paged_generation;
        char text[61];
        char reply[61];
        char preview[25];
        char expected[80];
        char over[26];
        unsigned j;
        unsigned emitted;

        memset(text, 'a', sizeof(text) - 1U);
        text[sizeof(text) - 1U] = '\0';
        memset(reply, 'b', sizeof(reply) - 1U);
        reply[sizeof(reply) - 1U] = '\0';
        le_voice_history_init(&paged);
        paged_generation = le_voice_history_generation(&paged);
        for (j = 0; j < 50; ++j) {
            struct le_voice_turn_record record;
            char request_id[32];

            snprintf(request_id, sizeof(request_id), "page-%u", j);
            record = make_record(request_id, LE_VOICE_TURN_COMPLETED,
                                 text, reply);
            CHECK(le_voice_history_add(&paged, paged_generation,
                                       &record) == 1);
        }
        length = le_voice_history_serialize_page(&paged, 0, buffer,
                                                 sizeof(buffer), &next);
        CHECK(length > 0 && (size_t)length < sizeof(buffer));
        CHECK((size_t)length == strlen(buffer));
        emitted = count_occurrences(buffer, "\"id\":");
        CHECK(emitted > 0);
        CHECK(emitted == next);
        CHECK(next < le_voice_history_count(&paged));
        CHECK(strstr(buffer, "\"total\":50") != NULL);
        CHECK(strstr(buffer, "\"offset\":0") != NULL);
        memset(preview, 'a', 24);
        preview[24] = '\0';
        snprintf(expected, sizeof(expected), "\"transcript_preview\":\"%s\"",
                 preview);
        CHECK(strstr(buffer, expected) != NULL);
        memset(preview, 'b', 24);
        preview[24] = '\0';
        snprintf(expected, sizeof(expected), "\"response_preview\":\"%s\"",
                 preview);
        CHECK(strstr(buffer, expected) != NULL);
        /* The preview stops at 24 even though the stored text is 60. */
        memset(over, 'a', 25);
        over[25] = '\0';
        CHECK(strstr(buffer, over) == NULL);
        CHECK(strstr(buffer, "\"transcript_truncated\":true") != NULL);
        CHECK(strstr(buffer, "\"response_truncated\":true") != NULL);
        CHECK(strstr(buffer, "\"transcript_length\":60") != NULL);
        CHECK(strstr(buffer, "\"response_length\":60") != NULL);

        /* ---- offset walking reaches every turn exactly once ---- */
        {
            unsigned offset = 0;
            unsigned seen = 0;
            unsigned pages = 0;
            unsigned first_page_next = 0;

            do {
                unsigned page_emitted;

                length = le_voice_history_serialize_page(
                    &paged, offset, buffer, sizeof(buffer), &next);
                CHECK(length > 0 && (size_t)length < sizeof(buffer));
                CHECK((size_t)length == strlen(buffer));
                page_emitted = count_occurrences(buffer, "\"id\":");
                if (pages == 0) {
                    first_page_next = next;
                    CHECK(strstr(buffer, "\"id\":50,") != NULL);
                }
                if (next != 0)
                    CHECK(page_emitted == next - offset);
                else
                    CHECK(page_emitted == 50 - offset);
                seen += page_emitted;
                offset = next;
                ++pages;
                CHECK(pages < 100);
            } while (offset != 0);
            CHECK(seen == 50);
            CHECK(pages > 1);
            CHECK(first_page_next > 0);
            /* The final page ends on the oldest surviving record. */
            CHECK(strstr(buffer, "\"id\":1,") != NULL);
        }

        /* ---- every buffer size either refuses or yields a whole page ---- */
        {
            unsigned buffer_size;

            for (buffer_size = 200; buffer_size <= SERIAL_BUFFER;
                 buffer_size += 3) {
                char local[SERIAL_BUFFER];
                unsigned page_next = 0;

                memset(local, 'Y', sizeof(local));
                length = le_voice_history_serialize_page(
                    &paged, 0, local, buffer_size, &page_next);
                if (length < 0)
                    continue;
                CHECK((size_t)length < buffer_size);
                CHECK(local[length] == '\0');
                CHECK(count_occurrences(local, "\"id\":") == page_next);
                CHECK(page_next > 0 && page_next < 50);
            }
        }

        /* ---- empty page at and beyond the total ---- */
        length = le_voice_history_serialize_page(&paged, 50, buffer,
                                                 sizeof(buffer), &next);
        CHECK(length > 0 && (size_t)length < sizeof(buffer));
        CHECK(next == 0);
        CHECK(strstr(buffer, "\"total\":50") != NULL);
        CHECK(strstr(buffer, "\"offset\":50") != NULL);
        CHECK(strstr(buffer, "\"turns\":[]") != NULL);
        length = le_voice_history_serialize_page(&paged, 55, buffer,
                                                 sizeof(buffer), &next);
        CHECK(length > 0 && (size_t)length < sizeof(buffer));
        CHECK(next == 0);
        CHECK(strstr(buffer, "\"offset\":55") != NULL);
        CHECK(strstr(buffer, "\"turns\":[]") != NULL);
    }

    /* ---- a buffer that cannot hold one turn returns -1, never overflows ---- */
    {
        struct le_voice_history tiny;
        struct le_voice_turn_record record =
            make_record("tiny", LE_VOICE_TURN_COMPLETED, "hello", "hi");
        char guard[SERIAL_BUFFER];
        unsigned long long tiny_generation;
        size_t empty_length;
        size_t i;

        le_voice_history_init(&tiny);
        tiny_generation = le_voice_history_generation(&tiny);
        CHECK(le_voice_history_add(&tiny, tiny_generation, &record) == 1);
        /* Header plus "]}" for the same total/offset width, without a turn. */
        length = le_voice_history_serialize_page(&tiny, 1, buffer,
                                                 sizeof(buffer), &next);
        CHECK(length > 0);
        empty_length = (size_t)length;
        memset(guard, 'X', sizeof(guard));
        CHECK(le_voice_history_serialize_page(&tiny, 0, guard,
                                              empty_length + 1U,
                                              &next) == -1);
        for (i = empty_length + 1U; i < sizeof(guard); ++i)
            CHECK(guard[i] == 'X');
        CHECK(le_voice_history_serialize_page(NULL, 0, buffer,
                                              sizeof(buffer), &next) == -1);
        CHECK(le_voice_history_serialize_page(&tiny, 0, NULL,
                                              sizeof(buffer), &next) == -1);
        CHECK(le_voice_history_serialize_page(&tiny, 0, buffer,
                                              sizeof(buffer), NULL) == -1);
        CHECK(le_voice_history_serialize_page(&tiny, 0, buffer, 0,
                                              &next) == -1);
    }

    /* ---- clear scrubs at once and stale completions cannot return ---- */
    {
        struct le_voice_history cleared;
        struct le_voice_turn_record record =
            make_record("clear", LE_VOICE_TURN_COMPLETED, "text", "reply");
        struct le_voice_turn_record stale =
            make_record("stale", LE_VOICE_TURN_COMPLETED, "late", "no");
        unsigned long long before;

        le_voice_history_init(&cleared);
        before = le_voice_history_generation(&cleared);
        CHECK(le_voice_history_add(&cleared, before, &record) == 1);
        le_voice_history_clear(&cleared);
        CHECK(le_voice_history_generation(&cleared) == before + 1);
        CHECK(le_voice_history_count(&cleared) == 0);
        CHECK(le_voice_history_at(&cleared, 0) == NULL);
        CHECK(le_voice_history_add(&cleared, before, &stale) == 0);
        CHECK(le_voice_history_count(&cleared) == 0);
        CHECK(le_voice_history_set_step(&cleared, before, 1,
                                        LE_VOICE_STEP_WAKE, 5) == 0);
        CHECK(le_voice_history_add(
                  &cleared, le_voice_history_generation(&cleared),
                  &stale) == 1);
        CHECK(le_voice_history_count(&cleared) == 1);
        length = le_voice_history_serialize_page(&cleared, 0, buffer,
                                                 sizeof(buffer), &next);
        CHECK(length > 0);
        CHECK(strstr(buffer, "\"total\":1") != NULL);
        CHECK(strstr(buffer, "\"history_generation\":2") != NULL);
        CHECK(strstr(buffer, "\"transcript_preview\":\"late\"") != NULL);
    }

    /* ---- filters: hides rejected/self-wake; status and path narrow ---- */
    {
        struct le_voice_history filtered;
        struct le_voice_turn_record record;
        struct le_voice_history_filter filter;
        unsigned long long filtered_generation;
        unsigned filtered_next = 0;

        le_voice_history_init(&filtered);
        filtered_generation = le_voice_history_generation(&filtered);
        record = make_record("local-completed", LE_VOICE_TURN_COMPLETED,
                             "a", "b");
        record.path = LE_VOICE_PATH_LOCAL;
        CHECK(le_voice_history_add(&filtered, filtered_generation,
                                   &record) == 1);
        record = make_record("ha-completed", LE_VOICE_TURN_COMPLETED,
                             "c", "d");
        record.path = LE_VOICE_PATH_HOME_ASSISTANT;
        CHECK(le_voice_history_add(&filtered, filtered_generation,
                                   &record) == 1);
        record = make_record("local-rejected", LE_VOICE_TURN_REJECTED, "", "");
        record.path = LE_VOICE_PATH_LOCAL;
        CHECK(le_voice_history_add(&filtered, filtered_generation,
                                   &record) == 1);
        record = make_record("ha-self", LE_VOICE_TURN_SELF_WAKE, "", "x");
        record.path = LE_VOICE_PATH_HOME_ASSISTANT;
        CHECK(le_voice_history_add(&filtered, filtered_generation,
                                   &record) == 1);

        filter.path = -1;
        filter.status = -1;
        filter.wakes_all = 0;
        length = le_voice_history_serialize_filtered_page(
            &filtered, 0, &filter, buffer, sizeof(buffer), &filtered_next);
        CHECK(length > 0 && (size_t)length < sizeof(buffer));
        CHECK(filtered_next == 0);
        CHECK(strstr(buffer, "\"total\":2") != NULL);
        CHECK(strstr(buffer, "\"status\":\"rejected\"") == NULL);
        CHECK(strstr(buffer, "\"status\":\"self_wake\"") == NULL);
        CHECK(strstr(buffer, "\"request_id\":\"local-completed\"") != NULL);
        CHECK(strstr(buffer, "\"request_id\":\"ha-completed\"") != NULL);

        /* wakes=all brings the hidden wakes back. */
        filter.wakes_all = 1;
        length = le_voice_history_serialize_filtered_page(
            &filtered, 0, &filter, buffer, sizeof(buffer), &filtered_next);
        CHECK(length > 0);
        CHECK(strstr(buffer, "\"total\":4") != NULL);
        CHECK(strstr(buffer, "\"status\":\"rejected\"") != NULL);
        CHECK(strstr(buffer, "\"status\":\"self_wake\"") != NULL);

        /* An explicit status wins over the default hide. */
        filter.wakes_all = 0;
        filter.status = LE_VOICE_TURN_REJECTED;
        length = le_voice_history_serialize_filtered_page(
            &filtered, 0, &filter, buffer, sizeof(buffer), &filtered_next);
        CHECK(length > 0);
        CHECK(strstr(buffer, "\"total\":1") != NULL);
        CHECK(strstr(buffer, "\"status\":\"rejected\"") != NULL);
        filter.status = LE_VOICE_TURN_SELF_WAKE;
        length = le_voice_history_serialize_filtered_page(
            &filtered, 0, &filter, buffer, sizeof(buffer), &filtered_next);
        CHECK(length > 0);
        CHECK(strstr(buffer, "\"total\":1") != NULL);
        CHECK(strstr(buffer, "\"status\":\"self_wake\"") != NULL);

        /* Path and status compose; the hide still applies while wakes=all
           is off. */
        filter.status = -1;
        filter.path = LE_VOICE_PATH_HOME_ASSISTANT;
        length = le_voice_history_serialize_filtered_page(
            &filtered, 0, &filter, buffer, sizeof(buffer), &filtered_next);
        CHECK(length > 0);
        CHECK(strstr(buffer, "\"total\":1") != NULL);
        CHECK(strstr(buffer, "\"request_id\":\"ha-completed\"") != NULL);
        filter.wakes_all = 1;
        length = le_voice_history_serialize_filtered_page(
            &filtered, 0, &filter, buffer, sizeof(buffer), &filtered_next);
        CHECK(length > 0);
        CHECK(strstr(buffer, "\"total\":2") != NULL);
        filter.path = LE_VOICE_PATH_LOCAL;
        filter.wakes_all = 0;
        filter.status = LE_VOICE_TURN_COMPLETED;
        length = le_voice_history_serialize_filtered_page(
            &filtered, 0, &filter, buffer, sizeof(buffer), &filtered_next);
        CHECK(length > 0);
        CHECK(strstr(buffer, "\"total\":1") != NULL);
        CHECK(strstr(buffer, "\"request_id\":\"local-completed\"") != NULL);

        /* An offset past the matching records is an empty page, not an
           error, and never skips hidden records into the count. */
        filter.status = -1;
        filter.path = -1;
        length = le_voice_history_serialize_filtered_page(
            &filtered, 2, &filter, buffer, sizeof(buffer), &filtered_next);
        CHECK(length > 0);
        CHECK(strstr(buffer, "\"total\":2") != NULL);
        CHECK(strstr(buffer, "\"offset\":2") != NULL);
        CHECK(strstr(buffer, "\"turns\":[]") != NULL);
    }

    /* ---- detail audio flag is opt-in; the older serializer is unchanged ---- */
    {
        struct le_voice_history audio_history;
        struct le_voice_turn_record record =
            make_record("audio", LE_VOICE_TURN_COMPLETED, "hello", "hi");
        unsigned long long audio_generation;
        char plain[SERIAL_BUFFER];
        char detail[SERIAL_BUFFER];
        int plain_length;
        uint64_t audio_id;

        le_voice_history_init(&audio_history);
        audio_generation = le_voice_history_generation(&audio_history);
        CHECK(le_voice_history_add(&audio_history, audio_generation,
                                   &record) == 1);
        audio_id = le_voice_history_at(&audio_history, 0)->id;
        plain_length = le_voice_history_serialize_entry(
            &audio_history, audio_id, plain, sizeof(plain));
        CHECK(plain_length > 0 && (size_t)plain_length < sizeof(plain));
        CHECK(strstr(plain, "\"audio\":") == NULL);

        length = le_voice_history_serialize_entry_audio(
            &audio_history, audio_id, 1, detail, sizeof(detail));
        CHECK(length > 0);
        CHECK(strstr(detail, "\"audio\":true") != NULL);
        length = le_voice_history_serialize_entry_audio(
            &audio_history, audio_id, 0, detail, sizeof(detail));
        CHECK(length > 0);
        CHECK(strstr(detail, "\"audio\":false") != NULL);
        /* -1 keeps the byte-identical output of the older entry. */
        length = le_voice_history_serialize_entry_audio(
            &audio_history, audio_id, -1, detail, sizeof(detail));
        CHECK(length == plain_length);
        CHECK(!strcmp(detail, plain));
        CHECK(le_voice_history_serialize_entry_audio(
                  &audio_history, audio_id + 100, 1, detail,
                  sizeof(detail)) == -1);
    }

    puts("voice history: 50-turn pages, text window, steps and statuses: ok");
    return 0;

cleanup:
    return result;
}
