#ifndef LIBREECHO_AUDIO_PROFILE_FIXTURE_H
#define LIBREECHO_AUDIO_PROFILE_FIXTURE_H

/* A profile carrying every key the image renderer can write, with names and
 * values no shipped board uses. It proves the reader is target-agnostic. */
static const char full_profile[] =
    "schema=1\n"
    "target_id=testboard\n"
    "speaker_chain=test_speaker\n"
    "codec_profile=Flat\n"
    "hp_driver_gain=6\n"
    "lo_driver_gain=6\n"
    "pre_gain_db=0.00\n"
    "bass_makeup_db=0.00\n"
    "playback_card=0\n"
    "playback_device=0\n"
    "playback_rate=48000\n"
    "playback_channels=2\n"
    "playback_format=s16_le\n"
    "capture_card=0\n"
    "capture_device=1\n"
    "capture_rate=16000\n"
    "capture_channels=8\n"
    "capture_format=s32_le\n"
    "capture_roles=mic0,mic1,mic2,mic3,mic4,mic5,mic6,line-in\n"
    "capture_chain=test_capture\n"
    "aec_source=separate-pcm\n"
    "aec_card=0\n"
    "aec_device=2\n"
    "aec_rate=48000\n"
    "aec_channels=2\n"
    "aec_format=s16_le\n"
    "default_volume=42\n"
    "chirp_amplitude=9000.0\n"
    "output_route_control=Test Output Route\n"
    "output_route_value=Test Speaker\n"
    "output_route_disabled_value=Test Line Out\n"
    "playback_switch_control=Test Playback Switch\n"
    "output_mixer_left=Test Left Mixer\n"
    "output_mixer_right=Test Right Mixer\n"
    "capture_adcs=ADCX1,ADCX2\n"
    "capture_left_switch_template=%s Left Test Switch\n"
    "capture_right_switch_template=%s Right Test Switch\n"
    "capture_mute_switch_template=%s Test Mute Switch\n"
    "capture_volume_template=%s Test Volume\n";

#endif
