/* Smart Home Hub (Echo Plus 2nd Gen only).  The unit's EFR32 802.15.4 radio
 * runs one firmware at a time: Zigbee (EmberZNet NCP, the stock Amazon
 * firmware or an owner build) or Thread (OpenThread RCP).  This file is the
 * web side of the contract with the device's libreecho-hubd service:
 *
 *   - "radio" (off|zigbee|thread) and "radio_zigbee_port" are persisted here
 *     and applied by libreecho-hubd at its next start.  The legacy "none"
 *     written by earlier builds loads as "off".
 *   - Owner firmware is uploaded in 8 KiB base64 chunks into
 *     /data/libreecho/firmware and checked as a Gecko bootloader image (GBL)
 *     before it is moved into place.  LibreEcho never ships radio firmware.
 *   - The stock backup (stock-zigbee.gbl) is written only by libreecho-hubd;
 *     this file reads it so the owner can see and download it, and refuses to
 *     select a mode that could flash the radio until the backup exists.
 *   - libreecho-hubd reports what the radio is doing in
 *     /run/libreecho/hub-status.json, which GET /api/v1/radio passes through.
 *
 * LE_RADIO_FIRMWARE_DIR and LE_HUB_STATUS override both paths for tests. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../../api.h"
#include "../../../api_target.h"
#include "../../../json.h"
#include "../../../le_sha256.h"
#include "../../../wake_model_store.h"
#include "gbl_check.h"

#define HUB_CHUNK_BYTES 8192u
#define HUB_PORT_DEFAULT 6638

static const char *firmware_dir(void)
{
    const char *dir = getenv("LE_RADIO_FIRMWARE_DIR");
    return dir && dir[0] ? dir : "/data/libreecho/firmware";
}

static const char *status_path(void)
{
    const char *path = getenv("LE_HUB_STATUS");
    return path && path[0] ? path : "/run/libreecho/hub-status.json";
}

static int mode_valid(const char *v)
{
    return v && (!strcmp(v, "off") || !strcmp(v, "zigbee") ||
                 !strcmp(v, "thread") || !strcmp(v, "none"));
}

/* "none" is the value earlier builds stored for "leave the radio alone". */
static const char *mode_canonical(const char *v)
{
    return !strcmp(v, "none") ? "off" : v;
}

static int port_valid(long long port)
{
    return port >= 1024 && port <= 65535;
}

/* Firmware slots, and the file each one maps to. */
static const char *slot_file(const char *slot)
{
    if (!strcmp(slot, "zigbee")) return "zigbee-ncp.gbl";
    if (!strcmp(slot, "thread")) return "lidar-ot-rcp.gbl";
    if (!strcmp(slot, "stock")) return "stock-zigbee.gbl";
    return NULL;
}

static int slot_writable(const char *slot)
{
    return !strcmp(slot, "zigbee") || !strcmp(slot, "thread");
}

static int slot_path(char *out, size_t size, const char *slot, const char *suffix)
{
    const char *file = slot_file(slot);
    int n;

    if (!file) return -1;
    n = snprintf(out, size, "%s/%s%s", firmware_dir(), file, suffix);
    return n < 0 || (size_t)n >= size ? -1 : 0;
}

static int read_whole(const char *path, unsigned char **data, size_t *size,
                      size_t limit)
{
    FILE *file = fopen(path, "rb");
    struct stat st;
    unsigned char *buffer;

    *data = NULL;
    *size = 0;
    if (!file) return -1;
    if (fstat(fileno(file), &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (size_t)st.st_size > limit) {
        fclose(file);
        return -1;
    }
    buffer = malloc(st.st_size ? (size_t)st.st_size : 1);
    if (!buffer || fread(buffer, 1, (size_t)st.st_size, file) != (size_t)st.st_size) {
        free(buffer);
        fclose(file);
        return -1;
    }
    fclose(file);
    *data = buffer;
    *size = (size_t)st.st_size;
    return 0;
}

/* {"present":bool,"size":n,"sha256":"hex"} for one slot. */
static void firmware_item(const char *slot, char *out, size_t size)
{
    char path[512], digest[65] = "";
    unsigned char *data = NULL;
    size_t length = 0;
    le_sha256 ctx;

    if (slot_path(path, sizeof(path), slot, "") ||
        read_whole(path, &data, &length, LE_GBL_MAX_BYTES)) {
        snprintf(out, size, "{\"present\":false}");
        return;
    }
    sha256_init(&ctx);
    sha256_update(&ctx, data, length);
    sha256_final(&ctx, digest, sizeof(digest));
    free(data);
    snprintf(out, size, "{\"present\":true,\"size\":%zu,\"sha256\":\"%s\"}",
             length, digest);
}

static int slot_present(const char *slot)
{
    char path[512];
    struct stat st;

    return !slot_path(path, sizeof(path), slot, "") && !stat(path, &st) &&
           S_ISREG(st.st_mode) && st.st_size > 0;
}

/* The status file is written by libreecho-hubd; pass it through only when it
 * is a small, valid JSON object, otherwise report null. */
static void status_item(char *out, size_t size)
{
    unsigned char *data = NULL;
    size_t length = 0;

    if (read_whole(status_path(), &data, &length, 2048) || length + 1 > size ||
        !json_valid_object((const char *)data, length)) {
        free(data);
        snprintf(out, size, "null");
        return;
    }
    memcpy(out, data, length);
    out[length] = 0;
    free(data);
}

static void hub_state(struct api_context *c, struct api_response *r)
{
    char status[2100], stock[160], zigbee[160], thread[160];
    char *data;
    size_t size = 3200;

    status_item(status, sizeof(status));
    firmware_item("stock", stock, sizeof(stock));
    firmware_item("zigbee", zigbee, sizeof(zigbee));
    firmware_item("thread", thread, sizeof(thread));
    data = malloc(size);
    if (!data) {
        le_api_target_error(r, 500, LE_IO, "Out of memory");
        return;
    }
    snprintf(data, size,
             "{\"radio\":\"%s\",\"zigbee_port\":%d,\"status\":%s,"
             "\"firmware\":{\"stock\":%s,\"zigbee\":%s,\"thread\":%s},"
             "\"chunk_bytes\":%u,\"max_firmware_bytes\":%u}",
             c->radio_setting, c->radio_zigbee_port, status, stock, zigbee,
             thread, HUB_CHUNK_BYTES, (unsigned)LE_GBL_MAX_BYTES);
    le_api_target_ok(r, data);
    free(data);
}

static void hub_put(struct api_context *c, const struct api_request *q,
                    struct api_response *r)
{
    char mode[8], previous[8];
    long long port = c->radio_zigbee_port;
    int port_field, previous_port, rc;

    if (json_get_string(q->body, "radio", mode, sizeof(mode)) != 1 ||
        !mode_valid(mode)) {
        le_api_target_error(r, 400, LE_INVALID, "radio must be off, zigbee or thread");
        return;
    }
    port_field = json_get_int64(q->body, "zigbee_port", &port);
    if (port_field < 0 || (port_field > 0 && !port_valid(port))) {
        le_api_target_error(r, 400, LE_INVALID, "zigbee_port must be from 1024 to 65535");
        return;
    }
    if (!strcmp(mode, "none")) strcpy(mode, "off");
    /* Both radio modes may flash the EFR32.  The stock firmware cannot be read
     * back from the chip, so nothing that could replace it is accepted until
     * the device has its own copy. */
    if (strcmp(mode, "off") && !slot_present("stock")) {
        le_api_target_error(r, 409, LE_BUSY,
                            "The stock Zigbee firmware has not been backed up yet; "
                            "restart the device once so it can make the backup");
        return;
    }
    if (!strcmp(mode, "thread") && !slot_present("thread")) {
        le_api_target_error(r, 409, LE_BUSY, "Upload Thread (OpenThread RCP) firmware first");
        return;
    }
    snprintf(previous, sizeof(previous), "%s", c->radio_setting);
    previous_port = c->radio_zigbee_port;
    snprintf(c->radio_setting, sizeof(c->radio_setting), "%s", mode);
    c->radio_zigbee_port = (int)port;
    rc = api_persist_configuration(c);
    if (rc) {
        snprintf(c->radio_setting, sizeof(c->radio_setting), "%s", previous);
        c->radio_zigbee_port = previous_port;
        le_api_target_error(r, 500, rc, "Smart Home Hub setting could not be saved");
        return;
    }
    hub_state(c, r);
}

static int ensure_firmware_dir(void)
{
    if (mkdir(firmware_dir(), 0700) && errno != EEXIST) return -1;
    return chmod(firmware_dir(), 0700);
}

/* POST /radio/firmware/<slot>: append one base64 chunk to <file>.part.  The
 * first chunk (offset 0) starts a new staging file; any other offset must
 * equal the bytes already staged, so a lost or repeated chunk is refused
 * instead of corrupting the image. */
static void firmware_chunk(const char *slot, const struct api_request *q,
                           struct api_response *r)
{
    char part[512], data[96];
    char *text;
    unsigned char bytes[HUB_CHUNK_BYTES];
    long long offset = -1;
    struct stat st;
    int decoded, fd;

    if (json_get_int64(q->body, "offset", &offset) != 1 || offset < 0) {
        le_api_target_error(r, 400, LE_INVALID, "offset is required");
        return;
    }
    text = malloc(HUB_CHUNK_BYTES * 2);
    if (!text) {
        le_api_target_error(r, 500, LE_IO, "Out of memory");
        return;
    }
    if (json_get_string(q->body, "data", text, HUB_CHUNK_BYTES * 2) <= 0) {
        free(text);
        le_api_target_error(r, 400, LE_INVALID, "data (base64) is required");
        return;
    }
    decoded = le_wake_model_base64_decode(text, strlen(text), bytes, sizeof(bytes));
    free(text);
    if (decoded <= 0) {
        le_api_target_error(r, 400, LE_INVALID, "data is not valid base64 or is larger than 8 KiB");
        return;
    }
    if ((unsigned long long)offset + (unsigned)decoded > LE_GBL_MAX_BYTES) {
        le_api_target_error(r, 413, LE_INVALID, "Firmware is larger than 1 MiB");
        return;
    }
    if (ensure_firmware_dir() || slot_path(part, sizeof(part), slot, ".part")) {
        le_api_target_error(r, 503, LE_IO, "The firmware store is unavailable");
        return;
    }
    if (offset == 0) {
        fd = open(part, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    } else {
        if (stat(part, &st) || (long long)st.st_size != offset) {
            le_api_target_error(r, 409, LE_INVALID,
                                "Chunk offset does not follow the staged bytes; start again from 0");
            return;
        }
        fd = open(part, O_WRONLY | O_APPEND | O_CLOEXEC);
    }
    if (fd < 0) {
        le_api_target_error(r, 503, LE_IO, "The chunk could not be stored");
        return;
    }
    if (write(fd, bytes, (size_t)decoded) != decoded) {
        close(fd);
        le_api_target_error(r, 503, LE_IO, "The chunk could not be stored");
        return;
    }
    if (close(fd)) {
        le_api_target_error(r, 503, LE_IO, "The chunk could not be stored");
        return;
    }
    snprintf(data, sizeof(data), "{\"staged_bytes\":%lld}", offset + decoded);
    le_api_target_ok(r, data);
}

static void firmware_commit(struct api_context *c, const char *slot,
                            struct api_response *r)
{
    char part[512], final[512], reason[160], message[220];
    unsigned char *data = NULL;
    size_t length = 0;
    int fd;

    if (slot_path(part, sizeof(part), slot, ".part") ||
        slot_path(final, sizeof(final), slot, "")) {
        le_api_target_error(r, 404, LE_NOT_SUPPORTED, "Unknown firmware slot");
        return;
    }
    if (read_whole(part, &data, &length, LE_GBL_MAX_BYTES)) {
        le_api_target_error(r, 404, LE_NOT_SUPPORTED, "Nothing has been uploaded for this slot");
        return;
    }
    if (le_gbl_check(data, length, reason, sizeof(reason))) {
        free(data);
        unlink(part);
        snprintf(message, sizeof(message), "Firmware rejected: %s", reason);
        le_api_target_error(r, 422, LE_INVALID, message);
        return;
    }
    free(data);
    fd = open(part, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        le_api_target_error(r, 503, LE_IO, "The firmware could not be stored");
        return;
    }
    if (fsync(fd)) {
        close(fd);
        le_api_target_error(r, 503, LE_IO, "The firmware could not be stored");
        return;
    }
    if (close(fd) || chmod(part, 0600) || rename(part, final)) {
        le_api_target_error(r, 503, LE_IO, "The firmware could not be stored");
        return;
    }
    hub_state(c, r);
}

static void firmware_delete(struct api_context *c, const char *slot,
                            struct api_response *r)
{
    char path[512];

    if (!strcmp(slot, "thread") && !strcmp(c->radio_setting, "thread")) {
        le_api_target_error(r, 409, LE_BUSY,
                            "Thread firmware is in use; turn the hub off or switch it to Zigbee first");
        return;
    }
    if (slot_path(path, sizeof(path), slot, "") || (unlink(path) && errno != ENOENT)) {
        le_api_target_error(r, 503, LE_IO, "The firmware could not be removed");
        return;
    }
    if (!slot_path(path, sizeof(path), slot, ".part")) unlink(path);
    hub_state(c, r);
}

static const char b64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t base64_encode(const unsigned char *in, size_t size, char *out)
{
    size_t i, o = 0;

    for (i = 0; i + 2 < size; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (uint32_t)in[i + 1] << 8 | in[i + 2];
        out[o++] = b64[v >> 18 & 63];
        out[o++] = b64[v >> 12 & 63];
        out[o++] = b64[v >> 6 & 63];
        out[o++] = b64[v & 63];
    }
    if (i < size) {
        uint32_t v = (uint32_t)in[i] << 16 |
                     (i + 1 < size ? (uint32_t)in[i + 1] << 8 : 0);
        out[o++] = b64[v >> 18 & 63];
        out[o++] = b64[v >> 12 & 63];
        out[o++] = i + 1 < size ? b64[v >> 6 & 63] : '=';
        out[o++] = '=';
    }
    out[o] = 0;
    return o;
}

/* GET /radio/firmware/<slot>/<offset>: one base64 chunk, so the owner can keep
 * a copy of the stock backup (or an upload) off the device. */
static void firmware_read(const char *slot, const char *offset_text,
                          struct api_response *r)
{
    char path[512], *end, *data;
    unsigned char *bytes = NULL;
    size_t length = 0, take, used;
    unsigned long long offset;
    int n;

    errno = 0;
    offset = strtoull(offset_text, &end, 10);
    if (!offset_text[0] || *end || errno || offset_text[0] == '-') {
        le_api_target_error(r, 400, LE_INVALID, "offset must be a whole number");
        return;
    }
    if (slot_path(path, sizeof(path), slot, "") ||
        read_whole(path, &bytes, &length, LE_GBL_MAX_BYTES)) {
        le_api_target_error(r, 404, LE_NOT_SUPPORTED, "That firmware is not on the device");
        return;
    }
    if (offset > length) {
        free(bytes);
        le_api_target_error(r, 400, LE_INVALID, "offset is past the end of the file");
        return;
    }
    take = length - offset < HUB_CHUNK_BYTES ? length - offset : HUB_CHUNK_BYTES;
    data = malloc(HUB_CHUNK_BYTES * 2 + 96);
    if (!data) {
        free(bytes);
        le_api_target_error(r, 500, LE_IO, "Out of memory");
        return;
    }
    n = snprintf(data, 96, "{\"offset\":%llu,\"size\":%zu,\"data\":\"", offset, length);
    used = (size_t)n + base64_encode(bytes + offset, take, data + n);
    snprintf(data + used, 3, "\"}");
    le_api_target_ok(r, data);
    free(data);
    free(bytes);
}

void le_api_target_radio_route(struct api_context *c,
                               const struct api_request *q,
                               struct api_response *r)
{
    const char *rest = q->path + strlen("/api/v1/radio");
    char slot[16];
    const char *tail;
    size_t n;

    if (!rest[0]) {
        if (!strcmp(q->method, "GET")) { hub_state(c, r); return; }
        if (!strcmp(q->method, "PUT")) { hub_put(c, q, r); return; }
        le_api_target_method_not_allowed(r);
        return;
    }
    if (strncmp(rest, "/firmware/", 10)) {
        le_api_target_error(r, 404, LE_NOT_SUPPORTED, "Not found");
        return;
    }
    rest += 10;
    n = strcspn(rest, "/");
    if (!n || n >= sizeof(slot)) {
        le_api_target_error(r, 404, LE_NOT_SUPPORTED, "Unknown firmware slot");
        return;
    }
    memcpy(slot, rest, n);
    slot[n] = 0;
    tail = rest[n] == '/' ? rest + n + 1 : NULL;
    if (!slot_file(slot)) {
        le_api_target_error(r, 404, LE_NOT_SUPPORTED, "Unknown firmware slot");
        return;
    }
    if (tail && strcmp(tail, "commit") && !strcmp(q->method, "GET")) {
        firmware_read(slot, tail, r);
        return;
    }
    if (!slot_writable(slot)) {
        le_api_target_error(r, 403, LE_NOT_SUPPORTED,
                            "The stock backup is written only by the device");
        return;
    }
    if (!tail) {
        if (!strcmp(q->method, "POST")) { firmware_chunk(slot, q, r); return; }
        if (!strcmp(q->method, "DELETE")) { firmware_delete(c, slot, r); return; }
        le_api_target_method_not_allowed(r);
        return;
    }
    if (!strcmp(tail, "commit")) {
        if (!strcmp(q->method, "POST")) { firmware_commit(c, slot, r); return; }
        le_api_target_method_not_allowed(r);
        return;
    }
    le_api_target_error(r, 404, LE_NOT_SUPPORTED, "Not found");
}

void le_api_target_radio_defaults(struct api_context *c)
{
    strcpy(c->radio_setting, "off");
    c->radio_zigbee_port = HUB_PORT_DEFAULT;
}

void le_api_target_radio_load(struct api_context *c, const char *saved)
{
    char radio[8];
    long long port;

    if (json_get_string(saved, "radio", radio, sizeof(radio)) == 1 && mode_valid(radio))
        snprintf(c->radio_setting, sizeof(c->radio_setting), "%s", mode_canonical(radio));
    if (json_get_int64(saved, "radio_zigbee_port", &port) == 1 && port_valid(port))
        c->radio_zigbee_port = (int)port;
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
    snprintf(out, size, ",\n  \"radio\": \"%s\",\n  \"radio_zigbee_port\": %d",
             c->radio_setting, c->radio_zigbee_port);
}

int le_api_target_radio_import_check(const char *value)
{
    return mode_valid(value);
}

void le_api_target_radio_import_apply(struct api_context *c, const char *value)
{
    snprintf(c->radio_setting, sizeof(c->radio_setting), "%s", mode_canonical(value));
}
