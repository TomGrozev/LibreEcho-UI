/* Echo Plus 2nd Gen: the MT7668 registers hci0 through the mainline
 * btmtksdio driver, so there is no WMT staging to run. */
#include <stddef.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../btd_target.h"
#include "../../../log.h"

/* The owner's saved Bluetooth choice: bit 8 of the web config's integrations
 * mask, as the web daemon reads it at boot.  A missing or unreadable config
 * keeps the default, which is to power the controller. */
static int saved_bluetooth_enabled(void)
{
    static char text[16384];
    const char *path = getenv("LE_CONFIG_PATH");
    const char *key;
    char *end;
    unsigned long integrations;
    FILE *file;
    size_t n;

    if (!path || !path[0])
        path = "/etc/libreecho/web-config.json";
    file = fopen(path, "r");
    if (!file)
        return 1;
    n = fread(text, 1, sizeof(text) - 1, file);
    fclose(file);
    text[n] = '\0';
    /* The web config is one flat object written by the daemon, so a plain
     * key lookup is enough here; btd links no JSON parser. */
    key = strstr(text, "\"integrations\"");
    if (!key)
        return 1;
    key = strchr(key + strlen("\"integrations\""), ':');
    if (!key)
        return 1;
    errno = 0;
    integrations = strtoul(key + 1, &end, 10);
    if (errno || end == key + 1)
        return 1;
    return (integrations & 8UL) != 0;
}

int le_btd_target_transport_ready(void)
{
    return le_btd_hci_present();
}

const char *le_btd_target_transport_name(void)
{
    return "mainline-btmtksdio-hci";
}

int le_btd_target_prepare_activation(struct bt_context *context)
{
    (void)context;
    return 0;
}

int le_btd_target_bring_up(struct bt_context *context)
{
    if (!le_btd_hci_present())
        return 0;
    /* Powering the controller while Bluetooth is saved off ignores the owner. */
    if (!saved_bluetooth_enabled()) {
        le_log_info("btd: Bluetooth saved off; controller left powered down");
        return 0;
    }
    if (le_btd_power_on(context) != 0) {
        le_log_warn("btd: mainline controller power-on failed");
        return -1;
    }
    le_btd_mark_activation_attempted(context);
    return 0;
}
