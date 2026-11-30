/* Echo Plus 2nd Gen: the MT7668 registers hci0 through the mainline
 * btmtksdio driver, so there is no WMT staging to run. */
#include <stddef.h>

#include "../../btd_target.h"
#include "../../../log.h"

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
    if (le_btd_power_on(context) != 0) {
        le_log_warn("btd: mainline controller power-on failed");
        return -1;
    }
    le_btd_mark_activation_attempted(context);
    return 0;
}
