#ifndef LIBREECHO_VOICE_COUNTS_H
#define LIBREECHO_VOICE_COUNTS_H

/*
 * Voice log counts: the counters since boot and the daily totals for the last
 * 30 local days (#49).
 *
 * The session counters and the session latency samples are since boot and are
 * never written to disk; only the day buckets take part in load/save.  The
 * save file holds a version line, field names, numbers and ISO dates, and no
 * transcript text or audio.  Apart from load/save this unit does no I/O.
 *
 * Day buckets are keyed by the caller's local date string ("YYYY-MM-DD"), so
 * the day boundary and DST are decided by whoever builds that string.  A new
 * date appends while fewer than LE_VOICE_COUNTS_DAYS buckets exist; at the
 * limit the lexicographically smallest date is evicted, and a date that is not
 * newer than it is refused.  The store never grows.
 */

#include <stddef.h>
#include <stdint.h>
#include <time.h>

/* 30 daily buckets, and the newest 32 latency samples per bucket. */
#define LE_VOICE_COUNTS_DAYS 30
#define LE_VOICE_COUNTS_SAMPLES 32
/* A retry is a near miss followed by an accepted wake within this window; a
 * re-wake is an accepted wake within this window after a reply ended.  Both
 * windows are inclusive and restart from the newest near miss / reply end. */
#define LE_VOICE_COUNTS_RETRY_MS 5000
#define LE_VOICE_COUNTS_REWAKE_MS 3000
/* "YYYY-MM-DD" plus NUL. */
#define LE_VOICE_COUNTS_DATE_MAX 11

enum le_voice_counts_path {
  LE_VOICE_COUNTS_LOCAL = 0,
  LE_VOICE_COUNTS_HOME_ASSISTANT = 1
};
/* C keeps one namespace for struct and enum tags, so the kind enum cannot be
 * tagged le_voice_counts_latency as well as the percentile struct below.  The
 * enumerators are the shared names; callers pass them as an int. */
enum le_voice_counts_latency_kind {
  LE_VOICE_COUNTS_WAKE_TO_TRANSCRIPT = 0,
  LE_VOICE_COUNTS_WAKE_TO_REPLY_AUDIO = 1
};

/* Latency ring of the newest LE_VOICE_COUNTS_SAMPLES samples.  Samples are
 * stored as deciseconds to keep the ring small, so a percentile is reported
 * back in milliseconds rounded to 10 ms.  'next' is the write cursor. */
struct le_voice_counts_series {
  uint16_t samples[LE_VOICE_COUNTS_SAMPLES];
  unsigned count, next;
};

/* A percentile pair, or reported == 0 when fewer than one sample exists. */
struct le_voice_counts_latency {
  int reported;
  uint32_t p50_ms, p90_ms;
};

/* One local day.  latency is indexed [path][kind]. */
struct le_voice_counts_day {
  char date[LE_VOICE_COUNTS_DATE_MAX];
  unsigned long wakes, turns, barge_ins, false_wakes_idle, false_wakes_playback,
      retries, re_wakes;
  struct le_voice_counts_series latency[2][2];
};

struct le_voice_counts {
  /* Session counters since boot; never persisted. */
  unsigned long wakes, turns, barge_ins, false_wakes_idle, false_wakes_playback,
      retries, re_wakes;
  /* Session latency samples since boot; never persisted. */
  struct le_voice_counts_series latency[2][2];
  /* At most one pending near miss and one pending reply end. */
  uint64_t last_near_miss_ms;
  int last_near_miss_valid;
  uint64_t last_reply_end_ms;
  int last_reply_end_valid;
  /* Pruned to the newest LE_VOICE_COUNTS_DAYS dates; persisted. */
  struct le_voice_counts_day days[LE_VOICE_COUNTS_DAYS];
  unsigned day_count;
};

/* Zero everything: the state a boot starts from. */
void le_voice_counts_init(struct le_voice_counts *counts);

/* Load the day buckets.  1 loaded, 0 file absent, -1 unreadable or invalid
 * (a wrong version or any malformed line rejects the whole file).  A failed
 * load leaves the struct untouched, so a caller that started from
 * le_voice_counts_init() keeps its initialised state.  Session counters and
 * session samples are never restored. */
int le_voice_counts_load(struct le_voice_counts *counts, const char *path);

/* Write the day buckets atomically (mkstemp beside the path, 0600, fwrite,
 * fflush, fsync, rename, directory fsync).  0 ok, -1 error. */
int le_voice_counts_save(const struct le_voice_counts *counts,
                         const char *path);

/* Note a wake that was not accepted.  It counts nothing by itself; only a
 * following accepted wake inside the retry window turns it into a retry. */
void le_voice_counts_near_miss(struct le_voice_counts *counts, uint64_t at_ms);

/* Note an accepted wake.  Returns LE_VOICE_COUNTS_RETRY, LE_VOICE_COUNTS_REWAKE
 * or both, 0 for neither.  A barge-in (playback_active) also counts barge_ins.
 * A wake consumes a pending near miss that is no newer than itself; a newer one
 * stays pending, because the Home Assistant path evaluates its wake from the
 * report that lands after the turn and may see a miss from inside it.  The
 * reply-end window stays valid until the next reply end. */
#define LE_VOICE_COUNTS_RETRY 1
#define LE_VOICE_COUNTS_REWAKE 2
int le_voice_counts_wake(struct le_voice_counts *counts, const char *date,
                         uint64_t at_ms, int playback_active);

/* Note a turn.  A turn with no transcript is a felt false wake, split into
 * idle or during playback. */
void le_voice_counts_turn(struct le_voice_counts *counts, const char *date,
                          int has_transcript, int playback_active);

/* The one-tap "false wake" mark on a turn, split the same way. */
void le_voice_counts_false_wake_mark(struct le_voice_counts *counts,
                                     const char *date, int playback_active);

/* Note that a reply finished playing. */
void le_voice_counts_reply_end(struct le_voice_counts *counts, uint64_t at_ms);

/* Add one latency sample to the session ring and to the day bucket. */
void le_voice_counts_latency(struct le_voice_counts *counts, const char *date,
                             int path, int latency, uint32_t ms);

/* Nearest-rank percentiles (ceil(p/100*n)-1 over the ascending samples) of the
 * session samples, or reported == 0 when there are none. */
struct le_voice_counts_latency
le_voice_counts_session_latency(const struct le_voice_counts *counts, int path,
                                int latency);

/* The counters-since-boot JSON of GET /api/v1/assistant/voice-log/counts:
 * {"session":{...}} with null for an unreported percentile.  0 ok, -1 when
 * 'out' cannot hold it.  The session block is not day keyed, so this needs no
 * clock; only the CSV does. */
int le_voice_counts_serialize(const struct le_voice_counts *counts, char *out,
                              size_t size);

/* One CSV header line plus 30 data rows for the local days ending at 'now',
 * oldest first.  A day with no bucket is all zeros and an unreported latency
 * cell is empty.  0 ok, -1 when 'out' cannot hold it. */
int le_voice_counts_serialize_csv(const struct le_voice_counts *counts,
                                  time_t now, char *out, size_t size);

#endif
