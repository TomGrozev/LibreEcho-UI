/* Echo Plus 2nd Gen placement and antenna make the stock Wi-Fi profiles too
 * sticky, so roam off a weak AP: scan every 30s, leave below -65 dBm, retry
 * every 300s while no better BSS is visible.  Must match the profiles
 * libreecho-wifi writes; wpa_supplicant only roams with CONFIG_BGSCAN_SIMPLE. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../../log.h"
#include "../../networkd_target.h"

#define WPA_BGSCAN "simple:30:-65:300"
#define WPA_REPLY_MAX 4096

int le_networkd_target_prepare_network(struct daemon_ctx *ctx, int id)
{
    char command[128], reply[WPA_REPLY_MAX];

    if (id < 0 ||
        snprintf(command, sizeof(command), "SET_NETWORK %d bgscan \"%s\"\n",
                 id, WPA_BGSCAN) >= (int)sizeof(command) ||
        le_networkd_wpa_ok(ctx, command, reply, sizeof(reply)) < 0)
        return -1;
    return 0;
}

/* SAVE_CONFIG rewrites every network block from the in-memory config, so a
 * profile that predates bgscan would be saved back without it.  Stamp each
 * network first, then persist. */
int le_networkd_target_stamp_bgscan(struct daemon_ctx *ctx)
{
    char reply[WPA_REPLY_MAX], *line, *next;

    if (le_networkd_wpa_call(ctx, "LIST_NETWORKS\n", reply, sizeof(reply)) < 0)
        return 0;
    line = reply;
    while (line && *line) {
        next = strchr(line, '\n');
        if (next)
            *next++ = '\0';
        if (line[0] >= '0' && line[0] <= '9') {
            int id = (int)strtol(line, NULL, 10);
            if (le_networkd_target_prepare_network(ctx, id) < 0)
                le_log_warn("networkd: bgscan rejected for network %d", id);
        }
        line = next;
    }
    return 0;
}
