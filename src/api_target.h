#ifndef LIBREECHO_API_TARGET_H
#define LIBREECHO_API_TARGET_H
/* API behaviour hooks for an image that implements the radio setting.  The
 * Makefile compiles src/adapter/targets/<target>/api_radio.c and defines
 * LE_RADIO_API only for such a target; without it the shared API has no route
 * and writes no "radio" key.  The shared API calls the hooks; it never asks at
 * runtime which product it is running on. */
#include <stddef.h>

struct api_context;
struct api_request;
struct api_response;

/* Serve /api/v1/radio and everything below it (Smart Home Hub). */
void le_api_target_radio_route(struct api_context*, const struct api_request*,
                               struct api_response*);
/* Append the "radio" configuration item.  Returns 0 on success (including
 * "nothing to append") and -1 when the output buffer is full. */
int le_api_target_radio_configuration_item(struct api_context*, char *out,
                                           size_t size, size_t *used,
                                           int *first);
/* Write the persisted-config suffix for the radio key, empty when absent. */
void le_api_target_radio_persist_key(struct api_context*, char *out,
                                     size_t size);
/* Set the radio defaults before the saved configuration is read. */
void le_api_target_radio_defaults(struct api_context*);
/* Read the radio keys from the saved configuration text. */
void le_api_target_radio_load(struct api_context*, const char *saved);
/* Validate an imported or restored "radio" value: nonzero if acceptable. */
int le_api_target_radio_import_check(const char *value);
/* Apply a value that le_api_target_radio_import_check() accepted. */
void le_api_target_radio_import_apply(struct api_context*, const char *value);

/* Helpers the target route calls back into the shared API. */
void le_api_target_ok(struct api_response*, const char *data);
void le_api_target_error(struct api_response*, int status, int rc,
                         const char *message);
void le_api_target_method_not_allowed(struct api_response*);
int le_api_target_configuration_string(char *out, size_t size, size_t *used,
                                       int *first, const char *key,
                                       const char *value);
#endif
