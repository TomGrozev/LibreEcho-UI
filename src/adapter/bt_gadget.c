/*
 * Wall-clock state for Alexa Gadgets.  See bt_gadget.h.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "adapter/bt_gadget.h"
#include "adapter/bt_agt.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

void le_gadget_clear_alerts(struct le_gadget *gadget)
{
    if (gadget)
        memset(gadget->alerts, 0, sizeof(gadget->alerts));
}

void le_gadget_init(struct le_gadget *gadget)
{
    if (gadget)
        memset(gadget, 0, sizeof(*gadget));
}

int le_gadget_set_timeinfo(struct le_gadget *gadget, const char *iso_local)
{
    size_t length;

    if (!gadget || !iso_local)
        return -1;
    length = strlen(iso_local);
    if (length == 0 || length >= sizeof(gadget->timeinfo))
        return -1;
    memcpy(gadget->timeinfo, iso_local, length + 1);
    gadget->timeinfo_valid = 1;
    return 0;
}

static struct le_gadget_alert *find_alert(struct le_gadget *gadget,
                                          const char *token)
{
    size_t i;

    for (i = 0; i < LE_GADGET_MAX_ALERTS; ++i)
        if (gadget->alerts[i].in_use &&
            strcmp(gadget->alerts[i].token, token) == 0)
            return &gadget->alerts[i];
    return NULL;
}

/* Copy `value` into a fixed buffer, rejecting anything that cannot fit. */
static int copy_field(char *out, size_t out_size, const char *value)
{
    size_t length;

    if (!value)
        return -1;
    length = strlen(value);
    if (length == 0 || length >= out_size)
        return -1;
    memcpy(out, value, length + 1);
    return 0;
}

int le_gadget_set_alert(struct le_gadget *gadget, const char *token,
                        const char *type, const char *scheduled_time)
{
    struct le_gadget_alert *alert;
    struct le_gadget_alert staged;
    size_t i;

    if (!gadget || !token || !type || !scheduled_time)
        return -1;
    memset(&staged, 0, sizeof(staged));
    staged.in_use = 1;
    if (copy_field(staged.token, sizeof(staged.token), token) < 0 ||
        copy_field(staged.type, sizeof(staged.type), type) < 0 ||
        copy_field(staged.scheduled_time, sizeof(staged.scheduled_time),
                   scheduled_time) < 0)
        return -1;
    alert = find_alert(gadget, token);
    if (!alert) {
        for (i = 0; i < LE_GADGET_MAX_ALERTS; ++i)
            if (!gadget->alerts[i].in_use) {
                alert = &gadget->alerts[i];
                break;
            }
        if (!alert)
            return -1;
    }
    *alert = staged;
    return 0;
}

int le_gadget_delete_alert(struct le_gadget *gadget, const char *token)
{
    struct le_gadget_alert *alert;

    if (!gadget || !token)
        return -1;
    alert = find_alert(gadget, token);
    if (!alert)
        return -1;
    memset(alert, 0, sizeof(*alert));
    return 0;
}

int le_gadget_set_timers_active(struct le_gadget *gadget, int active)
{
    if (!gadget)
        return 0;
    /* A real Echo sends `active` once per ring and `cleared` afterwards. */
    if (active) {
        if (gadget->timers_announced)
            return 0;
        gadget->timers_announced = 1;
        return 1;
    }
    if (!gadget->timers_announced)
        return 0;
    gadget->timers_announced = 0;
    return 1;
}

/* Append one already-built message as a frame; returns the new length. */
static size_t append_frame(struct le_gadget *gadget, uint8_t *frames,
                           size_t frames_size, size_t used,
                           const uint8_t *message, size_t message_length)
{
    size_t frame_length;

    if (!message_length)
        return used;
    if (++gadget->seq > 0xEF)
        gadget->seq = 1;
    frame_length = le_agt_encode(frames + used, frames_size - used, gadget->seq,
                                message, message_length);
    return frame_length ? used + frame_length : used;
}

size_t le_gadget_build_connect_frames(struct le_gadget *gadget, uint8_t *frames,
                                      size_t frames_size)
{
    uint8_t message[LE_AGT_FRAME_MAX];
    size_t used = 0;

    if (!gadget || !frames || !frames_size)
        return 0;
    used = append_frame(gadget, frames, frames_size, used, message,
                        le_agt_build_discover(message, sizeof(message)));
    if (gadget->timeinfo_valid)
        used = append_frame(gadget, frames, frames_size, used, message,
                            le_agt_build_state_update(message, sizeof(message),
                                                      "timeinfo",
                                                      gadget->timeinfo));
    used = append_frame(gadget, frames, frames_size, used, message,
                        le_agt_build_clear_indicator(message, sizeof(message)));
    return used;
}

size_t le_gadget_build_alert_frames(const struct le_gadget *gadget,
                                    uint8_t *frames, size_t frames_size)
{
    uint8_t message[LE_AGT_FRAME_MAX];
    struct le_gadget *mutable_gadget = (struct le_gadget *)gadget;
    size_t used = 0;
    size_t i;

    if (!gadget || !frames || !frames_size)
        return 0;
    for (i = 0; i < LE_GADGET_MAX_ALERTS; ++i) {
        const struct le_gadget_alert *alert = &gadget->alerts[i];
        size_t message_length;

        if (!alert->in_use)
            continue;
        message_length = le_agt_build_set_alert(
            message, sizeof(message), alert->token, alert->type,
            alert->scheduled_time);
        used = append_frame(mutable_gadget, frames, frames_size, used, message,
                            message_length);
    }
    return used;
}

/* ---- the owner's switch and the gadgets btd may dial ------------------ */

static int write_atomic(const char *path, const char *text, size_t length)
{
    char temp[256];
    int fd;

    if (!path || snprintf(temp, sizeof(temp), "%s.tmp", path) >= (int)sizeof(temp))
        return -1;
    fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    if ((length && write(fd, text, length) != (ssize_t)length) || fsync(fd) != 0) {
        close(fd);
        unlink(temp);
        return -1;
    }
    close(fd);
    if (rename(temp, path) != 0) {
        unlink(temp);
        return -1;
    }
    return 0;
}

int le_gadget_setting_load(const char *path)
{
    char value[4] = "";
    int fd;
    ssize_t n;

    if (!path)
        return 0;
    fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return 0;
    n = read(fd, value, sizeof(value) - 1);
    close(fd);
    return n > 0 && value[0] == '1';
}

int le_gadget_setting_save(const char *path, int enabled)
{
    return write_atomic(path, enabled ? "1\n" : "0\n", 2);
}

int le_gadget_known_has(const struct le_gadget_known *known,
                        const uint8_t *address)
{
    size_t i;

    if (!known || !address)
        return 0;
    for (i = 0; i < known->count && i < LE_GADGET_KNOWN_MAX; ++i)
        if (!memcmp(known->address[i], address, 6))
            return 1;
    return 0;
}

int le_gadget_known_add(struct le_gadget_known *known, const uint8_t *address)
{
    if (!known || !address || le_gadget_known_has(known, address))
        return 0;
    if (known->count >= LE_GADGET_KNOWN_MAX) {
        memmove(known->address[0], known->address[1],
                (LE_GADGET_KNOWN_MAX - 1) * sizeof(known->address[0]));
        known->count = LE_GADGET_KNOWN_MAX - 1;
    }
    memcpy(known->address[known->count++], address, 6);
    return 1;
}

int le_gadget_known_remove(struct le_gadget_known *known,
                           const uint8_t *address)
{
    size_t i;

    if (!known || !address)
        return 0;
    for (i = 0; i < known->count; ++i)
        if (!memcmp(known->address[i], address, 6)) {
            memmove(known->address[i], known->address[i + 1],
                    (known->count - i - 1) * sizeof(known->address[0]));
            known->count--;
            return 1;
        }
    return 0;
}

/* MGMT order is little-endian; text is the usual most-significant first. */
void le_gadget_known_load(struct le_gadget_known *known, const char *path)
{
    FILE *file;
    char line[32];

    if (!known)
        return;
    memset(known, 0, sizeof(*known));
    if (!path || !(file = fopen(path, "r")))
        return;
    while (fgets(line, sizeof(line), file)) {
        unsigned int b[6];
        uint8_t address[6];
        int i;

        if (sscanf(line, "%02x:%02x:%02x:%02x:%02x:%02x",
                   &b[5], &b[4], &b[3], &b[2], &b[1], &b[0]) != 6)
            continue;
        for (i = 0; i < 6; ++i)
            address[i] = (uint8_t)b[i];
        (void)le_gadget_known_add(known, address);
    }
    fclose(file);
}

int le_gadget_known_save(const struct le_gadget_known *known, const char *path)
{
    char text[LE_GADGET_KNOWN_MAX * 18 + 1];
    size_t i, used = 0;

    if (!known)
        return -1;
    for (i = 0; i < known->count && i < LE_GADGET_KNOWN_MAX; ++i) {
        const uint8_t *a = known->address[i];

        used += (size_t)snprintf(text + used, sizeof(text) - used,
                                 "%02X:%02X:%02X:%02X:%02X:%02X\n",
                                 a[5], a[4], a[3], a[2], a[1], a[0]);
    }
    return write_atomic(path, text, used);
}

int le_gadget_name_is_clock(const char *name)
{
    /* EchoWallClk10U (the captured unit), EWCMickeyMouse05B (Disney). */
    return name && (!strncmp(name, "EchoWallClk", 11) ||
                    !strncmp(name, "EWC", 3));
}

int le_gadget_should_dial(const struct le_gadget_known *known,
                          const uint8_t *address, int bonded,
                          const char *name)
{
    if (!address)
        return 0;
    if (le_gadget_known_has(known, address))
        return 1;
    return bonded && le_gadget_name_is_clock(name);
}
