#define _POSIX_C_SOURCE 200809L

#include "adapter/adapter.h"
#include "adapter/voice_listening_led.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "check failed at %s:%d: %s\n", \
                __FILE__, __LINE__, #condition); \
        return 1; \
    } \
} while (0)

struct le_adapter {
    int audio;
};

static struct le_adapter audio_adapter = {1};
static struct le_adapter led_adapter = {0};
static int audio_available = 1;
static int audio_calls;
static int led_calls;
static char audio_command[32];
static char audio_args[128];
static int ring_shows;
static char ring_owner[64];
static char ring_default[256];
static char led_args[2][256];

/* The real helper is covered by test-listening-ring.  Here we only need to
   know that the production listening path asks for the listening cue with
   the red pulse as its default (the direction ring is opt-in). */
int le_listening_ring_show(const char *led_socket, const char *owner,
                           const char *default_args)
{
    (void)led_socket;
    ++ring_shows;
    snprintf(ring_owner, sizeof(ring_owner), "%s", owner ? owner : "");
    snprintf(ring_default, sizeof(ring_default), "%s",
             default_args ? default_args : "");
    return 0;
}

struct le_adapter *le_adapter_connect(const char *path, int timeout_ms)
{
    (void)timeout_ms;
    if (!strcmp(path, LE_ADAPTER_AUDIO_SOCK))
        return audio_available ? &audio_adapter : NULL;
    if (!strcmp(path, LE_ADAPTER_LED_SOCK))
        return &led_adapter;
    return NULL;
}

void le_adapter_close(struct le_adapter *adapter)
{
    (void)adapter;
}

int le_adapter_call(struct le_adapter *adapter, const char *command,
                    const char *args, char *output, size_t output_size)
{
    (void)output;
    (void)output_size;
    if (adapter->audio) {
        ++audio_calls;
        snprintf(audio_command, sizeof(audio_command), "%s", command);
        snprintf(audio_args, sizeof(audio_args), "%s", args ? args : "");
        if (strcmp(command, "wake_chirp") && strcmp(command, "event_sound"))
            return -1;
        return 0;
    }
    if (led_calls < 2)
        snprintf(led_args[led_calls], sizeof(led_args[led_calls]), "%s", args);
    ++led_calls;
    return strcmp(command, "pattern") ? -1 : 0;
}

static void reset_calls(void)
{
    audio_calls = 0;
    led_calls = 0;
    audio_command[0] = '\0';
    audio_args[0] = '\0';
    ring_shows = 0;
    ring_owner[0] = '\0';
    ring_default[0] = '\0';
    memset(led_args, 0, sizeof(led_args));
}

int main(void)
{
    reset_calls();
    le_voice_listening_led_set(1);
    CHECK(audio_calls == 0);
    CHECK(led_calls == 0);
    CHECK(ring_shows == 1);
    CHECK(strcmp(ring_owner, "voice-listening") == 0);
    CHECK(strstr(ring_default, "\"name\":\"pulse\"") != NULL);
    CHECK(strstr(ring_default, "\"r\":255,\"g\":0,\"b\":0") != NULL);
    CHECK(strstr(ring_default, "\"owner\":\"voice-listening\"") != NULL);

    reset_calls();
    le_voice_listening_feedback_set(1);
    CHECK(audio_calls == 1);
    CHECK(led_calls == 0);
    CHECK(ring_shows == 1);
    CHECK(strcmp(ring_owner, "voice-listening") == 0);

    audio_available = 0;
    reset_calls();
    le_voice_listening_feedback_set(1);
    CHECK(audio_calls == 0);
    CHECK(led_calls == 0);
    CHECK(ring_shows == 1);
    CHECK(strcmp(ring_owner, "voice-listening") == 0);
    audio_available = 1;

    reset_calls();
    le_voice_listening_feedback_set(0);
    CHECK(audio_calls == 0);
    CHECK(ring_shows == 0);
    CHECK(led_calls == 2);
    CHECK(strstr(led_args[0], "\"owner\":\"voice-listening\"") != NULL);
    CHECK(strstr(led_args[1], "\"owner\":\"wakeword\"") != NULL);

    CHECK(setenv("LE_VOICE_WAKE_CHIRP", "0", 1) == 0);
    reset_calls();
    le_voice_listening_feedback_set(1);
    CHECK(audio_calls == 0);
    CHECK(led_calls == 0);
    CHECK(ring_shows == 1);
    CHECK(strcmp(ring_owner, "voice-listening") == 0);
    CHECK(unsetenv("LE_VOICE_WAKE_CHIRP") == 0);

    /* The finished-listening chime asks audiod for the owner's sound only;
       it never touches the ring and is silent when audiod is gone. */
    reset_calls();
    le_voice_listening_end_sound();
    CHECK(audio_calls == 1);
    CHECK(led_calls == 0);
    CHECK(!strcmp(audio_command, "event_sound"));
    CHECK(strstr(audio_args, "\"event\":\"end\"") != NULL);
    audio_available = 0;
    reset_calls();
    le_voice_listening_end_sound();
    CHECK(audio_calls == 0);
    audio_available = 1;

    puts("voice listening feedback: ring-only, chirped and end-chime paths: ok");
    return 0;
}
