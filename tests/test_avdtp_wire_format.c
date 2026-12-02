#define _POSIX_C_SOURCE 200809L

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "adapter/bt_profile.h"
#include "adapter/bt-sbc/sbc.h"

static int failures;

/* A2DP SBC codec information byte 1 (spec 4.3.2): block length in bits 7-4,
 * subbands in bits 3-2 (0x08 = 4, 0x04 = 8), allocation in bits 1-0 (0x02 =
 * SNR, 0x01 = loudness). Every one-hot combination is checked. */
static const uint8_t sbc_block_bits[4] = { 0x80, 0x40, 0x20, 0x10 };
static const uint8_t sbc_block_codes[4] = {
    SBC_BLK_4, SBC_BLK_8, SBC_BLK_12, SBC_BLK_16
};
static const uint8_t sbc_subband_bits[2] = { 0x08, 0x04 };
static const uint8_t sbc_subband_codes[2] = { SBC_SB_4, SBC_SB_8 };
static const uint8_t sbc_alloc_bits[2] = { 0x02, 0x01 };
static const uint8_t sbc_alloc_codes[2] = { SBC_AM_SNR, SBC_AM_LOUDNESS };

static void check(int condition, const char *what)
{
    if (condition)
        printf("ok: %s\n", what);
    else {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static ssize_t configure(struct le_profiles *profiles, const uint8_t *request,
                         size_t request_len, uint8_t *response,
                         uint8_t *followup, ssize_t *followup_len)
{
    ssize_t length;

    if (le_profile_test_init(profiles, "LibreEcho") != 0)
        return -1;
    length = le_profile_test_avdtp_exchange_followup(
        profiles, request, request_len, response, 64, followup, 64,
        followup_len);
    le_profile_test_cleanup(profiles);
    return length;
}

static void check_delay_reporting(void)
{
    struct le_profiles profiles;
    uint8_t response[64];
    uint8_t followup[64];
    ssize_t length;
    ssize_t followup_len;
    const uint8_t get_all_capabilities[] = { 0x30, 0x0c, 0x04 };
    const uint8_t expected_all[] = {
        0x32, 0x0c,
        0x01, 0x00,
        0x07, 0x06, 0x00, 0x00, 0xff, 0xff, 0x02, 0x35,
        0x08, 0x00,
    };
    const uint8_t with_delay[] = {
        0x40, 0x03, 0x04, 0x08,
        0x01, 0x00,
        0x07, 0x06, 0x00, 0x00, 0x21, 0x15, 0x02, 0x35,
        0x08, 0x00,
    };
    const uint8_t without_delay[] = {
        0x40, 0x03, 0x04, 0x08,
        0x01, 0x00,
        0x07, 0x06, 0x00, 0x00, 0x21, 0x15, 0x02, 0x35,
    };
    const uint8_t bad_delay[] = {
        0x40, 0x03, 0x04, 0x08,
        0x07, 0x06, 0x00, 0x00, 0x21, 0x15, 0x02, 0x35,
        0x08, 0x01, 0x00,
    };
    const uint8_t report_accepted[] = { 0x02, 0x0d };
    const uint8_t report_rejected[] = { 0x03, 0x0d, 0x31 };
    const uint8_t open_stream[] = { 0x50, 0x06, 0x04 };
    const uint8_t expected_report[] = {
        0x00, 0x0d, 0x08,
        (uint8_t)(LE_A2DP_DELAY_START_TENTHS >> 8),
        (uint8_t)(LE_A2DP_DELAY_START_TENTHS & 0xff),
    };

    check(le_profile_test_init(&profiles, "LibreEcho") == 0,
          "profile test state initializes for GET_ALL_CAPABILITIES");
    length = le_profile_test_avdtp_exchange(&profiles, get_all_capabilities,
                                             sizeof(get_all_capabilities),
                                             response, sizeof(response));
    check(length == (ssize_t)sizeof(expected_all) &&
          memcmp(response, expected_all, sizeof(expected_all)) == 0,
          "GET_ALL_CAPABILITIES adds Delay Reporting after the SBC codec");
    le_profile_test_cleanup(&profiles);

    length = configure(&profiles, with_delay, sizeof(with_delay), response,
                       followup, &followup_len);
    check(length == 2 && response[0] == 0x42 && response[1] == 0x03,
          "SET_CONFIGURATION naming Delay Reporting is accepted");
    check(followup_len == (ssize_t)sizeof(expected_report) &&
          memcmp(followup, expected_report, sizeof(expected_report)) == 0,
          "the accept is followed by DELAY_REPORT to the phone's SEID");
    check(LE_A2DP_DELAY_START_TENTHS > 0 &&
          LE_A2DP_DELAY_START_TENTHS <= 10000,
          "the first delay report is within Apple's 1000 ms limit");

    check(le_profile_test_init(&profiles, "LibreEcho") == 0,
          "profile test state initializes for the phone's answer");
    length = le_profile_test_avdtp_exchange_followup(
        &profiles, with_delay, sizeof(with_delay), response, sizeof(response),
        followup, sizeof(followup), &followup_len);
    check(length == 2 && followup_len == (ssize_t)sizeof(expected_report),
          "the stream is configured and the delay is reported");
    length = le_profile_test_avdtp_exchange(&profiles, report_accepted,
                                             sizeof(report_accepted), response,
                                             sizeof(response));
    check(length == -1, "the phone's accept of DELAY_REPORT gets no answer");
    length = le_profile_test_avdtp_exchange(&profiles, report_rejected,
                                             sizeof(report_rejected), response,
                                             sizeof(response));
    check(length == -1, "the phone's reject of DELAY_REPORT gets no answer");
    length = le_profile_test_avdtp_exchange(&profiles, open_stream,
                                             sizeof(open_stream), response,
                                             sizeof(response));
    check(length == 2 && response[0] == 0x52 && response[1] == 0x06,
          "after either answer the stream still opens");
    le_profile_test_cleanup(&profiles);

    length = configure(&profiles, without_delay, sizeof(without_delay),
                       response, followup, &followup_len);
    check(length == 2 && response[0] == 0x42 && followup_len == -1,
          "SET_CONFIGURATION without Delay Reporting gets no DELAY_REPORT");

    length = configure(&profiles, bad_delay, sizeof(bad_delay), response,
                       followup, &followup_len);
    check(length >= 2 && (response[0] & 0x03) == 0x03 && followup_len == -1,
          "Delay Reporting with a non-zero length is rejected");
}

static void check_delay_arithmetic(void)
{
    uint16_t base = le_profile_a2dp_delay_tenths(0);

    check(le_profile_a2dp_delay_tenths(4800) - base == 1000,
          "100 ms of queued media adds 100.0 ms to the delay");
    check(base > 0 && base < 10000, "the fixed remainder is a positive delay");
    check(le_profile_a2dp_delay_tenths(UINT64_C(1) << 40) == 10000,
          "the delay is capped at 1000 ms");
    check(!le_profile_a2dp_delay_report_due(2999, 0, 0, 3000, 4000),
          "no report while the stream settles");
    check(le_profile_a2dp_delay_report_due(3000, 0, 0, 3000, 3200),
          "a 20 ms change after the settle time is reported");
    check(!le_profile_a2dp_delay_report_due(5000, 0, 4500, 3000, 4000),
          "reports are at least a second apart");
    check(!le_profile_a2dp_delay_report_due(9000, 0, 0, 3000, 3199),
          "a change under 20 ms is not reported");
    check(le_profile_a2dp_delay_report_due(9000, 0, 0, 3200, 3000),
          "a 20 ms drop is reported");
}

static void check_fifo_level(void)
{
    char dir[] = "/tmp/avdtp-fifo-XXXXXX";
    char path[64];
    uint8_t bytes[4000];
    int reader = -1;
    int writer = -1;

    memset(bytes, 0, sizeof(bytes));
    check(mkdtemp(dir) != NULL, "temporary directory for the FIFO");
    snprintf(path, sizeof(path), "%s/media.pcm", dir);
    check(mkfifo(path, 0600) == 0, "test FIFO is created");
    reader = open(path, O_RDONLY | O_NONBLOCK);
    writer = open(path, O_WRONLY | O_NONBLOCK);
    check(reader >= 0 && writer >= 0, "test FIFO opens both ends");
    check(le_profile_a2dp_queued_frames(writer) == 0,
          "an empty FIFO holds no frames");
    check(write(writer, bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes),
          "4000 bytes are written to the FIFO");
    check(le_profile_a2dp_queued_frames(writer) == 1000,
          "FIONREAD on the write end counts 1000 queued frames");
    check(le_profile_a2dp_queued_frames(-1) == -1,
          "a closed media bus has no level");
    if (writer >= 0)
        close(writer);
    if (reader >= 0)
        close(reader);
    unlink(path);
    rmdir(dir);
}

int main(void)
{
    struct le_profiles profiles;
    uint8_t response[64];
    /* transaction=1, packet=SINGLE, message=COMMAND, signal=DISCOVER */
    const uint8_t discover[] = { 0x10, 0x01 };
    /* ACCEPT + DISCOVER, endpoint SEID 1, audio, TSEP=SINK. */
    const uint8_t expected[] = { 0x12, 0x01, 0x04, 0x08 };
    /* transaction=2, packet=SINGLE, message=COMMAND, signal=GET_CAPS,
     * ACP_SEID=1.  Media Codec has six value octets: media type, codec type,
     * four-byte SBC codec information element. */
    const uint8_t get_capabilities[] = { 0x20, 0x02, 0x04 };
    const uint8_t expected_capabilities[] = {
        0x22, 0x02,
        0x01, 0x00,
        0x07, 0x06, 0x00, 0x00, 0xff, 0xff, 0x02, 0x35,
    };
    ssize_t length;

    check(le_profile_test_init(&profiles, "LibreEcho") == 0,
          "profile test state initializes");
    length = le_profile_test_avdtp_exchange(&profiles, discover,
                                             sizeof(discover), response,
                                             sizeof(response));
    check(length == (ssize_t)sizeof(expected),
          "AVDTP DISCOVER response uses a two-byte SINGLE packet header");
    check(length == (ssize_t)sizeof(expected) &&
          memcmp(response, expected, sizeof(expected)) == 0,
          "AVDTP DISCOVER accept encodes a sink SEP and six-bit signal ID");

    length = le_profile_test_avdtp_exchange(&profiles, get_capabilities,
                                             sizeof(get_capabilities), response,
                                             sizeof(response));
    check(length == (ssize_t)sizeof(expected_capabilities),
          "AVDTP GET_CAPABILITIES returns a complete SBC capability element");
    check(length == (ssize_t)sizeof(expected_capabilities) &&
          memcmp(response, expected_capabilities,
                 sizeof(expected_capabilities)) == 0,
          "AVDTP SBC capability separates media type and codec type octets");
    le_profile_test_cleanup(&profiles);

    /* SET_CONFIGURATION, transaction 2, ACP SEID 1, INT SEID 1, one Media
     * Codec element. Byte 3 of the SBC element is varied; each combination
     * starts from fresh profile state because a configured session rejects a
     * second SET_CONFIGURATION. */
    {
        int b, s, a;

        for (b = 0; b < 4; ++b) {
            for (s = 0; s < 2; ++s) {
                for (a = 0; a < 2; ++a) {
                    uint8_t byte3 = (uint8_t)(sbc_block_bits[b] |
                                              sbc_subband_bits[s] |
                                              sbc_alloc_bits[a]);
                    const uint8_t set_configuration[] = {
                        0x20, 0x03,
                        0x04, 0x04,
                        0x07, 0x06,
                        0x00, 0x00,
                        0x21, byte3, 0x02, 0x35,
                    };
                    uint8_t blocks = 0xff, subbands = 0xff, allocation = 0xff;
                    char what[96];

                    check(le_profile_test_init(&profiles, "LibreEcho") == 0,
                          "profile test state initializes for SBC byte 3");
                    length = le_profile_test_avdtp_exchange(
                        &profiles, set_configuration,
                        sizeof(set_configuration), response, sizeof(response));
                    check(length >= 2 && (response[0] & 0x03) == 0x02,
                          "SET_CONFIGURATION with SBC element is accepted");
                    snprintf(what, sizeof(what),
                             "SBC byte 3 0x%02x configures block, subband "
                             "and allocation", (unsigned)byte3);
                    check(le_profile_test_avdtp_sbc_byte3(&profiles, &blocks,
                                                          &subbands,
                                                          &allocation) == 0 &&
                          blocks == sbc_block_codes[b] &&
                          subbands == sbc_subband_codes[s] &&
                          allocation == sbc_alloc_codes[a], what);
                    le_profile_test_cleanup(&profiles);
                }
            }
        }
    }

    check_delay_reporting();
    check_delay_arithmetic();
    check_fifo_level();

    if (failures) {
        printf("avdtp wire format: %d FAILURE(s)\n", failures);
        return 1;
    }
    puts("avdtp wire format: all checks passed");
    return 0;
}