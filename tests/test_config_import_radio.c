/*
 * The radio setting rides in the exported configuration and in config import:
 * a document may omit it (the Smart Home Hub stays "off") or carry one of
 * the values the owner can choose, but an unknown value is rejected before
 * anything is written.  "none", stored by earlier builds, is read as "off". It is only persisted in an image that implements the
 * radio API, so other targets' exports stay byte-identical.
 *
 * LE_RADIO_API links the target implementation and enables the route in the
 * shared API; without it the route must answer 404 and no "radio" key may be
 * written.
 */
#define _POSIX_C_SOURCE 200809L
#include "../src/api.c"
#include "../src/backend_internal.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static const char csrf[] =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

static void add_radio(const char *src, const char *value, char *out, size_t size)
{
    const char *key = strstr(src, "\"radio\": \"");
    if (key != NULL) {
        const char *start = key + strlen("\"radio\": \"");
        const char *end = strchr(start, '"');
        assert(end != NULL);
        assert(snprintf(out, size, "%.*s%s%s", (int)(start - src), src,
                        value, end) < (int)size);
        return;
    }
    {
        const char *brace = strrchr(src, '}');
        assert(brace != NULL);
        assert(snprintf(out, size, "%.*s,\n  \"radio\": \"%s\"%s",
                        (int)(brace - src), src, value, brace) < (int)size);
    }
}

static void request_radio(struct api_context *api, const char *method,
                          const char *body, struct api_response *response)
{
    struct api_request request;

    memset(&request, 0, sizeof(request));
    snprintf(request.path, sizeof(request.path), "/api/v1/radio");
    snprintf(request.method, sizeof(request.method), "%s", method);
    snprintf(request.csrf, sizeof(request.csrf), "%s", csrf);
    if (body != NULL) {
        request.body = body;
        request.body_len = strlen(body);
    }
    memset(response, 0, sizeof(*response));
    api_handle(api, &request, response);
}

int main(void)
{
    char dir[] = "/tmp/libreecho-import.XXXXXX";
    char path[384], firmware[400], stock[440], exported[8192], document[8192];
    struct le_backend *backend = NULL;
    struct api_context api;
    struct api_response response;
#ifdef LE_RADIO_API
    struct stat st;
#endif
    FILE *file;
    size_t length;

    assert(mkdtemp(dir));
    snprintf(path, sizeof(path), "%s/config.json", dir);
    /* Selecting a radio mode needs the device's stock firmware backup. */
    snprintf(firmware, sizeof(firmware), "%s/firmware", dir);
    snprintf(stock, sizeof(stock), "%s/stock-zigbee.gbl", firmware);
    assert(mkdir(firmware, 0700) == 0);
    file = fopen(stock, "wb");
    assert(file != NULL && fputs("stock", file) >= 0 && fclose(file) == 0);
    setenv("LE_RADIO_FIRMWARE_DIR", firmware, 1);
    setenv("LE_HUB_STATUS", "/nonexistent/hub-status.json", 1);
    assert(le_backend_init(&backend, "mock", NULL, NULL, 7) == LE_OK);
    assert(api_init(&api, backend, 1, 0, NULL, NULL, csrf, path, NULL) == 0);

    assert(configuration_json(&api, exported, sizeof(exported)) == 0);
    {
        int schema = 0;

        assert(json_get_int(exported, "schema_version", &schema) == 1);
        assert(schema == 1);
    }
#ifdef LE_RADIO_API
    assert(strstr(exported, "\"radio\": \"off\"") != NULL);
#else
    /* A product without an EFR32 exports no radio key. */
    assert(strstr(exported, "\"radio\":") == NULL);
#endif

    /* A malformed document is rejected before anything is written. */
    assert(import_configuration(&api, "{}", 2) == LE_INVALID);
#ifdef LE_RADIO_API
    assert(!strcmp(api.radio_setting, "off"));
#endif

    /* radio is optional and defaults to off. */
    add_radio(exported, "thread", document, sizeof(document));
    assert(import_configuration(&api, document, strlen(document)) == LE_OK);
#ifdef LE_RADIO_API
    assert(!strcmp(api.radio_setting, "thread"));
    /* A present value must be one this build implements. */
    add_radio(exported, "bogus", document, sizeof(document));
    assert(import_configuration(&api, document, strlen(document)) ==
           LE_INVALID);
    assert(!strcmp(api.radio_setting, "thread"));
    /* Zigbee is a supported mode. */
    add_radio(exported, "zigbee", document, sizeof(document));
    assert(import_configuration(&api, document, strlen(document)) == LE_OK);
    assert(!strcmp(api.radio_setting, "zigbee"));
    /* The legacy "none" is restored as "off". */
    add_radio(exported, "none", document, sizeof(document));
    assert(import_configuration(&api, document, strlen(document)) == LE_OK);
    assert(!strcmp(api.radio_setting, "off"));
    add_radio(exported, "thread", document, sizeof(document));
    assert(import_configuration(&api, document, strlen(document)) == LE_OK);
    length = (size_t)config_read(path, document, sizeof(document));
    assert(length > 0 && strstr(document, "\"radio\": \"thread\"") != NULL);
    assert(stat(path, &st) == 0);
    assert(S_ISREG(st.st_mode));
    assert((st.st_mode & 0777) == 0600);

    /* The imported document survives a re-export unchanged in the fields the
     * restore is responsible for. */
    {
        char again[8192];

        assert(configuration_json(&api, again, sizeof(again)) == 0);
        assert(strstr(again, "\"schema_version\": 1") != NULL);
        assert(strstr(again, "\"volume\":") != NULL);
        assert(strstr(again, "\"radio\": \"thread\"") != NULL);
    }

    /* The endpoint exists only in an image with the radio API and rejects a
     * value outside the enum before it is stored. */
    request_radio(&api, "GET", NULL, &response);
    assert(response.status == 200);
    assert(strstr(response.body, "\"radio\":\"thread\"") != NULL);

    request_radio(&api, "PUT", "{\"radio\":\"bogus\"}", &response);
    assert(response.status == 400);
    assert(!strcmp(api.radio_setting, "thread"));

    request_radio(&api, "PUT", "{\"radio\":\"zigbee\"}", &response);
    assert(response.status == 200);
    assert(strstr(response.body, "\"radio\":\"zigbee\"") != NULL);
    length = (size_t)config_read(path, document, sizeof(document));
    assert(length > 0 && strstr(document, "\"radio\": \"zigbee\"") != NULL);

    request_radio(&api, "PUT", "{\"radio\":\"none\"}", &response);
    assert(response.status == 200);
    assert(strstr(response.body, "\"radio\":\"off\"") != NULL);
    assert(!strcmp(api.radio_setting, "off"));

    /* Thread needs owner firmware first; the setting is unchanged. */
    request_radio(&api, "PUT", "{\"radio\":\"thread\"}", &response);
    assert(response.status == 409);
    assert(!strcmp(api.radio_setting, "off"));
    snprintf(stock, sizeof(stock), "%s/lidar-ot-rcp.gbl", firmware);
    file = fopen(stock, "wb");
    assert(file != NULL && fputs("rcp", file) >= 0 && fclose(file) == 0);
    request_radio(&api, "PUT", "{\"radio\":\"thread\"}", &response);
    assert(response.status == 200);
    assert(strstr(response.body, "\"radio\":\"thread\"") != NULL);
    assert(!strcmp(api.radio_setting, "thread"));

    /* A "none" value left by an older build loads as "off". */
    {
        struct api_context restored;
        FILE *stale;

        add_radio(exported, "none", document, sizeof(document));
        stale = fopen(path, "w");
        assert(stale != NULL);
        assert(fwrite(document, 1, strlen(document), stale) ==
               strlen(document));
        assert(fclose(stale) == 0);
        assert(api_init(&restored, backend, 1, 0, NULL, NULL, csrf, path,
                        NULL) == 0);
        assert(!strcmp(restored.radio_setting, "off"));
        request_radio(&restored, "GET", NULL, &response);
        assert(response.status == 200);
        assert(strstr(response.body, "\"radio\":\"off\"") != NULL);
    }
#else
    /* An image without the radio API drops an imported value. */
    length = (size_t)config_read(path, document, sizeof(document));
    assert(length > 0);
    assert(strstr(document, "\"radio\"") == NULL);

    /* The endpoint is absent from a product without an EFR32. */
    request_radio(&api, "GET", NULL, &response);
    assert(response.status == 404);
    request_radio(&api, "PUT", "{\"radio\":\"thread\"}", &response);
    assert(response.status == 404);
#endif

    file = fopen(path, "r");
    assert(file != NULL);
    fclose(file);
    remove(path);
    remove(stock);
    snprintf(stock, sizeof(stock), "%s/stock-zigbee.gbl", firmware);
    remove(stock);
    rmdir(firmware);
    rmdir(dir);
    le_backend_destroy(backend);
#ifdef LE_RADIO_API
    puts("config import: Lidar radio round-trips through import and export: ok");
#else
    puts("config import: radio stays absent without a target radio: ok");
#endif
    return 0;
}
