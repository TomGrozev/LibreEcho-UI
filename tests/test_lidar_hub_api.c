/*
 * Smart Home Hub API (Echo Plus 2nd Gen only).
 *
 * Owner firmware is uploaded in chunks and must be a complete, unencrypted
 * Gecko bootloader image before it is moved into place.  A mode that could
 * flash the radio is refused until the device holds its stock firmware
 * backup, the backup itself is read-only over the API, and the device
 * service's status file is passed through only when it is valid JSON.
 */
#define _POSIX_C_SOURCE 200809L
#include "../src/api.c"
#include "../src/backend_internal.h"
#include "../src/adapter/targets/lidar/gbl_check.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char csrf[] =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
static char root[] = "/tmp/libreecho-hub.XXXXXX";
static char firmware[400], status_file[400];

static void request(struct api_context *api, const char *method, const char *path,
                    const char *body, struct api_response *response)
{
    struct api_request q;

    memset(&q, 0, sizeof(q));
    snprintf(q.path, sizeof(q.path), "%s", path);
    snprintf(q.method, sizeof(q.method), "%s", method);
    snprintf(q.csrf, sizeof(q.csrf), "%s", csrf);
    if (body) {
        q.body = body;
        q.body_len = strlen(body);
    }
    memset(response, 0, sizeof(*response));
    api_handle(api, &q, response);
}

static void put_u32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

/* HEADER, one program tag of `payload` bytes (or an ENC_DATA tag), END. */
static size_t make_gbl(unsigned char *out, size_t payload, int encrypted,
                       int bad_crc)
{
    size_t n = 0, i;

    put_u32(out + n, LE_GBL_TAG_HEADER); put_u32(out + n + 4, 8);
    put_u32(out + n + 8, 0x03000000u); put_u32(out + n + 12, 0);
    n += 16;
    put_u32(out + n, encrypted ? LE_GBL_TAG_ENC_DATA : 0xFE0101FEu);
    put_u32(out + n + 4, (uint32_t)payload);
    n += 8;
    for (i = 0; i < payload; i++) out[n + i] = (unsigned char)(i * 7 + 3);
    n += payload;
    put_u32(out + n, LE_GBL_TAG_END); put_u32(out + n + 4, 4);
    put_u32(out + n + 8, le_gbl_crc32(out, n + 8) ^ (bad_crc ? 1u : 0u));
    return n + 12;
}

static const char alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void encode(const unsigned char *in, size_t size, char *out)
{
    size_t i, o = 0;

    for (i = 0; i < size; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 |
                     (i + 1 < size ? (uint32_t)in[i + 1] << 8 : 0) |
                     (i + 2 < size ? in[i + 2] : 0);
        out[o++] = alphabet[v >> 18 & 63];
        out[o++] = alphabet[v >> 12 & 63];
        out[o++] = i + 1 < size ? alphabet[v >> 6 & 63] : '=';
        out[o++] = i + 2 < size ? alphabet[v & 63] : '=';
    }
    out[o] = 0;
}

static int decode_char(char c)
{
    const char *p = strchr(alphabet, c);
    return p && c ? (int)(p - alphabet) : -1;
}

static size_t decode(const char *in, size_t len, unsigned char *out)
{
    size_t i, o = 0;

    for (i = 0; i + 3 < len; i += 4) {
        int a = decode_char(in[i]), b = decode_char(in[i + 1]);
        int c = in[i + 2] == '=' ? 0 : decode_char(in[i + 2]);
        int d = in[i + 3] == '=' ? 0 : decode_char(in[i + 3]);
        uint32_t v = (uint32_t)a << 18 | (uint32_t)b << 12 | (uint32_t)c << 6 | (uint32_t)d;
        out[o++] = (unsigned char)(v >> 16);
        if (in[i + 2] != '=') out[o++] = (unsigned char)(v >> 8);
        if (in[i + 3] != '=') out[o++] = (unsigned char)v;
    }
    return o;
}

static void chunk(struct api_context *api, const char *slot, size_t offset,
                  const unsigned char *data, size_t size, struct api_response *r)
{
    static char text[12000], body[12200], path[96];

    encode(data, size, text);
    snprintf(body, sizeof(body), "{\"offset\":%zu,\"data\":\"%s\"}", offset, text);
    snprintf(path, sizeof(path), "/api/v1/radio/firmware/%s", slot);
    request(api, "POST", path, body, r);
}

/* Upload in 8 KiB chunks and commit; returns the commit status. */
static int upload(struct api_context *api, const char *slot,
                  const unsigned char *data, size_t size, struct api_response *r)
{
    char path[96];
    size_t offset;

    for (offset = 0; offset < size; offset += 8192) {
        size_t take = size - offset < 8192 ? size - offset : 8192;
        chunk(api, slot, offset, data + offset, take, r);
        assert(r->status == 200);
    }
    snprintf(path, sizeof(path), "/api/v1/radio/firmware/%s/commit", slot);
    request(api, "POST", path, "{}", r);
    return r->status;
}

static void write_file(const char *path, const void *data, size_t size)
{
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(data, 1, size, f) == size && fclose(f) == 0);
}

static int exists(const char *name)
{
    char path[512];
    struct stat st;

    snprintf(path, sizeof(path), "%s/%s", firmware, name);
    return !stat(path, &st);
}

int main(void)
{
    static unsigned char image[40000], back[40000];
    char config[400], path[512];
    struct le_backend *backend = NULL;
    struct api_context api;
    struct api_response r;
    struct stat st;
    size_t size, got;

    assert(mkdtemp(root));
    snprintf(config, sizeof(config), "%s/config.json", root);
    snprintf(firmware, sizeof(firmware), "%s/firmware", root);
    snprintf(status_file, sizeof(status_file), "%s/hub-status.json", root);
    setenv("LE_RADIO_FIRMWARE_DIR", firmware, 1);
    setenv("LE_HUB_STATUS", status_file, 1);
    assert(le_backend_init(&backend, "mock", NULL, NULL, 7) == LE_OK);
    assert(api_init(&api, backend, 1, 0, NULL, NULL, csrf, config, NULL) == 0);

    /* Fresh device: hub off, no backup, no status from the device service. */
    request(&api, "GET", "/api/v1/radio", NULL, &r);
    assert(r.status == 200);
    assert(strstr(r.body, "\"radio\":\"off\""));
    assert(strstr(r.body, "\"zigbee_port\":6638"));
    assert(strstr(r.body, "\"status\":null"));
    assert(strstr(r.body, "\"stock\":{\"present\":false}"));

    /* No mode that could flash the radio before the stock backup exists. */
    request(&api, "PUT", "/api/v1/radio", "{\"radio\":\"zigbee\"}", &r);
    assert(r.status == 409 && strstr(r.body, "backed up"));
    assert(!strcmp(api.radio_setting, "off"));
    request(&api, "PUT", "/api/v1/radio", "{\"radio\":\"off\"}", &r);
    assert(r.status == 200);

    /* The backup slot is never writable over the API. */
    size = make_gbl(image, 100, 0, 0);
    chunk(&api, "stock", 0, image, size, &r);
    assert(r.status == 403);
    request(&api, "POST", "/api/v1/radio/firmware/stock/commit", "{}", &r);
    assert(r.status == 403);
    request(&api, "DELETE", "/api/v1/radio/firmware/stock", NULL, &r);
    assert(r.status == 403);
    request(&api, "POST", "/api/v1/radio/firmware/bogus", "{}", &r);
    assert(r.status == 404);
    request(&api, "GET", "/api/v1/radio/other", NULL, &r);
    assert(r.status == 404);

    /* A multi-chunk Thread upload; a chunk at the wrong offset is refused. */
    size = make_gbl(image, 20000, 0, 0);
    chunk(&api, "thread", 0, image, 8192, &r);
    assert(r.status == 200 && strstr(r.body, "\"staged_bytes\":8192"));
    chunk(&api, "thread", 4096, image + 4096, 8192, &r);
    assert(r.status == 409);
    assert(upload(&api, "thread", image, size, &r) == 200);
    assert(strstr(r.body, "\"thread\":{\"present\":true,\"size\":20036"));
    snprintf(path, sizeof(path), "%s/lidar-ot-rcp.gbl", firmware);
    assert(!stat(path, &st) && (st.st_mode & 0777) == 0600);
    assert(!stat(firmware, &st) && (st.st_mode & 0777) == 0700);
    assert(!exists("lidar-ot-rcp.gbl.part"));

    /* Damaged, encrypted, truncated and padded images are refused and the
     * staging file removed; the slot keeps the previous good image. */
    size = make_gbl(image, 300, 0, 1);
    assert(upload(&api, "zigbee", image, size, &r) == 422);
    assert(strstr(r.body, "checksum"));
    assert(!exists("zigbee-ncp.gbl") && !exists("zigbee-ncp.gbl.part"));
    size = make_gbl(image, 300, 1, 0);
    assert(upload(&api, "zigbee", image, size, &r) == 422);
    assert(strstr(r.body, "encrypted"));
    size = make_gbl(image, 300, 0, 0);
    assert(upload(&api, "zigbee", image, size - 12, &r) == 422);
    assert(strstr(r.body, "no end tag"));
    image[size] = 0;
    assert(upload(&api, "zigbee", image, size + 1, &r) == 422);
    assert(strstr(r.body, "after the end tag"));
    memcpy(back, "not a gbl at all, just some text that is long enough to pass the size floor....", 80);
    assert(upload(&api, "thread", back, 80, &r) == 422);
    assert(strstr(r.body, "header"));
    assert(exists("lidar-ot-rcp.gbl"));
    assert(upload(&api, "zigbee", image, size, &r) == 200);
    assert(exists("zigbee-ncp.gbl"));

    /* Thread still needs the backup; once it exists every mode works. */
    request(&api, "PUT", "/api/v1/radio", "{\"radio\":\"thread\"}", &r);
    assert(r.status == 409);
    size = make_gbl(image, 30000, 0, 0);
    snprintf(path, sizeof(path), "%s/stock-zigbee.gbl", firmware);
    write_file(path, image, size);
    request(&api, "PUT", "/api/v1/radio", "{\"radio\":\"thread\"}", &r);
    assert(r.status == 200 && strstr(r.body, "\"radio\":\"thread\""));

    /* The Thread image cannot be removed while Thread is the saved mode. */
    request(&api, "DELETE", "/api/v1/radio/firmware/thread", NULL, &r);
    assert(r.status == 409);
    assert(exists("lidar-ot-rcp.gbl"));

    /* Zigbee with a custom bridge port; the port is range-checked and both
     * values survive a reload of the saved configuration. */
    request(&api, "PUT", "/api/v1/radio", "{\"radio\":\"zigbee\",\"zigbee_port\":80}", &r);
    assert(r.status == 400 && !strcmp(api.radio_setting, "thread"));
    request(&api, "PUT", "/api/v1/radio", "{\"radio\":\"zigbee\",\"zigbee_port\":7000}", &r);
    assert(r.status == 200 && strstr(r.body, "\"zigbee_port\":7000"));
    request(&api, "DELETE", "/api/v1/radio/firmware/thread", NULL, &r);
    assert(r.status == 200 && strstr(r.body, "\"thread\":{\"present\":false}"));
    {
        struct api_context again;

        assert(api_init(&again, backend, 1, 0, NULL, NULL, csrf, config, NULL) == 0);
        assert(!strcmp(again.radio_setting, "zigbee"));
        assert(again.radio_zigbee_port == 7000);
    }

    /* The stock backup can be downloaded chunk by chunk, byte for byte. */
    for (got = 0; got < size;) {
        const char *data;
        char *end;

        snprintf(path, sizeof(path), "/api/v1/radio/firmware/stock/%zu", got);
        request(&api, "GET", path, NULL, &r);
        assert(r.status == 200);
        assert(strstr(r.body, "\"size\":30036"));
        data = strstr(r.body, "\"data\":\"");
        assert(data);
        data += 8;
        end = strchr(data, '"');
        assert(end);
        got += decode(data, (size_t)(end - data), back + got);
    }
    assert(got == size && !memcmp(back, image, size));
    request(&api, "GET", "/api/v1/radio/firmware/stock/40000", NULL, &r);
    assert(r.status == 400);
    request(&api, "GET", "/api/v1/radio/firmware/stock/-1", NULL, &r);
    assert(r.status == 400);
    request(&api, "GET", "/api/v1/radio/firmware/thread/0", NULL, &r);
    assert(r.status == 404);

    /* The device service's status is passed through only as valid JSON. */
    write_file(status_file, "{\"mode\":\"zigbee\",\"state\":\"running\"}", 35);
    request(&api, "GET", "/api/v1/radio", NULL, &r);
    assert(strstr(r.body, "\"status\":{\"mode\":\"zigbee\",\"state\":\"running\"}"));
    write_file(status_file, "{\"mode\":", 8);
    request(&api, "GET", "/api/v1/radio", NULL, &r);
    assert(strstr(r.body, "\"status\":null"));

    le_backend_destroy(backend);
    puts("smart home hub api: upload, validation, backup safety and status: ok");
    return 0;
}
