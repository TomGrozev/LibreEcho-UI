#define _POSIX_C_SOURCE 200809L

#include "voice_counts.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* A whole save file: 30 bucket lines plus 120 latency lines (30 days x 2 paths
 * x 2 kinds) of 32 five-digit deciseconds, so ~26 KiB at the densest. */
#define LE_VOICE_COUNTS_FILE_MAX 40960U
#define LE_VOICE_COUNTS_LINE_MAX 512U
#define LE_VOICE_COUNTS_VERSION 1
#define LE_VOICE_COUNTS_DECISECOND_MS 10U
#define LE_VOICE_COUNTS_SAMPLE_MAX 65535UL

struct le_voice_counts_text {
  char *out;
  size_t size, used;
};

static int date_valid(const char *date) {
  size_t index;

  if (!date || strlen(date) != LE_VOICE_COUNTS_DATE_MAX - 1U)
    return 0;
  for (index = 0; index < LE_VOICE_COUNTS_DATE_MAX - 1U; index++) {
    if (index == 4U || index == 7U) {
      if (date[index] != '-')
        return 0;
    } else if (date[index] < '0' || date[index] > '9')
      return 0;
  }
  return 1;
}

static int day_index(const struct le_voice_counts *counts, const char *date) {
  unsigned index;

  for (index = 0; index < counts->day_count; index++)
    if (!memcmp(counts->days[index].date, date, LE_VOICE_COUNTS_DATE_MAX - 1U))
      return (int)index;
  return -1;
}

static void day_clear(struct le_voice_counts_day *day, const char *date) {
  memset(day, 0, sizeof(*day));
  memcpy(day->date, date, LE_VOICE_COUNTS_DATE_MAX - 1U);
}

/* The bucket for 'date', created while there is room or when 'date' is newer
 * than the oldest bucket.  NULL for a malformed or too old date: the store
 * never holds more than LE_VOICE_COUNTS_DAYS dates and never grows. */
static struct le_voice_counts_day *day_mutable(struct le_voice_counts *counts,
                                               const char *date) {
  unsigned index, oldest;
  int existing;

  if (!date_valid(date))
    return NULL;
  existing = day_index(counts, date);
  if (existing >= 0)
    return &counts->days[existing];
  if (counts->day_count < LE_VOICE_COUNTS_DAYS)
    index = counts->day_count++;
  else {
    oldest = 0;
    for (index = 1; index < LE_VOICE_COUNTS_DAYS; index++)
      if (strcmp(counts->days[index].date, counts->days[oldest].date) < 0)
        oldest = index;
    if (strcmp(date, counts->days[oldest].date) <= 0)
      return NULL;
    index = oldest;
  }
  day_clear(&counts->days[index], date);
  return &counts->days[index];
}

static void series_append(struct le_voice_counts_series *series,
                          uint16_t sample) {
  series->samples[series->next] = sample;
  series->next = (series->next + 1U) % LE_VOICE_COUNTS_SAMPLES;
  if (series->count < LE_VOICE_COUNTS_SAMPLES)
    series->count++;
}

static void series_sort(const struct le_voice_counts_series *series,
                        uint16_t *sorted) {
  unsigned index, position;

  memcpy(sorted, series->samples, series->count * sizeof(sorted[0]));
  for (index = 1; index < series->count; index++) {
    uint16_t value = sorted[index];
    for (position = index; position > 0 && sorted[position - 1U] > value;
         position--)
      sorted[position] = sorted[position - 1U];
    sorted[position] = value;
  }
}

/* Nearest rank: the ascending sample at ceil(p/100*n)-1, in milliseconds. */
static uint32_t series_rank_ms(const struct le_voice_counts_series *series,
                               unsigned percentile) {
  uint16_t sorted[LE_VOICE_COUNTS_SAMPLES];
  unsigned rank;

  if (!series->count)
    return 0;
  series_sort(series, sorted);
  rank = (series->count * percentile + 99U) / 100U - 1U;
  if (rank >= series->count)
    rank = series->count - 1U;
  return (uint32_t)sorted[rank] * LE_VOICE_COUNTS_DECISECOND_MS;
}

static struct le_voice_counts_latency
series_pair(const struct le_voice_counts_series *series) {
  struct le_voice_counts_latency latency;

  memset(&latency, 0, sizeof(latency));
  if (!series->count)
    return latency;
  latency.reported = 1;
  latency.p50_ms = series_rank_ms(series, 50U);
  latency.p90_ms = series_rank_ms(series, 90U);
  return latency;
}

void le_voice_counts_init(struct le_voice_counts *counts) {
  if (!counts)
    return;
  memset(counts, 0, sizeof(*counts));
}

static int text_add(struct le_voice_counts_text *text, const char *format,
                    ...) {
  va_list args;
  int written;

  if (!text->out || text->used >= text->size)
    return -1;
  va_start(args, format);
  written =
      vsnprintf(text->out + text->used, text->size - text->used, format, args);
  va_end(args);
  if (written < 0 || (size_t)written >= text->size - text->used)
    return -1;
  text->used += (size_t)written;
  return 0;
}

static int text_latency(struct le_voice_counts_text *text,
                        const struct le_voice_counts_latency *latency) {
  if (!latency->reported)
    return text_add(text, "{\"p50\":null,\"p90\":null}");
  return text_add(text, "{\"p50\":%lu,\"p90\":%lu}",
                  (unsigned long)latency->p50_ms,
                  (unsigned long)latency->p90_ms);
}

int le_voice_counts_serialize(const struct le_voice_counts *counts, char *out,
                              size_t size) {
  static const char *const paths[2] = {"local", "home_assistant"};
  static const char *const kinds[2] = {"wake_to_transcript",
                                       "wake_to_reply_audio"};
  struct le_voice_counts_text text;
  struct le_voice_counts_latency latency;
  int path, kind;

  if (!counts || !out || !size)
    return -1;
  text.out = out;
  text.size = size;
  text.used = 0;
  out[0] = 0;
  if (text_add(&text,
               "{\"session\":{\"wakes\":%lu,\"turns\":%lu,\"barge_ins\":%lu,"
               "\"false_wakes_idle\":%lu,\"false_wakes_playback\":%lu,"
               "\"retries\":%lu,\"re_wakes\":%lu,\"latency\":{",
               counts->wakes, counts->turns, counts->barge_ins,
               counts->false_wakes_idle, counts->false_wakes_playback,
               counts->retries, counts->re_wakes) != 0)
    return -1;
  for (path = 0; path < 2; path++) {
    if (text_add(&text, "%s\"%s\":{", path ? "," : "", paths[path]) != 0)
      return -1;
    for (kind = 0; kind < 2; kind++) {
      latency = le_voice_counts_session_latency(counts, path, kind);
      if (text_add(&text, "%s\"%s\":", kind ? "," : "", kinds[kind]) != 0)
        return -1;
      if (text_latency(&text, &latency) != 0)
        return -1;
    }
    if (text_add(&text, "}") != 0)
      return -1;
  }
  return text_add(&text, "}}}");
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

/* Local date 'days_back' days before 'now'.  mktime normalises the day offset
 * and tm_isdst = -1 lets the host decide about DST. */
static int local_day(char *out, size_t size, time_t now, int days_back) {
  struct tm stamp;
  time_t when;

  if (!localtime_r(&now, &stamp))
    return -1;
  stamp.tm_mday -= days_back;
  stamp.tm_isdst = -1;
  when = mktime(&stamp);
  if (when == (time_t)-1 || !localtime_r(&when, &stamp))
    return -1;
  if (strftime(out, size, "%Y-%m-%d", &stamp) == 0)
    return -1;
  return 0;
}

static int csv_row(struct le_voice_counts_text *text,
                   const struct le_voice_counts *counts, const char *date) {
  struct le_voice_counts_latency latency;
  const struct le_voice_counts_day *day = NULL;
  int index, path, kind;

  index = day_index(counts, date);
  if (index >= 0)
    day = &counts->days[index];
  if (text_add(text, "%s,%lu,%lu,%lu,%lu,%lu,%lu,%lu", date,
               day ? day->wakes : 0UL, day ? day->turns : 0UL,
               day ? day->barge_ins : 0UL, day ? day->false_wakes_idle : 0UL,
               day ? day->false_wakes_playback : 0UL, day ? day->retries : 0UL,
               day ? day->re_wakes : 0UL) != 0)
    return -1;
  for (path = 0; path < 2; path++)
    for (kind = 0; kind < 2; kind++) {
      memset(&latency, 0, sizeof(latency));
      if (day)
        latency = series_pair(&day->latency[path][kind]);
      if (!latency.reported) {
        if (text_add(text, ",,") != 0)
          return -1;
        continue;
      }
      if (text_add(text, ",%lu,%lu", (unsigned long)latency.p50_ms,
                   (unsigned long)latency.p90_ms) != 0)
        return -1;
    }
  return text_add(text, "\n");
}

int le_voice_counts_serialize_csv(const struct le_voice_counts *counts,
                                  time_t now, char *out, size_t size) {
  struct le_voice_counts_text text;
  char date[LE_VOICE_COUNTS_DATE_MAX];
  int days_back;

  if (!counts || !out || !size)
    return -1;
  text.out = out;
  text.size = size;
  text.used = 0;
  out[0] = 0;
  if (text_add(&text, "%s\n", csv_header) != 0)
    return -1;
  for (days_back = (int)LE_VOICE_COUNTS_DAYS - 1; days_back >= 0; days_back--) {
    if (local_day(date, sizeof(date), now, days_back) != 0)
      return -1;
    if (csv_row(&text, counts, date) != 0)
      return -1;
  }
  return 0;
}

static int parse_day(struct le_voice_counts *counts, const char *line) {
  char date[LE_VOICE_COUNTS_DATE_MAX];
  struct le_voice_counts_day *day;
  unsigned long wakes, turns, barge_ins, idle, playback, retries, re_wakes;
  int consumed = 0;

  if (sscanf(line, "day %10s %lu %lu %lu %lu %lu %lu %lu%n", date, &wakes,
             &turns, &barge_ins, &idle, &playback, &retries, &re_wakes,
             &consumed) != 8)
    return -1;
  if (!date_valid(date) || consumed <= 0 || (size_t)consumed != strlen(line))
    return -1;
  day = day_mutable(counts, date);
  if (!day)
    return -1;
  day->wakes = wakes;
  day->turns = turns;
  day->barge_ins = barge_ins;
  day->false_wakes_idle = idle;
  day->false_wakes_playback = playback;
  day->retries = retries;
  day->re_wakes = re_wakes;
  return 0;
}

static int parse_latency(struct le_voice_counts *counts, const char *line) {
  char date[LE_VOICE_COUNTS_DATE_MAX];
  struct le_voice_counts_day *day;
  struct le_voice_counts_series series;
  unsigned path, kind, count, sample;
  int consumed = 0;
  const char *rest;

  if (sscanf(line, "latency %10s %u %u %u%n", date, &path, &kind, &count,
             &consumed) != 4)
    return -1;
  if (!date_valid(date) || consumed <= 0 ||
      path > LE_VOICE_COUNTS_HOME_ASSISTANT ||
      kind > LE_VOICE_COUNTS_WAKE_TO_REPLY_AUDIO ||
      count > LE_VOICE_COUNTS_SAMPLES)
    return -1;
  memset(&series, 0, sizeof(series));
  rest = line + consumed;
  for (sample = 0; sample < count; sample++) {
    char *end = NULL;
    unsigned long value;

    while (*rest == ' ')
      rest++;
    if (*rest < '0' || *rest > '9')
      return -1;
    value = strtoul(rest, &end, 10);
    if (end == rest || value > LE_VOICE_COUNTS_SAMPLE_MAX)
      return -1;
    series.samples[sample] = (uint16_t)value;
    rest = end;
  }
  while (*rest == ' ')
    rest++;
  if (*rest)
    return -1;
  series.count = count;
  series.next = count % LE_VOICE_COUNTS_SAMPLES;
  day = day_mutable(counts, date);
  if (!day)
    return -1;
  day->latency[path][kind] = series;
  return 0;
}

static int parse_line(struct le_voice_counts *counts, const char *line) {
  if (!strncmp(line, "day ", 4))
    return parse_day(counts, line);
  if (!strncmp(line, "latency ", 8))
    return parse_latency(counts, line);
  return -1;
}

int le_voice_counts_load(struct le_voice_counts *counts, const char *path) {
  char buffer[LE_VOICE_COUNTS_FILE_MAX + 1U];
  struct le_voice_counts parsed;
  FILE *file;
  size_t length;
  char *line, *end;
  int seen_header = 0;
  char header[32];

  if (!counts || !path)
    return -1;
  snprintf(header, sizeof(header), "le_voice_counts %d",
           LE_VOICE_COUNTS_VERSION);
  file = fopen(path, "r");
  if (!file)
    return errno == ENOENT ? 0 : -1;
  length = fread(buffer, 1, LE_VOICE_COUNTS_FILE_MAX, file);
  if (ferror(file) || !feof(file) || length >= LE_VOICE_COUNTS_FILE_MAX) {
    fclose(file);
    return -1;
  }
  fclose(file);
  if (memchr(buffer, 0, length))
    return -1;
  buffer[length] = 0;
  le_voice_counts_init(&parsed);
  line = buffer;
  while (*line) {
    end = strchr(line, '\n');
    if (end)
      *end = 0;
    if (*line) {
      if (!seen_header) {
        if (strcmp(line, "le_voice_counts 1") != 0)
          return -1;
        seen_header = 1;
      } else if (parse_line(&parsed, line) != 0)
        return -1;
    }
    if (!end)
      break;
    line = end + 1;
  }
  if (!seen_header)
    return -1;
  counts->day_count = parsed.day_count;
  memcpy(counts->days, parsed.days, sizeof(parsed.days));
  return 1;
}

static int write_line(FILE *file, const char *format, ...) {
  char line[LE_VOICE_COUNTS_LINE_MAX];
  va_list args;
  int length;

  va_start(args, format);
  length = vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  if (length < 0 || (size_t)length >= sizeof(line))
    return -1;
  return fwrite(line, 1, (size_t)length, file) == (size_t)length ? 0 : -1;
}

/* Make the rename durable too: a power cut must not lose the new file. */
static void fsync_directory(const char *path) {
  char directory[512];
  char *slash;
  int fd;

  if (!path || strlen(path) >= sizeof(directory))
    return;
  memcpy(directory, path, strlen(path) + 1U);
  slash = strrchr(directory, '/');
  if (!slash)
    memcpy(directory, ".", 2U);
  else if (slash == directory)
    directory[1] = 0;
  else
    *slash = 0;
  fd = open(directory, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return;
  (void)fsync(fd);
  close(fd);
}

int le_voice_counts_save(const struct le_voice_counts *counts,
                         const char *path) {
  char temporary[512];
  unsigned order[LE_VOICE_COUNTS_DAYS];
  unsigned count, index, position, path_index, kind_index;
  FILE *file;
  int fd;

  if (!counts || !path || !path[0])
    return -1;
  if (snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", path) >=
      (int)sizeof(temporary))
    return -1;
  fd = mkstemp(temporary);
  if (fd < 0)
    return -1;
  if (fchmod(fd, 0600) < 0) {
    close(fd);
    unlink(temporary);
    return -1;
  }
  file = fdopen(fd, "w");
  if (!file) {
    close(fd);
    unlink(temporary);
    return -1;
  }
  if (write_line(file, "le_voice_counts %d\n", LE_VOICE_COUNTS_VERSION) != 0)
    goto failed;
  count = counts->day_count < LE_VOICE_COUNTS_DAYS ? counts->day_count
                                                   : LE_VOICE_COUNTS_DAYS;
  for (index = 0; index < count; index++)
    order[index] = index;
  for (index = 1; index < count; index++) {
    unsigned value = order[index];
    for (position = index;
         position > 0 && strcmp(counts->days[order[position - 1U]].date,
                                counts->days[value].date) > 0;
         position--)
      order[position] = order[position - 1U];
    order[position] = value;
  }
  for (position = 0; position < count; position++) {
    const struct le_voice_counts_day *day = &counts->days[order[position]];
    if (write_line(file, "day %s %lu %lu %lu %lu %lu %lu %lu\n", day->date,
                   day->wakes, day->turns, day->barge_ins,
                   day->false_wakes_idle, day->false_wakes_playback,
                   day->retries, day->re_wakes) != 0)
      goto failed;
    for (path_index = 0; path_index < 2; path_index++)
      for (kind_index = 0; kind_index < 2; kind_index++) {
        const struct le_voice_counts_series *series =
            &day->latency[path_index][kind_index];
        unsigned sample;
        if (!series->count)
          continue;
        if (write_line(file, "latency %s %u %u %u", day->date, path_index,
                       kind_index, series->count) != 0)
          goto failed;
        for (sample = 0; sample < series->count; sample++)
          if (write_line(file, " %u", (unsigned)series->samples[sample]) != 0)
            goto failed;
        if (write_line(file, "\n") != 0)
          goto failed;
      }
  }
  if (fflush(file) != 0 || fsync(fileno(file)) != 0 || fclose(file) != 0) {
    unlink(temporary);
    return -1;
  }
  if (rename(temporary, path) != 0) {
    unlink(temporary);
    return -1;
  }
  fsync_directory(path);
  return 0;

failed:
  fclose(file);
  unlink(temporary);
  return -1;
}

void le_voice_counts_near_miss(struct le_voice_counts *counts, uint64_t at_ms) {
  if (!counts)
    return;
  counts->last_near_miss_ms = at_ms;
  counts->last_near_miss_valid = 1;
}

static int within_window(uint64_t at_ms, uint64_t since_ms,
                         unsigned window_ms) {
  return at_ms >= since_ms && at_ms - since_ms <= window_ms;
}

int le_voice_counts_wake(struct le_voice_counts *counts, const char *date,
                         uint64_t at_ms, int playback_active) {
  struct le_voice_counts_day *day;
  int result = 0;

  if (!counts)
    return 0;
  counts->wakes++;
  if (playback_active)
    counts->barge_ins++;
  if (counts->last_near_miss_valid) {
    if (within_window(at_ms, counts->last_near_miss_ms,
                      LE_VOICE_COUNTS_RETRY_MS)) {
      counts->retries++;
      result |= LE_VOICE_COUNTS_RETRY;
      counts->last_near_miss_valid = 0;
    } else if (counts->last_near_miss_ms <= at_ms)
      counts->last_near_miss_valid =
          0; /* older than this wake and out of its window */
  }
  if (counts->last_reply_end_valid &&
      within_window(at_ms, counts->last_reply_end_ms,
                    LE_VOICE_COUNTS_REWAKE_MS)) {
    counts->re_wakes++;
    result |= LE_VOICE_COUNTS_REWAKE;
  }
  day = day_mutable(counts, date);
  if (day) {
    day->wakes++;
    if (playback_active)
      day->barge_ins++;
    if (result & LE_VOICE_COUNTS_RETRY)
      day->retries++;
    if (result & LE_VOICE_COUNTS_REWAKE)
      day->re_wakes++;
  }
  return result;
}

static void count_false_wake(struct le_voice_counts *counts,
                             struct le_voice_counts_day *day,
                             int playback_active) {
  if (playback_active) {
    counts->false_wakes_playback++;
    if (day)
      day->false_wakes_playback++;
  } else {
    counts->false_wakes_idle++;
    if (day)
      day->false_wakes_idle++;
  }
}

void le_voice_counts_turn(struct le_voice_counts *counts, const char *date,
                          int has_transcript, int playback_active) {
  struct le_voice_counts_day *day;

  if (!counts)
    return;
  counts->turns++;
  day = day_mutable(counts, date);
  if (day)
    day->turns++;
  if (!has_transcript)
    count_false_wake(counts, day, playback_active);
}

void le_voice_counts_false_wake_mark(struct le_voice_counts *counts,
                                     const char *date, int playback_active) {
  if (!counts)
    return;
  count_false_wake(counts, day_mutable(counts, date), playback_active);
}

void le_voice_counts_reply_end(struct le_voice_counts *counts, uint64_t at_ms) {
  if (!counts)
    return;
  counts->last_reply_end_ms = at_ms;
  counts->last_reply_end_valid = 1;
}

void le_voice_counts_latency(struct le_voice_counts *counts, const char *date,
                             int path, int latency, uint32_t ms) {
  struct le_voice_counts_day *day;
  uint32_t deciseconds;

  if (!counts || path < LE_VOICE_COUNTS_LOCAL ||
      path > LE_VOICE_COUNTS_HOME_ASSISTANT ||
      latency < LE_VOICE_COUNTS_WAKE_TO_TRANSCRIPT ||
      latency > LE_VOICE_COUNTS_WAKE_TO_REPLY_AUDIO)
    return;
  deciseconds =
      (ms + LE_VOICE_COUNTS_DECISECOND_MS / 2U) / LE_VOICE_COUNTS_DECISECOND_MS;
  if ((unsigned long)deciseconds > LE_VOICE_COUNTS_SAMPLE_MAX)
    deciseconds = (uint32_t)LE_VOICE_COUNTS_SAMPLE_MAX;
  series_append(&counts->latency[path][latency], (uint16_t)deciseconds);
  day = day_mutable(counts, date);
  if (day)
    series_append(&day->latency[path][latency], (uint16_t)deciseconds);
}

struct le_voice_counts_latency
le_voice_counts_session_latency(const struct le_voice_counts *counts, int path,
                                int latency) {
  struct le_voice_counts_latency empty;

  memset(&empty, 0, sizeof(empty));
  if (!counts || path < LE_VOICE_COUNTS_LOCAL ||
      path > LE_VOICE_COUNTS_HOME_ASSISTANT ||
      latency < LE_VOICE_COUNTS_WAKE_TO_TRANSCRIPT ||
      latency > LE_VOICE_COUNTS_WAKE_TO_REPLY_AUDIO)
    return empty;
  return series_pair(&counts->latency[path][latency]);
}
