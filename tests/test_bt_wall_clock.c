/*
 * Host contract for Echo Wall Clock hosting in btd's profile layer:
 *
 *   - the owner's switch: off by default, and off means no SPP record, no
 *     RFCOMM 4 listener, no dial and nothing in the poll set;
 *   - btd dials only a known gadget, never evicts a clock that answered, and
 *     never blocks on a dial (the socket completes through the poll set);
 *   - the half-hour timeinfo goes out once per slot (now / 1800), and
 *     gadget.timeinfo is written only after a send went out;
 *   - a corrupt frame does not hide the valid frame behind it.
 *
 * Includes bt_profile.c directly, like test_bt_spp_liveness.c, so the session
 * slots can be driven with local sockets and fixed timestamps.
 */
#define _POSIX_C_SOURCE 200809L
#define LE_TIMEINFO_STATE "build/test-bt-wall-clock.timeinfo"
#include "adapter/bt_profile.c"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>

#define KNOWN_PATH "build/test-bt-wall-clock.gadgets"
#define SETTING_PATH "build/test-bt-wall-clock.setting"

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
                __FILE__, __LINE__, #expr); \
        return 1; \
    } \
} while (0)

static const uint8_t clock_address[6] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06 };
static const uint8_t phone_address[6] = { 0x11, 0x12, 0x13, 0x14, 0x15, 0x16 };

static size_t count_sub(const uint8_t *buf, size_t len, const char *s)
{
    size_t sl = strlen(s), i, n = 0;

    for (i = 0; sl && i + sl <= len; ++i)
        if (!memcmp(buf + i, s, sl))
            ++n;
    return n;
}

static ssize_t drain(int fd, uint8_t *buf, size_t max)
{
    struct pollfd pfd;
    ssize_t total = 0;

    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    while ((size_t)total < max && poll(&pfd, 1, 20) > 0 &&
           (pfd.revents & POLLIN)) {
        ssize_t n = read(fd, buf + total, max - (size_t)total);
        if (n <= 0)
            break;
        total += n;
    }
    return total;
}

static size_t discover_response(uint8_t *out, size_t max)
{
    static const char ns[] = "Alexa.Discovery";
    static const char nm[] = "Discover.Response";
    uint8_t msg[128];
    size_t ns_len = sizeof(ns) - 1, nm_len = sizeof(nm) - 1;
    size_t hdr_len = 2 + ns_len + 2 + nm_len, off = 0;

    msg[off++] = 0x0a;
    msg[off++] = (uint8_t)(2 + hdr_len);
    msg[off++] = 0x0a;
    msg[off++] = (uint8_t)hdr_len;
    msg[off++] = 0x0a;
    msg[off++] = (uint8_t)ns_len;
    memcpy(msg + off, ns, ns_len);
    off += ns_len;
    msg[off++] = 0x12;
    msg[off++] = (uint8_t)nm_len;
    memcpy(msg + off, nm, nm_len);
    off += nm_len;
    return le_agt_encode(out, max, 1, msg, off);
}

/* Records an SDP ServiceSearch for SPP (0x1101) finds. */
static int sdp_spp_records(struct le_profiles *p)
{
    static const uint8_t request[] = {
        0x02, 0x00, 0x01, 0x00, 0x08,
        0x35, 0x03, 0x19, 0x11, 0x01,
        0x00, 0x10, 0x00
    };
    uint8_t response[256];
    ssize_t n = le_profile_test_sdp_exchange(p, request, sizeof(request),
                                             response, sizeof(response));

    if (n < 9 || response[0] != 0x03)
        return -1;
    return (response[5] << 8) | response[6];
}

static int tcp_listener(struct sockaddr_in *addr)
{
    socklen_t alen = sizeof(*addr);
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0)
        return -1;
    memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)addr, sizeof(*addr)) != 0 ||
        listen(fd, 4) != 0 ||
        getsockname(fd, (struct sockaddr *)addr, &alen) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void open_session(struct le_spp_session *s, int fd, struct le_gadget *g,
                         int answered)
{
    spp_session_reset(s, fd, g);
    s->offered = 1;
    s->answered = answered;
    s->opened_at = time(NULL);
}

/* 1. Off by default; off means nothing registered and nothing dialled. */
static int test_switch(void)
{
    struct le_profiles p;
    struct le_gadget g;
    struct le_profile_sessions *sessions;
    struct pollfd pollfds[LE_PROFILE_MAX_FDS];
    int fd_map[LE_PROFILE_MAX_FDS];
    struct sockaddr_in addr;
    int listener, fds[2];

    unlink(LE_TIMEINFO_STATE);
    le_gadget_init(&g);
    CHECK(le_profile_test_init(&p, "Test") == 0);
    sessions = p.sessions;

    CHECK(!le_profile_spp_enabled(&p));
    CHECK(!le_profile_registered_spp(&p));
    CHECK(p.spp_listener == -1);
    CHECK(!sessions->records[LE_SDP_SPP_SLOT].in_use);
    CHECK(sdp_spp_records(&p) == 0);
    CHECK(le_profile_spp_connect(&p, clock_address, 0) == -1);
    CHECK(sessions->spp[0].fd == -1 && sessions->spp[1].fd == -1);
    CHECK(le_profile_poll_setup(&p, pollfds, LE_PROFILE_MAX_FDS, fd_map) == 0);
    CHECK(le_profile_spp_resync(&p) == -1);
    CHECK(!le_profile_spp_session_open(&p));
    le_profile_spp_tick(&p, 1800 * 1000000LL);
    le_profile_spp_tick(&p, 1800 * 1000001LL);
    CHECK(access(LE_TIMEINFO_STATE, F_OK) != 0);

    /* On: the record and the listener appear. */
    listener = tcp_listener(&addr);
    CHECK(listener >= 0);
    CHECK(spp_apply_enable(&p, &g, listener) == 0);
    CHECK(le_profile_spp_enabled(&p));
    CHECK(le_profile_registered_spp(&p));
    CHECK(sdp_spp_records(&p) == 1);
    CHECK(le_profile_poll_setup(&p, pollfds, LE_PROFILE_MAX_FDS, fd_map) == 1);
    CHECK(fd_map[0] == 4);

    /* Off again: an open session closes, the record and listener go. */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    open_session(&sessions->spp[0], fds[0], &g, 1);
    CHECK(le_profile_spp_connected(&p));
    CHECK(le_profile_spp_enable(&p, NULL) == 0);
    CHECK(sessions->spp[0].fd == -1);
    CHECK(!le_profile_spp_enabled(&p) && !le_profile_registered_spp(&p));
    CHECK(p.spp_listener == -1);
    CHECK(sdp_spp_records(&p) == 0);
    CHECK(le_profile_poll_setup(&p, pollfds, LE_PROFILE_MAX_FDS, fd_map) == 0);
    close(fds[1]);

    /* The stored switch: missing means off; it round-trips. */
    unlink(SETTING_PATH);
    CHECK(le_gadget_setting_load(SETTING_PATH) == 0);
    CHECK(le_gadget_setting_save(SETTING_PATH, 1) == 0);
    CHECK(le_gadget_setting_load(SETTING_PATH) == 1);
    CHECK(le_gadget_setting_save(SETTING_PATH, 0) == 0);
    CHECK(le_gadget_setting_load(SETTING_PATH) == 0);
    unlink(SETTING_PATH);
    le_profile_test_cleanup(&p);
    return 0;
}

/* 2. Only known gadgets are dialled. */
static int test_known_gadget_only(void)
{
    struct le_gadget_known known, loaded;

    memset(&known, 0, sizeof(known));
    CHECK(!le_gadget_should_dial(&known, phone_address, 1, "Pixel 7"));
    CHECK(!le_gadget_should_dial(&known, phone_address, 1, NULL));
    CHECK(!le_gadget_should_dial(&known, phone_address, 1, "Unknown device"));
    /* A clock's name alone is not enough while it is not bonded. */
    CHECK(!le_gadget_should_dial(&known, clock_address, 0, "EchoWallClk10U"));
    CHECK(le_gadget_should_dial(&known, clock_address, 1, "EchoWallClk10U"));
    CHECK(le_gadget_should_dial(&known, clock_address, 1, "EWCMickeyMouse05B"));

    /* Answered Discover once: dialled whatever its stored name. */
    CHECK(le_gadget_known_add(&known, clock_address) == 1);
    CHECK(le_gadget_known_add(&known, clock_address) == 0);
    CHECK(le_gadget_should_dial(&known, clock_address, 0, NULL));
    CHECK(!le_gadget_should_dial(&known, phone_address, 1, "Pixel 7"));

    unlink(KNOWN_PATH);
    CHECK(le_gadget_known_save(&known, KNOWN_PATH) == 0);
    le_gadget_known_load(&loaded, KNOWN_PATH);
    CHECK(loaded.count == 1 && le_gadget_known_has(&loaded, clock_address));
    CHECK(le_gadget_known_remove(&loaded, clock_address) == 1);
    CHECK(!le_gadget_should_dial(&loaded, clock_address, 0, NULL));

    /* Bounded: the oldest makes room. */
    {
        uint8_t a[6] = { 0 };
        int i;

        memset(&known, 0, sizeof(known));
        for (i = 0; i < LE_GADGET_KNOWN_MAX + 2; ++i) {
            a[0] = (uint8_t)(i + 1);
            (void)le_gadget_known_add(&known, a);
        }
        CHECK(known.count == LE_GADGET_KNOWN_MAX);
        a[0] = 1;
        CHECK(!le_gadget_known_has(&known, a));
        a[0] = (uint8_t)(LE_GADGET_KNOWN_MAX + 2);
        CHECK(le_gadget_known_has(&known, a));
    }
    unlink(KNOWN_PATH);
    return 0;
}

static uint8_t answered_address[6];
static int answered_calls;

static void on_answered(void *context, const uint8_t *address)
{
    (void)context;
    memcpy(answered_address, address, 6);
    ++answered_calls;
}

/*
 * 3. The dial never blocks and never evicts a clock that answered: a dial in
 *    progress waits for POLLOUT in the poll set, completes there, and a dial
 *    that never completes is dropped by the tick.
 */
static int test_nonblocking_dial(void)
{
    struct le_profiles p;
    struct le_gadget g;
    struct le_profile_sessions *sessions;
    struct pollfd pollfds[LE_PROFILE_MAX_FDS];
    int fd_map[LE_PROFILE_MAX_FDS];
    struct sockaddr_in addr;
    int listener, dial, peer, old[2], count, i;
    uint8_t wire[2048];
    ssize_t n;
    time_t base = 1700100000;

    unlink(LE_TIMEINFO_STATE);
    le_gadget_init(&g);
    CHECK(le_profile_test_init(&p, "Test") == 0);
    CHECK(spp_apply_enable(&p, &g, -1) == 0);
    sessions = p.sessions;

    /* A clock that answered, in slot 0. */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, old) == 0);
    open_session(&sessions->spp[0], old[0], &g, 1);
    sessions->spp[0].has_address = 1;
    memcpy(sessions->spp[0].address, clock_address, 6);

    /* The same clock connecting again is not dialled a second time. */
    CHECK(le_profile_spp_connect(&p, clock_address, 0) == 0);
    CHECK(sessions->spp[0].fd == old[0] && sessions->spp[1].fd == -1);

    /* A dial in progress (loopback TCP stands in for RFCOMM) in slot 1. */
    listener = tcp_listener(&addr);
    CHECK(listener >= 0);
    dial = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(dial >= 0);
    CHECK(connect(dial, (struct sockaddr *)&addr, sizeof(addr)) == 0 ||
          errno == EINPROGRESS);
    spp_session_reset(&sessions->spp[1], dial, &g);
    sessions->spp[1].connecting = 1;
    sessions->spp[1].connect_started = base;
    sessions->spp[1].has_address = 1;
    memcpy(sessions->spp[1].address, phone_address, 6);

    count = le_profile_poll_setup(&p, pollfds, LE_PROFILE_MAX_FDS, fd_map);
    CHECK(count == 2);
    for (i = 0; i < count; ++i)
        if (pollfds[i].fd == dial)
            break;
    CHECK(i < count && pollfds[i].events == POLLOUT);
    CHECK(poll(pollfds, (nfds_t)count, 500) >= 1);
    le_profile_poll_events(&p, pollfds, fd_map, count);
    CHECK(sessions->spp[1].fd == dial);
    CHECK(!sessions->spp[1].connecting && sessions->spp[1].offered);
    CHECK(sessions->spp[0].fd == old[0]);          /* the clock is kept */
    peer = accept(listener, NULL, NULL);
    CHECK(peer >= 0);
    n = drain(peer, wire, sizeof(wire));
    CHECK(n > 0 && count_sub(wire, (size_t)n, "Alexa.Discovery") == 1);
    CHECK(count_sub(wire, (size_t)n, "ClearIndicator") == 1);

    /* Both slots have answered: a third gadget is refused, both are kept. */
    sessions->spp[1].answered = 1;
    CHECK(le_profile_spp_connect(&p, (const uint8_t *)"\x21\x22\x23\x24\x25\x26", 0) == -1);
    CHECK(sessions->spp[0].fd == old[0] && sessions->spp[1].fd == dial);
    {
        int incoming = socket(AF_INET, SOCK_STREAM, 0);

        p.spp_listener = listener;
        CHECK(incoming >= 0);
        CHECK(connect(incoming, (struct sockaddr *)&addr, sizeof(addr)) == 0);
        count = le_profile_poll_setup(&p, pollfds, LE_PROFILE_MAX_FDS, fd_map);
        CHECK(poll(pollfds, (nfds_t)count, 500) >= 1);
        le_profile_poll_events(&p, pollfds, fd_map, count);
        CHECK(sessions->spp[0].fd == old[0] && sessions->spp[1].fd == dial);
        CHECK(read(incoming, wire, sizeof(wire)) == 0);     /* refused */
        close(incoming);
        p.spp_listener = -1;
    }

    /* A dial that never completes is dropped at 15 s, not before. */
    spp_close_session(&sessions->spp[1], NULL);
    close(peer);
    dial = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(dial >= 0);
    spp_session_reset(&sessions->spp[1], dial, &g);
    sessions->spp[1].connecting = 1;
    sessions->spp[1].connect_started = base;
    le_profile_spp_tick(&p, base + LE_GADGET_CONNECT_TIMEOUT_SECONDS - 1);
    CHECK(sessions->spp[1].fd == dial);
    le_profile_spp_tick(&p, base + LE_GADGET_CONNECT_TIMEOUT_SECONDS);
    CHECK(sessions->spp[1].fd == -1);
    CHECK(sessions->spp[0].fd == old[0]);

    /*
     * A corrupt frame (bad checksum) ahead of a valid Discover.Response must
     * not hide it; the answer reports the gadget's address to btd.
     */
    sessions->spp[0].answered = 0;
    p.gadget_answered = on_answered;
    answered_calls = 0;
    {
        uint8_t frame[LE_AGT_FRAME_MAX], bad[LE_AGT_FRAME_MAX];
        size_t flen = discover_response(frame, sizeof(frame));

        CHECK(flen > 8);
        memcpy(bad, frame, flen);
        bad[flen - 2] ^= 0x01;           /* checksum low byte */
        CHECK(write(old[1], bad, flen) == (ssize_t)flen);
        CHECK(write(old[1], frame, flen) == (ssize_t)flen);
    }
    pollfds[0].fd = old[0];
    pollfds[0].events = POLLIN;
    pollfds[0].revents = POLLIN;
    fd_map[0] = 50;
    le_profile_poll_events(&p, pollfds, fd_map, 1);
    CHECK(sessions->spp[0].answered == 1);
    CHECK(answered_calls == 1 && !memcmp(answered_address, clock_address, 6));

    close(old[1]);
    close(listener);
    le_profile_test_cleanup(&p);
    unlink(LE_TIMEINFO_STATE);
    return 0;
}

static int state_epoch(long long *epoch)
{
    FILE *file = fopen(LE_TIMEINFO_STATE, "r");
    int ok;

    if (!file)
        return -1;
    ok = fscanf(file, "%lld", epoch) == 1;
    fclose(file);
    return ok ? 0 : -1;
}

/* 4. timeinfo once per half-hour slot; /data written only after a send. */
static int test_half_hour_refresh(void)
{
    struct le_profiles p;
    struct le_gadget g;
    struct le_profile_sessions *sessions;
    int fds[2];
    uint8_t wire[16384];
    ssize_t n;
    long long epoch = 0;
    time_t slot0 = (time_t)1800 * 944500;   /* a slot boundary */
    time_t t;

    unlink(LE_TIMEINFO_STATE);
    last_timeinfo_epoch = 0;
    le_gadget_init(&g);
    CHECK(le_profile_test_init(&p, "Test") == 0);
    CHECK(spp_apply_enable(&p, &g, -1) == 0);
    sessions = p.sessions;

    /* No session: a boundary passes, nothing is sent or written. */
    le_profile_spp_tick(&p, slot0 - 1);
    le_profile_spp_tick(&p, slot0 + 1);
    CHECK(access(LE_TIMEINFO_STATE, F_OK) != 0);

    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    open_session(&sessions->spp[0], fds[0], &g, 1);
    sessions->timeinfo_slot = 0;

    /* Connected mid-slot: the first pass only records the slot. */
    le_profile_spp_tick(&p, slot0 + 1800 - 60);
    CHECK(access(LE_TIMEINFO_STATE, F_OK) != 0);

    /* Twice a second through the whole :00 minute and a bit more. */
    for (t = slot0 + 1800 - 59; t < slot0 + 1800 + 180; ++t) {
        le_profile_spp_tick(&p, t);
        le_profile_spp_tick(&p, t);
    }
    n = drain(fds[1], wire, sizeof(wire));
    CHECK(n > 0 && count_sub(wire, (size_t)n, "timeinfo") == 1);
    CHECK(state_epoch(&epoch) == 0 && epoch == (long long)(slot0 + 1800));

    /* Nothing more for the rest of the slot; the next slot sends again. */
    for (t = slot0 + 1800 + 180; t < slot0 + 3600; t += 7)
        le_profile_spp_tick(&p, t);
    n = drain(fds[1], wire, sizeof(wire));
    CHECK(n <= 0 || count_sub(wire, (size_t)n, "timeinfo") == 0);
    le_profile_spp_tick(&p, slot0 + 3600);
    le_profile_spp_tick(&p, slot0 + 3600);
    n = drain(fds[1], wire, sizeof(wire));
    CHECK(n > 0 && count_sub(wire, (size_t)n, "timeinfo") == 1);
    CHECK(state_epoch(&epoch) == 0 && epoch == (long long)(slot0 + 3600));

    /* The send fails (peer gone): the stored copy is not rewritten. */
    close(fds[1]);
    le_profile_spp_tick(&p, slot0 + 5400);
    CHECK(sessions->spp[0].fd == -1);
    CHECK(state_epoch(&epoch) == 0 && epoch == (long long)(slot0 + 3600));

    /* Resync: a connected clock gets the time now, and it is stored. */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    open_session(&sessions->spp[0], fds[0], &g, 1);
    CHECK(le_profile_spp_resync(&p) == 0);
    n = drain(fds[1], wire, sizeof(wire));
    CHECK(n > 0 && count_sub(wire, (size_t)n, "timeinfo") == 1);
    CHECK(state_epoch(&epoch) == 0 && epoch >= (long long)time(NULL) - 5);
    close(fds[1]);

    le_profile_test_cleanup(&p);
    unlink(LE_TIMEINFO_STATE);
    return 0;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    if (test_switch() || test_known_gadget_only() || test_nonblocking_dial() ||
        test_half_hour_refresh())
        return 1;
    printf("bt wall clock switch, dial and refresh contract: ok\n");
    return 0;
}
