#ifndef LIBREECHO_BTD_TARGET_H
#define LIBREECHO_BTD_TARGET_H
/* Bluetooth transport hooks.  The Makefile compiles
 * src/adapter/targets/$(TARGET)/btd.c and defines LE_BTD_TARGET only when
 * that source exists; btd.c then drives the controller through these hooks
 * instead of the MT8163 WMT staging it compiles otherwise. */
struct bt_context;

int le_btd_target_transport_ready(void);
const char *le_btd_target_transport_name(void);
int le_btd_target_prepare_activation(struct bt_context *context);
int le_btd_target_bring_up(struct bt_context *context);

/* Helpers a target transport may call. */
int le_btd_hci_present(void);
int le_btd_power_on(struct bt_context *context);
void le_btd_mark_activation_attempted(struct bt_context *context);
#endif
