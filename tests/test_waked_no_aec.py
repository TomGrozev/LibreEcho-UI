#!/usr/bin/env python3
"""--no-aec keeps the echo canceller and its reference socket out of waked.

The owner's echo-cancellation switch must turn cancellation off, not merely
omit --reference-socket: without the flag waked falls back to its compiled
reference path. This runs the real daemon through the public control and
audio wire:

- with --no-aec and a --reference-socket, waked does not open the socket and
  stream_audio carries the microphone samples through unchanged;
- with only --reference-socket (the switch on), waked opens the socket as
  before.

The scripted microphone streams a deterministic signal, so the expected
samples come from the generator and not from the daemon.
"""
import os
import pathlib
import random
import struct
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_waked_clap import RATE, ScriptedMic  # noqa: E402
from test_waked_subscriber_slots import call  # noqa: E402

WAKED = os.environ.get('WAKED_BIN', str(ROOT / 'build' / 'libreecho-waked'))
FRAME_SAMPLES = 160  # waked's 10 ms processing frame
HEADER_BYTES = 24
STREAM_MAGIC = 0x3153564C
STREAM_VERSION = 1
FRAMES = 4


def deterministic_signal(seconds, seed):
    """A fixed, full-range signal the daemon must hand back untouched."""
    rng = random.Random(seed)
    return [rng.randint(-30000, 30000) for _ in range(int(seconds * RATE))]


def read_frame(sock):
    """Read one voice_stream frame: header, then count int16 LE samples."""
    header = b''
    while len(header) < HEADER_BYTES:
        chunk = sock.recv(HEADER_BYTES - len(header))
        if not chunk:
            raise AssertionError('waked closed the audio stream')
        header += chunk
    magic, version, flags, first_sample, count, reserved = struct.unpack('<IHHQII', header)
    if magic != STREAM_MAGIC or version != STREAM_VERSION or reserved != 0:
        raise AssertionError('bad frame header %r' % (header,))
    payload = b''
    while len(payload) < count * 2:
        chunk = sock.recv(count * 2 - len(payload))
        if not chunk:
            raise AssertionError('waked closed the audio stream')
        payload += chunk
    samples = list(struct.unpack('<%dh' % count, payload))
    return flags, first_sample, samples


class NoAecWire(unittest.TestCase):
    def setUp(self):
        if not os.access(WAKED, os.X_OK):
            if os.environ.get('WAKED_REQUIRED') == '1':
                self.fail('libreecho-waked not built: ' + WAKED)
            self.skipTest('libreecho-waked not built')
        self.dir = tempfile.mkdtemp(prefix='waked-no-aec-', dir=os.environ.get('TMPDIR'))
        self.samples = deterministic_signal(2.0, seed=45)
        self.mic = ScriptedMic(os.path.join(self.dir, 'mic.sock'), self.samples)
        self.mic.start()
        self.proc = None
        self.sock = os.path.join(self.dir, 'wake.sock')
        self.ref = os.path.join(self.dir, 'ref.sock')

    def start(self, *aec_args):
        self.proc = subprocess.Popen(
            [WAKED, '--foreground', *aec_args, '--socket', self.sock,
             '--mic-socket', self.mic.path,
             '--led-socket', os.path.join(self.dir, 'led.sock')],
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        deadline = time.time() + 5
        while not os.path.exists(self.sock):
            if self.proc.poll() is not None or time.time() > deadline:
                err = self.proc.stderr.read() if self.proc.stderr else b''
                raise AssertionError('waked did not start: %s' % err.decode(errors='replace'))
            time.sleep(.05)

    def tearDown(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            self.proc.wait(5)
        if self.proc and self.proc.stderr:
            self.proc.stderr.close()
        if self.mic:
            self.mic.stop.set()
            self.mic.join(2)

    def test_no_aec_leaves_the_reference_socket_closed(self):
        self.start('--no-aec', '--reference-socket', self.ref)
        self.assertFalse(os.path.exists(self.ref),
                         'waked opened the reference socket while --no-aec was set')
        stream, reply = call(self.sock, 'stream_audio')
        self.assertTrue(reply['ok'], reply)
        stream.settimeout(5)
        try:
            for _ in range(FRAMES):
                flags, first_sample, delivered = read_frame(stream)
                self.assertEqual(flags, 0)
                self.assertGreater(len(delivered), 0)
                self.assertEqual(first_sample % FRAME_SAMPLES, 0)
                expected = self.samples[first_sample:first_sample + len(delivered)]
                self.assertEqual(len(expected), len(delivered))
                self.assertEqual(delivered, expected,
                                 'audio differs from the microphone signal at sample %d' % first_sample)
        finally:
            stream.close()

    def test_aec_on_opens_the_reference_socket(self):
        self.start('--reference-socket', self.ref)
        deadline = time.time() + 2
        while not os.path.exists(self.ref) and time.time() < deadline:
            time.sleep(.02)
        self.assertTrue(os.path.exists(self.ref),
                        'waked did not open the reference socket with AEC on')


if __name__ == '__main__':
    unittest.main()
