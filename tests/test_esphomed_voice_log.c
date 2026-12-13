/* Voice log HA report (#47) and kept turn audio (#48).
 * A real HA turn opened by voice_start() accumulates its steps and texts and
 * sends exactly one voice_log_report to agentd from turn_clear().  An
 * announcement and a failed voice_start() send nothing.  With Keep audio on,
 * the turn's WAV is written only after the report answers with its record id,
 * and it starts in the 1.5 s pre-wake window. */
#define _POSIX_C_SOURCE 200809L
#define main esphomed_main
#ifndef ESPHOMED_SOURCE
#define ESPHOMED_SOURCE "../src/adapter/esphomed.c"
#endif
#include ESPHOMED_SOURCE
#undef main
#include <assert.h>

static char agent_path[108], status_path[256], missing[256];
static int agent_listener = -1, reply_listener = -1, peer = -1;

static void make_agent_listener(const char *path) {
  struct sockaddr_un a;
  assert(strlen(path) < sizeof a.sun_path);
  unlink(path);
  agent_listener =
      socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  assert(agent_listener >= 0);
  memset(&a, 0, sizeof a);
  a.sun_family = AF_UNIX;
  memcpy(a.sun_path, path, strlen(path) + 1);
  assert(!bind(agent_listener, (struct sockaddr *)&a, sizeof a) &&
         !listen(agent_listener, 16));
}
/* A real TCP listener so esp_playback_start() can connect and start. */
static void make_reply_listener(void) {
  struct sockaddr_in a;
  int yes = 1;
  socklen_t n = sizeof a;
  reply_listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  assert(reply_listener >= 0);
  (void)setsockopt(reply_listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_port = 0;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  assert(!bind(reply_listener, (struct sockaddr *)&a, sizeof a) &&
         !listen(reply_listener, 16) &&
         !getsockname(reply_listener, (struct sockaddr *)&a, &n));
}
static void setup(const char *dir) {
  memset(&S, 0, sizeof S);
  S.owner = 0;
  S.now = 1000;
  S.ha_selected = S.active_wake = 1;
  S.turn_limit = 120000;
  S.privacy = 0;
  S.last_audio_status = S.now;
  le_voice_turn_audio_init(&S.turn_audio);
  for (unsigned i = 0; i < CLIENTS; i++)
    S.clients[i].fd = -1;
  for (unsigned i = 0; i < JOBS; i++)
    S.jobs[i].fd = -1;
  S.wake.fd = S.mic.fd = S.mdns_fd = -1;
  esp_playback_init(&S.playback);
#ifdef JOB_TIMER
  S.timer_cleanup.fd = -1;
#endif
  snprintf(status_path, sizeof status_path, "%s/status.json", dir);
  snprintf(missing, sizeof missing, "%s/absent.sock", dir);
  S.status_path = status_path;
  S.agent_path = agent_path;
  S.led_path = S.audio_path = S.radio_path = S.timer_path = S.wake_path =
      missing;
  S.bus_path = "";
  S.ca_path = NULL;
  int v[2];
  assert(
      !socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, v));
  peer = v[1];
  struct client *c = &S.clients[0];
  c->fd = v[0];
  c->mode = 0;
  c->hello = 1;
  c->last_seen = S.now;
  c->deadline = S.now + 120000;
}
static void teardown(void) {
  for (unsigned i = 0; i < JOBS; i++)
    io_close(&S.jobs[i]);
  io_close(&S.wake);
  if (S.clients[0].fd >= 0)
    close(S.clients[0].fd);
  if (peer >= 0)
    close(peer);
  S.clients[0].fd = peer = -1;
  esp_playback_close(&S.playback);
  le_voice_turn_audio_release(&S.turn_audio);
  unlink(status_path);
}
/* VoiceAssistantEventRequest: type (1), then one EventData (2) per pair.
 * EventData is name (1), value (2). */
static void ha_event(unsigned type, const char *k1, const char *v1,
                     const char *k2, const char *v2) {
  unsigned char n1[1100], n2[1100], b[2400];
  struct ep_writer w = {b, sizeof b, 0, 0};
  ep_uint(&w, 1, type);
  if (k1) {
    struct ep_writer d = {n1, sizeof n1, 0, 0};
    ep_string(&d, 1, k1);
    ep_string(&d, 2, v1);
    ep_bytes(&w, 2, n1, d.length);
  }
  if (k2) {
    struct ep_writer d = {n2, sizeof n2, 0, 0};
    ep_string(&d, 1, k2);
    ep_string(&d, 2, v2);
    ep_bytes(&w, 2, n2, d.length);
  }
  voice_event(b, w.length);
}
/* Deliver one waked event line on the wake stream, exactly as waked does. */
static void wake_line(const char *line) {
  struct io *j = &S.wake;
  int v[2];
  if (j->fd < 0) {
    assert(
        !socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, v));
    j->fd = v[0];
  }
  j->stage = 3;
  j->deadline = UINT64_MAX;
  j->rx_n = (size_t)snprintf(j->rx, sizeof j->rx, "%s\n", line);
  stream_tick(j, 0);
  j->rx_n = 0;
}
/* VoiceAssistantResponse with error 0: Home Assistant accepted the run, which
 * is the moment esphomed starts streaming command audio. */
static void ha_accept(void) {
  unsigned char b[8], frame[64];
  struct ep_writer w = {b, sizeof b, 0, 0};
  size_t z;
  ep_uint(&w, 1, 0);
  ep_uint(&w, 2, 0);
  z = ef_plain_encode(frame, sizeof frame, 91, w.data, w.length);
  assert(z > 0);
  struct client *c = &S.clients[0];
  memcpy(c->rx, frame, z);
  c->rx_n = z;
  assert(process_rx(0) >= 0 && !c->rx_n);
}
/* One queued report line from the fake agent socket, or 0 when none arrived. */
static int read_report(char *out, size_t cap) {
  int fd = accept(agent_listener, NULL, NULL), n;
  if (fd < 0)
    return 0;
  n = (int)recv(fd, out, cap - 1, 0);
  close(fd);
  if (n <= 0)
    return 0;
  out[n] = 0;
  return 1;
}
static const char *report_args(char *line) {
  char *p = strstr(line, "\"args\":");
  assert(p && "report envelope must carry args");
  return p + 7;
}
/* args points into the envelope and still carries its closing brace and the
 * trailing newline; return the length of the args object alone. */
static size_t report_args_len(const char *args) {
  size_t n = strlen(args);
  while (n &&
         (args[n - 1] == '\n' || args[n - 1] == '\r' || args[n - 1] == ' '))
    n--;
  if (n)
    n--;
  return n;
}
/* Answer one job whose request jobs_tick() has already sent: read its line,
 * send one adapter response, and close. */
static int answer_job(char *line, size_t cap, const char *reply) {
  int fd = accept(agent_listener, NULL, NULL), n;
  if (fd < 0)
    return 0;
  n = (int)recv(fd, line, cap - 1, 0);
  if (n <= 0) {
    close(fd);
    return 0;
  }
  line[n] = 0;
  if (reply && reply[0])
    (void)send(fd, reply, strlen(reply), MSG_NOSIGNAL);
  close(fd);
  return 1;
}
/* Resolve a queued voice_log_report: ok carries the new record id, a refusal
 * carries none. */
static void finish_report(char *line, size_t cap, long long id, int ok) {
  char reply[192];
  jobs_tick();
  if (ok)
    snprintf(reply, sizeof reply,
             "{\"v\":1,\"id\":1,\"ok\":true,\"data\":{\"id\":%lld}}\n", id);
  else
    snprintf(reply, sizeof reply,
             "{\"v\":1,\"id\":1,\"ok\":false,\"data\":null,\"error\":{\"code\":"
             "\"refused\",\"message\":\"refused\"}}\n");
  assert(answer_job(line, cap, reply) &&
         "the report must reach the fake agent");
  jobs_tick();
}
/* Feed one 20 ms frame into the device ring and let capture drain what it
 * can.  The test client socket is kept empty so backpressure never cancels. */
static void pump_frame(void) {
  char junk[8192];
  for (unsigned k = 0; k < 320; k++) {
    uint64_t at = S.ring_end + k;
    S.ring[at % RING_SAMPLES] = (int16_t)(at % 30000);
  }
  S.ring_end += 320;
  capture_tick();
  client_tick(0, 0);
  while (recv(peer, junk, sizeof junk, MSG_DONTWAIT) > 0) {
  }
}
static size_t read_wav(const char *path, int16_t *samples, size_t max,
                       unsigned *rate, unsigned *channels, unsigned *bits) {
  unsigned char h[44];
  FILE *f;
  size_t n;
  f = fopen(path, "rb");
  assert(f && "kept turn audio must exist");
  assert(fread(h, 1, sizeof h, f) == sizeof h);
  assert(!memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WAVE", 4) &&
         !memcmp(h + 12, "fmt ", 4) && !memcmp(h + 36, "data", 4));
  *channels = (unsigned)((unsigned)h[22] | ((unsigned)h[23] << 8));
  *rate = (unsigned)h[24] | ((unsigned)h[25] << 8) | ((unsigned)h[26] << 16) |
          ((unsigned)h[27] << 24);
  *bits = (unsigned)((unsigned)h[34] | ((unsigned)h[35] << 8));
  n = fread(samples, 2, max, f);
  fclose(f);
  return n;
}
static void scenario_audio_kept(const char *dir) {
  char line[4096], path[512];
  int16_t got[48000], first;
  unsigned rate = 0, ch = 0, bits = 0;
  size_t n, expected;
  setup(dir);
  S.keep_audio = 1;
  for (unsigned i = 0; i < RING_SAMPLES; i++)
    S.ring[i] = (int16_t)(i * 7);
  S.ring_first = 0;
  S.ring_end = 40000;
  assert(voice_start(40000, 0) == 0);
  assert(S.turn_audio_on && "keep audio starts at the accepted wake");
  assert(le_voice_turn_audio_count(&S.turn_audio) ==
         LE_VOICE_TURN_AUDIO_PREROLL_SAMPLES);
  first = S.ring[16000];
  S.turn = 2;
  for (unsigned i = 0; i < 16; i++)
    pump_frame();
  expected = S.capture_next > 40000 ? S.capture_next - 40000 : 0;
  assert(expected > 0 && "frames after the wake must be captured");
  assert(le_voice_turn_audio_count(&S.turn_audio) ==
         LE_VOICE_TURN_AUDIO_PREROLL_SAMPLES + expected);
  S.now = 5000;
  turn_clear("success", 0);
  finish_report(line, sizeof line, 42, 1);
  assert(le_voice_turn_audio_exists(le_voice_turn_audio_directory(), 42) &&
         "a stored record's audio is kept");
  assert(!le_voice_turn_audio_path(le_voice_turn_audio_directory(), 42, path,
                                   sizeof path));
  n = read_wav(path, got, sizeof got / sizeof got[0], &rate, &ch, &bits);
  assert(rate == 16000 && ch == 1 && bits == 16 &&
         "kept audio is 16 kHz mono 16-bit");
  assert(n == LE_VOICE_TURN_AUDIO_PREROLL_SAMPLES + expected &&
         "pre-roll plus captured frames");
  assert(got[0] == first && "the WAV starts in the pre-wake window");
  assert(!S.turn_audio_ready && le_voice_turn_audio_count(&S.turn_audio) == 0);
  teardown();
}
static void scenario_audio_off(const char *dir) {
  char line[4096];
  setup(dir);
  assert(!S.keep_audio);
  S.ring_first = 0;
  S.ring_end = 40000;
  assert(voice_start(40000, 0) == 0);
  assert(!S.turn_audio_on && "keep audio off captures nothing");
  S.turn = 2;
  for (unsigned i = 0; i < 8; i++)
    pump_frame();
  S.now = 5000;
  turn_clear("success", 0);
  finish_report(line, sizeof line, 43, 1);
  assert(!le_voice_turn_audio_exists(le_voice_turn_audio_directory(), 43) &&
         "keep audio off writes nothing");
  assert(le_voice_turn_audio_count(&S.turn_audio) == 0);
  teardown();
}
static void scenario_audio_refused(const char *dir) {
  char line[4096];
  setup(dir);
  S.keep_audio = 1;
  S.ring_first = 0;
  S.ring_end = 40000;
  assert(voice_start(40000, 0) == 0);
  S.turn = 2;
  for (unsigned i = 0; i < 8; i++)
    pump_frame();
  S.now = 5000;
  turn_clear("success", 0);
  finish_report(line, sizeof line, 0, 0);
  assert(!le_voice_turn_audio_exists(le_voice_turn_audio_directory(), 44) &&
         "a refused report keeps nothing");
  assert(!S.turn_audio_ready && le_voice_turn_audio_count(&S.turn_audio) == 0);
  teardown();
}
static void scenario_audio_stale(const char *dir) {
  char line[4096];
  setup(dir);
  S.keep_audio = 1;
  S.history_known = 1;
  S.history_generation = 5;
  S.ring_first = 0;
  S.ring_end = 40000;
  assert(voice_start(40000, 0) == 0);
  assert(S.turn_audio_on);
  S.turn = 2;
  for (unsigned i = 0; i < 4; i++)
    pump_frame();
  history_generation_seen(6); /* Clear during the turn */
  S.now = 5000;
  turn_clear("success", 0);
  jobs_tick();
  assert(accept(agent_listener, NULL, NULL) < 0 &&
         "a stale generation reports nothing");
  assert(!S.turn_audio_ready && le_voice_turn_audio_count(&S.turn_audio) == 0);
  assert(!le_voice_turn_audio_exists(le_voice_turn_audio_directory(), 45));
  (void)line;
  teardown();
}
static void scenario_audio_cancelled(const char *dir) {
  char line[4096];
  setup(dir);
  S.keep_audio = 1;
  S.ring_first = 0;
  S.ring_end = 40000;
  assert(voice_start(40000, 0) == 0);
  S.turn = 2;
  for (unsigned i = 0; i < 4; i++)
    pump_frame();
  S.now = 5000;
  turn_clear("cancelled", 0);
  finish_report(line, sizeof line, 46, 1);
  assert(!le_voice_turn_audio_exists(le_voice_turn_audio_directory(), 46) &&
         "a cancelled turn keeps nothing");
  teardown();
}
static void scenario_audio_truncated(const char *dir) {
  char line[4096], path[512];
  struct stat st;
  setup(dir);
  S.keep_audio = 1;
  S.ring_first = 0;
  S.ring_end = 40000;
  assert(voice_start(40000, 0) == 0);
  S.turn = 2;
  for (unsigned i = 0; i < 1800; i++)
    pump_frame();
  assert(le_voice_turn_audio_count(&S.turn_audio) ==
             LE_VOICE_TURN_AUDIO_MAX_SAMPLES &&
         "30 s ceiling");
  S.now = 5000;
  turn_clear("success", 0);
  finish_report(line, sizeof line, 47, 1);
  assert(!le_voice_turn_audio_path(le_voice_turn_audio_directory(), 47, path,
                                   sizeof path));
  assert(!stat(path, &st) &&
         st.st_size == 44 + (off_t)LE_VOICE_TURN_AUDIO_MAX_SAMPLES * 2);
  teardown();
}
static void scenario_settings_poll(const char *dir) {
  char line[4096];
  setup(dir);
  assert(!S.keep_audio && "keep audio starts off");
  assert(!job(S.agent_path, "voice_log_settings", "{}", VOICE_LOG_SETTINGS_KIND,
              0));
  jobs_tick();
  assert(answer_job(
      line, sizeof line,
      "{\"v\":1,\"id\":1,\"ok\":true,\"data\":{\"keep_audio\":true}}\n"));
  jobs_tick();
  assert(S.keep_audio == 1 && "the polled setting reaches the adapter");
  assert(!job(S.agent_path, "voice_log_settings", "{}", VOICE_LOG_SETTINGS_KIND,
              0));
  jobs_tick();
  assert(answer_job(line, sizeof line,
                    "{\"v\":1,\"id\":1,\"ok\":false,\"data\":null,\"error\":{"
                    "\"code\":\"x\",\"message\":\"x\"}}\n"));
  jobs_tick();
  assert(!S.keep_audio && "an error defaults to off");
  teardown();
}
static void scenario_success(const char *dir) {
  static char url[128];
  char line[4096], text[64];
  const char *args;
  int v;
  struct sockaddr_in a;
  socklen_t alen = sizeof a;
  setup(dir);
  S.ring_first = 0;
  S.ring_end = 10000;
  /* The wake event is the only source of the word, score and cutoff. */
  wake_line("{\"v\":1,\"event\":\"wake_detected\",\"data\":{\"detection_"
            "sample\":10000,\"score\":0.973,\"cutoff\":0.85,\"vad_score\":1.0,"
            "\"playback_active\":true,\"model\":\"okay_nabu\"}}");
  assert(S.turn == 1 && S.voice_log_open && "a real wake opens the HA turn");
  assert(S.capture_next == 6800 && "the 200 ms pre-roll is rewound");
  S.now = 1040;
  ha_accept();
  assert(S.turn == 2 && "HA accepting the run starts capture");
  S.now = 1150;
  ha_event(11, NULL, NULL, NULL, NULL);
  S.now = 2100;
  capture_end();
  S.now = 2200;
  ha_event(4, "text", "turn on the kitchen light", NULL, NULL);
  S.now = 2300;
  ha_event(5, NULL, NULL, NULL, NULL);
  S.now = 2400;
  ha_event(6, "conversation_id", "conv-42", "continue_conversation", "0");
  S.now = 2500;
  ha_event(7, "text", "Kitchen light is on.", NULL, NULL);
  assert(!getsockname(reply_listener, (struct sockaddr *)&a, &alen));
  snprintf(url, sizeof url, "http://127.0.0.1:%u/reply.wav",
           (unsigned)ntohs(a.sin_port));
  S.now = 2700;
  ha_event(8, "url", url, NULL, NULL);
  assert(S.playing && "event 8 must start the reply");
  S.now = 5300;
  turn_clear("success", 0);
  assert(!S.voice_log_open && "a turn reports once");
  jobs_tick();
  assert(read_report(line, sizeof line) &&
         "turn_clear must send one voice_log_report");
  assert(!read_report(line, sizeof line) && "exactly one report per turn");
  assert(strlen(line) < LE_ADAPTER_MSG_MAX &&
         "the whole adapter message must fit");
  args = report_args(line);
  assert(json_valid_object(args, report_args_len(args)) &&
         "report args must be a JSON object");
  assert(json_get_string(args, "status", text, sizeof text) == 1 &&
         !strcmp(text, "completed"));
  assert(json_get_string(args, "transcript", text, sizeof text) == 1 &&
         !strcmp(text, "turn on the kitchen light"));
  assert(json_get_string(args, "response", text, sizeof text) == 1 &&
         !strcmp(text, "Kitchen light is on."));
  assert(json_get_string(args, "ha_conversation", text, sizeof text) == 1 &&
         !strcmp(text, "conv-42"));
  assert(json_get_int(args, "continued", &v) == 1 && v == 0);
  assert(json_get_int(args, "wake_ms", &v) == 1 && v == 0);
  assert(json_get_int(args, "capture_start_ms", &v) == 1 && v == 40 &&
         "capture starts at the accepted run, never before the wake");
  assert(json_get_int(args, "speech_start_ms", &v) == 1 && v == 150);
  assert(json_get_int(args, "end_of_speech_ms", &v) == 1 && v == 1100);
  assert(json_get_int(args, "transcript_ms", &v) == 1 && v == 1200);
  assert(json_get_int(args, "assistant_start_ms", &v) == 1 && v == 1300);
  assert(json_get_int(args, "assistant_end_ms", &v) == 1 && v == 1400);
  assert(json_get_int(args, "first_reply_audio_ms", &v) == 1 && v == 1700);
  assert(json_get_int(args, "end_of_playback_ms", &v) == 1 && v == 4300);
  assert(strstr(args, "\"wake_word\":\"okay_nabu\"") &&
         "the fired model is reported");
  assert(strstr(args, "\"wake_score\":0.973000") &&
         "the real wake score is reported");
  assert(strstr(args, "\"wake_cutoff\":0.850000") &&
         "the cutoff in force is reported");
  assert(strstr(args, "\"pre_roll_ms\":200") &&
         "200 ms of pre-wake audio was sent");
  assert(strstr(args, "\"playback_active\":1"));
  assert(strstr(args, "\"continue_conversation\":0"));
  assert(strstr(args, "\"streamed_reply\":0"));
  assert(strstr(args, "\"ha_error_code\":null"));
  assert(json_get_int(args, "wake_at_ms", &v) == 1 && v == 1000 &&
         "the absolute wake stamp is reported");
  assert(json_get_int(args, "reply_end_at_ms", &v) == 1 && v == 5300 &&
         "the absolute end-of-playback stamp is reported");
  assert(json_get_string(args, "error", text, sizeof text) < 1 &&
         "completed carries no error");
  teardown();
}
/* HA's error event: the machine code is kept and sanitized, the free-text
 * message never leaves the device. */
static void scenario_ha_error_code(const char *dir) {
  char line[4096], text[64];
  const char *args;
  setup(dir);
  assert(voice_start(10000, 0) == 0);
  S.now = 2000;
  ha_event(0, "code", "x y!z", "message", "provider secret detail");
  jobs_tick();
  assert(read_report(line, sizeof line));
  args = report_args(line);
  assert(json_valid_object(args, report_args_len(args)));
  assert(json_get_string(args, "status", text, sizeof text) == 1 &&
         !strcmp(text, "assistant_failed"));
  assert(json_get_string(args, "error", text, sizeof text) == 1 &&
         !strcmp(text, "ha_error"));
  assert(json_get_string(args, "ha_error_code", text, sizeof text) == 1 &&
         !strcmp(text, "xyz") && "only [A-Za-z0-9_.-] survives");
  assert(!strstr(line, "provider secret detail") && !strstr(line, "message") &&
         "the HA message is never stored");
  assert(strstr(args, "\"wake_score\":null") &&
         "a turn without a local wake reports no score, not 0");
  assert(strstr(args, "\"wake_cutoff\":null"));
  assert(strstr(args, "\"wake_word\":null"));
  assert(strstr(args, "\"pre_roll_ms\":null"));
  assert(!strstr(args, "wake_at_ms") && !strstr(args, "reply_end_at_ms") &&
         "a turn with no wake and no reply omits both absolute stamps");
  teardown();
}
/* waked's near-miss event is forwarded to agentd as voice_near_miss with this
 * device's monotonic clock; it never opens a turn or a report. */
static void scenario_near_miss(const char *dir) {
  char line[4096];
  const char *args;
  int v;
  setup(dir);
  wake_line("{\"v\":1,\"event\":\"wake_near_miss\",\"data\":{\"detection_"
            "sample\":512,\"score\":0.421000,\"cutoff\":0.800000,\"vad_"
            "score\":1.000,\"playback_active\":true}}");
  assert(S.turn == 0 && !S.voice_log_open &&
         "a near miss opens no turn of its own");
  jobs_tick();
  assert(read_report(line, sizeof line) &&
         "a near miss must reach agentd");
  assert(strstr(line, "\"cmd\":\"voice_near_miss\"") &&
         "the near miss is its own adapter command");
  args = report_args(line);
  assert(json_valid_object(args, report_args_len(args)) &&
         "near-miss args must be a JSON object");
  assert(json_get_int(args, "at_ms", &v) == 1 && v == 1000 &&
         "at_ms is this device's monotonic clock");
  assert(json_get_int(args, "playback_active", &v) == 1 && v == 1 &&
         "the playback flag is carried through");
  teardown();
}
/* A follow-up turn has no wake of its own: a wake event still pending from an
 * earlier turn must not be reported as this turn's wake. */
static void scenario_follow_up(const char *dir) {
  char line[4096];
  const char *args;
  setup(dir);
  S.wake_pending.known = 1;
  S.wake_pending.score_known = 1;
  S.wake_pending.score = 0.99;
  S.wake_pending.cutoff_known = 1;
  S.wake_pending.cutoff = 0.5;
  snprintf(S.wake_pending.word, sizeof S.wake_pending.word, "leaked");
  S.ring_first = 0;
  S.ring_end = 40000;
  assert(voice_start(40000, 1) == 0);
  S.now = 3000;
  turn_clear("success", 0);
  jobs_tick();
  assert(read_report(line, sizeof line));
  args = report_args(line);
  assert(json_valid_object(args, report_args_len(args)));
  assert(!strstr(args, "leaked") && strstr(args, "\"wake_word\":null"));
  assert(strstr(args, "\"wake_score\":null") &&
         strstr(args, "\"wake_cutoff\":null"));
  assert(strstr(args, "\"pre_roll_ms\":null") && "no wake, no pre-roll");
  teardown();
}
/* Escape-heavy text at both bounds must still fit one adapter message: the
 * trim loop shortens the text instead of tearing or dropping the report. */
static void scenario_wire_budget(const char *dir) {
  char line[8192], text[1100];
  const char *args;
  setup(dir);
  assert(voice_start(10000, 0) == 0);
  memset(text, '"', 767);
  text[767] = 0;
  S.now = 1200;
  ha_event(4, "text", text, NULL, NULL);
  memset(text, '"', 1023);
  text[1023] = 0;
  S.now = 1300;
  ha_event(7, "text", text, NULL, NULL);
  S.now = 5000;
  turn_clear("success", 0);
  jobs_tick();
  assert(read_report(line, sizeof line) &&
         "an escape-heavy turn still reports");
  assert(strlen(line) < LE_ADAPTER_MSG_MAX &&
         "the whole message must fit one frame");
  args = report_args(line);
  assert(json_valid_object(args, report_args_len(args)) &&
         "trimming must leave valid JSON");
  teardown();
}
static void scenario_cancelled(const char *dir) {
  char line[4096], text[64];
  const char *args;
  setup(dir);
  assert(voice_start(10000, 0) == 0);
  S.now = 2000;
  turn_clear("cancelled", 0);
  jobs_tick();
  assert(read_report(line, sizeof line));
  args = report_args(line);
  assert(json_valid_object(args, report_args_len(args)));
  assert(json_get_string(args, "status", text, sizeof text) == 1 &&
         !strcmp(text, "cancelled"));
  assert(json_get_string(args, "error", text, sizeof text) == 1 &&
         !strcmp(text, "cancelled"));
  teardown();
}
static void scenario_generation_learned(const char *dir) {
  char line[4096];
  const char *args;
  long long generation;
  setup(dir);
  assert(!S.history_known && "the generation starts unknown");
  assert(voice_start(10000, 0) == 0 && S.voice_log_open);
  assert(!S.history_known && "opening the turn does not learn a generation");
  /* agentd's first generation reply arrives during the turn; that is not a
   * clear, so the report must still be sent, carrying the learned value. */
  history_generation_seen(1);
  S.now = 2000;
  turn_clear("success", 0);
  jobs_tick();
  assert(read_report(line, sizeof line) &&
         "a generation learned mid-turn keeps the report");
  args = report_args(line);
  assert(json_valid_object(args, report_args_len(args)));
  assert(json_get_int64(args, "generation", &generation) == 1 &&
         generation == 1);
  teardown();
}
static void scenario_announcement(const char *dir) {
  setup(dir);
  S.turn = 3;
  S.announcement = 1;
  S.voice_open = 1;
  S.now = 2000;
  turn_clear("success", 1);
  jobs_tick();
  assert(accept(agent_listener, NULL, NULL) < 0 &&
         "an announcement reports nothing");
  assert(!S.voice_log_open);
  teardown();
}
int main(int argc, char **argv) {
  assert(argc == 2);
  setbuf(stdout, NULL);
  snprintf(agent_path, sizeof agent_path, "%s/agent.sock", argv[1]);
  assert(!setenv(LE_VOICE_TURN_AUDIO_ENV, argv[1], 1));
  make_agent_listener(agent_path);
  make_reply_listener();
  scenario_success(argv[1]);
  scenario_ha_error_code(argv[1]);
  scenario_near_miss(argv[1]);
  scenario_follow_up(argv[1]);
  scenario_wire_budget(argv[1]);
  scenario_cancelled(argv[1]);
  scenario_generation_learned(argv[1]);
  scenario_announcement(argv[1]);
  scenario_settings_poll(argv[1]);
  scenario_audio_kept(argv[1]);
  scenario_audio_off(argv[1]);
  scenario_audio_refused(argv[1]);
  scenario_audio_stale(argv[1]);
  scenario_audio_cancelled(argv[1]);
  scenario_audio_truncated(argv[1]);
  close(agent_listener);
  close(reply_listener);
  unlink(agent_path);
  printf("voice-log-ha-report: PASS\n");
  return 0;
}
