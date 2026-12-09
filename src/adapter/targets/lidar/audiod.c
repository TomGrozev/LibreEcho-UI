/* Echo Plus 2nd Gen audio codec.  The DAC reaches the line-out drivers
 * through the two output mixers and the codec has no Ext_Speaker_Amp_Switch;
 * Amazon's boot sequence selects the machine driver's Speaker route and runs
 * both output mixers, and the same writes here keep playback working even
 * when the engine's arm sequence has not run.  The engine still owns the
 * LO DAC mute switch.  Names, route value and levels are the image's
 * rendered profile, so no codec constant is compiled into this target. */
#include "../../audio_profile.h"
#include "../../audiod_target.h"
#include "../../../log.h"

#include <string.h>

int le_audiod_target_claim_control(struct audio_hw *audio,
                                   const struct le_audio_profile *profile,
                                   const char *name,
                                   const struct snd_ctl_elem_id *id,
                                   const struct snd_ctl_elem_info *info)
{
    if (profile->output_route_control[0] &&
        !strcmp(name, profile->output_route_control)) {
        le_audiod_claim_control(audio, LE_AUDIOD_CONTROL_OUTPUT_ROUTE, id, info);
        return 1;
    }
    if (profile->playback_switch_control[0] &&
        !strcmp(name, profile->playback_switch_control)) {
        le_audiod_claim_control(audio, LE_AUDIOD_CONTROL_AMPLIFIER_SWITCH,
                                id, info);
        return 1;
    }
    /* Both mixers are enabled by name in init, but the shared matching must
     * not mistake them for master or capture controls. */
    if ((profile->output_mixer_left[0] &&
         !strcmp(name, profile->output_mixer_left)) ||
        (profile->output_mixer_right[0] &&
         !strcmp(name, profile->output_mixer_right)))
        return 1;
    return 0;
}

void le_audiod_target_init_hardware(struct audio_hw *audio,
                                    const struct le_audio_profile *profile)
{
    if (profile->output_route_control[0] && profile->output_route_value[0] &&
        le_audiod_write_control(audio, profile->output_route_control,
                                profile->output_route_value) < 0)
        le_log_warn("audiod: Lidar output route refused");
    if (profile->output_mixer_left[0] &&
        le_audiod_write_control(audio, profile->output_mixer_left, "1") < 0)
        le_log_warn("audiod: Lidar left output mixer unavailable");
    if (profile->output_mixer_right[0] &&
        le_audiod_write_control(audio, profile->output_mixer_right, "1") < 0)
        le_log_warn("audiod: Lidar right output mixer unavailable");
}

int le_audiod_target_master_volume(const struct le_audio_profile *profile)
{
    return profile->default_volume;
}

double le_audiod_target_chirp_amplitude(const struct le_audio_profile *profile)
{
    return profile->chirp_amplitude;
}
