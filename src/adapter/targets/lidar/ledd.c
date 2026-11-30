/* Echo Plus 2nd Gen exposes the per-LED-class sysfs driver and the IS31FL3236
 * frame interface at once; sysfs averages the 12-pixel ring into one logical
 * LED, so probe the controller first and fall back only when it is absent. */
#include "../../ledd_target.h"

void le_target_led_detect(struct hardware *hw)
{
    if (le_ledd_detect_is31(hw))
        return;
    (void)le_ledd_detect_sysfs(hw);
}
