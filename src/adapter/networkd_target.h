#ifndef LIBREECHO_NETWORKD_TARGET_H
#define LIBREECHO_NETWORKD_TARGET_H
/* Wi-Fi profile hooks.  The Makefile compiles
 * src/adapter/targets/$(TARGET)/networkd.c and defines LE_NETWORKD_TARGET only
 * when that source exists; networkd.c then lets the target prepare each
 * network before it is saved, instead of leaving profiles exactly as written.
 */
#include <stddef.h>

struct daemon_ctx;

int le_networkd_wpa_call(struct daemon_ctx *ctx, const char *command,
                         char *reply, size_t size);
int le_networkd_wpa_ok(struct daemon_ctx *ctx, const char *command,
                       char *reply, size_t size);
int le_networkd_target_prepare_network(struct daemon_ctx *ctx, int id);
int le_networkd_target_stamp_bgscan(struct daemon_ctx *ctx);
#endif
