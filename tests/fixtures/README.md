# Test fixtures

## microWakeWord engine test

`okay_nabu_turn_on_the_lights.wav` is a synthetic Piper TTS clip of
"Okay Nabu, turn on the lights". It was generated with Piper TTS and contains
no recorded human voice. It is the end-to-end positive for
`tests/test_wake_engine_mww.cpp`. The Piper voice model used to generate it is
not recorded in this repository.

`wake_engine_mww_expected.txt` is generated from this clip and the Alexa e2e
fixtures by `tests/gen_wake_engine_mww_expected.py`, with the command in that
script's docstring.

`okay_nabu_turn_on_the_lights.wav` sha256 `048e643d778873b2858abc3496989602c21beb45dfd90fa98c616e439a5bdb51`
