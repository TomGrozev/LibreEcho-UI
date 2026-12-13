#include "adapter/voice_dsp.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { \
    if (!(x)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
        return 1; \
    } \
} while (0)

/*
 * The codec left-justifies its 16 valid bits inside the 24-bit word, so a
 * 16-bit sample occupies the top two bytes and the low byte is padding.
 * This helper previously packed right-justified, which matched the decoder
 * but not the hardware -- on a real device the 24-bit word routinely
 * exceeded the int16 range and the decoder's clamp pinned it to the rails.
 */
static void pack_s16_as_s24_3le(int16_t value, uint8_t output[3])
{
    uint32_t packed = ((uint32_t)(int32_t)value << 8) & 0x00ffffffU;

    output[0] = (uint8_t)packed;
    output[1] = (uint8_t)(packed >> 8);
    output[2] = (uint8_t)(packed >> 16);
}

int main(void)
{
    static const uint8_t identity[LE_VOICE_LOGICAL_CHANNELS] =
        {0, 1, 2, 3, 4, 5, 6};
    int gains[LE_VOICE_LOGICAL_CHANNELS] = {
        16384, 8192, 16384, 16384, 32768, 16384, 16384
    };
    struct le_voice_calibration calibration;
    uint8_t raw[LE_VOICE_RAW_FRAME_BYTES];
    uint8_t beam_raw[12 * LE_VOICE_RAW_FRAME_BYTES];
    int16_t logical[LE_VOICE_LOGICAL_CHANNELS];
    int16_t beam_output[12];
    struct le_voice_highpass highpass;
    struct le_voice_vad vad;
    struct le_voice_vad_result vad_result;
    int16_t frame[LE_VOICE_FRAME_SAMPLES];
    int i;

    {
        /* Left-justified: the sample sits in the top 16 bits. */
        const uint8_t positive[3] = {0x00, 0xff, 0x7f};
        const uint8_t negative[3] = {0x00, 0x00, 0x80};
        const uint8_t minus_one[3] = {0x00, 0xff, 0xff};
        /* The low byte is padding and must not affect the result. */
        const uint8_t padded[3] = {0xff, 0xff, 0x7f};
        /* A word that overflows int16 when read as a 24-bit integer: the
           old decoder clamped this to the rail, which is what made a quiet
           room measure as 2.6% clipped samples. */
        const uint8_t quiet[3] = {0x00, 0x00, 0x01};

        CHECK(le_voice_unpack_s24_3le(positive) == 32767);
        CHECK(le_voice_unpack_s24_3le(negative) == -32768);
        CHECK(le_voice_unpack_s24_3le(minus_one) == -1);
        CHECK(le_voice_unpack_s24_3le(padded) == 32767);
        CHECK(le_voice_unpack_s24_3le(quiet) == 256);
    }

    memset(raw, 0, sizeof(raw));
    for (i = 0; i < LE_VOICE_LOGICAL_CHANNELS; ++i)
        pack_s16_as_s24_3le(1000, raw + i * 3);
    le_voice_calibration_init(
        &calibration, gains, identity, LE_VOICE_CALIBRATION_DIRECT_Q14);
    le_voice_decode_calibrated(raw, &calibration, logical);
    CHECK(logical[0] == 1000);
    CHECK(logical[1] == 500);
    CHECK(logical[4] == 2000);
    CHECK(le_voice_mix_selected(logical, (1U << 0) | (1U << 1)) == 750);
    CHECK(le_voice_mix_selected(logical, LE_VOICE_WAKE_MIC_MASK) == 1125);

    /*
     * The wake path averages its four microphones with no delay: a sample on
     * each selected lane comes out in the same frame, across an awkward
     * five-frame read boundary, and unselected lanes are ignored.  A delay
     * here would only suit one source direction (the fixed-beam stage in
     * mic_beamformer.c does the steering).
     */
    memset(beam_raw, 0, sizeof(beam_raw));
    for (i = 0; i < 12; ++i) {
        uint8_t *frame_raw = beam_raw + i * LE_VOICE_RAW_FRAME_BYTES;

        pack_s16_as_s24_3le((int16_t)((i + 1) * 100), frame_raw + 0 * 3);
        pack_s16_as_s24_3le((int16_t)((i + 1) * 300), frame_raw + 1 * 3);
        pack_s16_as_s24_3le((int16_t)((i + 1) * 100), frame_raw + 3 * 3);
        pack_s16_as_s24_3le((int16_t)((i + 1) * 300), frame_raw + 4 * 3);
        /* Lane 2 is not a wake microphone and must not leak in. */
        pack_s16_as_s24_3le(30000, frame_raw + 2 * 3);
    }
    le_voice_calibration_init(
        &calibration, NULL, identity, LE_VOICE_CALIBRATION_OFF);
    le_voice_process_interleaved(beam_raw, 5, &calibration,
                                 LE_VOICE_WAKE_MIC_MASK, NULL, beam_output);
    le_voice_process_interleaved(beam_raw + 5 * LE_VOICE_RAW_FRAME_BYTES, 7,
                                 &calibration, LE_VOICE_WAKE_MIC_MASK, NULL,
                                 beam_output + 5);
    for (i = 0; i < 12; ++i)
        CHECK(beam_output[i] == (i + 1) * 200);

    le_voice_calibration_init(
        &calibration, gains, identity, LE_VOICE_CALIBRATION_INVERSE_Q14);
    le_voice_decode_calibrated(raw, &calibration, logical);
    CHECK(logical[0] == 1000);
    CHECK(logical[1] == 2000);
    CHECK(logical[4] == 500);

    le_voice_highpass_init(&highpass);
    for (i = 0; i < LE_VOICE_RATE / 2; ++i)
        (void)le_voice_highpass_sample(&highpass, 1000);
    CHECK(le_voice_highpass_sample(&highpass, 1000) >= -1);
    CHECK(le_voice_highpass_sample(&highpass, 1000) <= 1);

    le_voice_vad_init(&vad);
    memset(frame, 0, sizeof(frame));
    for (i = 0; i < 20; ++i) {
        vad_result = le_voice_vad_process(&vad, frame,
                                          LE_VOICE_FRAME_SAMPLES);
        CHECK(!vad_result.active);
    }
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 3000 : -3000;
    vad_result = le_voice_vad_process(&vad, frame,
                                      LE_VOICE_FRAME_SAMPLES);
    CHECK(vad_result.speech);
    CHECK(!vad_result.active);
    vad_result = le_voice_vad_process(&vad, frame,
                                      LE_VOICE_FRAME_SAMPLES);
    CHECK(vad_result.active);
    memset(frame, 0, sizeof(frame));
    for (i = 0; i < 20; ++i)
        vad_result = le_voice_vad_process(&vad, frame,
                                          LE_VOICE_FRAME_SAMPLES);
    CHECK(vad_result.active);
    vad_result = le_voice_vad_process(&vad, frame,
                                      LE_VOICE_FRAME_SAMPLES);
    CHECK(!vad_result.active);

    le_voice_vad_init(&vad);
    CHECK(le_voice_vad_set_floor_rms(&vad, 0) < 0);
    CHECK(le_voice_vad_set_floor_rms(&vad, 16) == 0);
    CHECK(vad.minimum_energy == 256);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 16 : -16;
    vad_result = le_voice_vad_process(&vad, frame,
                                      LE_VOICE_FRAME_SAMPLES);
    CHECK(!vad_result.speech);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 80 : -80;
    vad_result = le_voice_vad_process(&vad, frame,
                                      LE_VOICE_FRAME_SAMPLES);
    CHECK(vad_result.speech);
    CHECK(!vad_result.active);
    vad_result = le_voice_vad_process(&vad, frame,
                                      LE_VOICE_FRAME_SAMPLES);
    CHECK(vad_result.active);

    /*
     * A capture that starts mid-sentence, or with a codec click, must not pin
     * the noise floor.  After the loud start and two seconds of a quiet room,
     * ordinary speech is detected again; seeding the floor from the first
     * frame and then averaging it down missed it for seconds.
     */
    le_voice_vad_init(&vad);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 3000 : -3000;
    for (i = 0; i < 4; ++i)
        (void)le_voice_vad_process(&vad, frame, LE_VOICE_FRAME_SAMPLES);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 30 : -30;
    for (i = 0; i < 200; ++i)
        (void)le_voice_vad_process(&vad, frame, LE_VOICE_FRAME_SAMPLES);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 150 : -150;
    vad_result = le_voice_vad_process(&vad, frame, LE_VOICE_FRAME_SAMPLES);
    CHECK(vad_result.speech);
    vad_result = le_voice_vad_process(&vad, frame, LE_VOICE_FRAME_SAMPLES);
    CHECK(vad_result.active);

    /*
     * One digital-silence frame in a 40 RMS room is not the noise floor: the
     * second-quietest frame of the window is, so the next room frame is not
     * mistaken for speech.
     */
    le_voice_vad_init(&vad);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 40 : -40;
    for (i = 0; i < 120; ++i)
        (void)le_voice_vad_process(&vad, frame, LE_VOICE_FRAME_SAMPLES);
    memset(frame, 0, sizeof(frame));
    (void)le_voice_vad_process(&vad, frame, LE_VOICE_FRAME_SAMPLES);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 40 : -40;
    vad_result = le_voice_vad_process(&vad, frame, LE_VOICE_FRAME_SAMPLES);
    CHECK(!vad_result.speech);

    /*
     * A room that idles above six times the configured floor is room noise,
     * not speech: the warm-up lets the floor rise to meet it, and speech
     * above that level still clears the gate.
     */
    le_voice_vad_init(&vad);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 45 : -45;
    for (i = 0; i < 200; ++i)
        vad_result = le_voice_vad_process(&vad, frame,
                                          LE_VOICE_FRAME_SAMPLES);
    CHECK(!vad_result.speech);
    CHECK(!vad_result.active);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 150 : -150;
    vad_result = le_voice_vad_process(&vad, frame, LE_VOICE_FRAME_SAMPLES);
    CHECK(vad_result.speech);

    /*
     * #41: a fan or a vacuum sits above the six-times gate for as long as it
     * runs.  While the detector is active it never revises its floor, so it
     * used to report speech forever and leave wake scoring degraded.
     *
     * The quiet frames come first: the detector records its first frames
     * regardless of activity, so a steady sound from the very first frame
     * would land in the window itself and never turn the detector on.
     */
    le_voice_vad_init(&vad);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 30 : -30;
    for (i = 0; i < 200; ++i)
        (void)le_voice_vad_process(&vad, frame, LE_VOICE_FRAME_SAMPLES);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 150 : -150;
    for (i = 0; i < 3000; ++i)   /* 3000 frames of 160 samples = 30 s */
        vad_result = le_voice_vad_process(&vad, frame,
                                          LE_VOICE_FRAME_SAMPLES);
    CHECK(!vad_result.active);
    CHECK(!vad_result.speech);
    /* The recovery must not make the detector deaf: wake-level sound is
       still speech on the corrected floor. */
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 3000 : -3000;
    vad_result = le_voice_vad_process(&vad, frame,
                                      LE_VOICE_FRAME_SAMPLES);
    CHECK(vad_result.speech);

    /*
     * The cap is deployment-tunable, so the setter refuses a value that would
     * clamp the detector shut.  Neither refusal may disturb the cap in force.
     */
    le_voice_vad_init(&vad);
    CHECK(vad.max_active_samples == 128000U);  /* 8000 ms at 16 kHz */
    CHECK(le_voice_vad_set_max_active_ms(&vad, 0) < 0);
    CHECK(vad.max_active_samples == 128000U);
    CHECK(le_voice_vad_set_max_active_ms(&vad, 60001) < 0);
    CHECK(vad.max_active_samples == 128000U);
    CHECK(le_voice_vad_set_max_active_ms(&vad, 1000) == 0);
    CHECK(vad.max_active_samples == 16000U);  /* 1000 ms at 16 kHz */

    /*
     * A short cap releases a steady sound that the default cap holds: the
     * same 150 RMS stretch is active for a while under the default cap and
     * has already recovered under a one-second cap.
     */
    le_voice_vad_init(&vad);
    CHECK(le_voice_vad_set_max_active_ms(&vad, 1000) == 0);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 30 : -30;
    for (i = 0; i < 200; ++i)
        (void)le_voice_vad_process(&vad, frame, LE_VOICE_FRAME_SAMPLES);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 150 : -150;
    for (i = 0; i < 150; ++i)
        vad_result = le_voice_vad_process(&vad, frame,
                                          LE_VOICE_FRAME_SAMPLES);
    CHECK(!vad_result.active);

    le_voice_vad_init(&vad);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 30 : -30;
    for (i = 0; i < 200; ++i)
        (void)le_voice_vad_process(&vad, frame, LE_VOICE_FRAME_SAMPLES);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 150 : -150;
    for (i = 0; i < 150; ++i)
        vad_result = le_voice_vad_process(&vad, frame,
                                          LE_VOICE_FRAME_SAMPLES);
    CHECK(vad_result.active);

    /* A real utterance is shorter than the cap, so it stays active. */
    le_voice_vad_init(&vad);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 30 : -30;
    for (i = 0; i < 200; ++i)
        (void)le_voice_vad_process(&vad, frame, LE_VOICE_FRAME_SAMPLES);
    for (i = 0; i < LE_VOICE_FRAME_SAMPLES; ++i)
        frame[i] = (i & 1) ? 150 : -150;
    for (i = 0; i < 60; ++i)
        vad_result = le_voice_vad_process(&vad, frame,
                                          LE_VOICE_FRAME_SAMPLES);
    CHECK(vad_result.active);

    puts("voice_dsp: conversion, calibration, wake mix, HPF and VAD ok");
    return 0;
}
