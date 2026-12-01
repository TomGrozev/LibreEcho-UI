/* Echo Plus 2nd Gen carries an EFR32 for Thread and Zigbee.  "thread" is the
 * only value libreecho-threadd acts on; "none" leaves the EFR32 untouched.
 * Switching the stock Zigbee firmware is not implemented, so "zigbee" is
 * rejected rather than stored as if it were applied.  A value left in an
 * older build's configuration loads as "none".  Only this image exposes the
 * radio setting in the API. */
#include <stdio.h>
#include <string.h>

#include "../../../api.h"
#include "../../../api_target.h"
#include "../../../json.h"

static int radio_setting_valid(const char *v)
{
    return v && (!strcmp(v, "thread") || !strcmp(v, "none"));
}

void le_api_target_radio_route(struct api_context *c,
                               const struct api_request *q,
                               struct api_response *r)
{
    char data[32];

    if (!strcmp(q->method, "GET")) {
        snprintf(data, sizeof(data), "{\"radio\":\"%s\"}", c->radio_setting);
        le_api_target_ok(r, data);
        return;
    }
    if (!strcmp(q->method, "PUT")) {
        char radio[8];
        int rc;

        if (json_get_string(q->body, "radio", radio, sizeof(radio)) != 1 ||
            !radio_setting_valid(radio)) {
            le_api_target_error(r, 400, LE_INVALID,
                                "radio must be thread or none");
            return;
        }
        strcpy(c->radio_setting, radio);
        rc = api_persist_configuration(c);
        if (rc) {
            le_api_target_error(r, 501, rc,
                                "Radio setting could not be saved");
            return;
        }
        snprintf(data, sizeof(data), "{\"radio\":\"%s\"}", c->radio_setting);
        le_api_target_ok(r, data);
        return;
    }
    le_api_target_method_not_allowed(r);
}

int le_api_target_radio_configuration_item(struct api_context *c, char *out,
                                           size_t size, size_t *used,
                                           int *first)
{
    return le_api_target_configuration_string(out, size, used, first, "radio",
                                              c->radio_setting);
}

void le_api_target_radio_persist_key(struct api_context *c, char *out,
                                     size_t size)
{
    snprintf(out, size, ",\n  \"radio\": \"%s\"", c->radio_setting);
}

int le_api_target_radio_import_check(const char *value)
{
    return radio_setting_valid(value);
}

void le_api_target_radio_import_apply(struct api_context *c, const char *value)
{
    strcpy(c->radio_setting, value);
}
