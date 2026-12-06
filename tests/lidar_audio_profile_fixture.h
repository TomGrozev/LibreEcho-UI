#ifndef LIBREECHO_LIDAR_AUDIO_PROFILE_FIXTURE_H
#define LIBREECHO_LIDAR_AUDIO_PROFILE_FIXTURE_H

/* The bytes libreecho_platform_targets.audio_profile_bytes('lidar') renders,
 * so the tests parse what the image build actually writes. */
static const char lidar_profile[] =
    "schema=1\n"
    "target_id=lidar\n"
    "speaker_chain=lidar\n"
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
    "capture_chain=lidar\n"
    "aec_source=separate-pcm\n"
    "aec_card=0\n"
    "aec_device=2\n"
    "aec_rate=48000\n"
    "aec_channels=2\n"
    "aec_format=s16_le\n"
    "default_volume=35\n"
    "chirp_amplitude=16384.0\n"
    "output_route_control=Output Route\n"
    "output_route_value=Speaker\n"
    "output_route_disabled_value=Line Out\n"
    "playback_switch_control=LO DAC Playback Switch\n"
    "output_mixer_left=LOL Output Mixer L_DAC Switch\n"
    "output_mixer_right=LOR Output Mixer R_DAC Switch\n"
    "capture_adcs=ADC1,ADC2,ADC3,ADC4\n"
    "capture_left_switch_template=%s Left Input DIF_2L_3L Capture Switch\n"
    "capture_right_switch_template=%s Right Input DIF_2R_3R Capture Switch\n"
    "capture_mute_switch_template=%s PGA Capture Switch\n"
    "capture_volume_template=%s PGA Capture Volume\n";

#endif
