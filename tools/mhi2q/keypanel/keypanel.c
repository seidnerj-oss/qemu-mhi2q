/*
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Emulator-only DSIKeyPanel provider for the mhi2q guest (--emu-keypanel).
 *
 * On the unit, the RCC board serves DSIKeyPanel (agent 402) over PCIe; the
 * emulator does not model that link. This library stands in for the RCC
 * side: it registers DSIKeyPanel with the ESO broker (10.0.0.15:21100), as
 * tools/mhi2/rcc_peer.py does, accepts the HMI's link on 10.0.0.16:21402,
 * answers its subscription, and then turns input records read from
 * /dev/ser3 (GSBI5, the host's keypanel_input.py) into updateKey2 and
 * updateEncoder2 messages.
 *
 * Input records are text lines (see keypanel_input.py):
 *   K <keyboard> <code> <state>\n   key, state 1 pressed or 0 released
 *   E <keyboard> <code> <ticks>\n   encoder, signed ticks
 *
 * The library is loaded with LD_PRELOAD into /bin/uname (run.sh); its init
 * function never returns. It is freestanding: libc and libsocket are only
 * linked, not included. With -DKP_PARSER_TEST it builds the record parser
 * alone, with a main() for the host unit test.
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

struct kp_event {
    char kind;          /* 'K' key or 'E' encoder */
    int keyboard;
    int code;
    int value;          /* key state or encoder ticks */
};

static int parse_int(const char **p, int *out)
{
    const char *s = *p;
    int neg = 0, digits = 0;
    long v = 0;

    while (*s == ' ') {
        s++;
    }
    if (*s == '+' || *s == '-') {
        neg = *s++ == '-';
    }
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s++ - '0');
        if (v > 0x7fffffff) {
            return 0;
        }
        digits++;
    }
    if (!digits) {
        return 0;
    }
    *out = neg ? (int)-v : (int)v;
    *p = s;
    return 1;
}

/* Parse one record line (without its newline); return 1 if valid. */
static int kp_parse(const char *line, struct kp_event *ev)
{
    const char *p = line + 1;

    if (line[0] != 'K' && line[0] != 'E') {
        return 0;
    }
    ev->kind = line[0];
    if (!parse_int(&p, &ev->keyboard) || !parse_int(&p, &ev->code) ||
        !parse_int(&p, &ev->value)) {
        return 0;
    }
    while (*p == ' ' || *p == '\r') {
        p++;
    }
    if (*p) {
        return 0;
    }
    if (ev->kind == 'K' && ev->value != 0 && ev->value != 1) {
        return 0;
    }
    return 1;
}

#ifdef KP_PARSER_TEST
#include <stdio.h>
#include <string.h>

int main(void)
{
    char line[256];
    struct kp_event ev;

    while (fgets(line, sizeof(line), stdin)) {
        line[strcspn(line, "\n")] = 0;
        if (kp_parse(line, &ev)) {
            printf("%c %d %d %d\n", ev.kind, ev.keyboard, ev.code, ev.value);
        } else {
            printf("bad\n");
        }
    }
    return 0;
}
#else

/* Freestanding: no headers, so the guest's libc and libsocket calls. */
extern int socket(int, int, int);
extern int connect(int, const void *, unsigned);
extern int bind(int, const void *, unsigned);
extern int listen(int, int);
extern int accept(int, void *, void *);
extern int fork(void);
extern int open(const char *, int, ...);
extern int close(int);
extern long read(int, void *, unsigned long);
extern long write(int, const void *, unsigned long);
extern unsigned sleep(unsigned);
extern void _exit(int) __attribute__((noreturn));

#define AGENT 402
#define INPUT_DEVICE "/dev/ser3"

static const u8 AGENT_UUID[16] = {0x78, 0xa0, 0x7e, 0x56, 0x25, 0x5a, 0x43,
    0x09, 0x8b, 0xde, 0xb1, 0xe1, 0xc7, 0x3b, 0xc7, 0x1c};
static const u8 AGENT_KEY[16] = {0x29, 0x95, 0x85, 0xa3, 0x5e, 0x89, 0x58,
    0x54, 0xa7, 0x16, 0xda, 0xfd, 0x54, 0xaf, 0x2e, 0x50};
static const u8 KP_UUID[16] = {0xbe, 0xff, 0x9a, 0x63, 0xa8, 0xc2, 0x50, 0x3f,
    0x89, 0x09, 0xdd, 0x71, 0x57, 0xfd, 0xa6, 0xdc};
static const u8 KP_KEY[16] = {0x50, 0x13, 0x0e, 0x55, 0xeb, 0x52, 0x53, 0x2e,
    0xab, 0x5c, 0x62, 0x78, 0x1c, 0x7f, 0x57, 0x05};

static int fd;
static u8 out[512];
static unsigned olen;

static void say(const char *s)
{
    unsigned n = 0;

    while (s[n]) {
        n++;
    }
    write(1, s, n);
}

static void say_event(const char *tag, const struct kp_event *ev)
{
    char line[64];
    unsigned i = 0, k;
    int vals[3] = {ev->keyboard, ev->code, ev->value};

    for (k = 0; tag[k]; k++) {
        line[i++] = tag[k];
    }
    line[i++] = ev->kind;
    for (k = 0; k < 3; k++) {
        /* ARMv7-A has no divide instruction and no libgcc is linked. */
        static const unsigned pow10[] = {1000000000, 100000000, 10000000,
            1000000, 100000, 10000, 1000, 100, 10, 1};
        unsigned v = vals[k] < 0 ? -vals[k] : vals[k];
        int started = 0;

        line[i++] = ' ';
        if (vals[k] < 0) {
            line[i++] = '-';
        }
        for (unsigned p = 0; p < 10; p++) {
            char d = '0';

            while (v >= pow10[p]) {
                v -= pow10[p];
                d++;
            }
            if (d != '0' || started || p == 9) {
                line[i++] = d;
                started = 1;
            }
        }
    }
    line[i++] = '\n';
    write(1, line, i);
}

static void put8(u8 v) { out[olen++] = v; }
static void put16(u16 v) { put8(v >> 8); put8(v); }
static void put32(u32 v) { put16(v >> 16); put16(v); }
static void putn(const u8 *p, unsigned n)
{
    while (n--) {
        put8(*p++);
    }
}
static u16 get16(const u8 *p) { return p[0] << 8 | p[1]; }
static u32 get32(const u8 *p) { return (u32)get16(p) << 16 | get16(p + 2); }

static int same(const u8 *a, const u8 *b, unsigned n)
{
    while (n--) {
        if (*a++ != *b++) {
            return 0;
        }
    }
    return 1;
}

/* ESO COMM framing: a 4-byte big-endian length, then the message. */
static void begin(u8 kind) { olen = 4; put8(kind); }

static void send(void)
{
    u32 n = olen - 4;

    out[0] = n >> 24;
    out[1] = n >> 16;
    out[2] = n >> 8;
    out[3] = n;
    write(fd, out, olen);
}

static void instance(const u8 *uid, u32 handle, const u8 *key)
{
    put8(0); put8(0); put8(0); put32(16); putn(uid, 16); put32(handle);
    put8(0); put8(0); put32(16); putn(key, 16);
}

static u16 broker_stub, agent_stub = 0xffff;
static int registered;
/* rcc_peer.py answers kinds 1, 9, 4 and 7 only on the link it opened. */
static int outgoing;
static u16 kp_reply;

/*
 * Initial values for the HMI's DSIKeyPanel subscription, keyboard 1 (the
 * center-console controller). The HMI rejects one for attribute 19
 * (method 6), so that attribute gets none.
 */
static void initial(u32 attr)
{
    switch (attr) {
    case 25:
        begin(6); put16(kp_reply); put16(38);
        put32(1); put32(0); put32(0); put32(0); put32(129);
        break;
    case 26:
        begin(6); put16(kp_reply); put16(43); put32(1); put32(1); put32(129);
        break;
    case 23:
        begin(6); put16(kp_reply); put16(30);
        put32(1); put32(0); put32(0); put32(0); put32(129);
        break;
    case 20:
        begin(6); put16(kp_reply); put16(42); put32(1); put32(0); put32(1);
        put8(0); put32(0); put32(0); put32(0); put32(0); put32(0);
        put32(129);
        break;
    default:
        return;
    }
    send();
}

/* updateKey2 (method 38) or updateEncoder2 (method 30), validity 1. */
static void send_event(const struct kp_event *ev)
{
    static u32 time;

    time += 100;
    begin(6); put16(kp_reply);
    if (ev->kind == 'K') {
        put16(38); put32(ev->keyboard); put32(ev->code); put32(ev->value);
        put32(time); put32(1);
    } else {
        put16(30); put32(ev->keyboard); put32(ev->code); put32(ev->value);
        put32(0); put32(1);
    }
    send();
}

/* A child reads records from INPUT_DEVICE and sends them on this link. */
static void input_reader(void)
{
    static char buf[64], line[64];
    unsigned n = 0;
    int dev, overflow = 0;
    struct kp_event ev;

    if (fork() != 0) {
        return;
    }
    while ((dev = open(INPUT_DEVICE, 0)) < 0) {
        sleep(1);
    }
    say("KP ready: input records on " INPUT_DEVICE "\n");
    for (;;) {
        long r = read(dev, buf, sizeof(buf));

        if (r <= 0) {
            sleep(1);
            continue;
        }
        for (long i = 0; i < r; i++) {
            if (buf[i] != '\n') {
                if (n < sizeof(line) - 1) {
                    line[n++] = buf[i];
                } else {
                    overflow = 1;
                }
                continue;
            }
            line[n] = 0;
            if (!overflow && kp_parse(line, &ev)) {
                send_event(&ev);
                say_event("KP input ", &ev);
            } else {
                say("KP bad input record\n");
            }
            n = 0;
            overflow = 0;
        }
    }
}

static void register_kp(void)
{
    begin(6); put16(broker_stub); put16(2);
    instance(KP_UUID, 0, KP_KEY); put16(AGENT);
    send();
}

static void handle(const u8 *m, unsigned n)
{
    switch (m[0]) {
    case 0:
        if (n >= 6) {
            begin(1); put16(AGENT); put8(1); put16(1); send();
        }
        break;
    case 1:
        if (outgoing && n >= 4) {
            begin(2); put8(m[3]); send();
        }
        break;
    case 9:
        if (outgoing && n >= 23) {
            begin(3); put16(AGENT); put16(1); putn(m + 3, 20); send();
        }
        break;
    case 4:
        if (outgoing && n >= 5 && !broker_stub) {
            broker_stub = get16(m + 3);
            begin(7); put16(broker_stub); send();
            begin(6); put16(broker_stub); put16(0);
            instance(AGENT_UUID, AGENT, AGENT_KEY); send();
            register_kp();
        }
        break;
    case 3:
        if (n >= 21 && same(m + 5, AGENT_UUID, 16)) {
            agent_stub = 2;
            begin(4); put16(get16(m + 3)); put16(2); send();
        }
        break;
    case 7:
        if (outgoing && n >= 3 && get16(m + 1) == agent_stub && !registered) {
            registered = 1;
            register_kp();
            say("KP registered DSIKeyPanel with the broker\n");
        }
        break;
    case 6:
        /* The HMI subscribes on stub 100, method 12: u32 count, u32 ids. */
        if (!outgoing && kp_reply && n >= 10 && get16(m + 1) == 100 &&
            get16(m + 3) == 12) {
            u32 count = get32(m + 6), i;

            if (count > 64 || n != 10 + count * 4) {
                say("KP bad subscription\n");
                break;
            }
            for (i = 0; i < count; i++) {
                initial(get32(m + 10 + 4 * i));
            }
            say("KP answered the HMI subscription\n");
            input_reader();
        }
        break;
    case 12:
        if (n >= 47 && same(m + 5, KP_UUID, 16)) {
            u16 proxy = get16(m + 3), reply = get16(m + 45);

            begin(13); put16(proxy); put16(100); put16(200); send();
            begin(7); put16(reply); send();
            say("KP CONNECT: the HMI opened DSIKeyPanel\n");
            kp_reply = reply;
        }
        break;
    }
}

static void serve(void)
{
    static u8 buf[8192];
    unsigned have = 0;

    for (;;) {
        long r = read(fd, buf + have, sizeof(buf) - have);

        if (r <= 0) {
            say("KP link closed\n");
            _exit(0);
        }
        have += r;
        while (have >= 4) {
            u32 len = (u32)buf[0] << 24 | buf[1] << 16 | buf[2] << 8 | buf[3];

            if (len > sizeof(buf) - 4) {
                say("KP oversize message\n");
                _exit(1);
            }
            if (have < len + 4) {
                break;
            }
            if (len) {
                handle(buf + 4, len);
            }
            have -= 4 + len;
            for (unsigned k = 0; k < have; k++) {
                buf[k] = buf[k + 4 + len];
            }
        }
    }
}

struct sockaddr_in4 {
    u8 len, family;
    u16 port;
    u32 addr;
    u8 zero[8];
};

void kp_init(void)
{
    struct sockaddr_in4 broker = {
        16, 2, __builtin_bswap16(21100), __builtin_bswap32(0x0a00000f), {0}
    };
    struct sockaddr_in4 me = {
        16, 2, 0, __builtin_bswap32(0x0a000010), {0}
    };

    say("KP provider start\n");
    for (;;) {
        fd = socket(2, 1, 0);
        if (fd >= 0 && bind(fd, &me, sizeof(me)) == 0 &&
            connect(fd, &broker, sizeof(broker)) == 0) {
            break;
        }
        if (fd >= 0) {
            close(fd);
        }
        sleep(2);
    }
    say("KP connected to the broker at 10.0.0.15:21100\n");
    /* The HMI's comm agent dials agent 402 directly (21000 + agent id). */
    if (fork() == 0) {
        int ls = socket(2, 1, 0);

        me.port = __builtin_bswap16(21000 + AGENT);
        if (ls < 0 || bind(ls, &me, sizeof(me)) != 0 || listen(ls, 4) != 0) {
            say("KP cannot listen on 10.0.0.16:21402\n");
            _exit(1);
        }
        for (;;) {
            fd = accept(ls, 0, 0);
            if (fd < 0) {
                sleep(1);
                continue;
            }
            if (fork() == 0) {
                serve();
            }
            close(fd);
        }
    }
    /* The connecting RCC agent speaks first, with its protocol version. */
    outgoing = 1;
    begin(0); put8(5); put16(AGENT); put16(0x1234); send();
    serve();
}
#endif
