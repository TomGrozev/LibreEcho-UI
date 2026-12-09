#include "adapter/audio_profile.h"
#include "lidar_audio_profile_fixture.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x) do { \
    if (!(x)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
        return 1; \
    } \
} while (0)

int main(void)
{
    char path[] = "/tmp/libreecho-lidar-profile-XXXXXX";
    struct le_audio_profile profile;
    unsigned int channel;
    int fd = mkstemp(path);
    FILE *file;

    CHECK(fd >= 0);
    file = fdopen(fd, "w");
    CHECK(file != NULL);
    CHECK(fputs(lidar_profile, file) >= 0);
    CHECK(fclose(file) == 0);

    CHECK(le_audio_profile_read(path, &profile) == 1);
    unlink(path);
    CHECK(!strcmp(profile.target_id, "lidar"));
    CHECK(!strcmp(profile.speaker_chain, "lidar"));
    CHECK(!strcmp(profile.capture_chain, "lidar"));
    CHECK(profile.capture_card == 0 && profile.capture_device == 1);
    CHECK(profile.capture_rate == 16000 && profile.capture_channels == 8);
    CHECK(profile.capture_format == LE_AUDIO_FORMAT_S32_LE);
    for (channel = 0; channel < 7; ++channel)
        CHECK(profile.capture_roles[channel] ==
              LE_AUDIO_ROLE_MIC0 + (int)channel);
    CHECK(profile.capture_roles[7] == LE_AUDIO_ROLE_LINE_IN);
    CHECK(profile.aec_source == LE_AUDIO_AEC_SEPARATE_PCM);
    CHECK(profile.aec_card == 0 && profile.aec_device == 2);
    CHECK(profile.aec_rate == 48000 && profile.aec_channels == 2);
    CHECK(profile.aec_format == LE_AUDIO_FORMAT_S16_LE);
    CHECK(profile.default_volume == 35);
    CHECK(profile.chirp_amplitude == 16384.0);
    CHECK(!strcmp(profile.output_route_control, "Output Route"));
    CHECK(!strcmp(profile.output_route_value, "Speaker"));
    CHECK(!strcmp(profile.output_route_disabled_value, "Line Out"));
    CHECK(!strcmp(profile.playback_switch_control, "LO DAC Playback Switch"));
    CHECK(!strcmp(profile.output_mixer_left,
                  "LOL Output Mixer L_DAC Switch"));
    CHECK(!strcmp(profile.output_mixer_right,
                  "LOR Output Mixer R_DAC Switch"));
    CHECK(profile.capture_adc_count == 4);
    for (channel = 0; channel < 4; ++channel) {
        char expected[8];

        snprintf(expected, sizeof(expected), "ADC%u", channel + 1);
        CHECK(!strcmp(profile.capture_adcs[channel], expected));
    }
    CHECK(!strcmp(profile.capture_left_switch_template,
                  "%s Left Input DIF_2L_3L Capture Switch"));
    CHECK(!strcmp(profile.capture_right_switch_template,
                  "%s Right Input DIF_2R_3R Capture Switch"));
    CHECK(!strcmp(profile.capture_mute_switch_template,
                  "%s PGA Capture Switch"));
    CHECK(!strcmp(profile.capture_volume_template, "%s PGA Capture Volume"));

    puts("audio profile: the Lidar image profile parses");
    return 0;
}
