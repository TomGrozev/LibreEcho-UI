/* Build-time selection: with LE_AUDIOD_TARGET the daemon takes its first-boot
 * volume, cue level and mixer names from the image's rendered profile, as the
 * image build writes it.  Nothing here may depend on a compiled literal. */
#define main audiod_program_main
#include "../src/adapter/audiod.c"
#undef main

#include "lidar_audio_profile_fixture.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int failures;

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "audiod lidar: %s\n", message);
        failures++;
    }
}

static int load_profile(void)
{
    char path[] = "/tmp/libreecho-audiod-lidar-XXXXXX";
    int fd = mkstemp(path);
    FILE *file;
    int rc;

    if (fd < 0)
        return -1;
    file = fdopen(fd, "w");
    if (!file) {
        close(fd);
        unlink(path);
        return -1;
    }
    if (fputs(lidar_profile, file) < 0 || fclose(file) != 0) {
        unlink(path);
        return -1;
    }
    rc = le_audio_profile_read(path, &audio_profile);
    unlink(path);
    return rc;
}

int main(void)
{
    struct audio_hw audio;
    struct snd_ctl_elem_id id;
    struct snd_ctl_elem_info info;

    if (load_profile() != 1) {
        fprintf(stderr, "audiod lidar: rendered profile did not parse\n");
        return 1;
    }
    audio_init(&audio, 97);
    check(audio.volume == 35,
          "first boot takes the profile's -40 dB volume");
    check(le_audiod_target_chirp_amplitude(&audio_profile) == 16384.0,
          "generated cues use the profile's peak");

    /* The hooks must follow the file rather than a compiled literal. */
    audio_profile.default_volume = 64;
    audio_profile.chirp_amplitude = 8192.0;
    audio_init(&audio, 97);
    check(audio.volume == 64, "volume follows the profile");
    check(le_audiod_target_chirp_amplitude(&audio_profile) == 8192.0,
          "chirp amplitude follows the profile");

    /* Control recognition uses the profile's names, including spaces. */
    memset(&id, 0, sizeof(id));
    memset(&info, 0, sizeof(info));
    check(le_audiod_target_claim_control(&audio, &audio_profile,
                                         audio_profile.output_route_control,
                                         &id, &info) == 1,
          "the output route is claimed by its profile name");
    check(le_audiod_target_claim_control(&audio, &audio_profile,
                                         audio_profile.playback_switch_control,
                                         &id, &info) == 1,
          "the playback switch is claimed by its profile name");
    check(le_audiod_target_claim_control(&audio, &audio_profile,
                                         audio_profile.output_mixer_left,
                                         &id, &info) == 1,
          "the left output mixer is claimed by its profile name");
    strcpy(audio_profile.output_route_control, "Test Route");
    check(le_audiod_target_claim_control(&audio, &audio_profile, "Test Route",
                                         &id, &info) == 1,
          "a renamed route is claimed by the new profile name");
    check(le_audiod_target_claim_control(&audio, &audio_profile,
                                         "Output Route", &id, &info) == 0,
          "the old route name is no longer claimed");

    if (failures)
        return 1;
    puts("audiod lidar: profile supplies volume, chirp level and control names");
    return 0;
}
