#!/usr/bin/env python3
"""Threaded fake agentd for the assistant history/latency API tests.

The 0.14 feature batch split the old single history ring in two:

  * ``GET /assistant/history`` now proxies the canonical private voice-turn
    collection (``voice_history``), with previews, ids and a generation.
  * ``GET /assistant/latency`` keeps the legacy latency history shape.

This stand-in answers every command the web daemon can send for those routes so
``tests/test_api.sh`` can drive the real HTTP layer without hardware:

  * ``history``              -> legacy latency ring (``history_generation`` + turns)
  * ``history_clear``        -> clears both rings and bumps both generations
  * ``voice_history``        -> one page of the canonical voice-turn log
  * ``voice_history_entry``  -> one bounded record, or a rejection for a bad id
  * ``voice_history_clear``  -> clears just the canonical ring
  * ``respond``              -> deliberately slow, for the in-flight test

Wire format mirrors src/adapter/adapter_client.c: one JSON request line in, one
JSON reply line out.
"""
import datetime
import json
import os
import socket
import socketserver
import sys
import time

SOCKET = sys.argv[1]
os.makedirs(os.path.dirname(SOCKET) or ".", exist_ok=True)
try:
    os.unlink(SOCKET)
except FileNotFoundError:
    pass

# The canonical voice-log page is newest first and carries the summary form:
# bounded previews and metadata only. 4242 is the local turn the detail route
# serves, escaping-heavy so the API pass-through is exercised too; 4241 is a
# Home Assistant turn whose wake score and cutoff Home Assistant never reports.
LOCAL_TRANSCRIPT = ('What time does the library close tonight, and is the '
                    'one on "Main" street open later on Thursdays?')
LOCAL_RESPONSE = ('The Main Street library closes at 8 PM tonight; Thursday '
                  'hours are the same.')
HA_TRANSCRIPT = ('Turn the kitchen lights down to twenty percent and start '
                 'the coffee maker for the morning.')
HA_RESPONSE = 'Kitchen lights are at 20 percent and the coffee maker starts at 6:30.'

VOICE_TURN = {
    "id": 4242,
    "conversation_id": 4241,
    "turn_index": 0,
    "kind": "wake",
    "path": "local",
    "request_id": "req-4242",
    "timestamp": "2026-10-01T10:00:00+00:00",
    "status": "completed",
    "false_wake": False,
    "transcript": LOCAL_TRANSCRIPT,
    "response": LOCAL_RESPONSE,
    "transcript_truncated": False,
    "response_truncated": False,
    "transcript_length": len(LOCAL_TRANSCRIPT),
    "response_length": len(LOCAL_RESPONSE),
    "steps": {
        "wake_ms": 0,
        "capture_start_ms": 0,
        "speech_start_ms": None,
        "end_of_speech_ms": 1180,
        "transcript_ms": 1420,
        "assistant_start_ms": 1450,
        "assistant_end_ms": 2860,
        "first_reply_audio_ms": 3410,
        "end_of_playback_ms": 7240,
    },
    "wake": {
        "word": "alexa",
        "score": 0.874,
        "cutoff": 0.5,
        "playback_active": False,
        "pre_roll_ms": 0,
    },
    "home_assistant": None,
    "error": None,
}

VOICE_TURN_OLDER = {
    "id": 4241,
    "conversation_id": 4240,
    "turn_index": 0,
    "kind": "wake",
    "path": "home_assistant",
    "request_id": "01J8W3K4Q7",
    "timestamp": "2026-09-30T18:00:00+00:00",
    "status": "completed",
    "false_wake": False,
    "transcript": HA_TRANSCRIPT,
    "response": HA_RESPONSE,
    "transcript_truncated": False,
    "response_truncated": False,
    "transcript_length": len(HA_TRANSCRIPT),
    "response_length": len(HA_RESPONSE),
    "steps": {
        "wake_ms": 0,
        "capture_start_ms": 240,
        "speech_start_ms": 610,
        "end_of_speech_ms": 2380,
        "transcript_ms": 3910,
        "assistant_start_ms": 4020,
        "assistant_end_ms": 6180,
        "first_reply_audio_ms": 7030,
        "end_of_playback_ms": 11420,
    },
    "wake": {
        "word": "ok_nabu",
        "score": None,
        "cutoff": None,
        "playback_active": False,
        "pre_roll_ms": 1480,
    },
    "home_assistant": {
        "conversation_id": "01J8W3K4Q7",
        "continue_conversation": False,
        "streamed_reply": True,
        "error_code": None,
    },
    "error": None,
}

VOICE_TURNS = [VOICE_TURN, VOICE_TURN_OLDER]

# The page record is the summary form: previews instead of the full text, and
# none of the detail-only objects.
DETAIL_ONLY_KEYS = ("steps", "wake", "home_assistant")
PREVIEW_CHARS = 120


def turn_audio_exists(record_id):
    """The kept WAV is the truth, as in agentd's voice_history_entry."""
    directory = os.environ.get("LIBREECHO_VOICE_LOG_AUDIO_DIR")
    if not directory:
        return False
    name = "turn-%010d-0000.wav" % record_id
    return os.path.exists(os.path.join(directory, name))


def page_turn(turn, generation):
    """One page record: the two text keys are bounded previews, everything
    else is metadata shared with the detail entry."""
    page = {key: value for key, value in turn.items()
            if key not in DETAIL_ONLY_KEYS
            and key not in ("transcript", "response")}
    page["transcript_preview"] = turn["transcript"][:PREVIEW_CHARS]
    page["response_preview"] = turn["response"][:PREVIEW_CHARS]
    page["transcript_truncated"] = len(turn["transcript"]) > PREVIEW_CHARS
    page["response_truncated"] = len(turn["response"]) > PREVIEW_CHARS
    page["transcript_length"] = len(turn["transcript"])
    page["response_length"] = len(turn["response"])
    page["history_generation"] = generation
    return page


def detail_turn(turn, generation):
    """One detail entry: the full bounded text plus steps, the wake readings
    and Home Assistant's side of the turn."""
    detail = dict(turn)
    detail["audio"] = turn_audio_exists(turn["id"])
    detail["history_generation"] = generation
    return detail

TURN_AUDIO_LIMITS = {
    "max_count": 10,
    "max_bytes": 8 * 1024 * 1024,
    "max_samples": 480000,
    "sample_rate": 16000,
}


def turn_audio_stats():
    """Count the kept WAVs in the directory the suite gave the daemon."""
    directory = os.environ.get("LIBREECHO_VOICE_LOG_AUDIO_DIR")
    count = 0
    total = 0
    if directory:
        try:
            for entry in os.scandir(directory):
                if entry.name.startswith("turn-") and entry.name.endswith(".wav"):
                    count += 1
                    total += entry.stat().st_size
        except OSError:
            pass
    return count, total


def clear_turn_audio():
    directory = os.environ.get("LIBREECHO_VOICE_LOG_AUDIO_DIR")
    if not directory:
        return
    try:
        for entry in os.scandir(directory):
            if entry.name.startswith("turn-") and entry.name.endswith(".wav"):
                os.unlink(entry.path)
    except OSError:
        pass


def settings_data(keep_audio):
    count, total = turn_audio_stats()
    data = {
        "keep_audio": bool(keep_audio),
        "audio_count": count,
        "audio_bytes": total,
    }
    data.update(TURN_AUDIO_LIMITS)
    return data


def request_args(request):
    args = request.get("args") or {}
    if isinstance(args, str):
        try:
            args = json.loads(args or "{}")
        except ValueError:
            args = {}
    return args


def filter_turns(path, status, wakes):
    turns = list(VOICE_TURNS)
    if path:
        turns = [turn for turn in turns if turn["path"] == path]
    if status:
        turns = [turn for turn in turns if turn["status"] == status]
    elif wakes != "all":
        turns = [turn for turn in turns
                 if turn["status"] not in ("rejected", "self_wake")]
    return turns


def find_turn(server, record_id):
    """The stored turn for a numeric id, or None when the ring was cleared or
    no such turn is stored. A marked turn carries false_wake true."""
    if isinstance(record_id, bool) or not isinstance(record_id, int):
        return None
    if server.voice_cleared:
        return None
    for turn in VOICE_TURNS:
        if turn["id"] == record_id:
            entry = dict(turn)
            if record_id in server.false_wake_ids:
                entry["false_wake"] = True
            return entry
    return None


def counts_data(server):
    """The session counters the device serves since boot."""
    return {
        "session": {
            "wakes": 12,
            "turns": 11,
            "barge_ins": 2,
            "false_wakes_idle": 1 + len(server.false_wake_ids),
            "false_wakes_playback": 1,
            "retries": 3,
            "re_wakes": 2,
            "latency": {
                "local": {
                    "wake_to_transcript": {"p50": 420, "p90": 900},
                    "wake_to_reply_audio": {"p50": 1200, "p90": 2400},
                },
                "home_assistant": {
                    "wake_to_transcript": {"p50": None, "p90": None},
                    "wake_to_reply_audio": {"p50": None, "p90": None},
                },
            },
        }
    }


COUNTS_CSV_HEADER = (
    "date,wakes,turns,barge_ins,false_wakes_idle,false_wakes_playback,"
    "retries,re_wakes,wake_to_transcript_p50_local,"
    "wake_to_transcript_p90_local,wake_to_reply_audio_p50_local,"
    "wake_to_reply_audio_p90_local,wake_to_transcript_p50_home_assistant,"
    "wake_to_transcript_p90_home_assistant,"
    "wake_to_reply_audio_p50_home_assistant,"
    "wake_to_reply_audio_p90_home_assistant")


def counts_csv():
    """The device's thirty daily totals as text: header, then 30 rows oldest
    first, today last."""
    today = datetime.date.today()
    rows = []
    for days_back in range(29, -1, -1):
        date = (today - datetime.timedelta(days=days_back)).isoformat()
        if days_back == 0:
            rows.append(date + ",12,11,2,2,1,3,2,420,900,1200,2400,0,0,0,0")
        else:
            rows.append(date + ",0,0,0,0,0,0,0,0,0,0,0,0,0,0,0")
    return COUNTS_CSV_HEADER + "\n" + "\n".join(rows) + "\n"


LATENCY_TURN = {
    "at_ms": 1724457600123,
    "stt_audio_ms": 1200,
    "stt_processing_ms": 2800,
    "stt_total_ms": 4000,
    "first_text_ms": 2500,
    "first_announce_ms": 3000,
    "first_pcm_ms": 3100,
    "follow_up": False,
}


class Handler(socketserver.StreamRequestHandler):
    def handle(self):
        try:
            request = json.loads(self.rfile.readline().decode())
            command = request.get("cmd")
            if command == "voice_history":
                args = request_args(request)
                offset = args.get("offset", 0)
                if isinstance(offset, bool) or not isinstance(offset, int) \
                        or offset < 0:
                    offset = 0
                turns = [] if self.server.voice_cleared else filter_turns(
                    args.get("path"), args.get("status"), args.get("wakes"))
                data = {
                    "capacity": 50,
                    "text_window": 10,
                    "total": len(turns),
                    "offset": offset,
                    "next_offset": 0,
                    "history_generation": self.server.voice_generation,
                    "turns": [
                        page_turn(turn, self.server.voice_generation)
                        for turn in turns[offset:]
                    ],
                }
            elif command == "voice_history_entry":
                args = request_args(request)
                turn = find_turn(self.server, args.get("id"))
                if turn is None:
                    self.reject(request.get("id", 0),
                                "voice history entry was not found")
                    return
                data = detail_turn(turn, self.server.voice_generation)
            elif command == "voice_history_clear":
                self.server.voice_cleared = True
                self.server.voice_generation += 1
                clear_turn_audio()
                data = {"cleared": True,
                        "history_generation": self.server.voice_generation}
            elif command == "voice_log_settings":
                args = request_args(request)
                if "keep_audio" in args:
                    self.server.keep_audio = bool(args["keep_audio"])
                data = settings_data(self.server.keep_audio)
            elif command == "voice_counts":
                data = counts_data(self.server)
            elif command == "voice_counts_csv":
                data = {"csv": counts_csv()}
            elif command == "voice_turn_false_wake":
                args = request_args(request)
                turn = find_turn(self.server, args.get("id"))
                if turn is None:
                    self.reject(request.get("id", 0),
                                "voice history entry was not found")
                    return
                self.server.false_wake_ids.add(turn["id"])
                data = {"id": turn["id"], "false_wake": True}
            elif command == "history":
                data = {"history_generation": self.server.generation,
                        "turns": [] if self.server.latency_cleared else [LATENCY_TURN]}
            elif command == "history_clear":
                self.server.latency_cleared = True
                self.server.voice_cleared = True
                self.server.generation += 1
                self.server.voice_generation += 1
                clear_turn_audio()
                data = {}
            elif command == "respond":
                time.sleep(2.0)
                data = {"queued": True, "text": "test response",
                        "first_text_ms": 25}
            else:
                data = {"ready": True}
            self.ok(request.get("id", 0), data)
        except Exception as exc:  # pragma: no cover - fixture diagnostics only
            self.reject(0, str(exc))

    def ok(self, rid, data):
        self.wfile.write((json.dumps(
            {"v": 1, "id": rid, "ok": True, "data": data},
            separators=(",", ":")) + "\n").encode())
        self.wfile.flush()

    def reject(self, rid, reason):
        self.wfile.write((json.dumps(
            {"v": 1, "id": rid, "ok": False, "error": reason},
            separators=(",", ":")) + "\n").encode())
        self.wfile.flush()


class Server(socketserver.ThreadingMixIn, socketserver.UnixStreamServer):
    daemon_threads = True
    allow_reuse_address = True
    latency_cleared = False
    voice_cleared = False
    keep_audio = False
    generation = 1
    voice_generation = 3
    false_wake_ids = set()


server = Server(SOCKET, Handler)
server.latency_cleared = False
server.voice_cleared = False
try:
    server.serve_forever()
finally:
    server.server_close()
    try:
        os.unlink(SOCKET)
    except FileNotFoundError:
        pass
