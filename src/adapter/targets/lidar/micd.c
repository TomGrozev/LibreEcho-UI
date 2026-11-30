/* Echo Plus 2nd Gen capture codec: four ADCs, each with its own DIF capture
 * switches and PGA, instead of the MT8163 MICPGA controls. */
#include <stdio.h>

#include "../../../log.h"
#include "../../micd_target.h"

int le_micd_target_capture_path(const char *mixer_bin, int gain_percent)
{
    static const char *const adc[4] = { "ADC1", "ADC2", "ADC3", "ADC4" };
    char volume[16];
    unsigned int i;

    /* The Lidar PGA range is 0..80 here, so a percentage matches audiod's
     * own writer. */
    (void)snprintf(volume, sizeof(volume), "%d%%", gain_percent);
    for (i = 0; i < 4; ++i) {
        char left[64], right[64], pga_volume[48];

        (void)snprintf(left, sizeof(left),
                       "%s Left Input DIF_2L_3L Capture Switch", adc[i]);
        (void)snprintf(right, sizeof(right),
                       "%s Right Input DIF_2R_3R Capture Switch", adc[i]);
        if (le_micd_apply_mixer_setting(mixer_bin, left, "1", NULL) < 0 ||
            le_micd_apply_mixer_setting(mixer_bin, right, "1", NULL) < 0) {
            le_log_error("micd: Lidar ADC %s setup failed", adc[i]);
            return -1;
        }
        (void)snprintf(pga_volume, sizeof(pga_volume),
                       "%s PGA Capture Volume", adc[i]);
        if (le_micd_apply_mixer_setting(mixer_bin, pga_volume, volume,
                                        volume) < 0) {
            le_log_warn("micd: capture PGA %s refused for %s", volume,
                        pga_volume);
            return -1;
        }
    }
    le_log_info("micd: Lidar OCM capture path configured (PGA %s)", volume);
    return 1;
}
