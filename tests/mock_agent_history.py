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

# The canonical voice-log page is newest first. 4242 is the turn the detail
# route serves, escaping-heavy so the API pass-through is exercised too.
VOICE_TURN = {
    "id": 4242,
    "conversation_id": 4241,
    "turn_index": 0,
    "kind": "wake",
    "path": "local",
    "request_id": "req-4242",
    "timestamp": "2026-10-01T10:00:00+00:00",
    "status": "completed",
    "transcript": "turn \"quoted\" \\ backslash caf\u00e9",
    "response": "ok",
    "transcript_truncated": False,
    "response_truncated": False,
    "transcript_length": 32,
    "response_length": 2,
    "steps": {
        "wake_ms": 0,
        "capture_start_ms": 0,
        "second_stage_ms": None,
        "end_of_speech_ms": 410,
        "transcript_ms": 520,
        "first_reply_audio_ms": 900,
        "end_of_playback_ms": 1800,
    },
    "scores": {
        "first_stage": 0.8,
        "first_stage_threshold": 0.5,
        "second_stage": 0.9,
        "second_stage_threshold": 0.7,
        "second_stage_verdict": "pass",
        "speaker": "alice",
        "speaker_score": 0.93,
        "speaker_threshold": 0.75,
        "speaker_outcome": "known",
        "playback_active": False,
    },
    "error": None,
    "history_generation": 3,
}

VOICE_TURN_OLDER = {
    "id": 4241,
    "conversation_id": 4240,
    "turn_index": 0,
    "kind": "wake",
    "path": "home_assistant",
    "request_id": "run-4241",
    "timestamp": "2026-09-30T18:00:00+00:00",
    "status": "completed",
    "transcript": "older turn",
    "response": "ok",
    "transcript_truncated": False,
    "response_truncated": False,
    "transcript_length": 10,
    "response_length": 2,
    "steps": {
        "wake_ms": 0,
        "capture_start_ms": -40,
        "second_stage_ms": None,
        "end_of_speech_ms": 380,
        "transcript_ms": 500,
        "first_reply_audio_ms": 760,
        "end_of_playback_ms": 1500,
    },
    "scores": {
        "first_stage": 0.7,
        "first_stage_threshold": 0.5,
        "second_stage": 0.0,
        "second_stage_threshold": 0.0,
        "second_stage_verdict": "none",
        "speaker": "",
        "speaker_score": 0.0,
        "speaker_threshold": 0.0,
        "speaker_outcome": "unknown",
        "playback_active": False,
    },
    "error": None,
    "history_generation": 3,
}

VOICE_TURNS = [VOICE_TURN, VOICE_TURN_OLDER]


def page_turn(turn, generation):
    """One page record: the two text keys are previews, everything else is
    shared with the detail entry."""
    page = dict(turn)
    page["transcript_preview"] = page.pop("transcript")
    page["response_preview"] = page.pop("response")
    page["history_generation"] = generation
    return page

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
                args = request.get("args") or {}
                if isinstance(args, str):
                    try:
                        args = json.loads(args or "{}")
                    except ValueError:
                        args = {}
                offset = args.get("offset", 0)
                if isinstance(offset, bool) or not isinstance(offset, int) \
                        or offset < 0:
                    offset = 0
                cleared = self.server.voice_cleared
                turns = [] if cleared else [
                    page_turn(turn, self.server.voice_generation)
                    for turn in VOICE_TURNS[offset:]
                ]
                data = {
                    "capacity": 50,
                    "text_window": 10,
                    "total": 0 if cleared else len(VOICE_TURNS),
                    "offset": offset,
                    "next_offset": 0,
                    "history_generation": self.server.voice_generation,
                    "turns": turns,
                }
            elif command == "voice_history_entry":
                args = request.get("args") or {}
                if isinstance(args, str):
                    try:
                        args = json.loads(args or "{}")
                    except ValueError:
                        args = {}
                if self.server.voice_cleared or args.get("id") != VOICE_TURN["id"]:
                    self.reject(request.get("id", 0),
                                "voice history entry was not found")
                    return
                data = dict(VOICE_TURN)
                data["history_generation"] = self.server.voice_generation
            elif command == "voice_history_clear":
                self.server.voice_cleared = True
                self.server.voice_generation += 1
                data = {"cleared": True,
                        "history_generation": self.server.voice_generation}
            elif command == "history":
                data = {"history_generation": self.server.generation,
                        "turns": [] if self.server.latency_cleared else [LATENCY_TURN]}
            elif command == "history_clear":
                self.server.latency_cleared = True
                self.server.voice_cleared = True
                self.server.generation += 1
                self.server.voice_generation += 1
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
    generation = 1
    voice_generation = 3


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
