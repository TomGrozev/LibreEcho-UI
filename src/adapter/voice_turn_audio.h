#ifndef LIBREECHO_VOICE_TURN_AUDIO_H
#define LIBREECHO_VOICE_TURN_AUDIO_H

/*
 * Opt-in, RAM-only audio for the voice log.
 *
 * "Keep audio" keeps the audio of a turn from the pre-wake window (1.5 s
 * before the wake) to the end of the command. Recordings are 16 kHz mono
 * S16_LE WAV files under a tmpfs directory, named after the turn record:
 * turn-<10-digit record id>-0000.wav, mode 0600. The newest ten files and
 * 8 MiB are kept; storing an eleventh prunes the oldest. Rebooting empties
 * the tmpfs and the Clear action removes every file.
 *
 * The capture side is a fixed circular buffer, bounded at thirty seconds of
 * audio, so a long command is truncated rather than growing memory. The
 * mutex makes the module safe between the capture thread and the agent that
 * reads the ring. There is no allocation in the ring itself; the owner may
 * place the structure in memory reserved when Keep audio is enabled.
 *
 * The directory defaults to the device path below. LIBREECHO_VOICE_LOG_AUDIO_DIR
 * overrides it, which is the test hook that keeps a suite run off /run.
 */

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#define LE_VOICE_TURN_AUDIO_DEFAULT_DIR "/run/libreecho/voice-log-audio"
#define LE_VOICE_TURN_AUDIO_ENV "LIBREECHO_VOICE_LOG_AUDIO_DIR"
#define LE_VOICE_TURN_AUDIO_SAMPLE_RATE 16000U
/* Pre-wake window: 1.5 s of audio before the wake sample. */
#define LE_VOICE_TURN_AUDIO_PREROLL_SAMPLES 24000U
/* Per-turn ceiling: 30 s. A longer command is truncated, newest audio kept. */
#define LE_VOICE_TURN_AUDIO_MAX_SAMPLES 480000U
#define LE_VOICE_TURN_AUDIO_MAX_COUNT 10U
#define LE_VOICE_TURN_AUDIO_MAX_BYTES (8U * 1024U * 1024U)
#define LE_VOICE_TURN_AUDIO_RECORD_ID_MAX 9999999999ULL

struct le_voice_turn_audio_stats {
    unsigned count;
    unsigned long long bytes;
};

struct le_voice_turn_audio {
    pthread_mutex_t mutex;
    int16_t ring[LE_VOICE_TURN_AUDIO_MAX_SAMPLES];
    size_t capacity;   /* 1..LE_VOICE_TURN_AUDIO_MAX_SAMPLES */
    size_t count;      /* samples currently held */
    size_t start;      /* ring index of the oldest held sample */
    int truncated;     /* a write dropped older audio */
};

/* Directory in use: LIBREECHO_VOICE_LOG_AUDIO_DIR when set and non-empty,
 * otherwise the device default. Never NULL. */
const char *le_voice_turn_audio_directory(void);

/* Lifecycle. init prepares the mutex; release destroys it. The storage stays
 * in the caller's object, so an owner that never enables Keep audio never
 * allocates it. */
void le_voice_turn_audio_init(struct le_voice_turn_audio *audio);
void le_voice_turn_audio_reset(struct le_voice_turn_audio *audio);
void le_voice_turn_audio_release(struct le_voice_turn_audio *audio);

/* Set the sample capacity, clamped to LE_VOICE_TURN_AUDIO_MAX_SAMPLES, and
 * clear the ring. Returns the capacity in use. */
size_t le_voice_turn_audio_reserve(struct le_voice_turn_audio *audio,
                                   size_t capacity);

/* Append samples. When they do not fit, the oldest samples are dropped and
 * the truncated flag is set; a single append larger than the capacity keeps
 * its newest capacity samples. Returns the number appended. */
size_t le_voice_turn_audio_append(struct le_voice_turn_audio *audio,
                                  const int16_t *samples, size_t count);

/* Copy the newest min(count, max) samples in chronological order into out.
 * Returns the number copied. */
size_t le_voice_turn_audio_snapshot(const struct le_voice_turn_audio *audio,
                                    int16_t *out, size_t max);

size_t le_voice_turn_audio_count(const struct le_voice_turn_audio *audio);
int le_voice_turn_audio_truncated(const struct le_voice_turn_audio *audio);

/* Canonical clip id for a record id: turn-<10 digits>-0000. Returns 0 on
 * success, -1 when the record id is not representable. */
int le_voice_turn_audio_id(uint64_t record_id, char *out, size_t size);

/* Store the ring under its record id. Returns 1 stored, 0 nothing to store,
 * -1 on a bad id or I/O error. */
int le_voice_turn_audio_store(const struct le_voice_turn_audio *audio,
                              uint64_t record_id);

/* Store caller-held samples under a record id (the agent keeps the captured
 * audio until the turn's record id exists). Same bounds as the ring. */
int le_voice_turn_audio_store_samples(const char *directory, uint64_t record_id,
                                      const int16_t *samples, size_t count);

int le_voice_turn_audio_exists(const char *directory, uint64_t record_id);
/* Resolve a record id to its WAV path. Returns 0, or -1 when absent. */
int le_voice_turn_audio_path(const char *directory, uint64_t record_id,
                             char *path, size_t size);

/* Delete every turn-audio file. Returns the number removed, or -1 on error. */
int le_voice_turn_audio_clear(const char *directory);

/* Count and total bytes of the kept turn audio. Returns 0, or -1 on error. */
int le_voice_turn_audio_stats(const char *directory,
                              struct le_voice_turn_audio_stats *stats);

#endif
