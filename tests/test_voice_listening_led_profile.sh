#!/bin/sh
set -eu

# Keep the producer of the listening cue aligned with the exact request
# covered by test_wake_led_profile.c. The real ledd handler test verifies the
# behaviour; this catches the helper's wire-format string drifting away from
# that fixture and the recognition caller losing its owner.
grep -Fq '\"profile\":\"listening\"' src/adapter/listening_ring.c
grep -Fq 'le_listening_ring_show(' src/adapter/voice_listening_led.c
# The default cue stays the red pulse that test_wake_led_profile.c fires.
grep -Fq '"{\"name\":\"pulse\",\"r\":255,\"g\":0,\"b\":0,"' src/adapter/voice_listening_led.c
grep -Fq '"{\"name\":\"pulse\",\"r\":255,\"g\":0,\"b\":0,"' src/adapter/wake_led.c
grep -Fq '"voice-listening"' src/adapter/voice_listening_led.c
echo 'voice-listening LED profile contract: ok'
