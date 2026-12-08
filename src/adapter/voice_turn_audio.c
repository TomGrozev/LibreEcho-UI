#include "voice_turn_audio.h"
#include "voice_clip_store.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Store serialises its snapshot through this scratch buffer so that it can
 * hand the clip writer one contiguous span. Fixed size, like the ring; the
 * module mutex covers it. */
static int16_t store_scratch[LE_VOICE_TURN_AUDIO_MAX_SAMPLES];
static pthread_mutex_t store_mutex = PTHREAD_MUTEX_INITIALIZER;

const char *le_voice_turn_audio_directory(void)
{
    const char *override = getenv(LE_VOICE_TURN_AUDIO_ENV);

    if (override && override[0])
        return override;
    return LE_VOICE_TURN_AUDIO_DEFAULT_DIR;
}

void le_voice_turn_audio_init(struct le_voice_turn_audio *audio)
{
    if (!audio)
        return;
    memset(audio, 0, sizeof(*audio));
    pthread_mutex_init(&audio->mutex, NULL);
    audio->capacity = LE_VOICE_TURN_AUDIO_MAX_SAMPLES;
}

void le_voice_turn_audio_reset(struct le_voice_turn_audio *audio)
{
    if (!audio)
        return;
    pthread_mutex_lock(&audio->mutex);
    audio->count = 0;
    audio->start = 0;
    audio->truncated = 0;
    pthread_mutex_unlock(&audio->mutex);
}

void le_voice_turn_audio_release(struct le_voice_turn_audio *audio)
{
    if (!audio)
        return;
    pthread_mutex_destroy(&audio->mutex);
}

size_t le_voice_turn_audio_reserve(struct le_voice_turn_audio *audio,
                                   size_t capacity)
{
    size_t result;

    if (!audio)
        return 0;
    if (capacity == 0 || capacity > LE_VOICE_TURN_AUDIO_MAX_SAMPLES)
        capacity = LE_VOICE_TURN_AUDIO_MAX_SAMPLES;
    pthread_mutex_lock(&audio->mutex);
    audio->capacity = capacity;
    audio->count = 0;
    audio->start = 0;
    audio->truncated = 0;
    result = audio->capacity;
    pthread_mutex_unlock(&audio->mutex);
    return result;
}

size_t le_voice_turn_audio_append(struct le_voice_turn_audio *audio,
                                  const int16_t *samples, size_t count)
{
    size_t skip = 0, index;

    if (!audio || !samples || count == 0)
        return 0;
    pthread_mutex_lock(&audio->mutex);
    if (audio->capacity == 0) {
        pthread_mutex_unlock(&audio->mutex);
        return 0;
    }
    if (count > audio->capacity) {
        skip = count - audio->capacity;
        count = audio->capacity;
        audio->truncated = 1;
    }
    if (audio->count + count > audio->capacity) {
        size_t drop = audio->count + count - audio->capacity;

        audio->start = (audio->start + drop) % audio->capacity;
        audio->count -= drop;
        audio->truncated = 1;
    }
    for (index = 0; index < count; ++index) {
        size_t slot = (audio->start + audio->count) % audio->capacity;

        audio->ring[slot] = samples[skip + index];
        ++audio->count;
    }
    pthread_mutex_unlock(&audio->mutex);
    return count;
}

size_t le_voice_turn_audio_snapshot(const struct le_voice_turn_audio *audio,
                                    int16_t *out, size_t max)
{
    size_t count, index;
    struct le_voice_turn_audio *mutable_audio =
        (struct le_voice_turn_audio *)(uintptr_t)audio;

    if (!audio || !out || max == 0)
        return 0;
    pthread_mutex_lock(&mutable_audio->mutex);
    count = audio->count < max ? audio->count : max;
    /* Asking for a prefix shorter than the ring takes the newest count
     * samples, which is what a bounded WAV needs. */
    for (index = 0; index < count; ++index) {
        size_t slot = (audio->start + audio->count - count + index) %
                      audio->capacity;

        out[index] = audio->ring[slot];
    }
    pthread_mutex_unlock(&mutable_audio->mutex);
    return count;
}

size_t le_voice_turn_audio_count(const struct le_voice_turn_audio *audio)
{
    size_t count;
    struct le_voice_turn_audio *mutable_audio =
        (struct le_voice_turn_audio *)(uintptr_t)audio;

    if (!audio)
        return 0;
    pthread_mutex_lock(&mutable_audio->mutex);
    count = audio->count;
    pthread_mutex_unlock(&mutable_audio->mutex);
    return count;
}

int le_voice_turn_audio_truncated(const struct le_voice_turn_audio *audio)
{
    int truncated;
    struct le_voice_turn_audio *mutable_audio =
        (struct le_voice_turn_audio *)(uintptr_t)audio;

    if (!audio)
        return 0;
    pthread_mutex_lock(&mutable_audio->mutex);
    truncated = audio->truncated;
    pthread_mutex_unlock(&mutable_audio->mutex);
    return truncated;
}

int le_voice_turn_audio_id(uint64_t record_id, char *out, size_t size)
{
    if (record_id == 0 || record_id > LE_VOICE_TURN_AUDIO_RECORD_ID_MAX ||
        !out || size == 0)
        return -1;
    if (snprintf(out, size, "turn-%010llu-0000",
                 (unsigned long long)record_id) >= (int)size)
        return -1;
    return 0;
}

int le_voice_turn_audio_store_samples(const char *directory, uint64_t record_id,
                                      const int16_t *samples, size_t count)
{
    char id[LE_VOICE_CLIP_ID_MAX];

    if (le_voice_turn_audio_id(record_id, id, sizeof(id)) != 0)
        return -1;
    return le_voice_clip_write_named(directory, id, samples, count,
                                     LE_VOICE_TURN_AUDIO_MAX_SAMPLES,
                                     LE_VOICE_TURN_AUDIO_MAX_COUNT,
                                     LE_VOICE_TURN_AUDIO_MAX_BYTES);
}

int le_voice_turn_audio_store(const struct le_voice_turn_audio *audio,
                              uint64_t record_id)
{
    size_t count;

    struct le_voice_turn_audio *mutable_audio =
        (struct le_voice_turn_audio *)(uintptr_t)audio;
    size_t index, result;

    if (!audio)
        return 0;
    /* The scratch buffer is module-wide, so stores serialise on it. The ring
     * lock is held only for the copy, not for the fsync. */
    pthread_mutex_lock(&store_mutex);
    pthread_mutex_lock(&mutable_audio->mutex);
    count = audio->count;
    if (count > LE_VOICE_TURN_AUDIO_MAX_SAMPLES)
        count = LE_VOICE_TURN_AUDIO_MAX_SAMPLES;
    for (index = 0; index < count; ++index) {
        size_t slot = (audio->start + audio->count - count + index) %
                      audio->capacity;

        store_scratch[index] = audio->ring[slot];
    }
    pthread_mutex_unlock(&mutable_audio->mutex);
    if (count == 0) {
        pthread_mutex_unlock(&store_mutex);
        return 0;
    }
    result = le_voice_turn_audio_store_samples(le_voice_turn_audio_directory(),
                                               record_id, store_scratch, count);
    pthread_mutex_unlock(&store_mutex);
    return (int)result;
}

int le_voice_turn_audio_exists(const char *directory, uint64_t record_id)
{
    char path[512];

    if (le_voice_turn_audio_path(directory, record_id, path, sizeof(path)) != 0)
        return 0;
    return 1;
}

int le_voice_turn_audio_path(const char *directory, uint64_t record_id,
                             char *path, size_t size)
{
    char id[LE_VOICE_CLIP_ID_MAX];

    if (le_voice_turn_audio_id(record_id, id, sizeof(id)) != 0)
        return -1;
    return le_voice_clip_path(directory ? directory : le_voice_turn_audio_directory(),
                              id, path, size);
}

int le_voice_turn_audio_clear(const char *directory)
{
    static struct le_voice_clip_entry entries[LE_VOICE_CLIP_LIST_MAX];
    int listed;
    unsigned total = 0;
    int index;
    int removed = 0;

    if (!directory)
        directory = le_voice_turn_audio_directory();
    listed = le_voice_clip_list(directory, entries, LE_VOICE_CLIP_LIST_MAX,
                                &total);
    if (listed < 0)
        return -1;
    for (index = 0; index < listed; ++index) {
        if (!strcmp(entries[index].kind, "turn") &&
            le_voice_clip_delete(directory, entries[index].id) == 1)
            ++removed;
    }
    return removed;
}

int le_voice_turn_audio_stats(const char *directory,
                              struct le_voice_turn_audio_stats *stats)
{
    static struct le_voice_clip_entry entries[LE_VOICE_CLIP_LIST_MAX];
    int listed;
    unsigned total = 0;
    int index;

    if (!stats)
        return -1;
    stats->count = 0;
    stats->bytes = 0;
    if (!directory)
        directory = le_voice_turn_audio_directory();
    listed = le_voice_clip_list(directory, entries, LE_VOICE_CLIP_LIST_MAX,
                                &total);
    if (listed < 0)
        return -1;
    for (index = 0; index < listed; ++index) {
        if (!strcmp(entries[index].kind, "turn")) {
            ++stats->count;
            stats->bytes += entries[index].bytes;
        }
    }
    return 0;
}
