#define _POSIX_C_SOURCE 200809L

/*
 * Focused harness for the canonical private voice history unit.
 *
 * Compile and run through the Makefile:
 *   make build/test-voice-history && ./build/test-voice-history
 *
 * The harness drives the production ring, serialization and clear paths.
 */

#include "adapter/voice_history.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      fprintf(stderr, "check failed at %s:%d: %s\n", __FILE__, __LINE__,       \
              #condition);                                                     \
      result = 1;                                                              \
      goto cleanup;                                                            \
    }                                                                          \
  } while (0)

#define SERIAL_BUFFER 8192U

static struct le_voice_turn_record make_record(const char *request_id,
                                               int status,
                                               const char *transcript,
                                               const char *response) {
  struct le_voice_turn_record record;

  memset(&record, 0, sizeof(record));
  snprintf(record.request_id, sizeof(record.request_id), "%s", request_id);
  record.status = status;
  snprintf(record.transcript, sizeof(record.transcript), "%s", transcript);
  snprintf(record.response, sizeof(record.response), "%s", response);
  return record;
}

static unsigned count_occurrences(const char *text, const char *needle) {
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
static int utf8_valid(const char *text) {
  const unsigned char *s = (const unsigned char *)text;

  while (*s) {
    unsigned char c = *s;
    unsigned int codepoint;
    size_t need;

    if (c < 0x80U) {
      ++s;
      continue;
    } else if (c >= 0xC2U && c <= 0xDFU) {
      need = 1U;
      codepoint = c & 0x1FU;
    } else if (c >= 0xE0U && c <= 0xEFU) {
      need = 2U;
      codepoint = c & 0x0FU;
    } else if (c >= 0xF0U && c <= 0xF4U) {
      need = 3U;
      codepoint = c & 0x07U;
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
    if (codepoint < 0x80U || (codepoint >= 0xD800U && codepoint <= 0xDFFFU) ||
        codepoint > 0x10FFFFU)
      return 0;
  }
  return 1;
}

int main(void) {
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
  length = le_voice_history_serialize_page(&history, 0, buffer, sizeof(buffer),
                                           &next);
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
  CHECK(LE_VOICE_HISTORY_PREVIEW_CHARS == 120U);

  /* ---- status vocabulary: rejected and self-wake are first-class ---- */
  CHECK(le_voice_turn_status_valid(LE_VOICE_TURN_REJECTED));
  CHECK(le_voice_turn_status_valid(LE_VOICE_TURN_SELF_WAKE));
  CHECK(!le_voice_turn_status_valid(LE_VOICE_TURN_NONE));
  CHECK(!le_voice_turn_status_valid(LE_VOICE_TURN_SELF_WAKE + 1));
  CHECK(!strcmp(le_voice_turn_status_name(LE_VOICE_TURN_REJECTED), "rejected"));
  CHECK(
      !strcmp(le_voice_turn_status_name(LE_VOICE_TURN_SELF_WAKE), "self_wake"));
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
                                    LE_VOICE_STEP_CAPTURE_START, 12) == 1);
    CHECK(le_voice_history_set_step(&history, generation, id,
                                    LE_VOICE_STEP_SPEECH_START, 140) == 1);
    CHECK(le_voice_history_set_step(&history, generation, id,
                                    LE_VOICE_STEP_END_OF_SPEECH, 1450) == 1);
    CHECK(le_voice_history_set_step(&history, generation, id,
                                    LE_VOICE_STEP_TRANSCRIPT, 1700) == 1);
    CHECK(le_voice_history_set_step(&history, generation, id,
                                    LE_VOICE_STEP_ASSISTANT_START, 1750) == 1);
    CHECK(le_voice_history_set_step(&history, generation, id,
                                    LE_VOICE_STEP_ASSISTANT_END, 2100) == 1);
    CHECK(le_voice_history_set_step(&history, generation, id,
                                    LE_VOICE_STEP_FIRST_REPLY_AUDIO,
                                    2300) == 1);
    CHECK(le_voice_history_set_step(&history, generation, id,
                                    LE_VOICE_STEP_END_OF_PLAYBACK, 4800) == 1);
    stored = le_voice_history_find(&history, id);
    CHECK(stored != NULL);
    CHECK(stored->steps.wake_ms == 0);
    CHECK(stored->steps.capture_start_ms == 12);
    CHECK(stored->steps.speech_start_ms == 140);
    CHECK(stored->steps.end_of_speech_ms == 1450);
    CHECK(stored->steps.transcript_ms == 1700);
    CHECK(stored->steps.assistant_start_ms == 1750);
    CHECK(stored->steps.assistant_end_ms == 2100);
    CHECK(stored->steps.first_reply_audio_ms == 2300);
    CHECK(stored->steps.end_of_playback_ms == 4800);
    /* The step below the first and above the last are refused. */
    CHECK(le_voice_history_set_step(&history, generation, id,
                                    LE_VOICE_STEP_WAKE - 1, 10) == 0);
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
    length =
        le_voice_history_serialize_entry(&history, id, buffer, sizeof(buffer));
    CHECK(length > 0);
    CHECK(strstr(buffer, "\"steps\":{\"wake_ms\":0,\"capture_start_ms\":12,"
                         "\"speech_start_ms\":140,\"end_of_speech_ms\":1450,"
                         "\"transcript_ms\":1700,\"assistant_start_ms\":1750,"
                         "\"assistant_end_ms\":2100,"
                         "\"first_reply_audio_ms\":2300,"
                         "\"end_of_playback_ms\":4800}") != NULL);
  }

  /* ---- a turn that measured nothing serializes nulls, never zeros ---- */
  {
    struct le_voice_turn_record record =
        make_record("no-steps", LE_VOICE_TURN_COMPLETED, "hello", "hi");
    const struct le_voice_turn_record *stored;

    memset(&record.steps, 0, sizeof(record.steps));
    record.steps.wake_ms = 0;
    record.steps.capture_start_ms = LE_VOICE_STEP_EMPTY;
    record.steps.speech_start_ms = LE_VOICE_STEP_EMPTY;
    record.steps.end_of_speech_ms = LE_VOICE_STEP_EMPTY;
    record.steps.transcript_ms = LE_VOICE_STEP_EMPTY;
    record.steps.assistant_start_ms = LE_VOICE_STEP_EMPTY;
    record.steps.assistant_end_ms = LE_VOICE_STEP_EMPTY;
    record.steps.first_reply_audio_ms = LE_VOICE_STEP_EMPTY;
    record.steps.end_of_playback_ms = LE_VOICE_STEP_EMPTY;
    record.wake.pre_roll_ms = LE_VOICE_STEP_EMPTY;
    CHECK(le_voice_history_add(&history, generation, &record) == 1);
    stored = le_voice_history_at(&history, 0);
    CHECK(stored != NULL);
    length = le_voice_history_serialize_entry(&history, stored->id, buffer,
                                              sizeof(buffer));
    CHECK(length > 0 && (size_t)length < sizeof(buffer));
    CHECK(strstr(buffer, "\"steps\":{\"wake_ms\":0,\"capture_start_ms\":null,"
                         "\"speech_start_ms\":null,\"end_of_speech_ms\":null,"
                         "\"transcript_ms\":null,\"assistant_start_ms\":null,"
                         "\"assistant_end_ms\":null,"
                         "\"first_reply_audio_ms\":null,"
                         "\"end_of_playback_ms\":null}") != NULL);
    /* No reading reported: null, not 0. */
    CHECK(strstr(buffer, "\"wake\":{\"word\":null,\"score\":null,"
                         "\"cutoff\":null,\"playback_active\":false,"
                         "\"pre_roll_ms\":null}") != NULL);
    CHECK(strstr(buffer, "\"score\":0.000") == NULL);
    CHECK(strstr(buffer, "\"home_assistant\":null") != NULL);
  }

  /* ---- a reported wake carries its word, score and cutoff ---- */
  {
    struct le_voice_turn_record record =
        make_record("wake-scores", LE_VOICE_TURN_COMPLETED, "hello", "hi");
    const struct le_voice_turn_record *stored;

    record.kind = LE_VOICE_TURN_BARGE_IN;
    snprintf(record.wake.word, sizeof(record.wake.word), "%s", "alexa");
    record.wake.score_reported = 1;
    record.wake.score = 0.973f;
    record.wake.cutoff_reported = 1;
    record.wake.cutoff = 0.85f;
    record.wake.playback_active = 1;
    record.wake.pre_roll_ms = 0;
    CHECK(le_voice_history_add(&history, generation, &record) == 1);
    stored = le_voice_history_at(&history, 0);
    CHECK(stored != NULL);
    length = le_voice_history_serialize_entry(&history, stored->id, buffer,
                                              sizeof(buffer));
    CHECK(length > 0);
    CHECK(strstr(buffer, "\"wake\":{\"word\":\"alexa\",\"score\":0.973,"
                         "\"cutoff\":0.850,\"playback_active\":true,"
                         "\"pre_roll_ms\":0}") != NULL);
    CHECK(strstr(buffer, "\"kind\":\"barge_in\"") != NULL);
  }

  /* ---- Home Assistant side: sanitized, bounded error code ---- */
  {
    struct le_voice_history ha_history;
    struct le_voice_turn_record record;
    const struct le_voice_turn_record *stored;
    unsigned long long ha_generation;
    char code[80];

    le_voice_history_init(&ha_history);
    ha_generation = le_voice_history_generation(&ha_history);
    record =
        make_record("ha-run", LE_VOICE_TURN_COMPLETED, "lights on", "done");
    record.path = LE_VOICE_PATH_HOME_ASSISTANT;
    record.wake.pre_roll_ms = 200;
    snprintf(record.home_assistant.conversation_id,
             sizeof(record.home_assistant.conversation_id), "%s",
             "01J-conversation");
    record.home_assistant.continue_conversation = 1;
    record.home_assistant.streamed_reply = 1;
    snprintf(record.home_assistant.error_code,
             sizeof(record.home_assistant.error_code), "%s",
             "intent_failed!<b>");
    CHECK(le_voice_history_add(&ha_history, ha_generation, &record) == 1);
    stored = le_voice_history_at(&ha_history, 0);
    CHECK(stored != NULL);
    length = le_voice_history_serialize_entry(&ha_history, stored->id, buffer,
                                              sizeof(buffer));
    CHECK(length > 0);
    CHECK(strstr(buffer, "\"home_assistant\":{\"conversation_id\":"
                         "\"01J-conversation\",\"continue_conversation\":true,"
                         "\"streamed_reply\":true,"
                         "\"error_code\":\"intent_failedb\"}") != NULL);

    /* Over-long free text is bounded and stripped to the code alphabet. */
    memset(code, 'A', 70);
    code[70] = '\0';
    record = make_record("ha-bound", LE_VOICE_TURN_ASSISTANT_FAILED, "", "");
    record.path = LE_VOICE_PATH_HOME_ASSISTANT;
    snprintf(record.home_assistant.error_code,
             sizeof(record.home_assistant.error_code), "%s", code);
    CHECK(le_voice_history_add(&ha_history, ha_generation, &record) == 1);
    stored = le_voice_history_at(&ha_history, 0);
    CHECK(stored != NULL);
    CHECK(strlen(stored->home_assistant.error_code) ==
          LE_VOICE_HISTORY_HA_ERROR_CODE_MAX);
    length = le_voice_history_serialize_entry(&ha_history, stored->id, buffer,
                                              sizeof(buffer));
    CHECK(length > 0);
    CHECK(strstr(buffer, "\"error_code\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
                         "AAAAAAAAAAAAAAAA\"") != NULL);
    /* The page summary drops the HA object entirely. */
    length = le_voice_history_serialize_page(&ha_history, 0, buffer,
                                             sizeof(buffer), &next);
    CHECK(length > 0);
    CHECK(strstr(buffer, "\"home_assistant\":") == NULL);
    CHECK(strstr(buffer, "\"steps\":{") == NULL);
    CHECK(strstr(buffer, "\"wake\":{") == NULL);
  }

  /* ---- rejected and self-wake turns carry their fixed reasons ---- */
  {
    struct le_voice_turn_record rejected =
        make_record("wake-rejected", LE_VOICE_TURN_REJECTED, "", "");
    struct le_voice_turn_record self_wake =
        make_record("wake-self", LE_VOICE_TURN_SELF_WAKE, "", "the reply");
    const struct le_voice_turn_record *stored;

    CHECK(le_voice_history_add(&history, generation, &rejected) > 0);
    stored = le_voice_history_at(&history, 0);
    CHECK(stored != NULL);
    length = le_voice_history_serialize_entry(&history, stored->id, buffer,
                                              sizeof(buffer));
    CHECK(length > 0);
    CHECK(strstr(buffer, "\"status\":\"rejected\"") != NULL);
    CHECK(strstr(buffer, "\"error\":\"wake not confirmed\"") != NULL);

    CHECK(le_voice_history_add(&history, generation, &self_wake) > 0);
    stored = le_voice_history_at(&history, 0);
    CHECK(stored != NULL);
    length = le_voice_history_serialize_entry(&history, stored->id, buffer,
                                              sizeof(buffer));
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

  /* ---- entry keeps bounded detail text; a page previews 120 bytes ---- */
  {
    struct le_voice_history limits;
    struct le_voice_turn_record record;
    const struct le_voice_turn_record *stored;
    char text[601];
    char reply[1101];
    char detail[769];
    char preview[121];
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
    memset(detail, 'b', LE_VOICE_HISTORY_DETAIL_RESPONSE_CHARS);
    detail[LE_VOICE_HISTORY_DETAIL_RESPONSE_CHARS] = '\0';
    snprintf(expected, sizeof(expected), "\"response\":\"%s\"", detail);
    CHECK(strstr(buffer, expected) != NULL);
    CHECK(strstr(buffer, "\"response_truncated\":true") != NULL);
    CHECK(strstr(buffer, "\"response_length\":1100") != NULL);

    memset(preview, 'a', 120);
    preview[120] = '\0';
    snprintf(expected, sizeof(expected), "\"transcript_preview\":\"%s\"",
             preview);
    length = le_voice_history_serialize_page(&limits, 0, buffer, sizeof(buffer),
                                             &next);
    CHECK(length > 0 && (size_t)length < sizeof(buffer));
    CHECK(next == 0);
    CHECK(strstr(buffer, expected) != NULL);
    memset(preview, 'b', 120);
    preview[120] = '\0';
    snprintf(expected, sizeof(expected), "\"response_preview\":\"%s\"",
             preview);
    CHECK(strstr(buffer, expected) != NULL);
    CHECK(strstr(buffer, "\"transcript_truncated\":true") != NULL);
    CHECK(strstr(buffer, "\"transcript_length\":600") != NULL);
    CHECK(strstr(buffer, "\"response_length\":1100") != NULL);
    /* The summary carries exactly the contract's page fields. */
    CHECK(strstr(buffer, "\"id\":") != NULL);
    CHECK(strstr(buffer, "\"conversation_id\":") != NULL);
    CHECK(strstr(buffer, "\"turn_index\":") != NULL);
    CHECK(strstr(buffer, "\"kind\":\"wake\"") != NULL);
    CHECK(strstr(buffer, "\"path\":\"local\"") != NULL);
    CHECK(strstr(buffer, "\"request_id\":\"limits\"") != NULL);
    CHECK(strstr(buffer, "\"timestamp\":\"") != NULL);
    CHECK(strstr(buffer, "\"error\":null") != NULL);
    CHECK(strstr(buffer, "\"history_generation\":") != NULL);
    CHECK(strstr(buffer, "\"steps\":{") == NULL);
    CHECK(strstr(buffer, "\"wake\":{") == NULL);
    CHECK(strstr(buffer, "\"scores\"") == NULL);
  }

  /* ---- a preview never splits a UTF-8 codepoint ---- */
  {
    const char euro[] = "\xE2\x82\xAC"; /* U+20AC, three bytes */
    struct le_voice_history utf8_history;
    struct le_voice_turn_record record;
    unsigned long long utf8_generation;
    char text[125];
    char preview[121];
    char expected[256];

    le_voice_history_init(&utf8_history);
    utf8_generation = le_voice_history_generation(&utf8_history);
    memset(text, 'a', 119);
    memcpy(text + 119, euro, 4); /* euro plus its NUL */
    record = make_record("utf8", LE_VOICE_TURN_COMPLETED, text, "");
    CHECK(le_voice_history_add(&utf8_history, utf8_generation, &record) == 1);
    length = le_voice_history_serialize_page(&utf8_history, 0, buffer,
                                             sizeof(buffer), &next);
    CHECK(length > 0 && (size_t)length < sizeof(buffer));
    CHECK(utf8_valid(buffer));
    memset(preview, 'a', 119);
    preview[119] = '\0';
    snprintf(expected, sizeof(expected), "\"transcript_preview\":\"%s\"",
             preview);
    CHECK(strstr(buffer, expected) != NULL);
    CHECK(strstr(buffer, "\"transcript_truncated\":true") != NULL);
  }

  /* ---- worst-case detail entry fits the adapter reply envelope ---- */
  {
    struct le_voice_history worst;
    struct le_voice_turn_record record;
    unsigned long long worst_generation;
    char quotes[LE_VOICE_HISTORY_TRANSCRIPT_MAX + 1U];
    char answer[LE_VOICE_HISTORY_RESPONSE_MAX + 1U];
    const struct le_voice_turn_record *stored;

    le_voice_history_init(&worst);
    worst_generation = le_voice_history_generation(&worst);
    memset(quotes, '"', sizeof(quotes) - 1U);
    quotes[sizeof(quotes) - 1U] = '\0';
    memset(answer, '\\', sizeof(answer) - 1U);
    answer[sizeof(answer) - 1U] = '\0';
    record = make_record("", LE_VOICE_TURN_ASSISTANT_FAILED, quotes, answer);
    /* Every string at its stored bound, so escaping is at its worst. */
    memset(record.request_id, '"', sizeof(record.request_id) - 1U);
    record.request_id[sizeof(record.request_id) - 1U] = '\0';
    memset(record.timestamp, '"', sizeof(record.timestamp) - 1U);
    record.timestamp[sizeof(record.timestamp) - 1U] = '\0';
    record.path = LE_VOICE_PATH_HOME_ASSISTANT;
    record.turn_index = 4294967295U;
    record.conversation_id = ~(uint64_t)0;
    memset(record.wake.word, '"', sizeof(record.wake.word) - 1U);
    record.wake.word[sizeof(record.wake.word) - 1U] = '\0';
    record.wake.score_reported = 1;
    record.wake.score = 1.0f;
    record.wake.cutoff_reported = 1;
    record.wake.cutoff = 1.0f;
    record.wake.playback_active = 1;
    record.wake.pre_roll_ms = 3200;
    memset(record.home_assistant.conversation_id, '"',
           sizeof(record.home_assistant.conversation_id) - 1U);
    record.home_assistant
        .conversation_id[sizeof(record.home_assistant.conversation_id) - 1U] =
        '\0';
    memset(record.home_assistant.error_code, 'Z',
           sizeof(record.home_assistant.error_code) - 1U);
    record.home_assistant
        .error_code[sizeof(record.home_assistant.error_code) - 1U] = '\0';
    record.home_assistant.continue_conversation = 1;
    record.home_assistant.streamed_reply = 1;
    CHECK(le_voice_history_add(&worst, worst_generation, &record) == 1);
    stored = le_voice_history_at(&worst, 0);
    CHECK(stored != NULL);
    length = le_voice_history_serialize_entry_audio(&worst, stored->id, 1,
                                                    buffer, sizeof(buffer));
    CHECK(length > 0 && (size_t)length < sizeof(buffer));
    CHECK(strstr(buffer, "\"transcript_truncated\":true") != NULL);
    /* Adapter envelope: {"v":1,"id":<id>,"ok":true,"data":<payload>}\n
     * fits in 4096 bytes, so the payload has 4095 - 30 - digits(id)
     * bytes.  Stored ids are small; allow the 20 digits a uint64 needs. */
    CHECK((size_t)length + 30U + 20U <= 4095U);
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
      record = make_record(request_id, LE_VOICE_TURN_COMPLETED, transcript,
                           response);
      CHECK(le_voice_history_add(&ring, ring_generation, &record) == 1);
    }
    CHECK(le_voice_history_count(&ring) == LE_VOICE_HISTORY_CAPACITY);
    CHECK(!strcmp(le_voice_history_at(&ring, 0)->request_id, "turn-50"));
    CHECK(!strcmp(le_voice_history_at(&ring, 49)->request_id, "turn-1"));
    /* The turn that left the ring is gone, metadata included. */
    CHECK(le_voice_history_find(&ring, 1) == NULL);
    for (j = 0; j < LE_VOICE_HISTORY_TEXT_WINDOW; ++j) {
      const struct le_voice_turn_record *record = le_voice_history_at(&ring, j);

      CHECK(record != NULL);
      CHECK(record->transcript[0] != '\0');
      CHECK(record->response[0] != '\0');
    }
    for (j = LE_VOICE_HISTORY_TEXT_WINDOW; j < 50; ++j) {
      const struct le_voice_turn_record *record = le_voice_history_at(&ring, j);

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
      record = make_record(request_id, LE_VOICE_TURN_COMPLETED, long_text,
                           long_text);
      record.transcript_truncated = 1;
      record.response_truncated = 1;
      CHECK(le_voice_history_add(&scrub, scrub_generation, &record) == 1);
    }
    CHECK(le_voice_history_count(&scrub) == 11);
    /* The newest record kept its (bounded, flagged) text. */
    CHECK(le_voice_history_at(&scrub, 0)->transcript_truncated == 1);
    /* The one that left the window lost the text and the flag. */
    length = le_voice_history_serialize_entry(
        &scrub, le_voice_history_at(&scrub, 10)->id, buffer, sizeof(buffer));
    CHECK(length > 0);
    CHECK(strstr(buffer, "\"transcript\":\"\"") != NULL);
    CHECK(strstr(buffer, "\"transcript_truncated\":false") != NULL);
    CHECK(strstr(buffer, "\"transcript_length\":0") != NULL);
  }

  /* ---- a 4096-byte page fits fewer than 50 turns, previews are full ---- */
  {
    struct le_voice_history paged;
    unsigned long long paged_generation;
    char text[181];
    char reply[181];
    char preview[121];
    char expected[256];
    char over[122];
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
      record = make_record(request_id, LE_VOICE_TURN_COMPLETED, text, reply);
      CHECK(le_voice_history_add(&paged, paged_generation, &record) == 1);
    }
    length = le_voice_history_serialize_page(&paged, 0, buffer, sizeof(buffer),
                                             &next);
    CHECK(length > 0 && (size_t)length < sizeof(buffer));
    CHECK((size_t)length == strlen(buffer));
    emitted = count_occurrences(buffer, "\"id\":");
    CHECK(emitted > 0);
    CHECK(emitted == next);
    CHECK(next < le_voice_history_count(&paged));
    CHECK(strstr(buffer, "\"total\":50") != NULL);
    CHECK(strstr(buffer, "\"offset\":0") != NULL);
    memset(preview, 'a', 120);
    preview[120] = '\0';
    snprintf(expected, sizeof(expected), "\"transcript_preview\":\"%s\"",
             preview);
    CHECK(strstr(buffer, expected) != NULL);
    memset(preview, 'b', 120);
    preview[120] = '\0';
    snprintf(expected, sizeof(expected), "\"response_preview\":\"%s\"",
             preview);
    CHECK(strstr(buffer, expected) != NULL);
    /* The preview stops at 120 even though the stored text is 180. */
    memset(over, 'a', 121);
    over[121] = '\0';
    CHECK(strstr(buffer, over) == NULL);
    CHECK(strstr(buffer, "\"transcript_truncated\":true") != NULL);
    CHECK(strstr(buffer, "\"response_truncated\":true") != NULL);
    CHECK(strstr(buffer, "\"transcript_length\":180") != NULL);
    CHECK(strstr(buffer, "\"response_length\":180") != NULL);

    /* ---- offset walking reaches every turn exactly once ---- */
    {
      unsigned offset = 0;
      unsigned seen = 0;
      unsigned pages = 0;
      unsigned first_page_next = 0;

      do {
        unsigned page_emitted;

        length = le_voice_history_serialize_page(&paged, offset, buffer,
                                                 sizeof(buffer), &next);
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
        CHECK(pages < 200);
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

      for (buffer_size = 200; buffer_size <= SERIAL_BUFFER; buffer_size += 3) {
        char local[SERIAL_BUFFER];
        unsigned page_next = 0;

        memset(local, 'Y', sizeof(local));
        length = le_voice_history_serialize_page(&paged, 0, local, buffer_size,
                                                 &page_next);
        if (length < 0)
          continue;
        CHECK((size_t)length < buffer_size);
        CHECK(local[length] == '\0');
        CHECK(count_occurrences(local, "\"id\":") == page_next);
        CHECK(page_next > 0 && page_next < 50);
      }
    }

    /* ---- empty page at and beyond the total ---- */
    length = le_voice_history_serialize_page(&paged, 50, buffer, sizeof(buffer),
                                             &next);
    CHECK(length > 0 && (size_t)length < sizeof(buffer));
    CHECK(next == 0);
    CHECK(strstr(buffer, "\"total\":50") != NULL);
    CHECK(strstr(buffer, "\"offset\":50") != NULL);
    CHECK(strstr(buffer, "\"turns\":[]") != NULL);
    length = le_voice_history_serialize_page(&paged, 55, buffer, sizeof(buffer),
                                             &next);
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
    length = le_voice_history_serialize_page(&tiny, 1, buffer, sizeof(buffer),
                                             &next);
    CHECK(length > 0);
    empty_length = (size_t)length;
    memset(guard, 'X', sizeof(guard));
    CHECK(le_voice_history_serialize_page(&tiny, 0, guard, empty_length + 1U,
                                          &next) == -1);
    for (i = empty_length + 1U; i < sizeof(guard); ++i)
      CHECK(guard[i] == 'X');
    CHECK(le_voice_history_serialize_page(NULL, 0, buffer, sizeof(buffer),
                                          &next) == -1);
    CHECK(le_voice_history_serialize_page(&tiny, 0, NULL, sizeof(buffer),
                                          &next) == -1);
    CHECK(le_voice_history_serialize_page(&tiny, 0, buffer, sizeof(buffer),
                                          NULL) == -1);
    CHECK(le_voice_history_serialize_page(&tiny, 0, buffer, 0, &next) == -1);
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
    CHECK(le_voice_history_set_step(&cleared, before, 1, LE_VOICE_STEP_WAKE,
                                    5) == 0);
    CHECK(le_voice_history_add(&cleared, le_voice_history_generation(&cleared),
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
    record = make_record("local-completed", LE_VOICE_TURN_COMPLETED, "a", "b");
    record.path = LE_VOICE_PATH_LOCAL;
    CHECK(le_voice_history_add(&filtered, filtered_generation, &record) == 1);
    record = make_record("ha-completed", LE_VOICE_TURN_COMPLETED, "c", "d");
    record.path = LE_VOICE_PATH_HOME_ASSISTANT;
    CHECK(le_voice_history_add(&filtered, filtered_generation, &record) == 1);
    record = make_record("local-rejected", LE_VOICE_TURN_REJECTED, "", "");
    record.path = LE_VOICE_PATH_LOCAL;
    CHECK(le_voice_history_add(&filtered, filtered_generation, &record) == 1);
    record = make_record("ha-self", LE_VOICE_TURN_SELF_WAKE, "", "x");
    record.path = LE_VOICE_PATH_HOME_ASSISTANT;
    CHECK(le_voice_history_add(&filtered, filtered_generation, &record) == 1);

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
    CHECK(le_voice_history_add(&audio_history, audio_generation, &record) == 1);
    audio_id = le_voice_history_at(&audio_history, 0)->id;
    plain_length = le_voice_history_serialize_entry(&audio_history, audio_id,
                                                    plain, sizeof(plain));
    CHECK(plain_length > 0 && (size_t)plain_length < sizeof(plain));
    CHECK(strstr(plain, "\"audio\":") == NULL);

    length = le_voice_history_serialize_entry_audio(&audio_history, audio_id, 1,
                                                    detail, sizeof(detail));
    CHECK(length > 0);
    CHECK(strstr(detail, "\"audio\":true") != NULL);
    length = le_voice_history_serialize_entry_audio(&audio_history, audio_id, 0,
                                                    detail, sizeof(detail));
    CHECK(length > 0);
    CHECK(strstr(detail, "\"audio\":false") != NULL);
    /* -1 keeps the byte-identical output of the older entry. */
    length = le_voice_history_serialize_entry_audio(&audio_history, audio_id,
                                                    -1, detail, sizeof(detail));
    CHECK(length == plain_length);
    CHECK(!strcmp(detail, plain));
    CHECK(le_voice_history_serialize_entry_audio(
              &audio_history, audio_id + 100, 1, detail, sizeof(detail)) == -1);
  }

  puts("voice history: 50-turn pages, text window, nine steps and wake: ok");
  return 0;

cleanup:
  return result;
}
