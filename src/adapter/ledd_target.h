#ifndef LIBREECHO_LEDD_TARGET_H
#define LIBREECHO_LEDD_TARGET_H
/* LED backend probe order.  The Makefile compiles
 * src/adapter/targets/$(TARGET)/ledd.c and defines LE_LEDD_TARGET only when
 * that source exists; ledd.c then lets the target probe the backends instead
 * of running its built-in sysfs-then-IS31FL3236 order. */
struct hardware;

int le_ledd_detect_sysfs(struct hardware *hw);
int le_ledd_detect_is31(struct hardware *hw);
void le_target_led_detect(struct hardware *hw);
#endif
