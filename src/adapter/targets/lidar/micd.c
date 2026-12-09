/* Echo Plus 2nd Gen capture codec: four ADCs, each with its own DIF capture
 * switches and PGA, instead of the MT8163 MICPGA controls.  The ADC list,
 * control-name templates and gain scale come from the image's rendered
 * profile. */
#include "../../audio_profile.h"
#include "../../micd_target.h"
#include "../../../log.h"

#include <stdio.h>

/* The level a refused PGA write falls back to: 40 of the 0..80 range, the
 * default the shared MT8163 path uses (MICPGA_DEFAULT_VOLUME). */
#define LIDAR_PGA_FALLBACK "50%"

int le_micd_target_capture_path(const struct le_audio_profile *profile,
                                const char *mixer_bin, int gain_percent)
{
    char volume[16];
    unsigned int i;

    /* A profile without the ADC program predates this target layout; let the
     * shared MT8163 mixer sequence run as it did for older images. */
    if (!profile->capture_adc_count ||
        !profile->capture_left_switch_template[0] ||
        !profile->capture_right_switch_template[0] ||
        !profile->capture_volume_template[0])
        return 0;
    /* The Lidar PGA range is 0..80 here, so a percentage matches audiod's
     * own writer. */
    (void)snprintf(volume, sizeof(volume), "%d%%", gain_percent);
    for (i = 0; i < profile->capture_adc_count; ++i) {
        const char *adc = profile->capture_adcs[i];
        char left[128], right[128], pga_volume[128];

        (void)snprintf(left, sizeof(left),
                       profile->capture_left_switch_template, adc);
        (void)snprintf(right, sizeof(right),
                       profile->capture_right_switch_template, adc);
        if (le_micd_apply_mixer_setting(mixer_bin, left, "1", NULL) < 0 ||
            le_micd_apply_mixer_setting(mixer_bin, right, "1", NULL) < 0) {
            le_log_error("micd: Lidar ADC %s setup failed", adc);
            return -1;
        }
        (void)snprintf(pga_volume, sizeof(pga_volume),
                       profile->capture_volume_template, adc);
        if (le_micd_apply_mixer_setting(mixer_bin, pga_volume, volume,
                                        volume) < 0) {
            /* As the shared path does: a refused level falls back to the
             * default rather than failing every stream and leaving the device
             * with no microphone.  Only a refused fallback is an error. */
            le_log_warn("micd: capture PGA %s refused for %s; using %s",
                        volume, pga_volume, LIDAR_PGA_FALLBACK);
            if (le_micd_apply_mixer_setting(mixer_bin, pga_volume,
                                            LIDAR_PGA_FALLBACK,
                                            LIDAR_PGA_FALLBACK) < 0) {
                le_log_warn("micd: capture PGA %s refused for %s",
                            LIDAR_PGA_FALLBACK, pga_volume);
                return -1;
            }
        }
    }
    le_log_info("micd: Lidar OCM capture path configured (PGA %s)", volume);
    return 1;
}
