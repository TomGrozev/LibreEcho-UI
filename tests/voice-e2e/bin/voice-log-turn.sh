#!/bin/bash
# Drive one voice-log turn end to end and read it back from agentd.
#
# Intended chain (the body is not implemented yet):
#   fixture WAV -> fake-tinycap -> micd -> real waked (--mic-socket,
#   --model-dir) -> agentd's voice_pipeline with sttd in mock model mode ->
#   read one page of the voice log from agentd.
#
# Usage: voice-log-turn.sh <fixture.wav> <model-dir>
set -euo pipefail

if [ "$#" -ne 2 ]; then
  echo "usage: $0 <fixture.wav> <model-dir>" >&2
  exit 2
fi

FIXTURE=$1
MODEL_DIR=$2
echo "voice-log-turn: body not implemented (fixture=$FIXTURE model-dir=$MODEL_DIR)" >&2
exit 2
