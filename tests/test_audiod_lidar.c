/* Build-time selection: with LE_AUDIOD_TARGET the daemon takes its first-boot
 * volume and cue level from the target source linked beside it. */
#define main audiod_program_main
#include "../src/adapter/audiod.c"
#undef main

#include <stdio.h>

static int failures;

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "audiod lidar: %s\n", message);
        failures++;
    }
}

int main(void)
{
    struct audio_hw audio;

    audio_init(&audio, 97);
    check(audio.volume == 35,
          "first boot starts at the Lidar -40 dB volume");
    check(le_audiod_target_chirp_amplitude() == 16384.0,
          "generated cues peak at -6 dBFS");
    if (failures)
        return 1;
    puts("audiod lidar: quiet default volume and -6 dBFS chirp hook");
    return 0;
}
