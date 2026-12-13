#define _POSIX_C_SOURCE 200809L

/*
 * Focused harness for the voice log counts unit (#49).
 *
 * Compile and run through tests/voice_history_harness.sh:
 *   tests/voice_history_harness.sh
 *
 * Every check prints one PASS or FAIL line; the process exits non-zero when
 * any check failed.  TZ is forced to UTC so daily bucketing and CSV dates are
 * deterministic.
 */

#include "adapter/voice_counts.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CSV_BUFFER 16384U
#define JSON_BUFFER 2048U
#define FIELD_MAX 40
#define FIELD_COUNT 16

static int failures;

#define CHECK(condition, name)                                                 \
  do {                                                                         \
    if (condition)                                                             \
      printf("PASS %s\n", name);                                               \
    else {                                                                     \
      printf("FAIL %s (%s:%d)\n", name, __FILE__, __LINE__);                   \
      failures++;                                                              \
    }                                                                          \
  } while (0)

static void day_date(char *out, size_t size, int day_of_month) {
  snprintf(out, size, "2026-01-%02d", day_of_month);
}

static time_t midday(int year, int month, int day) {
  struct tm stamp;

  memset(&stamp, 0, sizeof(stamp));
  stamp.tm_year = year - 1900;
  stamp.tm_mon = month - 1;
  stamp.tm_mday = day;
  stamp.tm_hour = 12;
  stamp.tm_min = 0;
  stamp.tm_sec = 0;
  stamp.tm_isdst = 0;
  return mktime(&stamp);
}

static int write_text(const char *path, const char *text) {
  FILE *file = fopen(path, "w");

  if (!file)
    return -1;
  if (fputs(text, file) == EOF || fclose(file) != 0)
    return -1;
  return 0;
}

static size_t read_text(const char *path, char *out, size_t size) {
  FILE *file = fopen(path, "r");
  size_t length;

  if (!file)
    return 0;
  length = fread(out, 1, size - 1U, file);
  fclose(file);
  out[length] = 0;
  return length;
}

static int split_fields(const char *line, char fields[FIELD_COUNT][FIELD_MAX]) {
  int count = 0;
  const char *start = line;

  while (count < FIELD_COUNT) {
    const char *comma = strchr(start, ',');
    size_t length = comma ? (size_t)(comma - start) : strlen(start);

    if (length >= FIELD_MAX)
      length = FIELD_MAX - 1U;
    memcpy(fields[count], start, length);
    fields[count][length] = 0;
    count++;
    if (!comma)
      break;
    start = comma + 1;
  }
  return count;
}

/* Copy the CSV line whose first field is 'date'; 0 when there is none. */
static int csv_row(const char *csv, const char *date, char *out, size_t size) {
  size_t date_length = strlen(date);
  const char *line = csv;

  while (line && *line) {
    const char *end = strchr(line, '\n');
    size_t length = end ? (size_t)(end - line) : strlen(line);

    if (length > date_length && !memcmp(line, date, date_length) &&
        line[date_length] == ',') {
      if (length >= size)
        length = size - 1U;
      memcpy(out, line, length);
      out[length] = 0;
      return 1;
    }
    line = end ? end + 1 : NULL;
  }
  return 0;
}

static unsigned count_lines(const char *text) {
  unsigned lines = 0;

  while (*text)
    if (*text++ == '\n')
      lines++;
  return lines;
}

static const char *const csv_header =
    "date,wakes,turns,barge_ins,false_wakes_idle,false_wakes_playback,retries,"
    "re_wakes,"
    "wake_to_transcript_p50_local,wake_to_transcript_p90_local,"
    "wake_to_reply_audio_p50_local,wake_to_reply_audio_p90_local,"
    "wake_to_transcript_p50_home_assistant,wake_to_transcript_p90_home_"
    "assistant,"
    "wake_to_reply_audio_p50_home_assistant,wake_to_reply_audio_p90_home_"
    "assistant";

static const char *const empty_json =
    "{\"session\":{\"wakes\":0,\"turns\":0,\"barge_ins\":0,\"false_wakes_"
    "idle\":0,"
    "\"false_wakes_playback\":0,\"retries\":0,\"re_wakes\":0,\"latency\":{"
    "\"local\":{\"wake_to_transcript\":{\"p50\":null,\"p90\":null},"
    "\"wake_to_reply_audio\":{\"p50\":null,\"p90\":null}},"
    "\"home_assistant\":{\"wake_to_transcript\":{\"p50\":null,\"p90\":null},"
    "\"wake_to_reply_audio\":{\"p50\":null,\"p90\":null}}}}}";

static void test_windows(void) {
  struct le_voice_counts counts;
  char day[LE_VOICE_COUNTS_DATE_MAX];
  int result;

  snprintf(day, sizeof(day), "%s", "2026-01-31");

  le_voice_counts_init(&counts);
  le_voice_counts_near_miss(&counts, 1000);
  result = le_voice_counts_wake(&counts, day, 6000, 0);
  CHECK(result == 1, "retry window: 5000 ms exactly counts a retry");
  CHECK(counts.retries == 1 && counts.wakes == 1,
        "retry window: the retry wake counts once");
  CHECK(counts.days[0].retries == 1 && counts.days[0].wakes == 1,
        "retry window: the day bucket sees the retry");

  le_voice_counts_init(&counts);
  le_voice_counts_near_miss(&counts, 1000);
  result = le_voice_counts_wake(&counts, day, 6001, 0);
  CHECK(result == 0 && counts.retries == 0,
        "retry window: 5001 ms does not count");
  CHECK(counts.wakes == 1,
        "retry window: the late wake still counts as a wake");

  le_voice_counts_init(&counts);
  le_voice_counts_near_miss(&counts, 0);
  CHECK(counts.wakes == 0 && counts.retries == 0 && counts.day_count == 0,
        "retry window: a near miss with no wake counts nothing");

  le_voice_counts_init(&counts);
  le_voice_counts_near_miss(&counts, 0);
  (void)le_voice_counts_wake(&counts, day, 1000, 0);
  (void)le_voice_counts_wake(&counts, day, 5001, 0);
  CHECK(counts.retries == 1,
        "retry window: one near miss is consumed by one wake");

  le_voice_counts_init(&counts);
  le_voice_counts_near_miss(&counts, 2000);
  /* The Home Assistant path reports a wake after its turn, so a miss from the
   * turn can be newer than the wake it is judged against. */
  (void)le_voice_counts_wake(&counts, day, 1000, 0);
  CHECK(counts.retries == 0,
        "retry window: a wake older than the miss keeps it pending");
  result = le_voice_counts_wake(&counts, day, 6000, 0);
  CHECK(result == 1 && counts.retries == 1,
        "retry window: the later wake pairs with the kept miss");

  le_voice_counts_init(&counts);
  le_voice_counts_reply_end(&counts, 1000);
  result = le_voice_counts_wake(&counts, day, 4000, 0);
  CHECK(result == 2, "re-wake window: 3000 ms exactly counts a re-wake");
  CHECK(counts.re_wakes == 1 && counts.days[0].re_wakes == 1,
        "re-wake window: the re-wake lands in the day bucket");

  le_voice_counts_init(&counts);
  le_voice_counts_reply_end(&counts, 1000);
  result = le_voice_counts_wake(&counts, day, 4001, 0);
  CHECK(result == 0 && counts.re_wakes == 0,
        "re-wake window: 3001 ms does not count");

  le_voice_counts_init(&counts);
  le_voice_counts_near_miss(&counts, 0);
  le_voice_counts_reply_end(&counts, 0);
  result = le_voice_counts_wake(&counts, day, 3000, 0);
  CHECK(result == 3 && counts.retries == 1 && counts.re_wakes == 1,
        "windows: a wake can be a retry and a re-wake at once");
}

static void test_false_wakes(void) {
  struct le_voice_counts counts;
  char day[LE_VOICE_COUNTS_DATE_MAX];

  snprintf(day, sizeof(day), "%s", "2026-01-31");

  le_voice_counts_init(&counts);
  le_voice_counts_turn(&counts, day, 0, 0);
  CHECK(counts.turns == 1 && counts.false_wakes_idle == 1 &&
            counts.false_wakes_playback == 0,
        "felt false wake: an idle wake with an empty transcript is idle");
  le_voice_counts_turn(&counts, day, 1, 1);
  CHECK(counts.turns == 2 && counts.false_wakes_playback == 0,
        "felt false wake: a turn with a transcript is not a false wake");
  le_voice_counts_turn(&counts, day, 0, 1);
  CHECK(counts.turns == 3 && counts.false_wakes_idle == 1 &&
            counts.false_wakes_playback == 1,
        "felt false wake: an empty transcript during playback is playback");
  CHECK(counts.days[0].turns == 3 && counts.days[0].false_wakes_idle == 1 &&
            counts.days[0].false_wakes_playback == 1,
        "felt false wake: the day bucket splits the same way");

  le_voice_counts_init(&counts);
  le_voice_counts_false_wake_mark(&counts, day, 0);
  CHECK(counts.false_wakes_idle == 1 && counts.turns == 0,
        "false wake mark: the one-tap mark counts an idle false wake");
  le_voice_counts_false_wake_mark(&counts, day, 1);
  CHECK(counts.false_wakes_idle == 1 && counts.false_wakes_playback == 1,
        "false wake mark: the one-tap mark counts a playback false wake");
  CHECK(counts.days[0].false_wakes_idle == 1 &&
            counts.days[0].false_wakes_playback == 1,
        "false wake mark: the day bucket sees both marks");
}

static void test_barge_in(void) {
  struct le_voice_counts counts;
  char day[LE_VOICE_COUNTS_DATE_MAX];

  snprintf(day, sizeof(day), "%s", "2026-01-31");
  le_voice_counts_init(&counts);
  (void)le_voice_counts_wake(&counts, day, 100, 1);
  (void)le_voice_counts_wake(&counts, day, 200, 0);
  CHECK(counts.wakes == 2 && counts.barge_ins == 1,
        "barge-in: only a wake during playback counts");
  CHECK(counts.days[0].barge_ins == 1, "barge-in: the day bucket sees it");
}

static void test_percentiles(void) {
  struct le_voice_counts counts;
  struct le_voice_counts_latency latency;
  char day[LE_VOICE_COUNTS_DATE_MAX];
  unsigned index;

  snprintf(day, sizeof(day), "%s", "2026-01-31");

  le_voice_counts_init(&counts);
  latency = le_voice_counts_session_latency(&counts, LE_VOICE_COUNTS_LOCAL,
                                            LE_VOICE_COUNTS_WAKE_TO_TRANSCRIPT);
  CHECK(latency.reported == 0 && latency.p50_ms == 0 && latency.p90_ms == 0,
        "percentiles: no samples reports nothing");

  for (index = 0; index < LE_VOICE_COUNTS_SAMPLES; index++)
    le_voice_counts_latency(&counts, day, LE_VOICE_COUNTS_LOCAL,
                            LE_VOICE_COUNTS_WAKE_TO_TRANSCRIPT,
                            (uint32_t)(index + 1U) * 100U);
  latency = le_voice_counts_session_latency(&counts, LE_VOICE_COUNTS_LOCAL,
                                            LE_VOICE_COUNTS_WAKE_TO_TRANSCRIPT);
  CHECK(latency.reported == 1 && latency.p50_ms == 1600 &&
            latency.p90_ms == 2900,
        "percentiles: 32 samples 100..3200 give nearest rank p50 1600 and p90 "
        "2900");
  latency =
      le_voice_counts_session_latency(&counts, LE_VOICE_COUNTS_HOME_ASSISTANT,
                                      LE_VOICE_COUNTS_WAKE_TO_TRANSCRIPT);
  CHECK(latency.reported == 0, "percentiles: another path stays empty");

  le_voice_counts_init(&counts);
  le_voice_counts_latency(&counts, day, LE_VOICE_COUNTS_LOCAL,
                          LE_VOICE_COUNTS_WAKE_TO_REPLY_AUDIO, 500);
  le_voice_counts_latency(&counts, day, LE_VOICE_COUNTS_LOCAL,
                          LE_VOICE_COUNTS_WAKE_TO_REPLY_AUDIO, 100);
  le_voice_counts_latency(&counts, day, LE_VOICE_COUNTS_LOCAL,
                          LE_VOICE_COUNTS_WAKE_TO_REPLY_AUDIO, 300);
  latency = le_voice_counts_session_latency(
      &counts, LE_VOICE_COUNTS_LOCAL, LE_VOICE_COUNTS_WAKE_TO_REPLY_AUDIO);
  CHECK(latency.p50_ms == 300 && latency.p90_ms == 500,
        "percentiles: 3 samples 100/300/500 give nearest rank p50 300 and p90 "
        "500");
}

static void test_serialize(void) {
  struct le_voice_counts counts;
  char json[JSON_BUFFER];
  char day[LE_VOICE_COUNTS_DATE_MAX];

  snprintf(day, sizeof(day), "%s", "2026-01-31");
  le_voice_counts_init(&counts);
  CHECK(le_voice_counts_serialize(&counts, json, sizeof(json)) == 0,
        "session json: an empty store serializes");
  CHECK(!strcmp(json, empty_json), "session json: the empty store has the "
                                   "counts route shape with null percentiles");

  le_voice_counts_latency(&counts, day, LE_VOICE_COUNTS_LOCAL,
                          LE_VOICE_COUNTS_WAKE_TO_TRANSCRIPT, 500);
  (void)le_voice_counts_wake(&counts, day, 100, 0);
  CHECK(le_voice_counts_serialize(&counts, json, sizeof(json)) == 0 &&
            strstr(json, "\"wakes\":1") != NULL &&
            strstr(json, "\"p50\":500,\"p90\":500") != NULL,
        "session json: reported percentiles and counters appear");
  CHECK(le_voice_counts_serialize(&counts, json, 16) == -1,
        "session json: a buffer that cannot hold it is refused");
}

static void test_csv(void) {
  struct le_voice_counts counts;
  char csv[CSV_BUFFER];
  char row[512];
  char fields[FIELD_COUNT][FIELD_MAX];
  char day[LE_VOICE_COUNTS_DATE_MAX];
  time_t now = midday(2026, 1, 31);
  int lines;

  le_voice_counts_init(&counts);
  snprintf(day, sizeof(day), "%s", "2026-01-31");
  (void)le_voice_counts_wake(&counts, day, 100, 0);
  le_voice_counts_latency(&counts, day, LE_VOICE_COUNTS_LOCAL,
                          LE_VOICE_COUNTS_WAKE_TO_TRANSCRIPT, 500);
  CHECK(le_voice_counts_serialize_csv(&counts, now, csv, sizeof(csv)) == 0,
        "csv: serialization succeeds");
  lines = (int)count_lines(csv);
  CHECK(lines == 31, "csv: exactly one header line and 30 data rows");
  CHECK(!strncmp(csv, csv_header, strlen(csv_header)) &&
            csv[strlen(csv_header)] == '\n',
        "csv: the first line is the contract header");

  CHECK(csv_row(csv, "2026-01-02", row, sizeof(row)) == 1,
        "csv: the oldest row is 29 days before now");
  lines = split_fields(row, fields);
  CHECK(lines == FIELD_COUNT && !strcmp(fields[1], "0") &&
            !strcmp(fields[7], "0") && !strcmp(fields[8], "") &&
            !strcmp(fields[15], ""),
        "csv: a day with no bucket is a zero row with empty latency cells");

  CHECK(csv_row(csv, "2026-01-31", row, sizeof(row)) == 1,
        "csv: the newest row is today");
  lines = split_fields(row, fields);
  CHECK(lines == FIELD_COUNT && !strcmp(fields[1], "1") &&
            !strcmp(fields[8], "500") && !strcmp(fields[9], "500") &&
            !strcmp(fields[10], "") && !strcmp(fields[11], ""),
        "csv: reported cells carry the percentile and unreported cells stay "
        "empty");
  CHECK(csv_row(csv, "2026-01-01", row, sizeof(row)) == 0,
        "csv: rows never reach beyond the last 30 days");

  CHECK(le_voice_counts_serialize_csv(&counts, now, csv, 64) == -1,
        "csv: a buffer that cannot hold it is refused");
}

static void test_save_load(const char *directory) {
  struct le_voice_counts counts, loaded;
  struct le_voice_counts_latency latency;
  char path[512];
  char text[CSV_BUFFER];
  char day[LE_VOICE_COUNTS_DATE_MAX];
  char csv[CSV_BUFFER];
  char row[512];
  char fields[FIELD_COUNT][FIELD_MAX];
  unsigned index;
  int found;

  snprintf(path, sizeof(path), "%s/counts", directory);
  snprintf(day, sizeof(day), "%s", "2026-01-31");

  le_voice_counts_init(&counts);
  (void)le_voice_counts_wake(&counts, day, 100, 0);
  (void)le_voice_counts_wake(&counts, day, 200, 0);
  le_voice_counts_turn(&counts, day, 1, 0);
  le_voice_counts_latency(&counts, day, LE_VOICE_COUNTS_LOCAL,
                          LE_VOICE_COUNTS_WAKE_TO_TRANSCRIPT, 500);
  le_voice_counts_latency(&counts, day, LE_VOICE_COUNTS_LOCAL,
                          LE_VOICE_COUNTS_WAKE_TO_TRANSCRIPT, 1500);
  CHECK(le_voice_counts_save(&counts, path) == 0,
        "save: the day buckets are written");

  le_voice_counts_init(&loaded);
  CHECK(le_voice_counts_load(&loaded, path) == 1, "load: the file is accepted");
  CHECK(loaded.wakes == 0 && loaded.turns == 0 && loaded.barge_ins == 0,
        "load: session counters stay since boot");
  latency = le_voice_counts_session_latency(&loaded, LE_VOICE_COUNTS_LOCAL,
                                            LE_VOICE_COUNTS_WAKE_TO_TRANSCRIPT);
  CHECK(latency.reported == 0, "load: session latency samples stay since boot");
  CHECK(loaded.day_count == 1 && !strcmp(loaded.days[0].date, day) &&
            loaded.days[0].wakes == 2 && loaded.days[0].turns == 1,
        "load: the day bucket survives with its counters");

  CHECK(le_voice_counts_serialize_csv(&loaded, midday(2026, 1, 31), csv,
                                      sizeof(csv)) == 0 &&
            csv_row(csv, day, row, sizeof(row)) == 1 &&
            split_fields(row, fields) == FIELD_COUNT &&
            !strcmp(fields[8], "500") && !strcmp(fields[9], "1500"),
        "load: the day latency samples survive as nearest-rank percentiles");

  {
    struct stat status;
    CHECK(stat(path, &status) == 0 && (status.st_mode & 0777) == 0600,
          "save: the file is written 0600");
  }

  read_text(path, text, sizeof(text));
  CHECK(!strncmp(text, "le_voice_counts 1\n", 18),
        "save: the file starts with the version line");
  CHECK(strstr(text, "transcript") == NULL && strstr(text, "\"") == NULL,
        "save: the file holds no transcript-like text");
  {
    const char *line = text;
    int clean = 1;

    while (*line) {
      const char *end = strchr(line, '\n');
      size_t length = end ? (size_t)(end - line) : strlen(line);

      if (length && strncmp(line, "le_voice_counts 1", 17) &&
          strncmp(line, "day ", 4) && strncmp(line, "latency ", 8))
        clean = 0;
      line = end ? end + 1 : line + length;
    }
    CHECK(clean,
          "save: every line is the version line, a day line or a latency line");
  }

  /* 30 buckets with a latency each survive a round trip, oldest first in CSV.
   */
  le_voice_counts_init(&counts);
  for (index = 0; index < LE_VOICE_COUNTS_DAYS; index++) {
    day_date(day, sizeof(day), (int)index + 1);
    (void)le_voice_counts_wake(&counts, day, 100, 0);
    le_voice_counts_latency(&counts, day, LE_VOICE_COUNTS_HOME_ASSISTANT,
                            LE_VOICE_COUNTS_WAKE_TO_REPLY_AUDIO, 100);
  }
  CHECK(le_voice_counts_save(&counts, path) == 0, "save: 30 days fit");
  le_voice_counts_init(&loaded);
  CHECK(le_voice_counts_load(&loaded, path) == 1, "load: 30 days load again");
  CHECK(loaded.day_count == LE_VOICE_COUNTS_DAYS,
        "load: all 30 days come back");
  found = 1;
  for (index = 0; index < LE_VOICE_COUNTS_DAYS; index++) {
    char expected[LE_VOICE_COUNTS_DATE_MAX];
    unsigned scan;
    int seen = 0;

    day_date(expected, sizeof(expected), (int)index + 1);
    for (scan = 0; scan < loaded.day_count; scan++)
      if (!strcmp(loaded.days[scan].date, expected) &&
          loaded.days[scan].wakes == 1 &&
          loaded.days[scan]
                  .latency[LE_VOICE_COUNTS_HOME_ASSISTANT]
                          [LE_VOICE_COUNTS_WAKE_TO_REPLY_AUDIO]
                  .count == 1)
        seen = 1;
    if (!seen)
      found = 0;
  }
  CHECK(found, "load: every day keeps its counters and its latency sample");

  CHECK(le_voice_counts_serialize_csv(&loaded, midday(2026, 1, 30), csv,
                                      sizeof(csv)) == 0,
        "csv: 30 loaded days serialize");
  {
    int ascending = 1;
    unsigned row_index = 0;
    const char *line = strchr(csv, '\n');

    if (line)
      line++;
    for (; line && *line && row_index < LE_VOICE_COUNTS_DAYS; row_index++) {
      char expected[LE_VOICE_COUNTS_DATE_MAX];
      const char *end = strchr(line, '\n');
      size_t length = end ? (size_t)(end - line) : strlen(line);

      if (length >= sizeof(row))
        length = sizeof(row) - 1U;
      memcpy(row, line, length);
      row[length] = 0;
      day_date(expected, sizeof(expected), (int)row_index + 1);
      if (strncmp(row, expected, strlen(expected)) ||
          split_fields(row, fields) != FIELD_COUNT || strcmp(fields[1], "1"))
        ascending = 0;
      line = end ? end + 1 : NULL;
    }
    CHECK(ascending && row_index == LE_VOICE_COUNTS_DAYS,
          "csv: 30 loaded days come out oldest first with their counters");
  }

  /* Densest store: every day, every path and kind, a full 32-sample ring. */
  le_voice_counts_init(&counts);
  for (index = 0; index < LE_VOICE_COUNTS_DAYS; index++) {
    unsigned path, kind, sample;

    day_date(day, sizeof(day), (int)index + 1);
    for (path = 0; path < 2; path++)
      for (kind = 0; kind < 2; kind++)
        for (sample = 0; sample < LE_VOICE_COUNTS_SAMPLES; sample++)
          le_voice_counts_latency(&counts, day, (int)path, (int)kind,
                                  1000 + sample * 7);
  }
  CHECK(le_voice_counts_save(&counts, path) == 0,
        "save: a full store of 30 days fits");
  le_voice_counts_init(&loaded);
  CHECK(le_voice_counts_load(&loaded, path) == 1 &&
            loaded.day_count == LE_VOICE_COUNTS_DAYS &&
            loaded.days[0]
                    .latency[LE_VOICE_COUNTS_HOME_ASSISTANT]
                            [LE_VOICE_COUNTS_WAKE_TO_REPLY_AUDIO]
                    .count == LE_VOICE_COUNTS_SAMPLES,
        "load: a full store of 30 days loads back");
}

static void test_day_limit(void) {
  struct le_voice_counts counts;
  char day[LE_VOICE_COUNTS_DATE_MAX];
  unsigned index, scan;
  int oldest_seen = 0, newest_seen = 0, refused_seen = 0;

  le_voice_counts_init(&counts);
  for (index = 0; index < LE_VOICE_COUNTS_DAYS; index++) {
    day_date(day, sizeof(day), (int)index + 1);
    (void)le_voice_counts_wake(&counts, day, 100, 0);
  }
  CHECK(counts.day_count == LE_VOICE_COUNTS_DAYS,
        "day limit: the store fills to 30 dates");

  (void)le_voice_counts_wake(&counts, "2026-01-31", 100, 0);
  CHECK(counts.day_count == LE_VOICE_COUNTS_DAYS,
        "day limit: the store never grows past 30");
  for (scan = 0; scan < counts.day_count; scan++) {
    oldest_seen |= !strcmp(counts.days[scan].date, "2026-01-01");
    newest_seen |= !strcmp(counts.days[scan].date, "2026-01-31");
  }
  CHECK(!oldest_seen && newest_seen,
        "day limit: the smallest date is the one evicted");

  (void)le_voice_counts_wake(&counts, "2025-12-31", 100, 0);
  for (scan = 0; scan < counts.day_count; scan++)
    refused_seen |= !strcmp(counts.days[scan].date, "2025-12-31");
  CHECK(counts.day_count == LE_VOICE_COUNTS_DAYS && !refused_seen,
        "day limit: a date older than the oldest is refused");
}

static void test_invalid_files(const char *directory) {
  struct le_voice_counts counts;
  char path[512];

  snprintf(path, sizeof(path), "%s/missing", directory);
  le_voice_counts_init(&counts);
  CHECK(le_voice_counts_load(&counts, path) == 0 && counts.day_count == 0,
        "load: a missing file is absent, not an error");

  snprintf(path, sizeof(path), "%s/version", directory);
  write_text(path, "le_voice_counts 2\nday 2026-01-01 1 0 0 0 0 0 0\n");
  le_voice_counts_init(&counts);
  CHECK(le_voice_counts_load(&counts, path) == -1,
        "load: a wrong version is rejected");
  CHECK(counts.day_count == 0 && counts.wakes == 0,
        "load: a rejected file leaves the store initialised");

  snprintf(path, sizeof(path), "%s/garbage", directory);
  write_text(path, "hello\n");
  le_voice_counts_init(&counts);
  CHECK(le_voice_counts_load(&counts, path) == -1,
        "load: garbage without a version is rejected");

  snprintf(path, sizeof(path), "%s/short", directory);
  write_text(path, "le_voice_counts 1\nday 2026-01-01 1 2 3\n");
  le_voice_counts_init(&counts);
  CHECK(le_voice_counts_load(&counts, path) == -1,
        "load: a malformed day line is rejected");

  snprintf(path, sizeof(path), "%s/date", directory);
  write_text(path, "le_voice_counts 1\nday 2026-1-01 1 0 0 0 0 0 0\n");
  le_voice_counts_init(&counts);
  CHECK(le_voice_counts_load(&counts, path) == -1,
        "load: a malformed date is rejected");

  snprintf(path, sizeof(path), "%s/key", directory);
  write_text(path, "le_voice_counts 1\ncounts 1 2 3\n");
  le_voice_counts_init(&counts);
  CHECK(le_voice_counts_load(&counts, path) == -1,
        "load: an unknown line is rejected");

  snprintf(path, sizeof(path), "%s/latency", directory);
  write_text(path, "le_voice_counts 1\nlatency 2026-01-01 0 0 3 10 20\n");
  le_voice_counts_init(&counts);
  CHECK(le_voice_counts_load(&counts, path) == -1,
        "load: a latency line with fewer samples than its count is rejected");

  snprintf(path, sizeof(path), "%s/truncated", directory);
  write_text(path, "");
  le_voice_counts_init(&counts);
  CHECK(le_voice_counts_load(&counts, path) == -1,
        "load: an empty file is rejected");

  snprintf(path, sizeof(path), "%s/empty", directory);
  write_text(path, "le_voice_counts 1\n");
  le_voice_counts_init(&counts);
  CHECK(le_voice_counts_load(&counts, path) == 1 && counts.day_count == 0,
        "load: a version line alone is a valid empty store");
}

int main(void) {
  char directory[] = "/tmp/voice-counts-XXXXXX";

  setenv("TZ", "UTC", 1);
  tzset();

  test_windows();
  test_false_wakes();
  test_barge_in();
  test_percentiles();
  test_serialize();
  test_csv();
  test_day_limit();

  if (!mkdtemp(directory)) {
    printf("FAIL temp dir (%s:%d)\n", __FILE__, __LINE__);
    return 1;
  }
  test_save_load(directory);
  test_invalid_files(directory);
  {
    char name[600];
    snprintf(name, sizeof(name), "%s/counts", directory);
    unlink(name);
    snprintf(name, sizeof(name), "%s/missing", directory);
    unlink(name);
    snprintf(name, sizeof(name), "%s/version", directory);
    unlink(name);
    snprintf(name, sizeof(name), "%s/garbage", directory);
    unlink(name);
    snprintf(name, sizeof(name), "%s/short", directory);
    unlink(name);
    snprintf(name, sizeof(name), "%s/date", directory);
    unlink(name);
    snprintf(name, sizeof(name), "%s/key", directory);
    unlink(name);
    snprintf(name, sizeof(name), "%s/latency", directory);
    unlink(name);
    snprintf(name, sizeof(name), "%s/truncated", directory);
    unlink(name);
    snprintf(name, sizeof(name), "%s/empty", directory);
    unlink(name);
  }
  rmdir(directory);

  if (failures) {
    printf("voice counts: %d check(s) failed\n", failures);
    return 1;
  }
  printf("voice counts: all checks passed\n");
  return 0;
}
