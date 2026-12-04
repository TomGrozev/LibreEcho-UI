/*
 * LibreEcho Bluetooth profile service layer (SDP / AVDTP A2DP-SINK / AVRCP).
 *
 * The MT8163 kernel HCI transport exposes raw L2CAP sockets; this layer
 * registers the userspace profile endpoints on top of them:
 *
 *   - SDP server            PSM 0x0001  (service discovery)
 *   - AVDTP signaling/media PSM 0x0019  (A2DP-SINK stream endpoint)
 *   - AVRCP target          PSM 0x0017  (AVCTP control + browsing)
 *
 * Decoded SBC audio is written as S16_LE/48 kHz/stereo PCM to the shared
 * media bus consumed by the audio engine.  All inbound lengths are
 * bounds-checked; malformed requests are rejected.
 *
 * The SBC codec is the vendored BlueZ library under src/adapter/bt-sbc/
 * (SPDX-License-Identifier: LGPL-2.1-or-later).
 */
#ifndef LIBREECHO_BT_PROFILE_H
#define LIBREECHO_BT_PROFILE_H

#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

/* Maximum file descriptors the profile layer can poll on. */
#define LE_PROFILE_MAX_FDS 24

struct le_profiles;

struct le_profiles {
    int sdp_listener;
    int avdtp_listener;
    int avrcp_listener;
    int spp_listener;
    int media_bus_fd;
    int registered_sdp;
    int registered_a2dp_sink;
    int registered_avrcp;
    int registered_spp;
    int stream_active;
    uint64_t media_frames_written;
    int volume_percent;                 /* speaker master 0..100, -1 unknown */
    int (*volume_set)(void *context, int percent);
    void *volume_context;
    void *sessions;
    /*
     * Wall-clock state for Alexa Gadgets on SPP.  Set only through
     * le_profile_spp_enable(); NULL while gadget hosting is off (the default),
     * and then no SPP record, listener, dial or session exists.
     */
    struct le_gadget *gadget;
    /* Called once a gadget has answered Discover, with its address (6 bytes,
     * MGMT order), so btd can remember it as a known gadget. */
    void (*gadget_answered)(void *context, const uint8_t *address);
    void *gadget_context;
    char service_name[64];
};

/*
 * Open the profile listeners.  service_name is used for the SDP service
 * name attribute.  Returns 0 when at least the SDP listener registered.
 */
int le_profile_open(struct le_profiles *p, const char *service_name);
void le_profile_close(struct le_profiles *p);

/*
 * Append the profile file descriptors to pollfds (up to max_fds) and return
 * the number added.  fd_map receives opaque indices consumed by
 * le_profile_poll_events.
 */
/*
 * Turn gadget hosting on (`gadget` non-NULL) or off (NULL).  On: listen on
 * RFCOMM 4 and publish the SPP SDP record.  Off: close the listener, every
 * gadget session and any dial in progress, and withdraw the record.  Returns
 * 0 when the requested state is in force (the record is published only while
 * the listener is up; outbound dials work without it).
 */
int le_profile_spp_enable(struct le_profiles *p, struct le_gadget *gadget);
int le_profile_spp_enabled(const struct le_profiles *p);

/*
 * Start a non-blocking RFCOMM 4 dial to `address` and push the connect
 * sequence once the link is up.  The clock never opens the data channel
 * itself: it becomes connectable, waits to be called, and only answers once
 * Discover arrives (PROTOCOL.md section 2).  The caller decides that the
 * address is a gadget; this never blocks: the in-progress socket joins the
 * poll set and completes in le_profile_poll_events().  Returns 0 when a dial
 * is in progress or a session to the same address already exists, -1 when
 * hosting is off or no slot is free.  A session that has answered Discover
 * is never closed to make room; only a slot that never answered is reused.
 */
int le_profile_spp_connect(struct le_profiles *p, const uint8_t *address,
                           int type);

/* True while a gadget session has had the connect sequence (timerd worth
 * polling), and while one has answered Discover (a clock is connected). */
int le_profile_spp_session_open(const struct le_profiles *p);
int le_profile_spp_connected(const struct le_profiles *p);

/*
 * Housekeeping for one loop pass: reap dials and handshakes that timed out,
 * and send the half-hour timeinfo.  Cheap; call it every pass.
 */
void le_profile_spp_tick(struct le_profiles *p, time_t now);

/*
 * The owner asked to re-set the clock: forget the stored timeinfo and send a
 * fresh one to every open session now.  With no session, the next connect
 * sends it.  Returns -1 while hosting is off.
 */
int le_profile_spp_resync(struct le_profiles *p);

/*
 * Mirror timerd's timers onto the clock as SetAlert directives.  `timers_json`
 * is timerd's "list" response; pass NULL to clear.  Called after connect and
 * whenever the timer set changes.
 */
void le_profile_spp_sync_alerts(struct le_profiles *p, const char *timers_json);

/* Re-send timeinfo once per half-hour slot (now / 1800), like a real Echo.
 * Only while a session is open; the stored copy is written after a send. */
void le_profile_spp_refresh_time(struct le_profiles *p, time_t now);

int le_profile_poll_setup(struct le_profiles *p, struct pollfd *pollfds,
                          int max_fds, int *fd_map);
void le_profile_poll_events(struct le_profiles *p, const struct pollfd *pollfds,
                            const int *fd_map, int count);

/*
 * AVRCP absolute volume (category 2).  The handler applies a phone's
 * SetAbsoluteVolume to the speaker master (returns 0 on success); btd reports
 * local master changes with le_profile_set_local_volume so registered phones
 * receive VOLUME_CHANGED.
 */
void le_profile_set_volume_handler(struct le_profiles *p,
                                   int (*set)(void *context, int percent),
                                   void *context);
void le_profile_set_local_volume(struct le_profiles *p, int percent);

int le_profile_registered_sdp(const struct le_profiles *p);
int le_profile_registered_a2dp_sink(const struct le_profiles *p);
int le_profile_registered_avrcp(const struct le_profiles *p);
/* True when the SPP record is registered and RFCOMM channel 4 is served;
 * always false while gadget hosting is off. */
int le_profile_registered_spp(const struct le_profiles *p);
int le_profile_stream_active(const struct le_profiles *p);

#define LE_A2DP_DELAY_START_TENTHS 3375U

long le_profile_a2dp_queued_frames(int fd);
uint16_t le_profile_a2dp_delay_tenths(uint64_t queued_frames);
int le_profile_a2dp_delay_report_due(uint64_t now_ms,
                                     uint64_t streaming_since_ms,
                                     uint64_t sent_at_ms, uint16_t sent,
                                     uint16_t value);

/*
 * Host-test seam.  le_profile_test_init builds the record set and session
 * slots without binding any L2CAP socket; le_profile_test_sdp_exchange feeds
 * one SDP PDU through the server logic over a socketpair and returns the
 * complete response bytes (or -1).  These make the SDP wire format
 * regression-testable on hosts without a Bluetooth controller.
 */
int le_profile_test_init(struct le_profiles *p, const char *service_name);
void le_profile_test_cleanup(struct le_profiles *p);
ssize_t le_profile_test_sdp_exchange(struct le_profiles *p,
                                     const uint8_t *request, size_t request_len,
                                     uint8_t *response, size_t response_max);
ssize_t le_profile_test_avdtp_exchange(struct le_profiles *p,
                                       const uint8_t *request,
                                       size_t request_len,
                                       uint8_t *response,
                                       size_t response_max);
ssize_t le_profile_test_avdtp_exchange_followup(struct le_profiles *p,
                                                const uint8_t *request,
                                                size_t request_len,
                                                uint8_t *response,
                                                size_t response_max,
                                                uint8_t *followup,
                                                size_t followup_max,
                                                ssize_t *followup_len);
/* Read back the SBC block length, subband and allocation values negotiated by
 * the first AVDTP session's SET_CONFIGURATION (raw sbc_struct codes).
 * Returns 0 when a codec was configured, -1 otherwise. */
int le_profile_test_avdtp_sbc_byte3(const struct le_profiles *p,
                                    uint8_t *blocks, uint8_t *subbands,
                                    uint8_t *allocation);
ssize_t le_profile_test_avrcp_exchange(struct le_profiles *p,
                                       const uint8_t *request,
                                       size_t request_len,
                                       uint8_t *response,
                                       size_t response_max);

/* Register VOLUME_CHANGED, then apply a local master change; returns the
 * CHANGED notification bytes (interim receives the interim response). */
ssize_t le_profile_test_avrcp_local_volume(struct le_profiles *p,
                                           const uint8_t *request,
                                           size_t request_len, int percent,
                                           uint8_t *interim,
                                           size_t interim_max,
                                           uint8_t *changed,
                                           size_t changed_max);

#endif /* LIBREECHO_BT_PROFILE_H */
