/* /api/v1/timers and /api/v1/alarms must report the same time for an alarm (#516). A repeating alarm shows the
   time it is set for, not the instant it will next ring, which after a snooze or a zone change is a different
   wall-clock time. The mock backend cannot ring an alarm, so a zone change stands in for the snooze instant. */
#include "../src/api.h"
#include "../src/json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures;
static const char *config_path = "/tmp/libreecho-alarm-time-test.json";
static const char csrf[] = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

#define CHECK(condition, message) do { \
    if (!(condition)) { fprintf(stderr, "FAIL: %s\n", message); failures++; } \
    else printf("ok: %s\n", message); } while (0)

static int request(struct api_context *context, const char *method, const char *path,
                   const char *body, struct api_response *response)
{
    struct api_request query;

    memset(&query, 0, sizeof(query));
    snprintf(query.method, sizeof(query.method), "%s", method);
    snprintf(query.path, sizeof(query.path), "%s", path);
    snprintf(query.csrf, sizeof(query.csrf), "%s", csrf);
    query.body = body ? body : "";
    query.body_len = strlen(query.body);
    memset(response, 0, sizeof(*response));
    api_handle(context, &query, response);
    return response->status;
}

int main(void)
{
    struct api_context context;
    struct le_backend *backend;
    struct api_response response;
    const char *timers_time, *alarms_time;

    setenv("TZ", "UTC0", 1);
    tzset();
    unlink(config_path);
    if (le_backend_init(&backend, "mock", NULL, NULL, 7) != LE_OK ||
        api_init(&context, backend, 1, 1, NULL, NULL, csrf, config_path, NULL) != 0) {
        fprintf(stderr, "FAIL: set up the mock backend\n");
        return 1;
    }
    CHECK(request(&context, "POST", "/api/v1/alarms",
                  "{\"time\":\"06:45\",\"days\":\"daily\"}", &response) == 201,
          "create a daily alarm at 06:45");
    setenv("TZ", "JST-9", 1);   /* the next ring is now 15:45 on the wall clock the web daemon sees */
    tzset();
    CHECK(request(&context, "GET", "/api/v1/alarms", NULL, &response) == 200, "list alarms");
    alarms_time = strstr(response.body, "\"time\":\"06:45\"");
    CHECK(alarms_time != NULL, "/alarms reports the time the alarm is set for");
    CHECK(request(&context, "GET", "/api/v1/timers", NULL, &response) == 200, "list timers");
    timers_time = strstr(response.body, "\"time\":\"06:45\"");
    CHECK(timers_time != NULL, "/timers reports the same time for the same alarm");
    /* An unknown microphone_mix names the valid values (#516). */
    CHECK(request(&context, "PUT", "/api/v1/audio", "{\"microphone_mix\":\"surround\"}", &response) == 400 &&
              strstr(response.body, "beamformer, average or single") != NULL,
          "an invalid microphone_mix lists the valid values");
    CHECK(request(&context, "PUT", "/api/v1/audio", "{\"microphone_mix\":\"average\"}", &response) == 200,
          "a valid microphone_mix is still accepted");
    le_backend_destroy(backend);
    unlink(config_path);
    return failures ? 1 : 0;
}
