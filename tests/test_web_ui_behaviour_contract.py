#!/usr/bin/env python3
"""Browser behaviour worth running rather than grepping.

The Simulation page's radio barge-in pair, the System update card's
loaded-image-size row, and the Voice log page.

Two layers. The source assertions below always run and pin the properties that
make the pair a pair rather than two unrelated phrases, and pin the Voice log
page's wiring. The behavioural harness next to this file drives the real page
code against a fake device and needs node; CI installs it, so a missing node
here is a local gap, and it is reported loudly rather than passing quietly.
"""
import pathlib
import shutil
import subprocess
import sys

source = pathlib.Path("web/js/app.js").read_text(encoding="utf-8")

# Ordered and adjacent: the stop half only means anything after the start half.
start = source.index("['Play the radio','Alexa, play the radio',simRadioStart]")
stop = source.index("['Stop the radio while it plays','Alexa, stop',simRadioStop]")
assert start < stop, "the start half must come first"
assert source[start:stop].count("\n") == 1, "the two halves must be adjacent"
assert source[stop:].lstrip().startswith(
    "['Stop the radio while it plays','Alexa, stop',simRadioStop]];"
), "the pair must be last, so nothing after it is measured over music"

# The verdict comes from the device, not from a log line.
assert "api('/integrations/radio')" in source
assert "api('/audio')" in source
assert "w.playing===false" in source and "w.amplifier_on===false" in source
assert "entry.voice_stopped=stoppedAt!==null" in source

# Cleanup is unconditional and in a finally, so a failed stop leaves it quiet.
assert "async function simRadioCleanup(){\n await api('/integrations/radio/stop'" in source
stop_fn = source[source.index("async function simRadioStop("):]
finally_block = stop_fn[stop_fn.index(" }finally{"):]
assert "await simRadioCleanup();" in finally_block[:400], "cleanup must run in the finally"

# The run-all sweep dispatches to a preset's own runner.
assert "for(const [label,phrase,runner] of SIM_PHRASES)" in source
assert "const run=runner||simRun;" in source

# The System update card shows the loaded image size against the daemon's cap.
assert 'id="update-size"' in source
assert "max_upload_bytes" in source and "'32 MiB'" not in source

# The music visualizer is on by default, and the read-back must not invert it.
# json_get_bool returns 0 for an absent key, so a `< 0` guard leaves the memset
# zero in place and reports "off" while the ring is reacting.
linux_backend = pathlib.Path("src/backend_linux.c").read_text(encoding="utf-8")
guard = linux_backend[linux_backend.index('json_get_bool(response, "visualizer_enabled"'):]
assert "&o->visualizer_enabled) <= 0)" in guard[:120], (
    "visualizer_enabled must default on via <= 0, not < 0")
assert "o->visualizer_enabled = 1;" in guard[:200]

# The Voice log page replaces the Simulation panel: the menu entry sits right
# after Wake Word, and the old panel and its binder are gone.
assert "['Wake Word','mic'],['Voice log','log'],['Simulation','mic']" in source
assert "'Voice log':'What the device heard and did'" in source
assert "voiceHistoryPanel(" not in source.replace("function voiceHistoryPanel", "")
assert "bindVoiceHistory(" not in source.replace("function bindVoiceHistory", "")

# The page fetches detail only when a row is opened, refreshes on its own
# timer, and never opens a row from that refresh.
assert "async function voiceLogPage(" in source
assert "VOICE_LOG_REFRESH_MS=5000" in source
assert "voiceLogOpen.set(id" in source
for attribute in ("voice-log-path", "voice-log-status", "voice-log-wakes"):
    assert attribute in source
assert "wakes=all" in source
assert "voice-keep-audio" not in source

voice_log = source[source.index("/* Voice log (#48)"):source.index("async function voiceLogPage(")]
row = voice_log[voice_log.index("function voiceLogRowHtml("):voice_log.index("function voiceLogBindRows(")]
assert "turn.steps" not in row and "turn.wake" not in row
# Every timeline time goes through one formatter that keeps the exact ms in a title.
assert '<span class="voice-time" title="${ms} ms">' in voice_log
for step in ("wake_ms", "capture_start_ms", "speech_start_ms", "end_of_speech_ms", "transcript_ms",
             "assistant_start_ms", "assistant_end_ms", "first_reply_audio_ms", "end_of_playback_ms"):
    assert f"['{step}'," in voice_log, f"timeline is missing {step}"

# The since-boot strip is one read of the session block, tallies and latencies
# named from one list each so a counter cannot appear in only half the strip.
assert "api('/assistant/voice-log/counts')" in source
assert "voiceLogCountsHtml(counts)" in source
assert '<h4 class="voice-log-strip-title">Since boot</h4>' in source
assert 'id="voice-log-strip-body"' in source
for key in ("wakes", "turns", "barge_ins", "false_wakes_idle", "false_wakes_playback",
            "retries", "re_wakes"):
    assert f"['{key}'," in voice_log, f"the strip is missing the {key} tile"
for latency in ("wake_to_transcript", "wake_to_reply_audio"):
    assert f"['{latency}'," in voice_log, f"the strip is missing {latency}"
# A percentile the device has no samples for is reported as missing, never 0 ms.
assert 'class="voice-log-not-reported">Not reported</span>' in voice_log
assert "voiceLogMs(value)" in voice_log

# The strip is re-read with the list, so one timer drives both, and a failed
# read leaves the numbers already on screen instead of blanking them.
assert "await Promise.all([voiceLogFetch(),voiceLogCountsRefresh(generation,seq)])" in source
assert "if(counts===null||voiceLogStale(seq,generation))return" in source

# The daily totals are downloaded from the route's own CSV string, so the file
# is byte-for-byte what the device sent, and the object URL is released.
assert "api('/assistant/voice-log/counts/csv')" in source
assert "new Blob([csv],{type:'text/csv'})" in source
assert "a.download='voice-log-counts-'+voiceLogToday()+'.csv'" in source
assert "setTimeout(()=>URL.revokeObjectURL(url),1000)" in source
assert 'id="voice-log-csv"' in source

# The false-wake mark is a sibling of the row's open button, never nested in it:
# a button inside a button is invalid and would open the row as well as mark it.
open_button = row[row.index('class="voice-log-open'):row.index("</button>")]
assert "voice-log-mark" not in open_button, "the mark must not sit inside the open button"
assert 'class="voice-log-mark${falseWake' in row
assert "turn.false_wake===true" in row
assert "aria-pressed=" in row
# A counted turn is disabled, so one tap cannot count twice; the device keeps it.
mark_html = row[row.index('aria-pressed="${falseWake'):]
assert "${falseWake?' disabled':''}" in mark_html
assert "+'/false-wake',{method:'POST'}" in source
# Marking re-reads the list, which is why the summary has to change the list's
# redraw signature as well.
assert "turn.false_wake].join('\\u0001')" in source

# Privacy owns the Keep audio switch, reads its state through the same route
# and links to the Voice log.
privacy = pathlib.Path("web/js/privacy-ui.js").read_text(encoding="utf-8")
assert "api('/assistant/voice-log')" in privacy
assert "privacy-keep-audio" in privacy
assert "Audio is kept in RAM only and is lost on reboot or Clear." in privacy
assert "bindVoiceLogPrivacy(voiceLog)" in privacy
assert "privacy-voice-log-link" in privacy
assert "showPage('Voice log')" in privacy

print("web ui source contract: ok")

harness = "tests/web_ui_behaviour_harness.js"
if shutil.which("node") is None:
    print("web ui behaviour harness: SKIPPED, node is not installed", file=sys.stderr)
else:
    subprocess.run(["node", harness], check=True)
