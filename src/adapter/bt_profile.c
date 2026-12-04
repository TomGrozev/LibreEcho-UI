/*
 * LibreEcho Bluetooth profile service layer implementation.
 *
 * Implements the userspace profile endpoints documented in bt_profile.h:
 * an SDP server, an AVDTP A2DP-SINK stream endpoint, and an AVRCP target.
 * See bt_profile.h for the design notes; the BlueZ specification constants
 * used here follow AVDTP 1.3, AVRCP 1.6, and SDP 3.0.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "adapter.h"
#include "bt_profile.h"
#include "bt_agt.h"
#include "bt_gadget.h"
#include "bt-sbc/sbc.h"
#include "log.h"
#include "radio_resample.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define LE_BTPROTO_L2CAP 0
#define LE_PSM_SDP 0x0001
#define LE_PSM_AVRCP 0x0017
#define LE_PSM_AVDTP 0x0019

#define LE_SOL_L2CAP 6
#define LE_L2CAP_OPTIONS 0x01
#define LE_L2CAP_IMTU 1024

/* AVDTP constants (A2DP transport profile, AVDTP 1.3). */
#define LE_AVDTP_MSG_COMMAND 0
#define LE_AVDTP_MSG_GENERAL_REJECT 1
#define LE_AVDTP_MSG_ACCEPT 2
#define LE_AVDTP_MSG_REJECT 3

#define LE_AVDTP_DISCOVER 0x01
#define LE_AVDTP_GET_CAPABILITIES 0x02
#define LE_AVDTP_SET_CONFIGURATION 0x03
#define LE_AVDTP_GET_CONFIGURATION 0x04
#define LE_AVDTP_RECONFIGURE 0x05
#define LE_AVDTP_OPEN 0x06
#define LE_AVDTP_START 0x07
#define LE_AVDTP_CLOSE 0x08
#define LE_AVDTP_SUSPEND 0x09
#define LE_AVDTP_ABORT 0x0A
#define LE_AVDTP_SECURITY_CONTROL 0x0B
#define LE_AVDTP_GET_ALL_CAPABILITIES 0x0C
#define LE_AVDTP_DELAY_REPORT 0x0D

#define LE_AVDTP_PKT_SINGLE 0
#define LE_AVDTP_PKT_START 1
#define LE_AVDTP_PKT_CONTINUE 2
#define LE_AVDTP_PKT_END 3

#define LE_AVDTP_CAT_MEDIA_TRANSPORT 0x01
#define LE_AVDTP_CAT_MEDIA_CODEC 0x07
#define LE_AVDTP_CAT_DELAY_REPORTING 0x08

#define LE_AVDTP_MEDIA_TYPE_AUDIO 0
#define LE_AVDTP_CODEC_SBC 0x00

#define LE_AVDTP_ERR_BAD_HEADER 0x01
#define LE_AVDTP_ERR_BAD_LENGTH 0x02
#define LE_AVDTP_ERR_BAD_ACP_SEID 0x03
#define LE_AVDTP_ERR_BAD_STATE 0x19
#define LE_AVDTP_ERR_BAD_CAPABILITIES 0x1b
#define LE_AVDTP_ERR_UNSUP_CAPABILITY 0x27

#define LE_AVDTP_SEID 1U
#define LE_MEDIA_RATE 48000
#define LE_MEDIA_CHUNK_FRAMES 512
#define LE_MEDIA_FIFO "/run/libreecho-audio/media.pcm"
#define LE_MEDIA_FRAME_BYTES 4

#define LE_A2DP_DELAY_REMAINDER_FRAMES 5200U
#define LE_A2DP_DELAY_MAX_TENTHS 10000U
#define LE_A2DP_DELAY_SETTLE_MS 3000U
#define LE_A2DP_DELAY_UPDATE_MS 1000U
#define LE_A2DP_DELAY_STEP_TENTHS 200U

/* AVRCP / AVCTP constants (AVRCP 1.6, AVCTP 1.4). */
#define LE_AVRCP_PID_CONTROL 0x110E
#define LE_AVRCP_COMPANY_BLUETOOTH 0x001958
#define LE_AVRCP_PDU_GET_CAPABILITIES 0x10
#define LE_AVRCP_PDU_GET_ELEMENT_ATTRIBUTES 0x20
#define LE_AVRCP_PDU_REGISTER_NOTIFICATION 0x31
#define LE_AVRCP_PDU_SET_ABSOLUTE_VOLUME 0x50
#define LE_CAP_ID_COMPANIES 0x02
#define LE_CAP_ID_EVENTS 0x03
#define LE_AVRCP_EVENT_PLAYBACK_STATUS 0x01
#define LE_AVRCP_EVENT_VOLUME_CHANGED 0x0d
#define LE_AVRCP_STATUS_CHANGED 0x0d
#define LE_AVRCP_STATUS_STABLE 0x0c
#define LE_AVRCP_STATUS_NOT_IMPLEMENTED 0x08
#define LE_AVRCP_STATUS_ACCEPTED 0x09
#define LE_AVRCP_STATUS_REJECTED 0x0a
#define LE_AVRCP_STATUS_INTERIM 0x0f

/* SDP constants (SDP 3.0). */
#define LE_SDP_DE_NIL 0x00
#define LE_SDP_DE_UINT16 0x09
#define LE_SDP_DE_UINT32 0x0a
#define LE_SDP_DE_TEXT8 0x25
#define LE_SDP_DE_UUID16 0x19
#define LE_SDP_DE_SEQUENCE 0x35

#define LE_SDP_PDU_ERROR 0x01
#define LE_SDP_PDU_SERVICE_SEARCH 0x02
#define LE_SDP_PDU_SERVICE_ATTR 0x04
#define LE_SDP_PDU_SERVICE_SEARCH_ATTR 0x06
/* Response PDU identifiers differ from their request counterparts. */
#define LE_SDP_PDU_SERVICE_SEARCH_RSP 0x03
#define LE_SDP_PDU_SERVICE_ATTR_RSP 0x05
#define LE_SDP_PDU_SERVICE_SEARCH_ATTR_RSP 0x07
#define LE_SDP_ERROR_INVALID_RECORD_HANDLE 0x0002
#define LE_SDP_ERROR_INVALID_SYNTAX 0x0003

#define LE_SDP_RECORD_SERVER 0x00000000u
#define LE_SDP_RECORD_BROWSE 0x00010000u
#define LE_SDP_RECORD_A2DP_SINK 0x00010001u
#define LE_SDP_RECORD_AVRCP 0x00010002u
#define LE_SDP_RECORD_PNP 0x00010004u
#define LE_SDP_RECORD_SPP 0x00010005u

/* RFCOMM channel the Alexa Gadget transport uses (Amazon AGT: channel 4). */
#define LE_SPP_RFCOMM_CHANNEL 4
#define LE_SDP_SPP_SLOT 5

#define LE_SDP_ATTR_HANDLE 0x0000
#define LE_SDP_ATTR_CLASS_ID_LIST 0x0001
#define LE_SDP_ATTR_RECORD_STATE 0x0002
#define LE_SDP_ATTR_PROTOCOL_LIST 0x0004
#define LE_SDP_ATTR_BROWSE_LIST 0x0005
#define LE_SDP_ATTR_SERVICE_NAME 0x0100
#define LE_SDP_ATTR_PROFILE_LIST 0x0009
#define LE_SDP_ATTR_VERSION_NUMBER_LIST 0x0200
#define LE_SDP_ATTR_SERVICE_DATABASE_STATE 0x0201
#define LE_SDP_ATTR_FEATURES 0x0311
#define LE_SDP_ATTR_DID_SPECIFICATION_ID 0x0200
#define LE_SDP_ATTR_DID_VENDOR_ID 0x0201
#define LE_SDP_ATTR_DID_PRODUCT_ID 0x0202
#define LE_SDP_ATTR_DID_VERSION 0x0203
#define LE_SDP_ATTR_DID_PRIMARY_RECORD 0x0204
#define LE_SDP_ATTR_DID_VENDOR_ID_SOURCE 0x0205

/* Device Identification Profile identity for the Echo 2nd-gen hardware
 * carrying LibreEcho.  The vendor/product pair is the underlying Lab126 USB
 * identity; the version is the Device ID profile version, not the OS version. */
#define LE_DID_SPECIFICATION_ID 0x0103
#define LE_DID_VENDOR_ID 0x1949
#define LE_DID_PRODUCT_ID 0x7232
#define LE_DID_VERSION 0x0100
#define LE_DID_VENDOR_ID_SOURCE_USB 0x0002

struct sockaddr_l2_local {
    sa_family_t l2_family;
    unsigned short l2_psm;
    uint8_t l2_bdaddr[6];
    unsigned short l2_cid;
    uint8_t l2_bdaddr_type;
};

/* RFCOMM (BTPROTO_RFCOMM = 3): the kernel serves the protocol. */
#define LE_BTPROTO_RFCOMM 3

struct sockaddr_rc_local {
    sa_family_t rc_family;
    uint8_t rc_bdaddr[6];
    uint8_t rc_channel;
};

struct l2cap_options_local {
    uint16_t omtu;
    uint16_t imtu;
    uint16_t flush_to;
    uint8_t mode;
    uint8_t fcs;
    uint8_t max_tx;
    uint16_t txwin_size;
};

#define LE_MAX_SDP_SESSIONS 2
#define LE_MAX_AVDTP_SESSIONS 2
#define LE_MAX_AVRCP_SESSIONS 2
#define LE_MAX_SPP_SESSIONS 2

struct le_sdp_record {
    int in_use;
    uint32_t handle;
    uint16_t searchable_uuid16[6];
    size_t searchable_uuid16_count;
    int public_browse;
    uint8_t data[2048];
    size_t length;
};

struct le_sdp_session {
    int fd;
    uint8_t buf[2048];
    size_t used;
};

struct le_avdtp_session {
    int fd;
    int media_fd;
    int configured;
    int open;
    int streaming;
    struct sbc_struct sbc;
    int sbc_ready;
    struct le_radio_resampler resampler;
    uint8_t signal_buf[2048];
    size_t signal_used;
    uint8_t media_buf[65536];
    size_t media_used;
    int delay_reporting;
    uint8_t remote_seid;
    uint8_t next_label;
    uint16_t delay_sent;
    uint64_t delay_sent_at_ms;
    uint64_t streaming_since_ms;
    uint64_t delay_window_at_ms;
    uint64_t delay_window_frames;
    uint32_t delay_window_samples;
};

struct le_avrcp_session {
    int fd;
    uint8_t buf[2048];
    size_t used;
    int volume_registered;   /* a VOLUME_CHANGED notification is pending */
    uint8_t volume_transaction;
};

/*
 * One Alexa Gadget (e.g. an Echo Wall Clock) on SPP/RFCOMM 4.  `buf` holds
 * partial AGT frames until a complete one arrives.
 */
#define LE_GADGET_HANDSHAKE_TIMEOUT_SECONDS 15
/* An outbound RFCOMM dial that has not completed by then is dropped. */
#define LE_GADGET_CONNECT_TIMEOUT_SECONDS 15

struct le_spp_session {
    int fd;
    int connecting;          /* non-blocking dial in progress (POLLOUT) */
    time_t connect_started;
    int has_address;
    uint8_t address[6];      /* peer, MGMT byte order */
    uint8_t buf[1024];
    size_t used;
    int offered;             /* Discover sent for this connection */
    int answered;            /* Discover.Response received for this connection */
    time_t opened_at;        /* when Discover was sent (handshake timeout) */
    uint8_t seq;             /* next frame sequence number */
    struct le_gadget *gadget; /* wall-clock state, NULL when not hosting */
    struct le_gadget_alert alert_sent[LE_GADGET_MAX_ALERTS];
    size_t alert_bytes;        /* alert set size when last written */
};

struct le_profile_sessions {
    struct le_sdp_session sdp[LE_MAX_SDP_SESSIONS];
    struct le_avdtp_session avdtp[LE_MAX_AVDTP_SESSIONS];
    struct le_avrcp_session avrcp[LE_MAX_AVRCP_SESSIONS];
    struct le_spp_session spp[LE_MAX_SPP_SESSIONS];
    struct le_sdp_record records[8];
    long long timeinfo_slot;  /* now / 1800 of the last half-hour refresh */
};

static ssize_t ignore_write(int fd, const void *buffer, size_t length)
{
    return write(fd, buffer, length);
}

static int l2cap_seqpacket_listen(unsigned short psm)
{
    struct sockaddr_l2_local addr;
    int fd;

    fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET, LE_BTPROTO_L2CAP);
    if (fd < 0)
        return -1;
    memset(&addr, 0, sizeof(addr));
    addr.l2_family = AF_BLUETOOTH;
    addr.l2_psm = psm;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(fd, 2) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/*
 * Bind and listen on an RFCOMM channel.  The kernel serves the protocol
 * (CONFIG_BT_RFCOMM), so this is the standard BTPROTO_RFCOMM socket; a
 * connected fd carries the byte stream Amazon's AGT framing sits on.
 */
static int rfcomm_channel_listen(unsigned char channel)
{
    struct sockaddr_rc_local addr;
    int fd;

    fd = socket(AF_BLUETOOTH, SOCK_STREAM, LE_BTPROTO_RFCOMM);
    if (fd < 0)
        return -1;
    memset(&addr, 0, sizeof(addr));
    addr.rc_family = AF_BLUETOOTH;
    memset(addr.rc_bdaddr, 0, sizeof(addr.rc_bdaddr));
    addr.rc_channel = channel;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(fd, 2) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void l2cap_set_imtu(int fd)
{
    struct l2cap_options_local options;
    socklen_t length = sizeof(options);

    if (getsockopt(fd, LE_SOL_L2CAP, LE_L2CAP_OPTIONS, &options, &length) == 0) {
        options.imtu = LE_L2CAP_IMTU;
        (void)setsockopt(fd, LE_SOL_L2CAP, LE_L2CAP_OPTIONS, &options,
                         sizeof(options));
    }
}

/* ---- SDP record serialization ----------------------------------------- */

static size_t sdp_put_uuid16(uint8_t *out, size_t size, size_t offset,
                             uint16_t uuid)
{
    if (offset + 3 > size)
        return offset;
    out[offset] = LE_SDP_DE_UUID16;
    out[offset + 1] = (uint8_t)(uuid >> 8);
    out[offset + 2] = (uint8_t)uuid;
    return offset + 3;
}

static size_t sdp_put_uint16(uint8_t *out, size_t size, size_t offset,
                             uint16_t value)
{
    if (offset + 3 > size)
        return offset;
    out[offset] = LE_SDP_DE_UINT16;
    out[offset + 1] = (uint8_t)(value >> 8);
    out[offset + 2] = (uint8_t)value;
    return offset + 3;
}

static size_t sdp_put_uint32(uint8_t *out, size_t size, size_t offset,
                             uint32_t value)
{
    if (offset + 5 > size)
        return offset;
    out[offset] = LE_SDP_DE_UINT32;
    out[offset + 1] = (uint8_t)(value >> 24);
    out[offset + 2] = (uint8_t)(value >> 16);
    out[offset + 3] = (uint8_t)(value >> 8);
    out[offset + 4] = (uint8_t)value;
    return offset + 5;
}

static size_t sdp_put_bool(uint8_t *out, size_t size, size_t offset, int value)
{
    if (offset + 2 > size)
        return offset;
    out[offset] = 0x28; /* Boolean, one-byte value */
    out[offset + 1] = value ? 1 : 0;
    return offset + 2;
}

static size_t sdp_put_text(uint8_t *out, size_t size, size_t offset,
                           const char *text)
{
    size_t length = strlen(text);

    if (length > 255)
        length = 255;
    if (offset + 2 + length > size)
        return offset;
    out[offset] = LE_SDP_DE_TEXT8;
    out[offset + 1] = (uint8_t)length;
    memcpy(out + offset + 2, text, length);
    return offset + 2 + length;
}

static size_t sdp_put_attr(uint8_t *out, size_t size, size_t offset,
                           uint16_t attr)
{
    return sdp_put_uint16(out, size, offset, attr);
}

static size_t sdp_put_uuid_list_attr(uint8_t *out, size_t size, size_t offset,
                                     uint16_t attr, const uint16_t *uuids,
                                     int count)
{
    size_t seq_start;
    size_t start;
    int i;

    offset = sdp_put_attr(out, size, offset, attr);
    if (offset + 2 > size)
        return offset;
    seq_start = offset;
    out[offset] = LE_SDP_DE_SEQUENCE;
    out[offset + 1] = 0;
    offset += 2;
    start = offset;
    for (i = 0; i < count; ++i)
        offset = sdp_put_uuid16(out, size, offset, uuids[i]);
    if (offset - start > 255)
        return offset;
    out[seq_start + 1] = (uint8_t)(offset - start);
    return offset;
}

static size_t sdp_put_uint16_list_attr(uint8_t *out, size_t size,
                                       size_t offset, uint16_t attr,
                                       const uint16_t *values, int count)
{
    size_t seq_start;
    size_t start;
    int i;

    offset = sdp_put_attr(out, size, offset, attr);
    if (offset + 2 > size)
        return offset;
    seq_start = offset;
    out[offset] = LE_SDP_DE_SEQUENCE;
    out[offset + 1] = 0;
    offset += 2;
    start = offset;
    for (i = 0; i < count; ++i)
        offset = sdp_put_uint16(out, size, offset, values[i]);
    if (offset - start > 255)
        return offset;
    out[seq_start + 1] = (uint8_t)(offset - start);
    return offset;
}

static size_t sdp_put_browse_list(uint8_t *out, size_t size, size_t offset)
{
    uint16_t browse[1] = { 0x1002 };
    return sdp_put_uuid_list_attr(out, size, offset, LE_SDP_ATTR_BROWSE_LIST,
                                  browse, 1);
}

/* L2CAP + protocol descriptor list: [[L2CAP, psm?], [protocol, version]] */
static size_t sdp_put_protocol_list(uint8_t *out, size_t size, size_t offset,
                                    uint16_t protocol_uuid, uint16_t version)
{
    size_t list_start;
    size_t seq;
    size_t start;

    offset = sdp_put_attr(out, size, offset, LE_SDP_ATTR_PROTOCOL_LIST);
    if (offset + 2 > size)
        return offset;
    list_start = offset;
    out[offset] = LE_SDP_DE_SEQUENCE;
    out[offset + 1] = 0;
    offset += 2;

    seq = offset;
    if (offset + 2 > size)
        return offset;
    out[offset] = LE_SDP_DE_SEQUENCE;
    out[offset + 1] = 0;
    offset += 2;
    start = offset;
    offset = sdp_put_uuid16(out, size, offset, 0x0100); /* L2CAP */
    if (protocol_uuid != 0x0100)
        offset = sdp_put_uint16(out, size, offset, protocol_uuid);
    out[seq + 1] = (uint8_t)(offset - start);

    seq = offset;
    if (offset + 2 > size)
        return offset;
    out[offset] = LE_SDP_DE_SEQUENCE;
    out[offset + 1] = 0;
    offset += 2;
    start = offset;
    offset = sdp_put_uuid16(out, size, offset, protocol_uuid);
    if (version)
        offset = sdp_put_uint16(out, size, offset, version);
    out[seq + 1] = (uint8_t)(offset - start);

    out[list_start + 1] = (uint8_t)(offset - (list_start + 2));
    return offset;
}

static size_t sdp_put_profile_list(uint8_t *out, size_t size, size_t offset,
                                   uint16_t uuid, uint16_t version)
{
    size_t list_start;
    size_t seq;
    size_t start;

    offset = sdp_put_attr(out, size, offset, LE_SDP_ATTR_PROFILE_LIST);
    if (offset + 2 > size)
        return offset;
    list_start = offset;
    out[offset] = LE_SDP_DE_SEQUENCE;
    out[offset + 1] = 0;
    offset += 2;
    seq = offset;
    out[offset] = LE_SDP_DE_SEQUENCE;
    out[offset + 1] = 0;
    offset += 2;
    start = offset;
    offset = sdp_put_uuid16(out, size, offset, uuid);
    offset = sdp_put_uint16(out, size, offset, version);
    out[seq + 1] = (uint8_t)(offset - start);
    out[list_start + 1] = (uint8_t)(offset - (list_start + 2));
    return offset;
}

static void build_record_set(struct le_profile_sessions *sessions,
                             const char *service_name)
{
    uint16_t server_classes[1] = { 0x1000 };
    uint16_t server_versions[1] = { 0x0100 };
    uint16_t a2dp_classes[1] = { 0x110b };
    uint16_t avrcp_classes[2] = { 0x110e, 0x110c };
    uint16_t pnp_classes[1] = { 0x1200 };
    uint16_t browse_classes[1] = { 0x1002 };
    struct le_sdp_record *record;

    memset(sessions->records, 0, sizeof(sessions->records));

    record = &sessions->records[0];
    record->in_use = 1;
    record->handle = LE_SDP_RECORD_SERVER;
    record->searchable_uuid16[0] = 0x1000;
    record->searchable_uuid16_count = 1;
    {
        size_t offset = 0;
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_HANDLE);
        offset = sdp_put_uint32(record->data, sizeof(record->data), offset,
                                record->handle);
        offset = sdp_put_uuid_list_attr(record->data, sizeof(record->data),
                                        offset, LE_SDP_ATTR_CLASS_ID_LIST,
                                        server_classes, 1);
        offset = sdp_put_uint16_list_attr(
            record->data, sizeof(record->data), offset,
            LE_SDP_ATTR_VERSION_NUMBER_LIST, server_versions, 1);
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_SERVICE_DATABASE_STATE);
        offset = sdp_put_uint32(record->data, sizeof(record->data), offset, 1);
        record->length = offset;
    }

    record = &sessions->records[1];
    record->in_use = 1;
    record->handle = LE_SDP_RECORD_BROWSE;
    record->searchable_uuid16[0] = 0x1002;
    record->searchable_uuid16_count = 1;
    record->public_browse = 1;
    {
        size_t offset = 0;
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_HANDLE);
        offset = sdp_put_uint32(record->data, sizeof(record->data), offset,
                                record->handle);
        offset = sdp_put_uuid_list_attr(record->data, sizeof(record->data),
                                        offset, LE_SDP_ATTR_CLASS_ID_LIST,
                                        browse_classes, 1);
        record->length = offset;
    }

    record = &sessions->records[2];
    record->in_use = 1;
    record->handle = LE_SDP_RECORD_A2DP_SINK;
    record->searchable_uuid16[0] = 0x110b;
    record->searchable_uuid16[1] = 0x0100;
    record->searchable_uuid16[2] = 0x0019;
    record->searchable_uuid16[3] = 0x110d;
    record->searchable_uuid16_count = 4;
    record->public_browse = 1;
    {
        size_t offset = 0;
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_HANDLE);
        offset = sdp_put_uint32(record->data, sizeof(record->data), offset,
                                record->handle);
        offset = sdp_put_uuid_list_attr(record->data, sizeof(record->data),
                                        offset, LE_SDP_ATTR_CLASS_ID_LIST,
                                        a2dp_classes, 1);
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_RECORD_STATE);
        offset = sdp_put_uint32(record->data, sizeof(record->data), offset, 1);
        /* SDP response attributes must be in ascending attribute-ID order. */
        offset = sdp_put_protocol_list(record->data, sizeof(record->data),
                                       offset, 0x0019, 0x0103); /* AVDTP 1.3 */
        offset = sdp_put_browse_list(record->data, sizeof(record->data),
                                     offset);
        offset = sdp_put_profile_list(record->data, sizeof(record->data),
                                      offset, 0x110d, 0x0103); /* A2DP 1.3 */
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_SERVICE_NAME);
        offset = sdp_put_text(record->data, sizeof(record->data), offset,
                              service_name[0] ? service_name : "LibreEcho");
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_FEATURES);
        offset = sdp_put_uint16(record->data, sizeof(record->data), offset,
                                0x0002); /* A2DP Audio Sink: Speaker */
        record->length = offset;
    }

    record = &sessions->records[3];
    record->in_use = 1;
    record->handle = LE_SDP_RECORD_AVRCP;
    record->searchable_uuid16[0] = 0x110e;
    record->searchable_uuid16[1] = 0x110c;
    record->searchable_uuid16[2] = 0x0100;
    record->searchable_uuid16[3] = 0x0017;
    record->searchable_uuid16_count = 4;
    record->public_browse = 1;
    {
        size_t offset = 0;
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_HANDLE);
        offset = sdp_put_uint32(record->data, sizeof(record->data), offset,
                                record->handle);
        offset = sdp_put_uuid_list_attr(record->data, sizeof(record->data),
                                        offset, LE_SDP_ATTR_CLASS_ID_LIST,
                                        avrcp_classes, 2);
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_RECORD_STATE);
        offset = sdp_put_uint32(record->data, sizeof(record->data), offset, 1);
        offset = sdp_put_browse_list(record->data, sizeof(record->data),
                                     offset);
        offset = sdp_put_protocol_list(record->data, sizeof(record->data),
                                       offset, 0x0017, 0x0106); /* AVRCP 1.6 */
        offset = sdp_put_profile_list(record->data, sizeof(record->data),
                                      offset, 0x110e, 0x0106);
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_FEATURES);
        offset = sdp_put_uint16(record->data, sizeof(record->data), offset,
                                0x0033); /* TG features: cat 1, cat 2
                                          * (absolute volume), settings, groups */
        record->length = offset;
    }

    record = &sessions->records[4];
    record->in_use = 1;
    record->handle = LE_SDP_RECORD_PNP;
    record->searchable_uuid16[0] = 0x1200;
    record->searchable_uuid16_count = 1;
    record->public_browse = 1;
    {
        size_t offset = 0;
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_HANDLE);
        offset = sdp_put_uint32(record->data, sizeof(record->data), offset,
                                record->handle);
        offset = sdp_put_uuid_list_attr(record->data, sizeof(record->data),
                                        offset, LE_SDP_ATTR_CLASS_ID_LIST,
                                        pnp_classes, 1);
        offset = sdp_put_browse_list(record->data, sizeof(record->data),
                                     offset);
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_DID_SPECIFICATION_ID);
        offset = sdp_put_uint16(record->data, sizeof(record->data), offset,
                                LE_DID_SPECIFICATION_ID);
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_DID_VENDOR_ID);
        offset = sdp_put_uint16(record->data, sizeof(record->data), offset,
                                LE_DID_VENDOR_ID);
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_DID_PRODUCT_ID);
        offset = sdp_put_uint16(record->data, sizeof(record->data), offset,
                                LE_DID_PRODUCT_ID);
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_DID_VERSION);
        offset = sdp_put_uint16(record->data, sizeof(record->data), offset,
                                LE_DID_VERSION);
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_DID_PRIMARY_RECORD);
        offset = sdp_put_bool(record->data, sizeof(record->data), offset, 1);
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_DID_VENDOR_ID_SOURCE);
        offset = sdp_put_uint16(record->data, sizeof(record->data), offset,
                                LE_DID_VENDOR_ID_SOURCE_USB);
        record->length = offset;
    }

    /*
     * Serial Port (SPP) on RFCOMM channel 4.  An Alexa Gadget such as the
     * Echo Wall Clock searches for SPP 0x1101 when it calls its partner back
     * after pairing, and then opens this channel.  The protocol UUID carries
     * the channel number, so the record must advertise RFCOMM 0x0003 with
     * channel 4 rather than a bare L2CAP entry.
     */
    record = &sessions->records[LE_SDP_SPP_SLOT];
    /* Published only while gadget hosting is on (le_profile_spp_enable). */
    record->in_use = 0;
    record->handle = LE_SDP_RECORD_SPP;
    record->searchable_uuid16[0] = 0x1101;
    record->searchable_uuid16_count = 1;
    record->public_browse = 1;
    {
        size_t offset = 0;
        uint16_t spp_classes[1] = { 0x1101 };
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_HANDLE);
        offset = sdp_put_uint32(record->data, sizeof(record->data), offset,
                                record->handle);
        offset = sdp_put_uuid_list_attr(record->data, sizeof(record->data),
                                        offset, LE_SDP_ATTR_CLASS_ID_LIST,
                                        spp_classes, 1);
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_RECORD_STATE);
        offset = sdp_put_uint32(record->data, sizeof(record->data), offset, 1);
        offset = sdp_put_attr(record->data, sizeof(record->data), offset,
                              LE_SDP_ATTR_SERVICE_NAME);
        offset = sdp_put_text(record->data, sizeof(record->data), offset,
                              "Serial Port");
        offset = sdp_put_browse_list(record->data, sizeof(record->data),
                                     offset);
        offset = sdp_put_protocol_list(record->data, sizeof(record->data),
                                       offset, 0x0003, LE_SPP_RFCOMM_CHANNEL);
        offset = sdp_put_profile_list(record->data, sizeof(record->data),
                                      offset, 0x1101, 0x0102); /* SPP 1.2 */
        record->length = offset;
    }
}

/* ---- SDP request handling --------------------------------------------- */

static int sdp_write_response(struct le_sdp_session *session,
                              const uint8_t *data, size_t length)
{
    ssize_t written = write(session->fd, data, length);
    return written == (ssize_t)length ? 0 : -1;
}

static void sdp_send_error(struct le_sdp_session *session, uint16_t tid,
                           uint16_t code)
{
    uint8_t response[7];

    response[0] = LE_SDP_PDU_ERROR;
    response[1] = (uint8_t)(tid >> 8);
    response[2] = (uint8_t)tid;
    response[3] = 0;
    response[4] = 2;
    response[5] = (uint8_t)(code >> 8);
    response[6] = (uint8_t)code;
    (void)sdp_write_response(session, response, sizeof(response));
}

/*
 * Match a record against the *content* of a ServiceSearchPattern DES (the
 * 0x35 sequence header and size bytes have already been consumed by the
 * caller).  A record matches when any listed UUID equals its class id, is
 * the wildcard 0xffff, or is the PublicBrowseRoot group 0x1002 (the SDP spec
 * matches browse-group UUIDs against the record BrowseList; every LibreEcho
 * record belongs to the PublicBrowseRoot group, so the group UUID matches all
 * of them).  UUID16, UUID32, and the base-UUID UUID128 forms are all
 * accepted; real clients (BlueZ sdptool) send the full 128-bit base-UUID
 * form for browse groups.
 */
/*
 * Bluetooth base UUID 0000xxxx-0000-1000-8000-00805F9B34FB (big-endian
 * wire order).  A UUID128 whose bytes 2..3 carry the 16-bit short form and
 * whose remaining 12 bytes equal this base is equivalent to that short UUID.
 * Real clients (BlueZ sdptool) send browse-group and class UUIDs in this
 * full 128-bit form.
 */
static const uint8_t le_sdp_bt_base_uuid[16] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb,
};

/* Returns 1 and sets *short_uuid when the 16 bytes are a base-UUID form. */
static int sdp_uuid128_short_form(const uint8_t *uuid, uint16_t *short_uuid)
{
    uint8_t canonical[16];

    memcpy(canonical, le_sdp_bt_base_uuid, sizeof(canonical));
    canonical[2] = uuid[2];
    canonical[3] = uuid[3];
    if (memcmp(canonical, uuid, sizeof(canonical)) != 0)
        return 0;
    *short_uuid = (uint16_t)((uuid[2] << 8) | uuid[3]);
    return 1;
}

/* Return whether one normalized short UUID is present in this record. */
static int sdp_record_has_uuid(const struct le_sdp_record *record,
                               uint16_t uuid)
{
    size_t i;

    if (uuid == 0xffff)
        return 1;
    if (uuid == 0x1002)
        return record->public_browse;
    for (i = 0; i < record->searchable_uuid16_count; ++i) {
        if (record->searchable_uuid16[i] == uuid)
            return 1;
    }
    return 0;
}

static int sdp_match_record(const struct le_sdp_record *record,
                            const uint8_t *pattern, size_t pattern_length)
{
    size_t offset = 0;
    int saw_uuid = 0;

    /* SDP ServiceSearchPattern semantics are conjunctive: every UUID in the
     * pattern must be present in the record's service-class or browse-group
     * attributes. */
    while (offset < pattern_length) {
        uint8_t type = pattern[offset];
        uint16_t short_uuid;

        if (type == LE_SDP_DE_UUID16) {
            if (offset + 3 > pattern_length)
                return 0;
            short_uuid = (uint16_t)((pattern[offset + 1] << 8) |
                                    pattern[offset + 2]);
            offset += 3;
        } else if (type == 0x1a) { /* UUID32 */
            uint32_t uuid32;

            if (offset + 5 > pattern_length)
                return 0;
            uuid32 = ((uint32_t)pattern[offset + 1] << 24) |
                     ((uint32_t)pattern[offset + 2] << 16) |
                     ((uint32_t)pattern[offset + 3] << 8) |
                     pattern[offset + 4];
            if (uuid32 > 0xffff)
                return 0;
            short_uuid = (uint16_t)uuid32;
            offset += 5;
        } else if (type == 0x1c) { /* UUID128 (Bluetooth base-UUID form) */
            if (offset + 17 > pattern_length)
                return 0;
            if (!sdp_uuid128_short_form(pattern + offset + 1, &short_uuid))
                return 0;
            offset += 17;
        } else {
            return 0;
        }
        saw_uuid = 1;
        if (!sdp_record_has_uuid(record, short_uuid))
            return 0;
    }
    return saw_uuid;
}

static size_t sdp_seq_header_size(size_t content)
{
    return content <= 255 ? 2 : 3;
}

static size_t sdp_put_seq_header(uint8_t *out, size_t size, size_t offset,
                                 size_t content)
{
    if (content <= 255) {
        if (offset + 2 > size)
            return offset;
        out[offset] = LE_SDP_DE_SEQUENCE;
        out[offset + 1] = (uint8_t)content;
        return offset + 2;
    }
    if (offset + 3 > size)
        return offset;
    out[offset] = 0x36;
    out[offset + 1] = (uint8_t)(content >> 8);
    out[offset + 2] = (uint8_t)content;
    return offset + 3;
}

static void sdp_handle_service_search_attr(struct le_profile_sessions *sessions,
                                           struct le_sdp_session *session,
                                           uint16_t tid,
                                           const uint8_t *params,
                                           size_t params_length)
{
    uint8_t response[4096];
    size_t response_offset;
    size_t total_list_bytes = 0;
    size_t outer_header;
    size_t outer_content;
    size_t pattern_size;
    size_t consumed;
    int i;

    if (params_length < 2) {
        sdp_send_error(session, tid, LE_SDP_ERROR_INVALID_SYNTAX);
        return;
    }
    /* ServiceSearchPattern is a DataElementSequence of UUID data elements;
     * its length comes from the sequence size descriptor, not the first
     * raw byte. */
    if (params[0] != LE_SDP_DE_SEQUENCE) {
        sdp_send_error(session, tid, LE_SDP_ERROR_INVALID_SYNTAX);
        return;
    }
    if (params[1] <= 0xfd) {
        pattern_size = 2 + params[1];
        consumed = 2;
    } else if (params[1] == 0xfe) {
        if (params_length < 4) {
            sdp_send_error(session, tid, LE_SDP_ERROR_INVALID_SYNTAX);
            return;
        }
        pattern_size = 3 + (((size_t)params[2] << 8) | params[3]);
        consumed = 4;
    } else {
        sdp_send_error(session, tid, LE_SDP_ERROR_INVALID_SYNTAX);
        return;
    }
    if (pattern_size > params_length ||
        consumed + 2 > pattern_size) {
        sdp_send_error(session, tid, LE_SDP_ERROR_INVALID_SYNTAX);
        return;
    }

    /* PDU header; AttributeListsByteCount (uint16) is patched in at
     * response[5..6] after the body is built.  Records are collected at
     * offset 7 first, then shifted right to make room for the outer
     * AttributeListsList DES header. */
    response[0] = LE_SDP_PDU_SERVICE_SEARCH_ATTR_RSP;
    response[1] = (uint8_t)(tid >> 8);
    response[2] = (uint8_t)tid;
    response[3] = 0;
    response[4] = 0;
    response_offset = 7;

    for (i = 0; i < 8; ++i) {
        const struct le_sdp_record *record = &sessions->records[i];
        size_t record_header;

        if (!record->in_use)
            continue;
        if (!sdp_match_record(record, params + consumed,
                              pattern_size - consumed))
            continue;
        record_header = sdp_seq_header_size(record->length);
        /* Leave room for the outer DES header (max 3 bytes) and the
         * trailing one-byte null continuation state. */
        if (response_offset + record_header + record->length >
            sizeof(response) - 4)
            continue;
        response_offset = sdp_put_seq_header(response, sizeof(response),
                                             response_offset, record->length);
        memcpy(response + response_offset, record->data, record->length);
        response_offset += record->length;
        total_list_bytes += record_header + record->length;
    }

    /* AttributeListsList: one DES wrapping every matching record list,
     * followed by a one-byte null continuation state.  An empty result is a
     * valid empty list, not an error PDU. */
    outer_content = total_list_bytes;
    outer_header = sdp_seq_header_size(outer_content);
    memmove(response + 7 + outer_header, response + 7, outer_content);
    (void)sdp_put_seq_header(response, sizeof(response), 7, outer_content);
    response_offset = 7 + outer_header + outer_content;
    response[response_offset++] = 0x00; /* no continuation */
    /* SDP 3.0: AttributeListsByteCount covers the AttributeListsList only
     * (header + content), never the continuation state.  BlueZ clients read
     * the continuation byte at offset 7 + count, so counting it here makes
     * them abort with "Service Search failed: Success". */
    {
        size_t count = outer_header + outer_content;

        response[5] = (uint8_t)(count >> 8);
        response[6] = (uint8_t)count;
    }
    response[3] = (uint8_t)((response_offset - 5) >> 8);
    response[4] = (uint8_t)(response_offset - 5);
    (void)sdp_write_response(session, response, response_offset);
}

static void sdp_handle_service_attr(struct le_profile_sessions *sessions,
                                    struct le_sdp_session *session,
                                    uint16_t tid, const uint8_t *params,
                                    size_t params_length)
{
    uint32_t handle;
    int i;

    /* Handle (uint32) + MaximumAttributeByteCount (uint16) minimum. */
    if (params_length < 6) {
        sdp_send_error(session, tid, LE_SDP_ERROR_INVALID_SYNTAX);
        return;
    }
    handle = ((uint32_t)params[0] << 24) | ((uint32_t)params[1] << 16) |
             ((uint32_t)params[2] << 8) | params[3];
    for (i = 0; i < 8; ++i) {
        const struct le_sdp_record *record = &sessions->records[i];
        uint8_t response[4096];
        size_t offset = 0;
        size_t header;

        if (!record->in_use || record->handle != handle)
            continue;
        response[offset++] = LE_SDP_PDU_SERVICE_ATTR_RSP;
        response[offset++] = (uint8_t)(tid >> 8);
        response[offset++] = (uint8_t)tid;
        response[offset++] = 0;
        response[offset++] = 0;
        header = sdp_seq_header_size(record->length);
        if (7 + header + record->length + 1 > sizeof(response))
            continue;
        /* AttributeListsByteCount: the AttributeList (header + content)
         * only; the continuation state is not counted. */
        response[offset++] = (uint8_t)((header + record->length) >> 8);
        response[offset++] = (uint8_t)(header + record->length);
        offset = sdp_put_seq_header(response, sizeof(response), offset,
                                    record->length);
        memcpy(response + offset, record->data, record->length);
        offset += record->length;
        response[offset++] = 0x00; /* null continuation state */
        response[3] = (uint8_t)((offset - 5) >> 8);
        response[4] = (uint8_t)(offset - 5);
        (void)sdp_write_response(session, response, offset);
        return;
    }
    sdp_send_error(session, tid, LE_SDP_ERROR_INVALID_RECORD_HANDLE);
}

static void sdp_handle_service_search(struct le_profile_sessions *sessions,
                                      struct le_sdp_session *session,
                                      uint16_t tid, const uint8_t *params,
                                      size_t params_length)
{
    uint8_t response[256];
    size_t offset;
    uint16_t total;
    uint16_t current = 0;
    size_t pattern_size;
    size_t consumed;
    int i;

    if (params_length < 2 || params[0] != LE_SDP_DE_SEQUENCE) {
        sdp_send_error(session, tid, LE_SDP_ERROR_INVALID_SYNTAX);
        return;
    }
    if (params[1] <= 0xfd) {
        pattern_size = 2 + params[1];
        consumed = 2;
    } else if (params[1] == 0xfe) {
        if (params_length < 4) {
            sdp_send_error(session, tid, LE_SDP_ERROR_INVALID_SYNTAX);
            return;
        }
        pattern_size = 3 + (((size_t)params[2] << 8) | params[3]);
        consumed = 4;
    } else {
        sdp_send_error(session, tid, LE_SDP_ERROR_INVALID_SYNTAX);
        return;
    }
    if (pattern_size > params_length || consumed + 2 > pattern_size) {
        sdp_send_error(session, tid, LE_SDP_ERROR_INVALID_SYNTAX);
        return;
    }
    total = 0;
    for (i = 0; i < 8; ++i) {
        if (sessions->records[i].in_use &&
            sdp_match_record(&sessions->records[i], params + consumed,
                             pattern_size - consumed))
            total++;
    }

    offset = 0;
    response[offset++] = LE_SDP_PDU_SERVICE_SEARCH_RSP;
    response[offset++] = (uint8_t)(tid >> 8);
    response[offset++] = (uint8_t)tid;
    response[offset++] = 0;
    response[offset++] = 0;
    response[offset++] = (uint8_t)(total >> 8);
    response[offset++] = (uint8_t)total;
    offset += 2; /* CurrentServiceRecordCount patched below. */
    for (i = 0; i < 8 && current < total && offset + 4 <= sizeof(response) - 1;
         ++i) {
        const struct le_sdp_record *record = &sessions->records[i];
        if (!record->in_use)
            continue;
        if (!sdp_match_record(record, params + consumed,
                              pattern_size - consumed))
            continue;
        response[offset++] = (uint8_t)(record->handle >> 24);
        response[offset++] = (uint8_t)(record->handle >> 16);
        response[offset++] = (uint8_t)(record->handle >> 8);
        response[offset++] = (uint8_t)record->handle;
        current++;
    }
    response[7] = (uint8_t)(current >> 8);
    response[8] = (uint8_t)current;
    response[offset++] = 0x00; /* null continuation state */
    response[3] = (uint8_t)((offset - 5) >> 8);
    response[4] = (uint8_t)(offset - 5);
    {
        char pattern_hex[129];
        size_t pattern_length = pattern_size - consumed;
        size_t logged = pattern_length < 64 ? pattern_length : 64;
        size_t j;

        for (j = 0; j < logged; ++j)
            (void)snprintf(pattern_hex + j * 2,
                           sizeof(pattern_hex) - j * 2, "%02x",
                           params[consumed + j]);
        pattern_hex[logged * 2] = '\0';
        le_log_info("btd-profiles: SDP service-search tid=0x%04x "
                    "pattern=%s%s total=%u current=%u",
                    tid, pattern_hex, pattern_length > logged ? "..." : "",
                    total, current);
    }
    (void)sdp_write_response(session, response, offset);
}

static void sdp_session_read(struct le_profile_sessions *sessions,
                             struct le_sdp_session *session)
{
    uint8_t *buffer = session->buf;
    ssize_t received = read(session->fd, buffer + session->used,
                            sizeof(session->buf) - session->used);

    if (received <= 0) {
        close(session->fd);
        session->fd = -1;
        session->used = 0;
        return;
    }
    session->used += (size_t)received;
    while (session->used >= 5) {
        uint8_t pdu = buffer[0];
        uint16_t tid = (uint16_t)((buffer[1] << 8) | buffer[2]);
        size_t param_length = ((size_t)buffer[3] << 8) | buffer[4];

        if (5 + param_length > session->used)
            break;
        switch (pdu) {
        case LE_SDP_PDU_SERVICE_SEARCH_ATTR:
            sdp_handle_service_search_attr(sessions, session, tid, buffer + 5,
                                           param_length);
            break;
        case LE_SDP_PDU_SERVICE_ATTR:
            sdp_handle_service_attr(sessions, session, tid, buffer + 5,
                                    param_length);
            break;
        case LE_SDP_PDU_SERVICE_SEARCH:
            sdp_handle_service_search(sessions, session, tid, buffer + 5,
                                      param_length);
            break;
        default:
            sdp_send_error(session, tid, LE_SDP_ERROR_INVALID_SYNTAX);
            break;
        }
        session->used -= 5 + param_length;
        memmove(buffer, buffer + 5 + param_length, session->used);
    }
}

/* ---- SBC decode and media delivery ------------------------------------ */

static void media_write(struct le_profiles *p, const int16_t *samples,
                        size_t frames)
{
    ssize_t expected;

    if (frames == 0)
        return;
    if (p->media_bus_fd < 0) {
        p->media_bus_fd = open(LE_MEDIA_FIFO, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (p->media_bus_fd < 0)
            return;
    }
    expected = (ssize_t)(frames * 2 * sizeof(int16_t));
    if (write(p->media_bus_fd, samples, (size_t)expected) == expected)
        p->media_frames_written += frames;
}

static void sbc_decode_chunk(struct le_profiles *p,
                             struct le_avdtp_session *session)
{
    size_t offset = 0;

    while (session->media_used - offset >= 4) {
        uint8_t *frame = session->media_buf + offset;
        size_t available = session->media_used - offset;
        ssize_t parsed;
        int16_t pcm[8192];
        size_t pcm_written = 0;

        if (frame[0] != 0x9c) { /* SBC sync word */
            offset++;
            continue;
        }
        if (!session->sbc_ready) {
            if (sbc_init(&session->sbc, 0) < 0)
                break;
            session->sbc_ready = 1;
        }
        parsed = sbc_parse(&session->sbc, frame, available);
        if (parsed <= 0 || (size_t)parsed > available)
            break;
        if (sbc_decode(&session->sbc, frame, (size_t)parsed, pcm,
                       sizeof(pcm), &pcm_written) < 0) {
            offset++;
            continue;
        }
        offset += (size_t)parsed;
        if (pcm_written && session->sbc.frequency == SBC_FREQ_48000) {
            size_t frames;
            int16_t output[LE_MEDIA_CHUNK_FRAMES * 2];
            size_t out_frames = 0;
            size_t i;
            int mono = session->sbc.mode == SBC_MODE_MONO;

            /* sbc_decode() reports output bytes, while the media bus and
             * loops below count PCM frames.  Treating bytes as samples reads
             * beyond the decoded block and injects stale stack data. */
            frames = pcm_written /
                (sizeof(int16_t) * (mono ? 1U : 2U));

            for (i = 0; i < frames && out_frames < LE_MEDIA_CHUNK_FRAMES; ++i) {
                output[out_frames * 2] = pcm[i * (mono ? 1 : 2)];
                output[out_frames * 2 + 1] = mono ? pcm[i] :
                    pcm[i * 2 + 1];
                out_frames++;
            }
            media_write(p, output, out_frames);
        } else if (pcm_written) {
            /* Resample non-48k streams to the fixed 48 kHz media bus.  The
             * resampler state persists across SBC frames: restarting the phase
             * every 128-sample frame emitted 140 frames instead of 139.3 at
             * 44.1 kHz, which overran the bus (dropped chunks) and modulated
             * the signal at the frame rate (audible crackle). */
            int16_t output[LE_MEDIA_CHUNK_FRAMES * 2];
            int source_rate;
            int mono;
            size_t frames;
            int out_frames;

            switch (session->sbc.frequency) {
            case SBC_FREQ_16000: source_rate = 16000; break;
            case SBC_FREQ_32000: source_rate = 32000; break;
            case SBC_FREQ_44100: source_rate = 44100; break;
            default: source_rate = 48000; break;
            }
            mono = session->sbc.mode == SBC_MODE_MONO;
            frames = pcm_written /
                (sizeof(int16_t) * (mono ? 1U : 2U));
            out_frames = le_radio_resample(&session->resampler, pcm,
                                           (int)frames,
                                           mono ? 1 : 2, source_rate, output,
                                           LE_MEDIA_CHUNK_FRAMES);
            if (out_frames > 0)
                media_write(p, output, (size_t)out_frames);
        }
    }
    if (offset) {
        session->media_used -= offset;
        memmove(session->media_buf, session->media_buf + offset,
                session->media_used);
    }
}

/* ---- AVDTP signaling --------------------------------------------------- */

static void avdtp_send(struct le_avdtp_session *session, uint8_t transaction,
                       uint8_t message_type, uint8_t signal_id,
                       const uint8_t *payload, size_t payload_length)
{
    uint8_t packet[2048];
    size_t total = 2 + payload_length;

    if (session->fd < 0 || total > sizeof(packet))
        return;
    /* AVDTP 1.3 section 8.4.6: SINGLE signaling packets have a two-byte
     * header. Message type occupies byte 0 bits 1:0; signal identifier is the
     * low six bits of byte 1. There is no per-packet payload-length field. */
    packet[0] = (uint8_t)((transaction << 4) |
                          (LE_AVDTP_PKT_SINGLE << 2) |
                          (message_type & 0x03));
    packet[1] = (uint8_t)(signal_id & 0x3f);
    if (payload_length)
        memcpy(packet + 2, payload, payload_length);
    (void)ignore_write(session->fd, packet, total);
}

static uint64_t monotonic_ms(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    return (uint64_t)now.tv_sec * 1000U + (uint64_t)now.tv_nsec / 1000000U;
}

long le_profile_a2dp_queued_frames(int fd)
{
    int queued = 0;

    if (fd < 0 || ioctl(fd, FIONREAD, &queued) != 0 || queued < 0)
        return -1;
    return (long)queued / LE_MEDIA_FRAME_BYTES;
}

uint16_t le_profile_a2dp_delay_tenths(uint64_t queued_frames)
{
    uint64_t tenths = (queued_frames + LE_A2DP_DELAY_REMAINDER_FRAMES) *
        10000U / LE_MEDIA_RATE;

    return (uint16_t)(tenths > LE_A2DP_DELAY_MAX_TENTHS ?
                      LE_A2DP_DELAY_MAX_TENTHS : tenths);
}

int le_profile_a2dp_delay_report_due(uint64_t now_ms,
                                     uint64_t streaming_since_ms,
                                     uint64_t sent_at_ms, uint16_t sent,
                                     uint16_t value)
{
    uint16_t step = value > sent ? (uint16_t)(value - sent) :
        (uint16_t)(sent - value);

    return now_ms - streaming_since_ms >= LE_A2DP_DELAY_SETTLE_MS &&
           now_ms - sent_at_ms >= LE_A2DP_DELAY_UPDATE_MS &&
           step >= LE_A2DP_DELAY_STEP_TENTHS;
}

static void avdtp_send_delay_report(struct le_avdtp_session *session,
                                    uint16_t tenths)
{
    uint8_t payload[3];

    payload[0] = (uint8_t)(session->remote_seid << 2);
    payload[1] = (uint8_t)(tenths >> 8);
    payload[2] = (uint8_t)(tenths & 0xff);
    avdtp_send(session, session->next_label, LE_AVDTP_MSG_COMMAND,
               LE_AVDTP_DELAY_REPORT, payload, sizeof(payload));
    session->next_label = (uint8_t)((session->next_label + 1U) & 0x0f);
    session->delay_sent = tenths;
    session->delay_sent_at_ms = monotonic_ms();
    le_log_info("btd-profiles: a2dp delay report %u.%u ms",
                (unsigned)(tenths / 10U), (unsigned)(tenths % 10U));
}

static void avdtp_track_delay(struct le_profiles *p,
                              struct le_avdtp_session *session)
{
    long queued;
    uint64_t now;
    uint16_t value;

    if (!session->delay_reporting || !session->streaming)
        return;
    queued = le_profile_a2dp_queued_frames(p->media_bus_fd);
    if (queued < 0)
        return;
    now = monotonic_ms();
    if (!session->delay_window_samples)
        session->delay_window_at_ms = now;
    session->delay_window_frames += (uint64_t)queued;
    session->delay_window_samples++;
    if (now - session->delay_window_at_ms < LE_A2DP_DELAY_UPDATE_MS)
        return;
    value = le_profile_a2dp_delay_tenths(session->delay_window_frames /
                                         session->delay_window_samples);
    session->delay_window_frames = 0;
    session->delay_window_samples = 0;
    if (le_profile_a2dp_delay_report_due(now, session->streaming_since_ms,
                                         session->delay_sent_at_ms,
                                         session->delay_sent, value))
        avdtp_send_delay_report(session, value);
}

static void avdtp_accept(struct le_avdtp_session *session, uint8_t transaction,
                         uint8_t signal_id)
{
    avdtp_send(session, transaction, LE_AVDTP_MSG_ACCEPT, signal_id, NULL, 0);
}

static void avdtp_reject(struct le_avdtp_session *session, uint8_t transaction,
                         uint8_t signal_id, uint8_t error)
{
    uint8_t payload[1] = { error };
    avdtp_send(session, transaction, LE_AVDTP_MSG_REJECT, signal_id, payload,
               1);
}

static void avdtp_general_reject(struct le_avdtp_session *session,
                                 uint8_t transaction, uint8_t signal_id)
{
    avdtp_send(session, transaction, LE_AVDTP_MSG_GENERAL_REJECT, signal_id,
               NULL, 0);
}

static void avdtp_handle_discover(struct le_avdtp_session *session,
                                  uint8_t transaction)
{
    uint8_t payload[2];

    payload[0] = (uint8_t)((LE_AVDTP_SEID << 2) | 0x00);
    /* TSEP=1 advertises an accepting (sink) SEP. TSEP=0 is a source SEP. */
    payload[1] = (uint8_t)((LE_AVDTP_MEDIA_TYPE_AUDIO << 4) | 0x08);
    avdtp_send(session, transaction, LE_AVDTP_MSG_ACCEPT, LE_AVDTP_DISCOVER,
               payload, sizeof(payload));
}

static void avdtp_handle_get_capabilities(struct le_avdtp_session *session,
                                          uint8_t transaction,
                                          uint8_t signal_id)
{
    uint8_t payload[16];
    size_t offset = 0;

    payload[offset++] = LE_AVDTP_CAT_MEDIA_TRANSPORT;
    payload[offset++] = 0;
    payload[offset++] = LE_AVDTP_CAT_MEDIA_CODEC;
    payload[offset++] = 6;
    payload[offset++] = (uint8_t)(LE_AVDTP_MEDIA_TYPE_AUDIO << 4);
    payload[offset++] = LE_AVDTP_CODEC_SBC;
    payload[offset++] = 0xff; /* 16/32/44.1/48 kHz, all channel modes */
    payload[offset++] = 0xff; /* all block lengths/subbands/allocation */
    payload[offset++] = 2;    /* min bitpool */
    payload[offset++] = 53;   /* max bitpool */
    if (signal_id == LE_AVDTP_GET_ALL_CAPABILITIES) {
        payload[offset++] = LE_AVDTP_CAT_DELAY_REPORTING;
        payload[offset++] = 0;
    }
    avdtp_send(session, transaction, LE_AVDTP_MSG_ACCEPT, signal_id, payload,
               offset);
}

static void avdtp_handle_set_configuration(struct le_profiles *p,
                                           struct le_avdtp_session *session,
                                           uint8_t transaction,
                                           const uint8_t *payload,
                                           size_t length)
{
    size_t offset;
    int codec_seen = 0;
    int delay_reporting = 0;

    if (length < 2) {
        avdtp_reject(session, transaction, LE_AVDTP_SET_CONFIGURATION,
                     LE_AVDTP_ERR_BAD_ACP_SEID);
        return;
    }
    if (session->configured || session->open || session->streaming) {
        avdtp_reject(session, transaction, LE_AVDTP_SET_CONFIGURATION,
                     LE_AVDTP_ERR_BAD_STATE);
        return;
    }
    offset = 2; /* skip ACP_SEID + INT_SEID */
    while (offset + 2 <= length) {
        uint8_t category = payload[offset];
        uint8_t cap_length = payload[offset + 1];
        const uint8_t *value = payload + offset + 2;

        if (offset + 2 + cap_length > length)
            break;
        if (category == LE_AVDTP_CAT_MEDIA_CODEC && cap_length >= 6) {
            uint8_t media_type = (uint8_t)(value[0] >> 4);
            uint8_t codec = value[1];

            if (media_type != LE_AVDTP_MEDIA_TYPE_AUDIO ||
                codec != LE_AVDTP_CODEC_SBC) {
                avdtp_reject(session, transaction, LE_AVDTP_SET_CONFIGURATION,
                             LE_AVDTP_ERR_UNSUP_CAPABILITY);
                return;
            }
            /* The SBC codec information element is validated by reinitialising
             * the decoder from the negotiated configuration. */
            if (!session->sbc_ready && sbc_init(&session->sbc, 0) < 0) {
                avdtp_reject(session, transaction, LE_AVDTP_SET_CONFIGURATION,
                             LE_AVDTP_ERR_UNSUP_CAPABILITY);
                return;
            }
            session->sbc_ready = 1;
            le_radio_resample_reset(&session->resampler);
            switch ((value[2] >> 4) & 0x0f) {
            case 0x08: session->sbc.frequency = SBC_FREQ_16000; break;
            case 0x04: session->sbc.frequency = SBC_FREQ_32000; break;
            case 0x02: session->sbc.frequency = SBC_FREQ_44100; break;
            case 0x01: session->sbc.frequency = SBC_FREQ_48000; break;
            default: session->sbc.frequency = SBC_FREQ_48000; break;
            }
            switch (value[2] & 0x0f) {
            case 0x08: session->sbc.mode = SBC_MODE_MONO; break;
            case 0x04: session->sbc.mode = SBC_MODE_DUAL_CHANNEL; break;
            case 0x02: session->sbc.mode = SBC_MODE_STEREO; break;
            case 0x01: session->sbc.mode = SBC_MODE_JOINT_STEREO; break;
            default: session->sbc.mode = SBC_MODE_JOINT_STEREO; break;
            }
            switch ((value[3] >> 4) & 0x0f) {
            case 0x08: session->sbc.blocks = SBC_BLK_4; break;
            case 0x04: session->sbc.blocks = SBC_BLK_8; break;
            case 0x02: session->sbc.blocks = SBC_BLK_12; break;
            case 0x01: session->sbc.blocks = SBC_BLK_16; break;
            default: session->sbc.blocks = SBC_BLK_16; break;
            }
            session->sbc.subbands = (value[3] & 0x04) ? SBC_SB_8 : SBC_SB_4;
            session->sbc.allocation = (value[3] & 0x02) ? SBC_AM_SNR :
                SBC_AM_LOUDNESS;
            session->sbc.bitpool = value[5] > 53 ? 53 : value[5];
            codec_seen = 1;
        } else if (category == LE_AVDTP_CAT_DELAY_REPORTING) {
            if (cap_length != 0) {
                avdtp_reject(session, transaction, LE_AVDTP_SET_CONFIGURATION,
                             LE_AVDTP_ERR_BAD_CAPABILITIES);
                return;
            }
            delay_reporting = 1;
        } else if (category != LE_AVDTP_CAT_MEDIA_TRANSPORT) {
            avdtp_reject(session, transaction, LE_AVDTP_SET_CONFIGURATION,
                         LE_AVDTP_ERR_BAD_CAPABILITIES);
            return;
        }
        offset += 2 + cap_length;
    }
    if (!codec_seen) {
        avdtp_reject(session, transaction, LE_AVDTP_SET_CONFIGURATION,
                     LE_AVDTP_ERR_BAD_CAPABILITIES);
        return;
    }
    session->configured = 1;
    session->delay_reporting = delay_reporting;
    session->remote_seid = (uint8_t)(payload[1] >> 2);
    avdtp_accept(session, transaction, LE_AVDTP_SET_CONFIGURATION);
    le_log_info("btd-profiles: a2dp stream configured%s",
                delay_reporting ? " with delay reporting" : "");
    if (delay_reporting)
        avdtp_send_delay_report(session, LE_A2DP_DELAY_START_TENTHS);
    (void)p;
}

static int sbc_reset_stream(struct le_avdtp_session *session)
{
    uint8_t frequency = session->sbc.frequency;
    uint8_t mode = session->sbc.mode;
    uint8_t subbands = session->sbc.subbands;
    uint8_t blocks = session->sbc.blocks;
    uint8_t allocation = session->sbc.allocation;
    uint8_t bitpool = session->sbc.bitpool;

    if (sbc_reinit(&session->sbc, 0) < 0)
        return -1;
    session->sbc.frequency = frequency;
    session->sbc.mode = mode;
    session->sbc.subbands = subbands;
    session->sbc.blocks = blocks;
    session->sbc.allocation = allocation;
    session->sbc.bitpool = bitpool;
    return 0;
}

static void avdtp_handle_open(struct le_avdtp_session *session,
                              uint8_t transaction)
{
    if (!session->configured) {
        avdtp_reject(session, transaction, LE_AVDTP_OPEN,
                     LE_AVDTP_ERR_BAD_STATE);
        return;
    }
    session->open = 1;
    session->streaming = 0;
    avdtp_accept(session, transaction, LE_AVDTP_OPEN);
}

static void avdtp_handle_start(struct le_avdtp_session *session,
                               uint8_t transaction)
{
    if (!session->open && !session->streaming) {
        avdtp_reject(session, transaction, LE_AVDTP_START,
                     LE_AVDTP_ERR_BAD_STATE);
        return;
    }
    if (sbc_reset_stream(session) < 0) {
        avdtp_reject(session, transaction, LE_AVDTP_START,
                     LE_AVDTP_ERR_BAD_STATE);
        return;
    }
    session->streaming = 1;
    session->media_used = 0;
    session->streaming_since_ms = monotonic_ms();
    session->delay_window_frames = 0;
    session->delay_window_samples = 0;
    avdtp_accept(session, transaction, LE_AVDTP_START);
}

static void avdtp_handle_suspend(struct le_avdtp_session *session,
                                 uint8_t transaction)
{
    if (!session->streaming) {
        avdtp_reject(session, transaction, LE_AVDTP_SUSPEND,
                     LE_AVDTP_ERR_BAD_STATE);
        return;
    }
    session->streaming = 0;
    avdtp_accept(session, transaction, LE_AVDTP_SUSPEND);
}

static void avdtp_handle_close(struct le_avdtp_session *session,
                               uint8_t transaction)
{
    session->streaming = 0;
    session->open = 0;
    if (session->media_fd >= 0) {
        close(session->media_fd);
        session->media_fd = -1;
    }
    avdtp_accept(session, transaction, LE_AVDTP_CLOSE);
}

static void avdtp_handle_abort(struct le_avdtp_session *session,
                               uint8_t transaction)
{
    session->configured = 0;
    session->delay_reporting = 0;
    session->open = 0;
    session->streaming = 0;
    if (session->media_fd >= 0) {
        close(session->media_fd);
        session->media_fd = -1;
    }
    session->media_used = 0;
    avdtp_accept(session, transaction, LE_AVDTP_ABORT);
}

static void avdtp_dispatch(struct le_profiles *p,
                           struct le_avdtp_session *session,
                           const uint8_t *data, size_t length)
{
    uint8_t transaction;
    uint8_t message_type;
    uint8_t signal_id;
    size_t payload_length;
    const uint8_t *payload;

    if (length < 2)
        return;
    transaction = (uint8_t)(data[0] >> 4);
    message_type = (uint8_t)(data[0] & 0x03);
    signal_id = (uint8_t)(data[1] & 0x3f);
    payload_length = length - 2;
    payload = data + 2;
    if (message_type != LE_AVDTP_MSG_COMMAND)
        return;

    switch (signal_id) {
    case LE_AVDTP_DISCOVER:
        avdtp_handle_discover(session, transaction);
        break;
    case LE_AVDTP_GET_CAPABILITIES:
    case LE_AVDTP_GET_ALL_CAPABILITIES:
        avdtp_handle_get_capabilities(session, transaction, signal_id);
        break;
    case LE_AVDTP_SET_CONFIGURATION:
        avdtp_handle_set_configuration(p, session, transaction, payload,
                                       payload_length);
        break;
    case LE_AVDTP_GET_CONFIGURATION:
        avdtp_accept(session, transaction, signal_id);
        break;
    case LE_AVDTP_OPEN:
        avdtp_handle_open(session, transaction);
        break;
    case LE_AVDTP_START:
        avdtp_handle_start(session, transaction);
        break;
    case LE_AVDTP_SUSPEND:
        avdtp_handle_suspend(session, transaction);
        break;
    case LE_AVDTP_CLOSE:
        avdtp_handle_close(session, transaction);
        break;
    case LE_AVDTP_ABORT:
        avdtp_handle_abort(session, transaction);
        break;
    case LE_AVDTP_DELAY_REPORT:
        avdtp_accept(session, transaction, signal_id);
        break;
    case LE_AVDTP_SECURITY_CONTROL:
        avdtp_reject(session, transaction, signal_id,
                     LE_AVDTP_ERR_UNSUP_CAPABILITY);
        break;
    case LE_AVDTP_RECONFIGURE:
        avdtp_reject(session, transaction, signal_id, LE_AVDTP_ERR_BAD_STATE);
        break;
    default:
        avdtp_general_reject(session, transaction, signal_id);
        break;
    }
}

static void avdtp_session_read(struct le_profiles *p,
                               struct le_avdtp_session *session)
{
    uint8_t *buffer = session->signal_buf;
    ssize_t received = read(session->fd, buffer, sizeof(session->signal_buf));

    if (received <= 0) {
        close(session->fd);
        session->fd = -1;
        if (session->media_fd >= 0) {
            close(session->media_fd);
            session->media_fd = -1;
        }
        session->streaming = 0;
        session->signal_used = 0;
        return;
    }
    /* L2CAP SOCK_SEQPACKET preserves one signaling packet per read. Small
     * A2DP control transactions fit in SINGLE packets; fragmented signaling
     * is deliberately rejected until a reassembly implementation exists. */
    if ((((uint8_t)buffer[0] >> 2) & 0x03) != LE_AVDTP_PKT_SINGLE) {
        le_log_warn("btd-profiles: fragmented AVDTP signaling unsupported");
        return;
    }
    avdtp_dispatch(p, session, buffer, (size_t)received);
    session->signal_used = 0;
}

static void avdtp_media_read(struct le_profiles *p,
                             struct le_avdtp_session *session)
{
    uint8_t packet[LE_L2CAP_IMTU + 64];
    ssize_t received = read(session->media_fd, packet, sizeof(packet));

    if (received <= 0) {
        if (session->media_fd >= 0)
            close(session->media_fd);
        session->media_fd = -1;
        session->streaming = 0;
        return;
    }
    if (!session->streaming)
        return;
    if (received <= 13) /* 12-byte RTP header + 1-byte SBC payload header */
        return;
    {
        /* The SBC media payload follows the fixed RTP header and the one-byte
         * fragmentation descriptor defined by the A2DP SBC payload format. */
        size_t payload_offset = 13;
        size_t payload_length = (size_t)received - payload_offset;

        if (payload_length > sizeof(session->media_buf) - session->media_used)
            payload_length = sizeof(session->media_buf) - session->media_used;
        memcpy(session->media_buf + session->media_used,
               packet + payload_offset, payload_length);
        session->media_used += payload_length;
        sbc_decode_chunk(p, session);
        avdtp_track_delay(p, session);
    }
}

/* ---- AVRCP over AVCTP --------------------------------------------------- */

#define LE_AVCTP_PACKET_SINGLE 0
#define LE_AVCTP_COMMAND 0
#define LE_AVCTP_RESPONSE 1
#define LE_AVC_OPCODE_VENDOR_DEPENDENT 0x00
#define LE_AVC_OPCODE_PASSTHROUGH 0x7c

static uint8_t avctp_make_header(uint8_t transaction, uint8_t packet_type,
                                 uint8_t cr)
{
    return (uint8_t)(((transaction & 0x0f) << 4) |
                     ((packet_type & 0x03) << 2) |
                     ((cr & 0x01) << 1));
}

static uint8_t avctp_transaction(uint8_t header)
{
    return (uint8_t)(header >> 4);
}

static uint8_t avctp_packet_type(uint8_t header)
{
    return (uint8_t)((header >> 2) & 0x03);
}

static uint8_t avctp_cr(uint8_t header)
{
    return (uint8_t)((header >> 1) & 0x01);
}

static void avrcp_send_pdu(struct le_avrcp_session *session, uint8_t transaction,
                           uint8_t pdu_id, uint8_t status,
                           const uint8_t *payload, size_t payload_length)
{
    uint8_t packet[256];
    size_t offset = 0;

    if (payload_length > sizeof(packet) - 13)
        payload_length = sizeof(packet) - 13;
    packet[offset++] = avctp_make_header(transaction, LE_AVCTP_PACKET_SINGLE,
                                         LE_AVCTP_RESPONSE);
    packet[offset++] = (uint8_t)(LE_AVRCP_PID_CONTROL >> 8);
    packet[offset++] = (uint8_t)(LE_AVRCP_PID_CONTROL & 0xff);
    packet[offset++] = status;               /* AV/C response ctype */
    packet[offset++] = 0x48;                 /* panel subunit id + type */
    packet[offset++] = LE_AVC_OPCODE_VENDOR_DEPENDENT;
    packet[offset++] = (uint8_t)((LE_AVRCP_COMPANY_BLUETOOTH >> 16) & 0xff);
    packet[offset++] = (uint8_t)((LE_AVRCP_COMPANY_BLUETOOTH >> 8) & 0xff);
    packet[offset++] = (uint8_t)(LE_AVRCP_COMPANY_BLUETOOTH & 0xff);
    packet[offset++] = pdu_id;
    packet[offset++] = 0x00;                 /* packet type: single */
    packet[offset++] = (uint8_t)(payload_length >> 8);
    packet[offset++] = (uint8_t)payload_length;
    if (payload_length)
        memcpy(packet + offset, payload, payload_length);
    (void)ignore_write(session->fd, packet, offset + payload_length);
}

static void avrcp_send_passthrough(struct le_avrcp_session *session,
                                   uint8_t transaction, uint8_t *packet,
                                   size_t packet_length)
{
    /* The caller has a complete frame in the bounded session buffer.
     * Echo both operands and any operation data, changing only the response
     * fields; a PLAY press/release includes a zero data-length operand. */
    packet[0] = avctp_make_header(transaction, LE_AVCTP_PACKET_SINGLE,
                                  LE_AVCTP_RESPONSE);
    packet[3] = LE_AVRCP_STATUS_ACCEPTED;
    (void)ignore_write(session->fd, packet, packet_length);
}

/* AVRCP absolute volume is 0..0x7f; the speaker master is 0..100. */
static uint8_t volume_percent_to_avrcp(int percent)
{
    if (percent < 0)
        percent = 50;
    if (percent > 100)
        percent = 100;
    return (uint8_t)((percent * 0x7f + 50) / 100);
}

static int volume_avrcp_to_percent(uint8_t absolute)
{
    return ((absolute & 0x7f) * 100 + 0x3f) / 0x7f;
}

static void avrcp_send_volume_changed(struct le_avrcp_session *session,
                                      uint8_t transaction, uint8_t status,
                                      int percent)
{
    uint8_t payload[2];

    payload[0] = LE_AVRCP_EVENT_VOLUME_CHANGED;
    payload[1] = volume_percent_to_avrcp(percent);
    avrcp_send_pdu(session, transaction, LE_AVRCP_PDU_REGISTER_NOTIFICATION,
                   status, payload, sizeof(payload));
}

static void spp_close_session(struct le_spp_session *session,
                              const char *reason)
{
    if (!session || session->fd < 0)
        return;
    if (reason)
        le_log_info("btd-profiles: gadget channel closed (%s)", reason);
    close(session->fd);
    session->fd = -1;
    session->connecting = 0;
    session->connect_started = 0;
    session->has_address = 0;
    session->used = 0;
    session->offered = 0;
    session->answered = 0;
    session->opened_at = 0;
    session->seq = 0;
    session->alert_bytes = 0;
    memset(session->alert_sent, 0, sizeof(session->alert_sent));
}

/*
 * Write framed bytes to a gadget session with a short POLLOUT / POLLHUP
 * liveness check so a dead or stalled peer is reaped immediately rather than
 * blocking btd or silently absorbing writes into a hung-up socket.
 */
static int spp_write_raw(struct le_spp_session *session, const uint8_t *data,
                         size_t length)
{
    size_t sent = 0;

    if (!session || session->fd < 0 || !data || length == 0)
        return -1;
    while (sent < length) {
        struct pollfd pfd;
        int ready;
        ssize_t written;

        pfd.fd = session->fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        do {
            ready = poll(&pfd, 1, 100);
        } while (ready < 0 && errno == EINTR);
        if (ready <= 0) {
            spp_close_session(session, ready == 0 ? "write timeout"
                                                  : strerror(errno));
            return -1;
        }
        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
            spp_close_session(session, "peer hangup/error before write");
            return -1;
        }
        do {
            written = send(session->fd, data + sent, length - sent,
                           MSG_NOSIGNAL);
        } while (written < 0 && errno == EINTR);
        if (written <= 0) {
            spp_close_session(session, written < 0 ? strerror(errno)
                                                   : "zero write");
            return -1;
        }
        sent += (size_t)written;
    }
    return 0;
}

/*
 * Send one AGT directive to a gadget.  The sequence number skips the
 * framing's reserved bytes, and a failed write reaps the session immediately.
 */
static int spp_send(struct le_spp_session *session, const uint8_t *message,
                    size_t message_length)
{
    uint8_t frame[LE_AGT_FRAME_MAX];
    size_t frame_length;

    if (!session || session->fd < 0 || message_length == 0)
        return -1;
    if (++session->seq > 0xEF)
        session->seq = 1;
    if (session->gadget)
        session->gadget->seq = session->seq;
    frame_length = le_agt_encode(frame, sizeof(frame), session->seq, message,
                                message_length);
    if (!frame_length)
        return -1;
    return spp_write_raw(session, frame, frame_length);
}

/* Local wall-clock time as ISO-8601 with a colon in the offset. */
static void spp_format_time(time_t now, char *out, size_t size)
{
    char buffer[40];
    struct tm tm;
    size_t length;

    out[0] = '\0';
    if (!localtime_r(&now, &tm) ||
        strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%S%z", &tm) == 0) {
        return;
    }
    length = strlen(buffer);
    if (length < 5 || (buffer[length - 5] != '+' && buffer[length - 5] != '-'))
        return;
    /* %z is +HHMM; AGT messages carry +HH:MM. */
    snprintf(out, size, "%.*s%c%.2s:%.2s", (int)(length - 5), buffer,
             buffer[length - 5], buffer + length - 4, buffer + length - 2);
}

/*
 * The link is up.  A real Echo opens the session by itself: Discover, then
 * timeinfo, then ClearIndicator (PROTOCOL.md, "Order on connect").  The clock
 * does not start talking until it hears Discover, so the partner must send it.
 */
/* Last timeinfo handed to a gadget: "epoch ISO8601", so a restart is free
 * and the half-hour rule survives one too. */
#ifndef LE_TIMEINFO_STATE
#define LE_TIMEINFO_STATE "/data/libreecho/config/gadget.timeinfo"
#endif
#define LE_TIMEINFO_MAX_AGE_SECONDS (30 * 60)

static time_t last_timeinfo_epoch;

static int read_timeinfo_state(char *out, size_t size)
{
    FILE *file = fopen(LE_TIMEINFO_STATE, "r");
    char line[96];
    long long epoch = 0;
    const char *iso;

    out[0] = '\0';
    last_timeinfo_epoch = 0;
    if (!file)
        return -1;
    if (!fgets(line, sizeof(line), file)) {
        fclose(file);
        return -1;
    }
    fclose(file);
    {
        size_t used = strlen(line);

        while (used && (line[used - 1] == '\n' || line[used - 1] == '\r'))
            line[--used] = '\0';
    }
    iso = strchr(line, ' ');
    if (!iso) {
        /* Older file held only the ISO value; treat it as stale.  Same
         * 32-byte ISO bound as below (and no -Wformat-truncation). */
        snprintf(out, size, "%.32s", line);
        return out[0] ? 0 : -1;
    }
    epoch = strtoll(line, NULL, 10);
    last_timeinfo_epoch = (time_t)epoch;
    /* Only the ISO prefix matters.  A longer value in the file (a hand edit,
     * a truncated write) must not make every comparison look "changed". */
    {
        size_t iso_length = strcspn(iso + 1, "\n\r");

        if (iso_length > 32)
            iso_length = 32;
        if (iso_length >= size)
            iso_length = size - 1;
        memcpy(out, iso + 1, iso_length);
        out[iso_length] = '\0';
    }
    return out[0] ? 0 : -1;
}

/* Atomic: temp file, fsync, rename, so a power cut never leaves half a line.
 * Written only after a timeinfo actually went out. */
static int write_timeinfo_state(const char *value, time_t when)
{
    char temp[sizeof(LE_TIMEINFO_STATE) + 8], line[96];
    int fd, length;

    /* The clock has the value even if /data cannot take it. */
    last_timeinfo_epoch = when;
    length = snprintf(line, sizeof(line), "%lld %s\n", (long long)when, value);
    if (length <= 0 || (size_t)length >= sizeof(line))
        return -1;
    snprintf(temp, sizeof(temp), "%s.tmp", LE_TIMEINFO_STATE);
    fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    if (write(fd, line, (size_t)length) != (ssize_t)length || fsync(fd) != 0) {
        close(fd);
        unlink(temp);
        return -1;
    }
    close(fd);
    if (rename(temp, LE_TIMEINFO_STATE) != 0) {
        unlink(temp);
        return -1;
    }
    return 0;
}

static int spp_send_bootstrap(struct le_spp_session *session)
{
    uint8_t message[LE_AGT_FRAME_MAX];
    char fresh[LE_GADGET_TIME_MAX];
    char last[LE_GADGET_TIME_MAX];
    int changed;

    if (!session->gadget)
        return -1;
    /*
     * A timeinfo makes the clock sweep twelve hours: 12 x 17 s = 204 s,
     * measured on the hardware.  So it is sent only when the clock would
     * display a different minute than the last value it was told, compared
     * against a persisted copy so a btd restart does not buy another sweep.
     * Sub-minute drift is invisible on a wall clock.
     */
    spp_format_time(time(NULL), fresh, sizeof(fresh));
    last[0] = '\0';
    (void)read_timeinfo_state(last, sizeof(last));
    /*
     * The clock keeps its own time, so a reconnect is not a reason to sweep.
     * A real Echo sends timeinfo every 30 minutes; older than that (or a
     * clock that was never told) is worth the 204 s of movement.
     */
    changed = fresh[0] &&
              (!last[0] || last_timeinfo_epoch == 0 ||
               time(NULL) - last_timeinfo_epoch >= LE_TIMEINFO_MAX_AGE_SECONDS);

    if (fresh[0]) {
        memcpy(session->gadget->timeinfo, fresh,
               sizeof(session->gadget->timeinfo));
        session->gadget->timeinfo_valid = 1;
    } else if (last[0]) {
        memcpy(session->gadget->timeinfo, last,
               sizeof(session->gadget->timeinfo));
        session->gadget->timeinfo_valid = 1;
    }

    if (spp_send(session, message,
                 le_agt_build_discover(message, sizeof(message))) < 0)
        return -1;
    if (!session->gadget->timeinfo_valid) {
        le_log_info("btd-profiles: no time known, clock keeps its own");
    } else if (!changed) {
        le_log_info("btd-profiles: clock already has %s, no sweep",
                    session->gadget->timeinfo);
    } else if (spp_send(session, message,
                        le_agt_build_state_update(message, sizeof(message),
                                                  "timeinfo",
                                                  session->gadget->timeinfo)) < 0) {
        return -1;
    } else {
        (void)write_timeinfo_state(session->gadget->timeinfo, time(NULL));
        le_log_info("btd-profiles: timeinfo %s sent, clock sweeps 204 s",
                    session->gadget->timeinfo);
    }
    if (spp_send(session, message,
                 le_agt_build_clear_indicator(message, sizeof(message))) < 0)
        return -1;
    session->offered = 1;
    session->answered = 0;
    session->opened_at = time(NULL);
    return 0;
}

/* The sockaddr_rc we need, without pulling in BlueZ headers. */
struct le_sockaddr_rc {
    unsigned short rc_family;
    unsigned char rc_bdaddr[6];
    unsigned char rc_channel;
};

/* Fresh state for a session slot that now owns `fd`. */
static void spp_session_reset(struct le_spp_session *session, int fd,
                              struct le_gadget *gadget)
{
    session->fd = fd;
    session->connecting = 0;
    session->connect_started = 0;
    session->has_address = 0;
    session->used = 0;
    session->offered = 0;
    session->answered = 0;
    session->opened_at = 0;
    session->seq = 0;
    session->gadget = gadget;
    session->alert_bytes = 0;
    memset(session->alert_sent, 0, sizeof(session->alert_sent));
}

/*
 * A slot for a new session.  A free one first; otherwise one that never
 * answered Discover.  A session that is talking to a clock is never evicted
 * for a newcomer: one that has answered stays until it closes.
 */
static struct le_spp_session *spp_free_slot(struct le_profile_sessions *sessions,
                                            const char *reason)
{
    int i;

    for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i)
        if (sessions->spp[i].fd < 0)
            return &sessions->spp[i];
    for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i)
        if (!sessions->spp[i].answered) {
            spp_close_session(&sessions->spp[i], reason);
            return &sessions->spp[i];
        }
    return NULL;
}

/* The link is up: back to blocking writes (spp_write_raw bounds them with
 * a POLLOUT check) and push the connect sequence. */
static int spp_link_up(struct le_spp_session *session)
{
    int flags = fcntl(session->fd, F_GETFL, 0);

    if (flags >= 0)
        (void)fcntl(session->fd, F_SETFL, flags & ~O_NONBLOCK);
    session->connecting = 0;
    session->connect_started = 0;
    if (spp_send_bootstrap(session) != 0) {
        spp_close_session(session, "bootstrap failed");
        return -1;
    }
    return 0;
}

/* POLLOUT (or an error) on a dial in progress. */
static void spp_finish_connect(struct le_spp_session *session, short revents)
{
    int error = 0;
    socklen_t error_size = sizeof(error);

    if (getsockopt(session->fd, SOL_SOCKET, SO_ERROR, &error, &error_size) < 0)
        error = errno;
    if (!error && (revents & (POLLERR | POLLNVAL)))
        error = EIO;
    if (error) {
        char reason[64];

        snprintf(reason, sizeof(reason), "dial failed: %s", strerror(error));
        spp_close_session(session, reason);
        return;
    }
    if (!(revents & POLLOUT))
        return;
    le_log_info("btd-profiles: gadget channel open");
    (void)spp_link_up(session);
}

/*
 * Dial RFCOMM 4 on a known gadget.  It does not open the data channel itself:
 * it becomes connectable, waits to be called, and only answers once Discover
 * arrives (PROTOCOL.md section 2).  The connect is non-blocking: the socket
 * joins btd's poll set and spp_finish_connect() completes it, so btd (also
 * the A2DP sink) never waits on a peer.
 */
int le_profile_spp_connect(struct le_profiles *p, const uint8_t *address,
                           int type)
{
    struct le_profile_sessions *sessions = p->sessions;
    struct le_sockaddr_rc addr;
    struct le_spp_session *session;
    int fd, flags, i;

    (void)type;
    if (!sessions || !address || !p->gadget)
        return -1;
    for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i)
        if (sessions->spp[i].fd >= 0 && sessions->spp[i].has_address &&
            !memcmp(sessions->spp[i].address, address, 6))
            return 0;           /* dialling it already, or already talking */
    session = spp_free_slot(sessions, "replaced by a new dial");
    if (!session)
        return -1;
    fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC, LE_BTPROTO_RFCOMM);
    if (fd < 0)
        return -1;
    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.rc_family = AF_BLUETOOTH;
    memcpy(addr.rc_bdaddr, address, 6);
    addr.rc_channel = LE_SPP_RFCOMM_CHANNEL;
    spp_session_reset(session, fd, p->gadget);
    session->has_address = 1;
    memcpy(session->address, address, 6);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0)
        return spp_link_up(session);
    if (errno != EINPROGRESS) {
        spp_close_session(session, NULL);
        return -1;
    }
    session->connecting = 1;
    session->connect_started = time(NULL);
    return 0;
}

/*
 * Mirrors the countdowns from timerd onto the clock.  Each alert carries its
 * END time as local ISO-8601 (PROTOCOL.md: scheduledTime is the end, not a
 * duration).  A timer that disappeared gets DeleteAlert.
 */
/*
 * Alerts whose DeleteAlert is deferred until their finish pulse has run.  The
 * clock pulses for about ten seconds and a DeleteAlert during that window
 * cuts the pulse short (techo5, internal/feature/wallclock/bridge.go).
 */
#define LE_GADGET_DEFERRED_MAX 8
#define LE_GADGET_PULSE_CLEAR_SECONDS 11

struct le_deferred_delete {
    char token[LE_GADGET_TOKEN_MAX];
    time_t at;
};

static struct le_deferred_delete deferred_delete[LE_GADGET_DEFERRED_MAX];

static void defer_delete(const char *token, time_t at)
{
    size_t i;

    for (i = 0; i < LE_GADGET_DEFERRED_MAX; ++i) {
        if (!deferred_delete[i].token[0] ||
            !strcmp(deferred_delete[i].token, token)) {
            snprintf(deferred_delete[i].token,
                     sizeof(deferred_delete[i].token), "%.15s", token);
            deferred_delete[i].at = at;
            return;
        }
    }
}

/* Write the DeleteAlerts whose pulse window has passed. */
static void flush_deferred_deletes(struct le_profile_sessions *sessions,
                                  time_t now)
{
    size_t i;

    for (i = 0; i < LE_GADGET_DEFERRED_MAX; ++i) {
        int slot;

        if (!deferred_delete[i].token[0] || now < deferred_delete[i].at)
            continue;
        for (slot = 0; slot < LE_MAX_SPP_SESSIONS; ++slot) {
            uint8_t message[LE_AGT_FRAME_MAX];

            if (sessions->spp[slot].fd < 0 || !sessions->spp[slot].offered)
                continue;
            if (spp_send(&sessions->spp[slot], message,
                         le_agt_build_delete_alert(
                             message, sizeof(message),
                             deferred_delete[i].token)) == 0)
                le_log_info("btd-profiles: deferred DeleteAlert for %s",
                            deferred_delete[i].token);
        }
        deferred_delete[i].token[0] = '\0';
        deferred_delete[i].at = 0;
    }
}

static void spp_sync_alerts_at(struct le_profiles *p, const char *timers_json,
                               time_t now)
{
    struct le_profile_sessions *sessions = p->sessions;
    struct le_gadget *gadget = p->gadget;
    const char *cursor;
    char previous[LE_GADGET_MAX_ALERTS][LE_GADGET_TOKEN_MAX];
    char previous_type[LE_GADGET_MAX_ALERTS];
    int had[LE_GADGET_MAX_ALERTS];
    int reminder_spoke = 0;
    static int was_pulsing;
    static time_t next_pulse;
    static time_t pulse_clear_at;
    int i;

    if (!sessions || !gadget || !timers_json)
        return;

    /* The response is a flat list of small objects; read the three fields the
     * clock needs rather than linking a JSON parser for this shape. */
    {
        /* Tokens the clock currently shows, so a timer that leaves the set
         * gets an explicit DeleteAlert; without it the segment stays lit. */
        size_t k;

        for (k = 0; k < LE_GADGET_MAX_ALERTS; ++k) {
            if (gadget->alerts[k].in_use) {
                memcpy(previous[k], gadget->alerts[k].token,
                       sizeof(previous[k]));
                previous_type[k] = gadget->alerts[k].type[0];
                had[k] = 1;
            } else {
                previous_type[k] = 0;
                had[k] = 0;
            }
        }
    }
    le_gadget_clear_alerts(gadget);
    {
        static size_t last_len;
        size_t len = strlen(timers_json);

        if (len != last_len) {
            last_len = len;
            le_log_info("btd-profiles: timerd JSON %zu bytes, first id at %s",
                        len, strstr(timers_json, "\"id\":") ? "yes" : "NO");
        }
    }
    cursor = timers_json;
    while ((cursor = strstr(cursor, "\"id\":")) != NULL) {
        char token[LE_GADGET_TOKEN_MAX];
        char type[12];
        char when[LE_GADGET_TIME_MAX];
        char *end = NULL;
        long id, seconds;
        const char *kind;
        const char *rem;
        struct tm due;
        char buffer[40];
        size_t length;

        cursor += 5;
        id = strtol(cursor, &end, 10);
        if (!end || end == cursor)
            break;
        cursor = end;

        kind = strstr(cursor, "\"kind\":\"");
        if (!kind)
            break;
        kind += 8;
        if (!strncmp(kind, "countdown", 9))
            strcpy(type, "TIMER");
        else if (!strncmp(kind, "alarm", 5))
            strcpy(type, "ALARM");
        else if (!strncmp(kind, "reminder", 8))
            strcpy(type, "REMINDER");
        else
            continue;               /* not an alert the clock draws */

        rem = strstr(cursor, "\"seconds_remaining\":");
        if (!rem)
            break;
        rem += 20;
        seconds = strtol(rem, &end, 10);
        if (!end || end == rem)
            break;
        cursor = end;
        /*
         * A ringing alert stays in the set: the clock needs its SetAlert for
         * the token, and the pulse comes from the matching StateUpdate.
         * Only a long-expired one is skipped.
         */
        if (seconds < -60)
            continue;

        /*
         * timerd reports the end as an epoch (due_epoch).  Use it: it is
         * zone-independent, and hour/minute is rendered in the daemon's
         * local zone, which need not match ours.
         */
        {
            const char *due_at = strstr(cursor, "\"due_epoch\":");
            time_t when_at;

            if (!due_at)
                continue;
            when_at = (time_t)strtoll(due_at + 12, &end, 10);
            if (!end || end == due_at + 12)
                continue;
            if (!localtime_r(&when_at, &due))
                continue;
        }
        if (strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%S%z", &due) == 0)
            continue;
        length = strlen(buffer);
        if (length < 5)
            continue;
        /* %z is +HHMM; AGT carries +HH:MM. */
        snprintf(when, sizeof(when), "%.*s%c%.2s:%.2s", (int)(length - 5),
                 buffer, buffer[length - 5], buffer + length - 4,
                 buffer + length - 2);
        snprintf(token, sizeof(token), "%ld", id);
        (void)le_gadget_set_alert(gadget, token, type, when);
    }

    {
        const char *ringing_at = strstr(timers_json, "\"ringing\":");
        int ringing = ringing_at ? (int)strtol(ringing_at + 10, NULL, 10) : 0;

        /* `timers=active` is what makes the clock pulse; it is sent once per
         * ring, not repeated, because the pulse self-terminates. */
        /*
         * The key names what is ringing.  A clock draws a timer's arc from
         * SetAlert alone, but an ALARM or REMINDER only pulses when the
         * matching StateUpdate arrives: PROTOCOL.md section 5 lists
         * "Nothing at the scheduled time unless alarms/reminders = active is
         * sent".  A reminder is spoken by timerd; the clock still pulses.
         */
        /*
         * timerd dismisses a reminder as it speaks it (announce_reminder ->
         * le_timer_dismiss_at), so it never reports state=ringing.  A REMINDER
         * that was in the previous set and is gone now has just spoken: that
         * is the moment the clock should pulse.
         */
        {
            size_t k;

            for (k = 0; k < LE_GADGET_MAX_ALERTS; ++k) {
                size_t j;
                int still = 0;

                if (!had[k] || previous_type[k] != 'R')
                    continue;
                for (j = 0; j < LE_GADGET_MAX_ALERTS; ++j)
                    if (gadget->alerts[j].in_use &&
                        !strcmp(gadget->alerts[j].token, previous[k])) {
                        still = 1;
                        break;
                    }
                if (!still)
                    reminder_spoke = 1;
            }
        }
        if (ringing > 0 || reminder_spoke) {
            time_t now_pulse = now;

            /*
             * The clock pulses for ~10 s per `active` and then goes dark, so a
             * ringing alert needs it re-sent about every 12 s (PROTOCOL.md).
             * A reminder is dismissed immediately by timerd as it speaks, so
             * hold `timers=cleared` for LE_GADGET_PULSE_CLEAR_SECONDS (11 s);
             * a countdown/alarm stays `ringing > 0` until stopped, so it
             * clears immediately once `ringing` drops back to 0.
             */
            if (reminder_spoke)
                pulse_clear_at = now_pulse + LE_GADGET_PULSE_CLEAR_SECONDS;
            else
                pulse_clear_at = 0;

            if (reminder_spoke || now_pulse >= next_pulse) {
                next_pulse = now_pulse + 12;
                le_gadget_set_timers_active(gadget, 1);
                was_pulsing = 1;
                for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i) {
                    uint8_t message[LE_AGT_FRAME_MAX];

                    if (sessions->spp[i].fd < 0 || !sessions->spp[i].offered)
                        continue;
                    if (spp_send(&sessions->spp[i], message,
                                 le_agt_build_state_update(
                                     message, sizeof(message), "timers",
                                     "active")) == 0)
                        le_log_info("btd-profiles: timers=active sent");
                }
            }
        } else if (was_pulsing && now >= pulse_clear_at) {
            /*
             * Send the clear once ringing stops and any reminder pulse window
             * has finished.  Reset `next_pulse` so an immediate new ring is
             * never suppressed by the previous throttle window.
             */
            was_pulsing = 0;
            next_pulse = 0;
            pulse_clear_at = 0;
            le_gadget_set_timers_active(gadget, 0);
            for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i) {
                uint8_t message[LE_AGT_FRAME_MAX];

                if (sessions->spp[i].fd < 0 || !sessions->spp[i].offered)
                    continue;
                if (spp_send(&sessions->spp[i], message,
                             le_agt_build_state_update(
                                 message, sizeof(message), "timers",
                                 "cleared")) == 0)
                    le_log_info("btd-profiles: timers=cleared sent");
            }
        }
    }

    for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i) {
        uint8_t frames[LE_AGT_FRAME_MAX * LE_GADGET_MAX_ALERTS];
        size_t length;

        if (sessions->spp[i].fd < 0 || !sessions->spp[i].offered)
            continue;
        {
            size_t k;

            for (k = 0; k < LE_GADGET_MAX_ALERTS; ++k) {
                uint8_t message[LE_AGT_FRAME_MAX];
                size_t j;
                int still = 0;

                if (!had[k])
                    continue;
                for (j = 0; j < LE_GADGET_MAX_ALERTS; ++j)
                    if (gadget->alerts[j].in_use &&
                        !strcmp(gadget->alerts[j].token, previous[k])) {
                        still = 1;
                        break;
                    }
                if (still)
                    continue;
                if (previous_type[k] == 'R') {
                    /* Let the pulse finish before the alert goes away. */
                    defer_delete(previous[k],
                                 now + LE_GADGET_PULSE_CLEAR_SECONDS);
                    le_log_info("btd-profiles: DeleteAlert for %s deferred "
                                "%ds", previous[k],
                                LE_GADGET_PULSE_CLEAR_SECONDS);
                    continue;
                }
                (void)spp_send(&sessions->spp[i], message,
                               le_agt_build_delete_alert(message,
                                                         sizeof(message),
                                                         previous[k]));
                if (sessions->spp[i].fd < 0)
                    break;
            }
        }
        if (sessions->spp[i].fd < 0)
            continue;
        length = le_gadget_build_alert_frames(gadget, frames, sizeof(frames));
        if (!length) {
            static int warned;
            /* Clear dedup cache so a later alert with the same token/time
             * is not mistakenly suppressed. */
            sessions->spp[i].alert_bytes = 0;
            memset(sessions->spp[i].alert_sent, 0,
                   sizeof(sessions->spp[i].alert_sent));
            if (!warned) {
                warned = 1;
                le_log_warn("btd-profiles: no alert frames built (in_use scanning)");
            }
            continue;
        }
        /*
         * Compare the alert set, not the framed bytes: append_frame bumps the
         * gadget sequence number on every encode, so identical content still
         * produces different frames.  The token and the end time are what the
         * clock draws, and they only move when a timer is added, removed,
         * paused or re-armed.
         */
        if (length == sessions->spp[i].alert_bytes &&
            !memcmp(gadget->alerts, sessions->spp[i].alert_sent,
                    sizeof(gadget->alerts)))
            continue;
        if (spp_write_raw(&sessions->spp[i], frames, length) != 0) {
            le_log_warn("btd-profiles: alert write %zu bytes failed", length);
            continue;
        }
        memcpy(sessions->spp[i].alert_sent, gadget->alerts,
               sizeof(gadget->alerts));
        sessions->spp[i].alert_bytes = length;
        le_log_info("btd-profiles: %zu alert bytes to the clock", length);
    }
    flush_deferred_deletes(sessions, now);
}

void le_profile_spp_sync_alerts(struct le_profiles *p, const char *timers_json)
{
    spp_sync_alerts_at(p, timers_json, time(NULL));
}

/*
 * A real Echo re-sends timeinfo every 30 minutes (PROTOCOL.md 5b).  Without
 * it the clock runs on its own quartz and drifts.  Keyed on the half-hour slot
 * (now / 1800), so it goes out once per slot however often the loop wakes,
 * and only while a session is open.  The first pass after a connect only
 * records the slot: a reconnect is not a reason to sweep the hands.  The
 * stored copy is rewritten only after a send went out.
 */
void le_profile_spp_refresh_time(struct le_profiles *p, time_t now)
{
    struct le_profile_sessions *sessions = p->sessions;
    long long slot = (long long)now / 1800;
    char iso[LE_GADGET_TIME_MAX];
    int i, open = 0, sent = 0;

    if (!sessions || !p->gadget)
        return;
    for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i)
        if (sessions->spp[i].fd >= 0 && sessions->spp[i].offered)
            open = 1;
    if (!open)
        return;
    if (sessions->timeinfo_slot == 0) {
        sessions->timeinfo_slot = slot;
        return;
    }
    if (slot == sessions->timeinfo_slot)
        return;
    sessions->timeinfo_slot = slot;
    /* The connect sequence already sent one in this slot. */
    if (last_timeinfo_epoch > 0 && (long long)last_timeinfo_epoch / 1800 == slot)
        return;
    spp_format_time(now, iso, sizeof(iso));
    if (!iso[0])
        return;
    for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i) {
        uint8_t message[LE_AGT_FRAME_MAX];

        if (sessions->spp[i].fd < 0 || !sessions->spp[i].offered)
            continue;
        if (spp_send(&sessions->spp[i], message,
                     le_agt_build_state_update(message, sizeof(message),
                                               "timeinfo", iso)) == 0)
            sent = 1;
    }
    if (!sent)
        return;
    memcpy(p->gadget->timeinfo, iso, sizeof(p->gadget->timeinfo));
    p->gadget->timeinfo[sizeof(p->gadget->timeinfo) - 1] = '\0';
    p->gadget->timeinfo_valid = 1;
    (void)write_timeinfo_state(p->gadget->timeinfo, now);
    le_log_info("btd-profiles: half-hour timeinfo %s sent", iso);
}

static void spp_session_read(struct le_profiles *p,
                             struct le_spp_session *session, short revents)
{
    ssize_t received;
    size_t consumed;
    int payload_length;
    uint8_t payload[LE_AGT_PAYLOAD_MAX];
    char namespace_out[48];
    char name_out[48];

    if (!session || session->fd < 0)
        return;
    if (revents & POLLIN) {
        if (session->used >= sizeof(session->buf))
            session->used = 0;
        received = read(session->fd, session->buf + session->used,
                        sizeof(session->buf) - session->used);
        if (received == 0) {
            spp_close_session(session, "peer closed");
            return;
        }
        if (received < 0) {
            if ((errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) &&
                !(revents & (POLLHUP | POLLERR | POLLNVAL)))
                return;
            spp_close_session(session, strerror(errno));
            return;
        }
        session->used += (size_t)received;

        /* Drain every complete frame the buffer holds. */
        for (;;) {
            consumed = 0;
            payload_length = le_agt_decode(session->buf, session->used, payload,
                                           sizeof(payload), &consumed);
            if (payload_length < 0) {
                /*
                 * Either a partial frame or a corrupt one.  STX and ETX are
                 * never sent raw inside a frame (they are escaped), so the
                 * head is only partial while it starts with STX and no ETX
                 * or later STX has arrived yet.  Anything else is corrupt:
                 * drop up to the next STX and try again, so one bad frame
                 * does not hide every valid frame behind it.
                 */
                size_t i, next = session->used;
                int ended = session->used && session->buf[0] != LE_AGT_STX;

                for (i = 1; i < session->used; ++i) {
                    if (session->buf[i] == LE_AGT_ETX)
                        ended = 1;
                    if (session->buf[i] == LE_AGT_STX) {
                        ended = 1;
                        next = i;
                        break;
                    }
                }
                if (!ended)
                    break;
                if (next < session->used)
                    memmove(session->buf, session->buf + next,
                            session->used - next);
                session->used -= next;
                if (!session->used)
                    break;
                continue;
            }
            if (consumed && session->used > consumed)
                memmove(session->buf, session->buf + consumed,
                        session->used - consumed);
            if (consumed)
                session->used -= consumed;

            if (le_agt_read_event_header(payload, (size_t)payload_length,
                                         namespace_out, sizeof(namespace_out),
                                         name_out, sizeof(name_out)) == 0 &&
                strcmp(namespace_out, "Alexa.Discovery") == 0 &&
                strcmp(name_out, "Discover.Response") == 0) {
                /* The connect sequence already went out on accept; the clock's
                 * own answer is only an acknowledgement. */
                int was_answered = session->answered;

                session->answered = 1;
                le_log_info("btd-profiles: gadget %s discovered",
                            session->offered ? "answered" : "unexpected");
                if (!was_answered && session->has_address &&
                    p->gadget_answered)
                    p->gadget_answered(p->gadget_context, session->address);
            }
        }
    }
    if (revents & (POLLHUP | POLLERR | POLLNVAL)) {
        char reason[48];

        snprintf(reason, sizeof(reason), "peer hangup/error revents=0x%x",
                 (unsigned)revents);
        spp_close_session(session, reason);
    }
}

static void avrcp_session_read(struct le_profiles *p,
                               struct le_avrcp_session *session)
{
    uint8_t *buffer = session->buf;
    ssize_t received = read(session->fd, buffer + session->used,
                            sizeof(session->buf) - session->used);

    if (received <= 0) {
        close(session->fd);
        session->fd = -1;
        session->used = 0;
        session->volume_registered = 0;
        return;
    }
    session->used += (size_t)received;
    while (session->used >= 6) {
        uint8_t header = buffer[0];
        uint8_t transaction = avctp_transaction(header);
        uint16_t profile_id = (uint16_t)((buffer[1] << 8) | buffer[2]);
        uint8_t ctype = buffer[3];
        uint8_t subunit = buffer[4];
        uint8_t opcode = buffer[5];

        (void)ctype;
        if (avctp_packet_type(header) != LE_AVCTP_PACKET_SINGLE ||
            avctp_cr(header) != LE_AVCTP_COMMAND ||
            profile_id != LE_AVRCP_PID_CONTROL) {
            session->used = 0;
            return;
        }
        if ((subunit >> 3) != 0x09) { /* panel subunit only */
            session->used = 0;
            return;
        }
        if (opcode == LE_AVC_OPCODE_VENDOR_DEPENDENT) {
            uint8_t pdu_id;
            size_t pdu_length;

            if (session->used < 13)
                break;
            pdu_id = buffer[9];
            pdu_length = ((size_t)buffer[11] << 8) | buffer[12];
            if (13 + pdu_length > session->used)
                break;
            switch (pdu_id) {
            case LE_AVRCP_PDU_GET_CAPABILITIES: {
                uint8_t payload[6];
                size_t offset = 0;

                if (pdu_length != 1 || (buffer[13] != 0x02 && buffer[13] != 0x03)) {
                    payload[0] = 0x01; /* invalid parameter */
                    avrcp_send_pdu(session, transaction, pdu_id,
                                   LE_AVRCP_STATUS_REJECTED, payload, 1);
                    break;
                }
                payload[offset++] = buffer[13]; /* requested capability only */
                payload[offset++] = buffer[13] == 0x02 ? 1 : 2;
                if (buffer[13] == 0x02) { /* company IDs */
                    payload[offset++] = (uint8_t)((LE_AVRCP_COMPANY_BLUETOOTH >> 16) & 0xff);
                    payload[offset++] = (uint8_t)((LE_AVRCP_COMPANY_BLUETOOTH >> 8) & 0xff);
                    payload[offset++] = (uint8_t)(LE_AVRCP_COMPANY_BLUETOOTH & 0xff);
                } else { /* supported events */
                    payload[offset++] = LE_AVRCP_EVENT_PLAYBACK_STATUS;
                    payload[offset++] = LE_AVRCP_EVENT_VOLUME_CHANGED;
                }
                avrcp_send_pdu(session, transaction, pdu_id,
                               LE_AVRCP_STATUS_STABLE, payload, offset);
                break;
            }
            case LE_AVRCP_PDU_GET_ELEMENT_ATTRIBUTES: {
                uint8_t payload[4] = { 0, 0, 0, 0 };
                avrcp_send_pdu(session, transaction, pdu_id,
                               LE_AVRCP_STATUS_STABLE, payload, 4);
                break;
            }
            case LE_AVRCP_PDU_REGISTER_NOTIFICATION: {
                /* Respond with STOPPED playback status; the event never
                 * changes for a sink that has no local transport state. */
                uint8_t payload[1] = { 0x00 };

                if (pdu_length >= 1 &&
                    buffer[13] == LE_AVRCP_EVENT_VOLUME_CHANGED) {
                    /* Interim now; CHANGED when the local master moves. */
                    session->volume_registered = 1;
                    session->volume_transaction = transaction;
                    avrcp_send_volume_changed(session, transaction,
                                              LE_AVRCP_STATUS_INTERIM,
                                              p->volume_percent);
                    break;
                }
                avrcp_send_pdu(session, transaction, pdu_id,
                               LE_AVRCP_STATUS_INTERIM, payload, 1);
                break;
            }
            case LE_AVRCP_PDU_SET_ABSOLUTE_VOLUME: {
                /* The phone's slider drives the speaker master, exactly as an
                 * AirPlay sender does, and the phone then streams full-scale
                 * PCM instead of attenuating it before SBC. */
                uint8_t payload[1];
                int percent;

                if (pdu_length != 1) {
                    payload[0] = 0x01; /* invalid parameter */
                    avrcp_send_pdu(session, transaction, pdu_id,
                                   LE_AVRCP_STATUS_REJECTED, payload, 1);
                    break;
                }
                percent = volume_avrcp_to_percent(buffer[13]);
                if (!p->volume_set ||
                    p->volume_set(p->volume_context, percent) != 0) {
                    payload[0] = 0x03; /* internal error */
                    avrcp_send_pdu(session, transaction, pdu_id,
                                   LE_AVRCP_STATUS_REJECTED, payload, 1);
                    break;
                }
                /* Our own write is not a local change to report back. */
                p->volume_percent = percent;
                payload[0] = (uint8_t)(buffer[13] & 0x7f);
                avrcp_send_pdu(session, transaction, pdu_id,
                               LE_AVRCP_STATUS_ACCEPTED, payload, 1);
                break;
            }
            default:
                avrcp_send_pdu(session, transaction, pdu_id,
                               LE_AVRCP_STATUS_NOT_IMPLEMENTED, NULL, 0);
                break;
            }
            session->used -= 13 + pdu_length;
            memmove(buffer, buffer + 13 + pdu_length, session->used);
            continue;
        }
        if (opcode == LE_AVC_OPCODE_PASSTHROUGH) {
            size_t packet_length;

            /* State/operation is followed by the operation-data length. */
            if (session->used < 8)
                break;
            packet_length = 8 + (size_t)buffer[7];
            if (packet_length > session->used)
                break;
            avrcp_send_passthrough(session, transaction, buffer, packet_length);
            session->used -= packet_length;
            memmove(buffer, buffer + packet_length, session->used);
            continue;
        }
        session->used = 0;
        return;
    }
}

/* ---- Public entry points ---------------------------------------------- */

int le_profile_open(struct le_profiles *p, const char *service_name)
{
    int fd;

    if (le_profile_test_init(p, service_name) != 0)
        return -1;

    fd = l2cap_seqpacket_listen(LE_PSM_SDP);
    if (fd >= 0) {
        p->sdp_listener = fd;
        p->registered_sdp = 1;
    } else {
        le_log_warn("btd-profiles: SDP listener failed: %s", strerror(errno));
    }
    fd = l2cap_seqpacket_listen(LE_PSM_AVDTP);
    if (fd >= 0) {
        p->avdtp_listener = fd;
        p->registered_a2dp_sink = 1;
    } else {
        le_log_warn("btd-profiles: AVDTP listener failed: %s", strerror(errno));
    }
    fd = l2cap_seqpacket_listen(LE_PSM_AVRCP);
    if (fd >= 0) {
        p->avrcp_listener = fd;
        p->registered_avrcp = 1;
    } else {
        le_log_warn("btd-profiles: AVRCP listener failed: %s", strerror(errno));
    }
    /* SPP for Alexa Gadgets is opt-in: le_profile_spp_enable(). */
    le_log_info("btd-profiles: sdp=%s avdtp=%s avrcp=%s",
                p->registered_sdp ? "listening" : "unavailable",
                p->registered_a2dp_sink ? "listening" : "unavailable",
                p->registered_avrcp ? "listening" : "unavailable");
    return p->registered_sdp || p->registered_a2dp_sink || p->registered_avrcp
        ? 0 : -1;
}

/*
 * Apply the switch.  `listener` is an already bound RFCOMM 4 socket or -1;
 * split out so the host test can hand in its own socket.
 */
static int spp_apply_enable(struct le_profiles *p, struct le_gadget *gadget,
                            int listener)
{
    struct le_profile_sessions *sessions = p->sessions;
    int i;

    if (!sessions) {
        if (listener >= 0)
            close(listener);
        return -1;
    }
    if (!gadget) {
        for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i)
            spp_close_session(&sessions->spp[i], "wall clock turned off");
        if (p->spp_listener >= 0)
            close(p->spp_listener);
        p->spp_listener = -1;
        p->registered_spp = 0;
        sessions->records[LE_SDP_SPP_SLOT].in_use = 0;
        sessions->timeinfo_slot = 0;
        if (p->gadget)
            le_log_info("btd-profiles: wall clock off: SPP withdrawn");
        p->gadget = NULL;
        if (listener >= 0)
            close(listener);
        return 0;
    }
    p->gadget = gadget;
    for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i)
        sessions->spp[i].gadget = gadget;
    if (p->spp_listener < 0 && listener >= 0) {
        p->spp_listener = listener;
    } else if (listener >= 0) {
        close(listener);
    }
    p->registered_spp = p->spp_listener >= 0;
    sessions->records[LE_SDP_SPP_SLOT].in_use = p->registered_spp;
    le_log_info("btd-profiles: wall clock on: spp=%s",
                p->registered_spp ? "listening" : "unavailable");
    return 0;
}

int le_profile_spp_enable(struct le_profiles *p, struct le_gadget *gadget)
{
    int listener = -1;

    if (gadget && p->spp_listener < 0) {
        /*
         * SPP on RFCOMM channel 4 for Alexa Gadgets.  The protocol is served
         * by the kernel (CONFIG_BT_RFCOMM), so userspace only binds the
         * channel and accepts connections; AGT framing sits on top.
         */
        listener = rfcomm_channel_listen(LE_SPP_RFCOMM_CHANNEL);
        if (listener < 0)
            le_log_warn("btd-profiles: SPP channel %d listener failed: %s",
                        LE_SPP_RFCOMM_CHANNEL, strerror(errno));
    }
    return spp_apply_enable(p, gadget, listener);
}

int le_profile_spp_enabled(const struct le_profiles *p)
{
    return p->gadget != NULL;
}

int le_profile_spp_session_open(const struct le_profiles *p)
{
    const struct le_profile_sessions *sessions = p->sessions;
    int i;

    if (!sessions || !p->gadget)
        return 0;
    for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i)
        if (sessions->spp[i].fd >= 0 && sessions->spp[i].offered)
            return 1;
    return 0;
}

int le_profile_spp_connected(const struct le_profiles *p)
{
    const struct le_profile_sessions *sessions = p->sessions;
    int i;

    if (!sessions || !p->gadget)
        return 0;
    for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i)
        if (sessions->spp[i].fd >= 0 && sessions->spp[i].answered)
            return 1;
    return 0;
}

/* Reap dials and handshakes that ran out of time, then the half hour. */
void le_profile_spp_tick(struct le_profiles *p, time_t now)
{
    struct le_profile_sessions *sessions = p->sessions;
    int i;

    if (!sessions || !p->gadget)
        return;
    for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i) {
        struct le_spp_session *s = &sessions->spp[i];

        if (s->fd < 0)
            continue;
        if (s->connecting && s->connect_started > 0 &&
            now - s->connect_started >= LE_GADGET_CONNECT_TIMEOUT_SECONDS)
            spp_close_session(s, "dial timeout");
        else if (s->offered && !s->answered && s->opened_at > 0 &&
                 now - s->opened_at >= LE_GADGET_HANDSHAKE_TIMEOUT_SECONDS)
            spp_close_session(s, "Discover.Response timeout");
    }
    le_profile_spp_refresh_time(p, now);
}

int le_profile_spp_resync(struct le_profiles *p)
{
    struct le_profile_sessions *sessions = p->sessions;
    char iso[LE_GADGET_TIME_MAX];
    time_t now = time(NULL);
    int i, sent = 0;

    if (!sessions || !p->gadget)
        return -1;
    (void)unlink(LE_TIMEINFO_STATE);
    last_timeinfo_epoch = 0;
    spp_format_time(now, iso, sizeof(iso));
    if (!iso[0])
        return 0;
    for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i) {
        uint8_t message[LE_AGT_FRAME_MAX];

        if (sessions->spp[i].fd < 0 || !sessions->spp[i].offered)
            continue;
        if (spp_send(&sessions->spp[i], message,
                     le_agt_build_state_update(message, sizeof(message),
                                               "timeinfo", iso)) == 0)
            sent = 1;
    }
    if (sent) {
        memcpy(p->gadget->timeinfo, iso, sizeof(p->gadget->timeinfo));
        p->gadget->timeinfo[sizeof(p->gadget->timeinfo) - 1] = '\0';
        p->gadget->timeinfo_valid = 1;
        sessions->timeinfo_slot = (long long)now / 1800;
        (void)write_timeinfo_state(p->gadget->timeinfo, now);
        le_log_info("btd-profiles: clock re-set to %s on request", iso);
    }
    return 0;
}

void le_profile_close(struct le_profiles *p)
{
    struct le_profile_sessions *sessions = p->sessions;
    int i;

    if (p->sdp_listener >= 0) close(p->sdp_listener);
    if (p->avdtp_listener >= 0) close(p->avdtp_listener);
    if (p->avrcp_listener >= 0) close(p->avrcp_listener);
    if (p->spp_listener >= 0) close(p->spp_listener);
    if (p->media_bus_fd >= 0) close(p->media_bus_fd);
    if (sessions) {
        for (i = 0; i < LE_MAX_SDP_SESSIONS; ++i)
            if (sessions->sdp[i].fd >= 0) close(sessions->sdp[i].fd);
        for (i = 0; i < LE_MAX_AVDTP_SESSIONS; ++i) {
            if (sessions->avdtp[i].fd >= 0) close(sessions->avdtp[i].fd);
            if (sessions->avdtp[i].media_fd >= 0) close(sessions->avdtp[i].media_fd);
            if (sessions->avdtp[i].sbc_ready) sbc_finish(&sessions->avdtp[i].sbc);
        }
        for (i = 0; i < LE_MAX_AVRCP_SESSIONS; ++i)
            if (sessions->avrcp[i].fd >= 0) close(sessions->avrcp[i].fd);
        for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i)
            if (sessions->spp[i].fd >= 0) close(sessions->spp[i].fd);
        free(sessions);
    }
    memset(p, 0, sizeof(*p));
    p->sdp_listener = -1;
    p->avdtp_listener = -1;
    p->avrcp_listener = -1;
    p->spp_listener = -1;
    p->media_bus_fd = -1;
}

int le_profile_poll_setup(struct le_profiles *p, struct pollfd *pollfds,
                          int max_fds, int *fd_map)
{
    struct le_profile_sessions *sessions = p->sessions;
    int count = 0;
    int i;

    if (!sessions)
        return 0;
    if (p->sdp_listener >= 0 && count < max_fds) {
        pollfds[count].fd = p->sdp_listener;
        pollfds[count].events = POLLIN;
        fd_map[count] = 1;
        count++;
    }
    if (p->avdtp_listener >= 0 && count < max_fds) {
        pollfds[count].fd = p->avdtp_listener;
        pollfds[count].events = POLLIN;
        fd_map[count] = 2;
        count++;
    }
    if (p->avrcp_listener >= 0 && count < max_fds) {
        pollfds[count].fd = p->avrcp_listener;
        pollfds[count].events = POLLIN;
        fd_map[count] = 3;
        count++;
    }
    for (i = 0; i < LE_MAX_SDP_SESSIONS && count < max_fds; ++i) {
        if (sessions->sdp[i].fd >= 0) {
            pollfds[count].fd = sessions->sdp[i].fd;
            pollfds[count].events = POLLIN;
            fd_map[count] = 10 + i;
            count++;
        }
    }
    for (i = 0; i < LE_MAX_AVDTP_SESSIONS && count < max_fds; ++i) {
        if (sessions->avdtp[i].fd >= 0) {
            pollfds[count].fd = sessions->avdtp[i].fd;
            pollfds[count].events = POLLIN;
            fd_map[count] = 20 + i;
            count++;
        }
        if (sessions->avdtp[i].media_fd >= 0 && count < max_fds) {
            pollfds[count].fd = sessions->avdtp[i].media_fd;
            pollfds[count].events = POLLIN;
            fd_map[count] = 30 + i;
            count++;
        }
    }
    for (i = 0; i < LE_MAX_AVRCP_SESSIONS && count < max_fds; ++i) {
        if (sessions->avrcp[i].fd >= 0) {
            pollfds[count].fd = sessions->avrcp[i].fd;
            pollfds[count].events = POLLIN;
            fd_map[count] = 40 + i;
            count++;
        }
    }
    if (p->spp_listener >= 0 && count < max_fds) {
        pollfds[count].fd = p->spp_listener;
        pollfds[count].events = POLLIN;
        fd_map[count] = 4;
        count++;
    }
    for (i = 0; i < LE_MAX_SPP_SESSIONS && count < max_fds; ++i) {
        if (sessions->spp[i].fd >= 0) {
            pollfds[count].fd = sessions->spp[i].fd;
            /* A dial in progress completes on POLLOUT. */
            pollfds[count].events = sessions->spp[i].connecting ? POLLOUT : POLLIN;
            fd_map[count] = 50 + i;
            count++;
        }
    }
    return count;
}

void le_profile_poll_events(struct le_profiles *p, const struct pollfd *pollfds,
                            const int *fd_map, int count)
{
    struct le_profile_sessions *sessions = p->sessions;
    int i;

    if (!sessions)
        return;
    for (i = 0; i < count; ++i) {
        if (!(pollfds[i].revents & (POLLIN | POLLOUT | POLLHUP | POLLERR | POLLNVAL)))
            continue;
        switch (fd_map[i]) {
        case 1: {
            int client = accept(p->sdp_listener, NULL, NULL);
            int slot;
            if (client < 0)
                break;
            for (slot = 0; slot < LE_MAX_SDP_SESSIONS; ++slot)
                if (sessions->sdp[slot].fd < 0)
                    break;
            if (slot == LE_MAX_SDP_SESSIONS) {
                close(client);
                break;
            }
            sessions->sdp[slot].fd = client;
            sessions->sdp[slot].used = 0;
            break;
        }
        case 2: {
            /* AVDTP PSM carries both the signaling channel and, after the
             * stream is opened, the media transport channel.  The first free
             * session takes the connection; an open stream waiting for media
             * claims it instead. */
            int client = accept(p->avdtp_listener, NULL, NULL);
            int slot;
            if (client < 0)
                break;
            for (slot = 0; slot < LE_MAX_AVDTP_SESSIONS; ++slot) {
                if (sessions->avdtp[slot].fd >= 0 &&
                    sessions->avdtp[slot].open &&
                    sessions->avdtp[slot].media_fd < 0) {
                    sessions->avdtp[slot].media_fd = client;
                    l2cap_set_imtu(client);
                    break;
                }
            }
            if (slot == LE_MAX_AVDTP_SESSIONS) {
                for (slot = 0; slot < LE_MAX_AVDTP_SESSIONS; ++slot)
                    if (sessions->avdtp[slot].fd < 0)
                        break;
                if (slot == LE_MAX_AVDTP_SESSIONS) {
                    close(client);
                    break;
                }
                memset(&sessions->avdtp[slot], 0,
                       sizeof(sessions->avdtp[slot]));
                sessions->avdtp[slot].fd = client;
                sessions->avdtp[slot].media_fd = -1;
            }
            break;
        }
        case 3: {
            int client = accept(p->avrcp_listener, NULL, NULL);
            int slot;
            if (client < 0)
                break;
            for (slot = 0; slot < LE_MAX_AVRCP_SESSIONS; ++slot)
                if (sessions->avrcp[slot].fd < 0)
                    break;
            if (slot == LE_MAX_AVRCP_SESSIONS) {
                close(client);
                break;
            }
            sessions->avrcp[slot].fd = client;
            sessions->avrcp[slot].used = 0;
            sessions->avrcp[slot].volume_registered = 0;
            break;
        }
        case 4: {
            struct le_sockaddr_rc peer;
            socklen_t peer_size = sizeof(peer);
            struct le_spp_session *session = NULL;
            int client, slot;

            memset(&peer, 0, sizeof(peer));
            client = accept(p->spp_listener, (struct sockaddr *)&peer,
                            &peer_size);
            if (client < 0)
                break;
            if (!p->gadget) {
                close(client);
                break;
            }
            /* The same gadget calling again: its old session is stale. */
            if (peer.rc_family == AF_BLUETOOTH)
                for (slot = 0; slot < LE_MAX_SPP_SESSIONS; ++slot)
                    if (sessions->spp[slot].fd >= 0 &&
                        sessions->spp[slot].has_address &&
                        !memcmp(sessions->spp[slot].address, peer.rc_bdaddr, 6)) {
                        spp_close_session(&sessions->spp[slot],
                                          "replaced by incoming");
                        session = &sessions->spp[slot];
                        break;
                    }
            if (!session)
                session = spp_free_slot(sessions, "replaced by incoming");
            if (!session) {
                /* Every slot is talking to a clock; keep them. */
                close(client);
                break;
            }
            spp_session_reset(session, client, p->gadget);
            if (peer.rc_family == AF_BLUETOOTH) {
                session->has_address = 1;
                memcpy(session->address, peer.rc_bdaddr, 6);
            }
            /*
             * A real Echo opens the session as soon as the gadget connects.
             * Waiting for the clock's Discover.Response deadlocks: it sends
             * nothing until it has heard Discover, then drops the link after
             * ~58 s (PROTOCOL.md section 2).
             */
            if (spp_send_bootstrap(session) != 0) {
                spp_close_session(session, "bootstrap failed");
                le_log_warn("btd-profiles: SPP bootstrap failed");
            }
            break;
        }
        default:
            if (fd_map[i] >= 10 && fd_map[i] < 10 + LE_MAX_SDP_SESSIONS) {
                sdp_session_read(sessions,
                                 &sessions->sdp[fd_map[i] - 10]);
            } else if (fd_map[i] >= 20 && fd_map[i] < 20 + LE_MAX_AVDTP_SESSIONS) {
                avdtp_session_read(p, &sessions->avdtp[fd_map[i] - 20]);
            } else if (fd_map[i] >= 30 && fd_map[i] < 30 + LE_MAX_AVDTP_SESSIONS) {
                avdtp_media_read(p, &sessions->avdtp[fd_map[i] - 30]);
            } else if (fd_map[i] >= 40 && fd_map[i] < 40 + LE_MAX_AVRCP_SESSIONS) {
                avrcp_session_read(p, &sessions->avrcp[fd_map[i] - 40]);
            } else if (fd_map[i] >= 50 && fd_map[i] < 50 + LE_MAX_SPP_SESSIONS) {
                struct le_spp_session *spp = &sessions->spp[fd_map[i] - 50];

                if (spp->connecting)
                    spp_finish_connect(spp, pollfds[i].revents);
                else
                    spp_session_read(p, spp, pollfds[i].revents);
            }
            break;
        }
    }
    {
        int active = 0;
        int i2;
        for (i2 = 0; i2 < LE_MAX_AVDTP_SESSIONS; ++i2)
            if (sessions->avdtp[i2].streaming)
                active = 1;
        p->stream_active = active;
    }
}

int le_profile_registered_sdp(const struct le_profiles *p)
{
    return p->registered_sdp;
}

int le_profile_registered_a2dp_sink(const struct le_profiles *p)
{
    return p->registered_a2dp_sink;
}

int le_profile_registered_avrcp(const struct le_profiles *p)
{
    return p->registered_avrcp;
}

int le_profile_registered_spp(const struct le_profiles *p)
{
    return p->registered_spp;
}

int le_profile_stream_active(const struct le_profiles *p)
{
    return p->stream_active;
}

/* ---- Test seam --------------------------------------------------------- */

/*
 * Initialize the profile state (records and session slots) without binding
 * any L2CAP sockets.  Used by the host-side wire-format regression test, and
 * shared with le_profile_open().
 */
int le_profile_test_init(struct le_profiles *p, const char *service_name)
{
    struct le_profile_sessions *sessions;
    int i;

    memset(p, 0, sizeof(*p));
    p->sdp_listener = -1;
    p->avdtp_listener = -1;
    p->avrcp_listener = -1;
    p->spp_listener = -1;
    p->media_bus_fd = -1;
    p->volume_percent = -1;
    snprintf(p->service_name, sizeof(p->service_name), "%s",
             service_name && service_name[0] ? service_name : "LibreEcho");
    sessions = calloc(1, sizeof(*sessions));
    if (!sessions)
        return -1;
    for (i = 0; i < LE_MAX_SDP_SESSIONS; ++i)
        sessions->sdp[i].fd = -1;
    for (i = 0; i < LE_MAX_AVDTP_SESSIONS; ++i) {
        sessions->avdtp[i].fd = -1;
        sessions->avdtp[i].media_fd = -1;
    }
    for (i = 0; i < LE_MAX_AVRCP_SESSIONS; ++i)
        sessions->avrcp[i].fd = -1;
    for (i = 0; i < LE_MAX_SPP_SESSIONS; ++i)
        sessions->spp[i].fd = -1;
    p->sessions = sessions;
    build_record_set(sessions, p->service_name);
    return 0;
}

void le_profile_test_cleanup(struct le_profiles *p)
{
    le_profile_close(p);
}

static ssize_t test_exchange(int (*reader)(struct le_profiles *,
                                           struct le_profile_sessions *,
                                           int slot),
                             struct le_profiles *p,
                             const uint8_t *request, size_t request_len,
                             uint8_t *response, size_t response_max)
{
    struct le_profile_sessions *sessions = p->sessions;
    int fds[2];
    ssize_t n;
    size_t used = 0;
    int slot;

    if (!sessions || request_len == 0 || response_max < 5)
        return -1;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) < 0)
        return -1;
    for (slot = 0; slot < LE_MAX_SDP_SESSIONS; ++slot)
        if (sessions->sdp[slot].fd < 0)
            break;
    if (slot == LE_MAX_SDP_SESSIONS) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    sessions->sdp[slot].fd = fds[0];
    sessions->sdp[slot].used = 0;
    if (write(fds[1], request, request_len) < 0) {
        close(fds[0]);
        close(fds[1]);
        sessions->sdp[slot].fd = -1;
        return -1;
    }
    reader(p, sessions, slot);
    /* Read the complete response; it may arrive in pieces. */
    while (used < response_max) {
        struct pollfd pollfd = { .fd = fds[1], .events = POLLIN };
        ssize_t count;

        if (used >= 5) {
            size_t param_length = ((size_t)response[3] << 8) | response[4];
            if (used >= 5 + param_length)
                break;
        }
        if (poll(&pollfd, 1, 2000) <= 0)
            break;
        count = read(fds[1], response + used, response_max - used);
        if (count <= 0)
            break;
        used += (size_t)count;
    }
    n = (ssize_t)used;
    close(fds[0]);
    close(fds[1]);
    sessions->sdp[slot].fd = -1;
    sessions->sdp[slot].used = 0;
    return n;
}

static int test_read_sdp_slot(struct le_profiles *p,
                              struct le_profile_sessions *sessions, int slot)
{
    sdp_session_read(sessions, &sessions->sdp[slot]);
    (void)p;
    return 0;
}

ssize_t le_profile_test_sdp_exchange(struct le_profiles *p,
                                     const uint8_t *request, size_t request_len,
                                     uint8_t *response, size_t response_max)
{
    return test_exchange(test_read_sdp_slot, p, request, request_len,
                         response, response_max);
}

ssize_t le_profile_test_avdtp_exchange(struct le_profiles *p,
                                       const uint8_t *request,
                                       size_t request_len,
                                       uint8_t *response,
                                       size_t response_max)
{
    return le_profile_test_avdtp_exchange_followup(p, request, request_len,
                                                   response, response_max,
                                                   NULL, 0, NULL);
}

ssize_t le_profile_test_avdtp_exchange_followup(struct le_profiles *p,
                                                const uint8_t *request,
                                                size_t request_len,
                                                uint8_t *response,
                                                size_t response_max,
                                                uint8_t *followup,
                                                size_t followup_max,
                                                ssize_t *followup_len)
{
    struct le_profile_sessions *sessions = p ? p->sessions : NULL;
    struct le_avdtp_session *session;
    struct pollfd pollfd;
    int fds[2];
    ssize_t result = -1;

    if (followup_len)
        *followup_len = -1;
    if (!sessions || !request || !request_len || !response || !response_max)
        return -1;
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds) < 0)
        return -1;
    session = &sessions->avdtp[0];
    session->fd = fds[0];
    session->signal_used = 0;
    if (write(fds[1], request, request_len) != (ssize_t)request_len)
        goto done;
    avdtp_session_read(p, session);
    pollfd.fd = fds[1];
    pollfd.events = POLLIN;
    pollfd.revents = 0;
    if (poll(&pollfd, 1, 100) > 0)
        result = read(fds[1], response, response_max);
    if (result > 0 && followup && followup_max && followup_len) {
        pollfd.revents = 0;
        if (poll(&pollfd, 1, 100) > 0)
            *followup_len = read(fds[1], followup, followup_max);
    }

done:
    close(fds[0]);
    close(fds[1]);
    session->fd = -1;
    session->signal_used = 0;
    return result;
}

int le_profile_test_avdtp_sbc_byte3(const struct le_profiles *p,
                                    uint8_t *blocks, uint8_t *subbands,
                                    uint8_t *allocation)
{
    const struct le_profile_sessions *sessions = p ? p->sessions : NULL;
    const struct le_avdtp_session *session;

    if (!sessions || !blocks || !subbands || !allocation)
        return -1;
    session = &sessions->avdtp[0];
    if (!session->configured)
        return -1;
    *blocks = session->sbc.blocks;
    *subbands = session->sbc.subbands;
    *allocation = session->sbc.allocation;
    return 0;
}

ssize_t le_profile_test_avrcp_exchange(struct le_profiles *p,
                                       const uint8_t *request,
                                       size_t request_len,
                                       uint8_t *response,
                                       size_t response_max)
{
    struct le_profile_sessions *sessions = p ? p->sessions : NULL;
    struct le_avrcp_session *session = NULL;
    struct pollfd pollfd;
    int fds[2];
    int slot;
    ssize_t result = -1;

    if (!sessions || !request || !request_len || !response || !response_max)
        return -1;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) < 0)
        return -1;
    for (slot = 0; slot < LE_MAX_AVRCP_SESSIONS; ++slot) {
        if (sessions->avrcp[slot].fd < 0) {
            session = &sessions->avrcp[slot];
            break;
        }
    }
    if (!session)
        goto close_pair;
    session->fd = fds[0];
    session->used = 0;
    session->volume_registered = 0;
    if (write(fds[1], request, request_len) != (ssize_t)request_len)
        goto done;
    avrcp_session_read(p, session);
    pollfd.fd = fds[1];
    pollfd.events = POLLIN;
    pollfd.revents = 0;
    if (poll(&pollfd, 1, 2000) > 0)
        result = read(fds[1], response, response_max);

done:
    close(fds[0]);
    close(fds[1]);
    session->fd = -1;
    session->used = 0;
    return result;

close_pair:
    close(fds[0]);
    close(fds[1]);
    return -1;
}

void le_profile_set_volume_handler(struct le_profiles *p,
                                   int (*set)(void *context, int percent),
                                   void *context)
{
    p->volume_set = set;
    p->volume_context = context;
}

void le_profile_set_local_volume(struct le_profiles *p, int percent)
{
    struct le_profile_sessions *sessions = p ? p->sessions : NULL;
    int i;

    if (!sessions || percent < 0 || percent > 100 ||
        percent == p->volume_percent)
        return;
    p->volume_percent = percent;
    /* A notification completes once; the phone re-registers after CHANGED. */
    for (i = 0; i < LE_MAX_AVRCP_SESSIONS; ++i) {
        struct le_avrcp_session *session = &sessions->avrcp[i];

        if (session->fd < 0 || !session->volume_registered)
            continue;
        session->volume_registered = 0;
        avrcp_send_volume_changed(session, session->volume_transaction,
                                  LE_AVRCP_STATUS_CHANGED, percent);
    }
}

ssize_t le_profile_test_avrcp_local_volume(struct le_profiles *p,
                                           const uint8_t *request,
                                           size_t request_len, int percent,
                                           uint8_t *interim,
                                           size_t interim_max,
                                           uint8_t *changed,
                                           size_t changed_max)
{
    struct le_profile_sessions *sessions = p ? p->sessions : NULL;
    struct le_avrcp_session *session = NULL;
    struct pollfd pollfd;
    int fds[2];
    int slot;
    ssize_t result = -1;

    if (!sessions || !request || !request_len || !interim || !changed)
        return -1;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) < 0)
        return -1;
    for (slot = 0; slot < LE_MAX_AVRCP_SESSIONS; ++slot) {
        if (sessions->avrcp[slot].fd < 0) {
            session = &sessions->avrcp[slot];
            break;
        }
    }
    if (!session) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    session->fd = fds[0];
    session->used = 0;
    session->volume_registered = 0;
    if (write(fds[1], request, request_len) != (ssize_t)request_len)
        goto done;
    avrcp_session_read(p, session);
    pollfd.fd = fds[1];
    pollfd.events = POLLIN;
    pollfd.revents = 0;
    if (poll(&pollfd, 1, 2000) <= 0 ||
        read(fds[1], interim, interim_max) <= 0)
        goto done;
    le_profile_set_local_volume(p, percent);
    pollfd.revents = 0;
    if (poll(&pollfd, 1, 2000) > 0)
        result = read(fds[1], changed, changed_max);

done:
    close(fds[0]);
    close(fds[1]);
    session->fd = -1;
    session->used = 0;
    session->volume_registered = 0;
    return result;
}
