/* Echo Plus 2nd Gen audio codec.  The DAC reaches the line-out drivers
 * through the two output mixers and the codec has no Ext_Speaker_Amp_Switch;
 * Amazon's boot sequence selects the machine driver's Speaker route and runs
 * both output mixers, and the same writes here keep playback working even
 * when the engine's arm sequence has not run.  The engine still owns the
 * LO DAC mute switch. */
#include <stdio.h>
#include <string.h>

#include "../../../log.h"
#include "../../audiod_target.h"

/* Amazon starts the speaker at -40 dB.  The engine's logical taper,
 * -12 - 48 * (1 - x)^1.3 dB, reaches that level in the lower third of the
 * scale, so first boot starts quiet instead of at the MT8163 default. */
#define LE_LIDAR_DEFAULT_VOLUME 35

/* -6 dBFS peak (-9 dBFS sine RMS), just above typical mastered music, so a
 * cue is heard at about the current music level; 6 dB of source headroom
 * keeps a cue and ducked music below the -12 dB master cap and -6 dB LO
 * gain.  MT8163 keeps the quieter shared level. */
#define LE_LIDAR_CHIRP_AMPLITUDE 16384.0

int le_audiod_target_claim_control(struct audio_hw *audio, const char *name,
                                   const struct snd_ctl_elem_id *id,
                                   const struct snd_ctl_elem_info *info)
{
    if (!strcmp(name, "Output Route")) {
        le_audiod_claim_control(audio, LE_AUDIOD_CONTROL_OUTPUT_ROUTE, id, info);
        return 1;
    }
    if (!strcmp(name, "LO DAC Playback Switch")) {
        le_audiod_claim_control(audio, LE_AUDIOD_CONTROL_AMPLIFIER_SWITCH,
                                id, info);
        return 1;
    }
    /* Both mixers are enabled by name in init, but the shared matching must
     * not mistake them for master or capture controls. */
    if (!strcmp(name, "LOL Output Mixer L_DAC Switch") ||
        !strcmp(name, "LOR Output Mixer R_DAC Switch"))
        return 1;
    return 0;
}

void le_audiod_target_init_hardware(struct audio_hw *audio)
{
    if (le_audiod_write_control(audio, "Output Route", "Speaker") < 0)
        le_log_warn("audiod: Lidar Output Route=Speaker refused");
    if (le_audiod_write_control(audio, "LOL Output Mixer L_DAC Switch", "1") < 0)
        le_log_warn("audiod: Lidar LOL output mixer unavailable");
    if (le_audiod_write_control(audio, "LOR Output Mixer R_DAC Switch", "1") < 0)
        le_log_warn("audiod: Lidar LOR output mixer unavailable");
}

int le_audiod_target_master_volume(void)
{
    return LE_LIDAR_DEFAULT_VOLUME;
}

double le_audiod_target_chirp_amplitude(void)
{
    return LE_LIDAR_CHIRP_AMPLITUDE;
}
