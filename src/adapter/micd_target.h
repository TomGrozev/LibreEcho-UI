#ifndef LIBREECHO_MICD_TARGET_H
#define LIBREECHO_MICD_TARGET_H
/* Capture-path hooks.  The Makefile compiles
 * src/adapter/targets/$(TARGET)/micd.c and defines LE_MICD_TARGET only when
 * that source exists; micd.c then lets the target program its codec instead
 * of running its built-in MT8163 mixer sequence. */
#include <stddef.h>

/* Program the target's capture path.  Returns 1 when the target handled it and
 * succeeded, -1 when it handled it and failed, and 0 when the shared MT8163
 * path should run instead. */
int le_micd_target_capture_path(const char *mixer_bin, int gain_percent);

/* Helper the target source calls back into the shared daemon. */
int le_micd_apply_mixer_setting(const char *mixer_bin, const char *control,
                                const char *value, const char *value2);
#endif
