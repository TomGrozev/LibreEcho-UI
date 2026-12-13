#!/bin/bash
# Drive one voice-log turn end to end and read it back from agentd.
#
#   fixture WAV -> fake-tinycap -> micd -> real (host, wake-less) waked
#   -> agentd's voice_pipeline with sttd in mock model mode -> voice log.
#
# The wake is injected with waked's own `listen` command (the push-to-talk
# path publishes the same wake_detected event a model detection would).
#
# Usage: voice-log-turn.sh <fixture.wav> [model-dir]
#   <model-dir> is optional; the host waked is wake-less and ignores it, so
#   the harness omits --model-dir unless a caller supplies one.
set -euo pipefail

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
  echo "usage: $0 <fixture.wav> [model-dir]" >&2
  exit 2
fi

FIXTURE=$1
MODEL_DIR=${2:-}
H="$(cd "$(dirname "$0")/.." && pwd)"
UI=${UI:-$(cd "$H/../.." && pwd)}
BIN=$UI/build/harness

for tool in libreecho-micd libreecho-waked libreecho-sttd libreecho-agentd \
            mock-llm-curl mock-audio-adapter fake-tinycap fake-tinymix; do
  [ -x "$BIN/$tool" ] || { echo "build first: $H/bin/build.sh" >&2; exit 1; }
done
[ -f "$FIXTURE" ] || { echo "fixture not found: $FIXTURE" >&2; exit 2; }

RUN=$(mktemp -d /tmp/voice-log-turn.XXXXXX)
PIDS=()

cleanup() {
  local status=$?
  trap - EXIT INT TERM
  local pid
  for pid in ${PIDS[@]+"${PIDS[@]}"}; do
    kill "$pid" 2>/dev/null || true
  done
  for pid in ${PIDS[@]+"${PIDS[@]}"}; do
    wait "$pid" 2>/dev/null || true
  done
  if [ "$status" -ne 0 ] && [ -d "$RUN" ]; then
    local log
    for log in "$RUN"/*.log; do
      [ -f "$log" ] || continue
      echo "===== $log" >&2
      tail -n 80 "$log" >&2
    done
  fi
  rm -rf "$RUN"
  exit "$status"
}
trap cleanup EXIT INT TERM

die() { echo "voice-log-turn: $*" >&2; exit 1; }

wait_socket() {
  local i
  for i in $(seq 1 100); do
    [ -S "$1" ] && return 0
    sleep 0.1
  done
  return 1
}

# Call one companion-daemon command and print its data body as JSON.
adapter() {
  PYTHONPATH="$H/lib" python3 -c '
import json, sys
from voice_log_probe import call
args = json.loads(sys.argv[3]) if len(sys.argv) > 3 and sys.argv[3] else None
print(json.dumps(call(sys.argv[1], sys.argv[2], args)))
' "$@"
}

# 16 kHz mono S16 raw, with 1.5 s of silence appended: fake-tinycap also
# prepends 1.5 s of room tone, so the command is still speaking when the wake
# is injected at 3.8 s.
python3 - "$FIXTURE" "$RUN/source.raw" <<'PY'
import sys, wave
source, raw_path = sys.argv[1], sys.argv[2]
with wave.open(source, "rb") as wav:
    if (wav.getframerate(), wav.getnchannels(), wav.getsampwidth()) != (16000, 1, 2):
        raise SystemExit("%s: expected 16 kHz mono S16, got %d Hz %d ch %d bytes"
                         % (source, wav.getframerate(), wav.getnchannels(),
                            wav.getsampwidth()))
    data = wav.readframes(wav.getnframes())
with open(raw_path, "wb") as raw:
    raw.write(data)
    raw.write(b"\x00\x00" * (16000 * 3 // 2))
PY

mkdir -p "$RUN/no-idme"
touch "$RUN/pcm-endpoint"    # micd only checks this path is readable

export LE_FAKE_TINYCAP_SOURCE="$RUN/source.raw"
export LE_FAKE_TINYCAP_ROOM_TONE_RMS="${LE_FAKE_TINYCAP_ROOM_TONE_RMS:-8}"
export LE_FAKE_TINYMIX_LOG="$RUN/tinymix.log"

"$BIN/libreecho-micd" --foreground --socket "$RUN/mic.sock" \
    --pcm-path "$RUN/pcm-endpoint" \
    --capture-bin "$BIN/fake-tinycap" --mixer-bin "$BIN/fake-tinymix" \
    --idme-dir "$RUN/no-idme" --dt-idme-dir "$RUN/no-idme" \
    >"$RUN/micd.log" 2>&1 &
PIDS+=($!)
wait_socket "$RUN/mic.sock" || die "micd did not come up"

LIBREECHO_MOCK_STT_TEXT='what time is it' \
  "$BIN/libreecho-sttd" --socket "$RUN/stt.sock" --model-dir mock \
  --threads 2 >"$RUN/sttd.log" 2>&1 &
PIDS+=($!)
wait_socket "$RUN/stt.sock" || die "sttd did not come up"

# mock-audio-adapter reads these when it first handles TTS, so they must be
# set before it starts; agentd watches the same path for first_reply_audio_ms.
export LE_TEST_TTS_MARKER="$RUN/first-pcm"
export LE_TEST_TTS_MARKER_DELAY_MS=200

"$BIN/mock-audio-adapter" "$RUN/audio.sock" "$RUN/audio.txt" \
    >"$RUN/audio.log" 2>&1 &
PIDS+=($!)
wait_socket "$RUN/audio.sock" || die "mock-audio-adapter did not come up"

export LE_TEST_CURL_CAPTURE="$RUN/curl.conf"
export LE_TEST_CURL_APPEND="$RUN/requests.log"
export LE_AGENT_AUTH_POLL_MIN_SECONDS=0

"$BIN/libreecho-agentd" --socket "$RUN/agent.sock" \
    --config "$RUN/agent.json" --credentials "$RUN/oauth.json" \
    --curl "$BIN/mock-llm-curl" \
    --audio-socket "$RUN/audio.sock" --tts-socket "$RUN/audio.sock" \
    --tts-first-pcm-file "$RUN/first-pcm" \
    --wake-socket "$RUN/wake.sock" --stt-socket "$RUN/stt.sock" \
    >"$RUN/agentd.log" 2>&1 &
PIDS+=($!)
wait_socket "$RUN/agent.sock" || die "agentd did not come up"

adapter "$RUN/agent.sock" auth_start >/dev/null
adapter "$RUN/agent.sock" auth_poll >/dev/null
adapter "$RUN/agent.sock" configure \
    '{"enabled":true,"model":"gpt-5.4","prompt":"Answer briefly for spoken playback."}' \
    >/dev/null

waked_args=(--foreground --socket "$RUN/wake.sock" \
    --mic-socket "$RUN/mic.sock" --led-socket "$RUN/led.sock" \
    --reference-socket "$RUN/reference.sock")
if [ -n "$MODEL_DIR" ]; then
  waked_args+=(--model-dir "$MODEL_DIR")
fi
"$BIN/libreecho-waked" "${waked_args[@]}" >"$RUN/waked.log" 2>&1 &
PIDS+=($!)
wait_socket "$RUN/wake.sock" || die "waked did not come up"

# The pipeline retries its subscriptions on a 250 ms timer; wait until both
# are up before the audio clock is allowed to run past the wake point.
subscribed=0
for i in $(seq 1 100); do
  status=$(adapter "$RUN/agent.sock" status)
  if python3 -c 'import json, sys
d = json.loads(sys.argv[1])
sys.exit(0 if d.get("wake_connected") and d.get("audio_connected") else 1)' \
      "$status"; then
    subscribed=1
    break
  fi
  sleep 0.05
done
if [ "$subscribed" -ne 1 ]; then
  missing=$(python3 -c 'import json, sys
d = json.loads(sys.argv[1])
print(", ".join(name for name in
                ("wake_connected", "audio_connected")
                if not d.get(name)))' "$status")
  echo "FAIL: pipeline subscriptions not up after 100 tries; missing: $missing" >&2
  exit 1
fi

# waked buffers 3 s of preroll and runs at real time.  Wait for 3.8 s of
# audio: the fixture's command is still in progress there, and the appended
# silence gives the mock recogniser its 200 ms endpoint tail.
PYTHONPATH="$H/lib" python3 - "$RUN/wake.sock" <<'PY'
import sys, time
from voice_log_probe import call
target = 380          # 380 frames x 160 samples = 3.8 s
deadline = time.time() + 20
while time.time() < deadline:
    if call(sys.argv[1], "status").get("processed_frames", 0) >= target:
        break
    time.sleep(0.02)
else:
    raise SystemExit("waked did not consume 3.8 s of audio")
PY

adapter "$RUN/wake.sock" listen >/dev/null

PYTHONPATH="$H/lib" python3 - "$RUN/agent.sock" <<'PY'
import json, sys, time
from voice_log_probe import voice_log_entry, voice_log_page

sock = sys.argv[1]
deadline = time.time() + 15
page = None
while time.time() < deadline:
    page = voice_log_page(sock)
    if page.get("total", 0) >= 1:
        break
    time.sleep(0.1)
else:
    raise SystemExit("voice log stayed empty: %r" % (page,))

turns = page.get("turns") or []

def check(ok, message, seen=None):
    if not ok:
        raise SystemExit("FAIL: %s\npage=%s" % (message, json.dumps(seen or page)))

check(page.get("total") == 1, "expected exactly one turn, total=%r"
      % page.get("total"))
check(len(turns) == 1, "expected exactly one turn in the page")
turn = turns[0]
check(turn.get("path") == "local", "path=%r" % turn.get("path"))
check(turn.get("kind") == "wake", "kind=%r" % turn.get("kind"))
check(turn.get("conversation_id"), "conversation_id is zero")
check(turn.get("transcript_preview") == "what time is it",
      "transcript_preview=%r" % turn.get("transcript_preview"))
check(turn.get("response_preview") == "Hello",
      "response_preview=%r" % turn.get("response_preview"))
# The page record is the summary form: the detail-only objects are absent.
check(not any(key in turn for key in ("steps", "wake", "home_assistant")),
      "page record carries detail keys")
record_id = turn.get("id")
check(type(record_id) is int and record_id > 0, "id=%r" % (record_id,))
# le_voice_history_init() starts a fresh history at generation 1; only a
# clear bumps it.
check(page.get("history_generation") == 1,
      "history_generation=%r" % page.get("history_generation"))

deadline = time.time() + 8
entry = None
while time.time() < deadline:
    entry = voice_log_entry(sock, record_id)
    if ((entry.get("steps") or {}).get("end_of_playback_ms")) is not None:
        break
    time.sleep(0.1)

check(entry.get("id") == record_id, "entry id=%r" % (entry.get("id"),), entry)
check(entry.get("transcript") == "what time is it",
      "transcript=%r" % entry.get("transcript"), entry)
check(entry.get("response") == "Hello", "response=%r" % entry.get("response"),
      entry)
steps = entry.get("steps") or {}
check(sorted(steps) == [
    "assistant_end_ms", "assistant_start_ms", "capture_start_ms",
    "end_of_playback_ms", "end_of_speech_ms", "first_reply_audio_ms",
    "speech_start_ms", "transcript_ms", "wake_ms"], "steps keys=%r"
    % sorted(steps), entry)
check(steps.get("wake_ms") == 0, "steps.wake_ms=%r" % steps.get("wake_ms"),
      entry)
# The local pipeline arms capture at the wake and does not measure speech
# onset, so capture_start_ms is a measured 0 and speech_start_ms is null.
check(steps.get("capture_start_ms") == 0,
      "steps.capture_start_ms=%r" % steps.get("capture_start_ms"), entry)
check(steps.get("speech_start_ms") is None,
      "steps.speech_start_ms=%r" % steps.get("speech_start_ms"), entry)
check(type(steps.get("end_of_speech_ms")) is int,
      "steps.end_of_speech_ms=%r" % steps.get("end_of_speech_ms"), entry)
check(type(steps.get("transcript_ms")) is int,
      "steps.transcript_ms=%r" % steps.get("transcript_ms"), entry)
first_reply_audio_ms = steps.get("first_reply_audio_ms")
check(type(first_reply_audio_ms) is int,
      "steps.first_reply_audio_ms=%r" % (first_reply_audio_ms,), entry)
end_of_playback_ms = steps.get("end_of_playback_ms")
check(type(end_of_playback_ms) is int,
      "steps.end_of_playback_ms=%r" % (end_of_playback_ms,), entry)
check(end_of_playback_ms >= first_reply_audio_ms,
      "steps.end_of_playback_ms=%r < steps.first_reply_audio_ms=%r"
      % (end_of_playback_ms, first_reply_audio_ms), entry)
wake = entry.get("wake") or {}
check(wake.get("pre_roll_ms") == 0, "wake.pre_roll_ms=%r"
      % (wake.get("pre_roll_ms"),), entry)
check(wake.get("playback_active") is False,
      "wake.playback_active=%r" % (wake.get("playback_active"),), entry)
check(entry.get("home_assistant") is None,
      "home_assistant=%r" % (entry.get("home_assistant"),), entry)
check(entry.get("history_generation") == 1,
      "entry history_generation=%r" % (entry.get("history_generation"),), entry)

print("PASS voice-log-turn: one local turn with its nine steps")
PY
