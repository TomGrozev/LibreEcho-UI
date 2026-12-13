#!/usr/bin/env python3
"""Adapter client for agentd's voice log (the ``voice_history`` route).

The companion protocol is one JSON request line in and one JSON response line
out; ``data`` carries the route body.  ``voice_log_page`` returns that body:
``{"capacity", "text_window", "total", "offset", "next_offset",
"history_generation", "turns": [...]}``.
"""
import argparse
import json
import socket
import sys


def call(socket_path, command, args=None, timeout=10.0):
    """Send one adapter command and return its parsed ``data`` body."""
    request = {"v": 1, "id": 1, "cmd": command, "args": args or {}}
    line = json.dumps(request, separators=(",", ":")).encode() + b"\n"

    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    try:
        s.connect(socket_path)
        s.sendall(line)
        reply = b""
        while not reply.endswith(b"\n"):
            chunk = s.recv(4096)
            if not chunk:
                raise RuntimeError("%s closed before responding" % socket_path)
            reply += chunk
    finally:
        s.close()

    response = json.loads(reply.decode())
    if not response.get("ok"):
        raise RuntimeError("%s: %s" % (command, response.get("error")))
    return response.get("data")


def voice_log_page(socket, offset=0):
    """Return the voice-log page starting at ``offset`` (newest first)."""
    return call(socket, "voice_history", {"offset": offset})


def voice_log_entry(socket, record_id):
    """Return one detail entry: full text, the nine steps and the wake."""
    return call(socket, "voice_history_entry", {"id": record_id})


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--socket", required=True)
    ap.add_argument("--offset", type=int, default=0)
    args = ap.parse_args()
    print(json.dumps(voice_log_page(args.socket, args.offset)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
