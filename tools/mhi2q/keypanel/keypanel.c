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
 * It also serves DSIPowerManagement, which reports the ignition as on: the
 * HMI disables menu entries that need clamp 15 until a provider says so.
 * More services can be linked in; see keypanel.h.
 *
 * Input records are text lines (see keypanel_input.py):
 *   K <keyboard> <code> <state>\n   key, state 1 pressed or 0 released
 *   E <keyboard> <code> <ticks>\n   encoder, signed ticks
 * Other records go to the linked-in services.
 *
 * The library is loaded with LD_PRELOAD into /bin/uname (run.sh); its init
 * function never returns. It is freestanding: libc and libsocket are only
 * linked, not included. With -DKP_HOST_TEST it builds without the sockets,
 * with a main() that takes messages and records from the host unit test.
 */
#include "keypanel.h"

struct kp_event {
    char kind;          /* 'K' key or 'E' encoder */
    int keyboard;
    int code;
    int value;          /* key state or encoder ticks */
};

int kp_parse_int(const char **p, int *out)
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
    if (!kp_parse_int(&p, &ev->keyboard) || !kp_parse_int(&p, &ev->code) ||
        !kp_parse_int(&p, &ev->value)) {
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

#ifdef KP_HOST_TEST
#include <stdio.h>
#include <string.h>
#else
/* Freestanding: no headers, so the guest's libc and libsocket calls. */
extern int socket(int, int, int);
extern int connect(int, const void *, unsigned);
extern int bind(int, const void *, unsigned);
extern int listen(int, int);
extern int accept(int, void *, void *);
extern int select(int, void *, void *, void *, void *);
extern int fork(void);
extern int open(const char *, int, ...);
extern int close(int);
extern long read(int, void *, unsigned long);
extern long write(int, const void *, unsigned long);
extern unsigned sleep(unsigned);
extern void _exit(int) __attribute__((noreturn));

static int fd;                  /* the link this process serves */
#endif

#define AGENT 402
#define INPUT_DEVICE "/dev/ser3"

static const u8 AGENT_UUID[16] = {0x78, 0xa0, 0x7e, 0x56, 0x25, 0x5a, 0x43,
    0x09, 0x8b, 0xde, 0xb1, 0xe1, 0xc7, 0x3b, 0xc7, 0x1c};
static const u8 AGENT_KEY[16] = {0x29, 0x95, 0x85, 0xa3, 0x5e, 0x89, 0x58,
    0x54, 0xa7, 0x16, 0xda, 0xfd, 0x54, 0xaf, 0x2e, 0x50};

static u8 out[1024];
static unsigned olen;
static char text[256];
static unsigned tlen;

/* One write() per line, so lines of several processes do not mix. */
void kp_say(const char *s)
{
    for (; *s; s++) {
        text[tlen++] = *s;
        if (*s == '\n' || tlen == sizeof(text)) {
#ifdef KP_HOST_TEST
            fwrite(text, 1, tlen, stdout);
#else
            write(1, text, tlen);
#endif
            tlen = 0;
        }
    }
}

void kp_say_int(int value)
{
    /* ARMv7-A has no divide instruction and no libgcc is linked. */
    static const unsigned pow10[] = {1000000000, 100000000, 10000000,
        1000000, 100000, 10000, 1000, 100, 10, 1};
    unsigned v = value < 0 ? -(unsigned)value : (unsigned)value;
    int started = 0;

    if (value < 0) {
        kp_say("-");
    }
    for (unsigned p = 0; p < 10; p++) {
        char d[2] = {'0', 0};

        while (v >= pow10[p]) {
            v -= pow10[p];
            d[0]++;
        }
        if (d[0] != '0' || started || p == 9) {
            kp_say(d);
            started = 1;
        }
    }
}

void kp_put8(u8 v)
{
    if (olen < sizeof(out)) {
        out[olen++] = v;
    }
}
static void put16(u16 v) { kp_put8(v >> 8); kp_put8(v); }
void kp_put32(u32 v) { put16(v >> 16); put16(v); }
static void putn(const u8 *p, unsigned n)
{
    while (n--) {
        kp_put8(*p++);
    }
}
static u16 get16(const u8 *p) { return p[0] << 8 | p[1]; }
u32 kp_get32(const u8 *p) { return (u32)get16(p) << 16 | get16(p + 2); }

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
static void begin(u8 kind) { olen = 4; kp_put8(kind); }

void kp_begin(u16 reply, unsigned method)
{
    begin(6); put16(reply); put16(method);
}

void kp_send(void)
{
    u32 n = olen - 4;

    out[0] = n >> 24;
    out[1] = n >> 16;
    out[2] = n >> 8;
    out[3] = n;
#ifdef KP_HOST_TEST
    printf("send ");
    for (unsigned i = 4; i < olen; i++) {
        printf("%02x", out[i]);
    }
    printf("\n");
#else
    write(fd, out, olen);
#endif
}

static void instance(const u8 *uid, u32 handle, const u8 *key)
{
    kp_put8(0); kp_put8(0); kp_put8(0); kp_put32(16); putn(uid, 16);
    kp_put32(handle);
    kp_put8(0); kp_put8(0); kp_put32(16); putn(key, 16);
}

static u16 broker_stub, agent_stub = 0xffff;
static int registered;
static int want_input;          /* this link reads the input device */
/* rcc_peer.py answers kinds 1, 9, 4 and 7 only on the link it opened. */
static int outgoing;

/*
 * Initial values for the HMI's DSIKeyPanel subscription, keyboard 1 (the
 * center-console controller). The HMI rejects one for attribute 19
 * (method 6), so that attribute gets none.
 */
static void kp_initial(u16 reply, u32 attr)
{
    switch (attr) {
    case 25:
        kp_begin(reply, 38);
        kp_put32(1); kp_put32(0); kp_put32(0); kp_put32(0); kp_put32(129);
        break;
    case 26:
        kp_begin(reply, 43); kp_put32(1); kp_put32(1); kp_put32(129);
        break;
    case 23:
        kp_begin(reply, 30);
        kp_put32(1); kp_put32(0); kp_put32(0); kp_put32(0); kp_put32(129);
        break;
    case 20:
        kp_begin(reply, 42); kp_put32(1); kp_put32(0); kp_put32(1);
        kp_put8(0); kp_put32(0); kp_put32(0); kp_put32(0); kp_put32(0);
        kp_put32(0); kp_put32(129);
        break;
    default:
        return;
    }
    kp_send();
}

/* updateKey2 (method 38) or updateEncoder2 (method 30), validity 1. */
static void send_event(u16 reply, const struct kp_event *ev)
{
    static u32 time;

    time += 100;
    kp_begin(reply, ev->kind == 'K' ? 38 : 30);
    if (ev->kind == 'K') {
        kp_put32(ev->keyboard); kp_put32(ev->code); kp_put32(ev->value);
        kp_put32(time); kp_put32(1);
    } else {
        kp_put32(ev->keyboard); kp_put32(ev->code); kp_put32(ev->value);
        kp_put32(0); kp_put32(1);
    }
    kp_send();
}

/* The HMI subscribes with method 12: null flag, u32 count, u32 ids. */
static void kp_call(u16 reply, unsigned method, const u8 *args, unsigned len)
{
    u32 count;

    if (method != 12 || len < 5) {
        return;
    }
    count = kp_get32(args + 1);
    if (count > 64 || len != 5 + count * 4) {
        kp_say("KP bad subscription\n");
        return;
    }
    for (u32 i = 0; i < count; i++) {
        kp_initial(reply, kp_get32(args + 5 + 4 * i));
    }
    kp_say("KP answered the HMI subscription\n");
    want_input = 1;
}

static int kp_record(u16 reply, const char *line)
{
    struct kp_event ev;
    char kind[2] = {line[0], 0};

    if (!kp_parse(line, &ev)) {
        return 0;
    }
    send_event(reply, &ev);
    kp_say("KP input ");
    kp_say(kind);
    kp_say(" ");
    kp_say_int(ev.keyboard);
    kp_say(" ");
    kp_say_int(ev.code);
    kp_say(" ");
    kp_say_int(ev.value);
    kp_say("\n");
    return 1;
}

static const struct kp_service kp_service = {
    "DSIKeyPanel",
    {0xbe, 0xff, 0x9a, 0x63, 0xa8, 0xc2, 0x50, 0x3f,
     0x89, 0x09, 0xdd, 0x71, 0x57, 0xfd, 0xa6, 0xdc},
    {0x50, 0x13, 0x0e, 0x55, 0xeb, 0x52, 0x53, 0x2e,
     0xab, 0x5c, 0x62, 0x78, 0x1c, 0x7f, 0x57, 0x05},
    kp_call, kp_record,
};

/*
 * DSIPowerManagement: a subscription to all attributes, a list or one, and
 * the clamp signal {null flag, clamp S, clamp 15, clamp X, clamp 50}.
 */
#define PM_SET_NOTIFICATION_ALL 9
#define PM_SET_NOTIFICATION_LIST 10
#define PM_SET_NOTIFICATION_ONE 11
#define PM_UPDATE_CLAMP_SIGNAL 16
#define PM_ATTR_CLAMP_SIGNAL 4

static void pm_call(u16 reply, unsigned method, const u8 *args, unsigned len)
{
    int clamp = method == PM_SET_NOTIFICATION_ALL;

    if (method == PM_SET_NOTIFICATION_LIST && len >= 5 && !args[0]) {
        u32 count = kp_get32(args + 1);

        for (u32 i = 0; i < count && 5 + 4 * i + 4 <= len; i++) {
            clamp |= kp_get32(args + 5 + 4 * i) == PM_ATTR_CLAMP_SIGNAL;
        }
    } else if (method == PM_SET_NOTIFICATION_ONE && len == 4) {
        clamp = kp_get32(args) == PM_ATTR_CLAMP_SIGNAL;
    }
    if (clamp) {
        kp_begin(reply, PM_UPDATE_CLAMP_SIGNAL);
        kp_put8(0); kp_put8(1); kp_put8(1); kp_put8(1); kp_put8(0);
        kp_put32(129);
        kp_send();
        kp_say("KP sent clamp 15 on\n");
    }
}

static const struct kp_service pm_service = {
    "DSIPowerManagement",
    {0x61, 0xe1, 0xc5, 0xfa, 0x94, 0xae, 0x55, 0x8d,
     0xaf, 0xb5, 0x94, 0x5b, 0xc7, 0x17, 0x81, 0xda},
    {0x9e, 0x7a, 0x46, 0xa4, 0x59, 0x4a, 0x54, 0x9f,
     0xa3, 0xef, 0x11, 0xea, 0x5b, 0x21, 0x99, 0xfe},
    pm_call, 0,
};

__attribute__((weak)) const struct kp_service *const kp_extra_services[] = {
    0
};

#define SERVICES 16             /* most services served, extra ones included */
#define FIRST_STUB 100          /* our stub of service i is FIRST_STUB + i */

static u16 replies[SERVICES];   /* the HMI's reply stubs on this link */

static const struct kp_service *service(unsigned i)
{
    if (i >= SERVICES) {
        return 0;
    }
    return i == 0 ? &kp_service : i == 1 ? &pm_service
                                         : kp_extra_services[i - 2];
}

static void register_services(void)
{
    const struct kp_service *s;

    for (unsigned i = 0; (s = service(i)); i++) {
        begin(6); put16(broker_stub); put16(2);
        instance(s->uuid, 0, s->key); put16(AGENT);
        kp_send();
    }
}

static void input_record(const char *line)
{
    const struct kp_service *s;

    for (unsigned i = 0; (s = service(i)); i++) {
        if (replies[i] && s->record && s->record(replies[i], line)) {
            return;
        }
    }
    kp_say("KP bad input record\n");
}

static void handle(const u8 *m, unsigned n)
{
    switch (m[0]) {
    case 0:
        if (n >= 6) {
            begin(1); put16(AGENT); kp_put8(1); put16(1); kp_send();
        }
        break;
    case 1:
        if (outgoing && n >= 4) {
            begin(2); kp_put8(m[3]); kp_send();
        }
        break;
    case 9:
        if (outgoing && n >= 23) {
            begin(3); put16(AGENT); put16(1); putn(m + 3, 20); kp_send();
        }
        break;
    case 4:
        if (outgoing && n >= 5 && !broker_stub) {
            broker_stub = get16(m + 3);
            begin(7); put16(broker_stub); kp_send();
            begin(6); put16(broker_stub); put16(0);
            instance(AGENT_UUID, AGENT, AGENT_KEY); kp_send();
            register_services();
        }
        break;
    case 3:
        if (n >= 21 && same(m + 5, AGENT_UUID, 16)) {
            agent_stub = 2;
            begin(4); put16(get16(m + 3)); put16(2); kp_send();
        }
        break;
    case 7:
        if (outgoing && n >= 3 && get16(m + 1) == agent_stub && !registered) {
            registered = 1;
            register_services();
            for (unsigned i = 0; service(i); i++) {
                kp_say("KP registered ");
                kp_say(service(i)->name);
                kp_say(" with the broker\n");
            }
        }
        break;
    case 6:
        if (!outgoing && n >= 5) {
            unsigned i = get16(m + 1) - FIRST_STUB;

            if (i < SERVICES && replies[i]) {
                service(i)->call(replies[i], get16(m + 3), m + 5, n - 5);
            }
        }
        break;
    case 12:
        for (unsigned i = 0; n >= 47 && service(i); i++) {
            if (same(m + 5, service(i)->uuid, 16)) {
                begin(13); put16(get16(m + 3)); put16(FIRST_STUB + i);
                put16(200 + i); kp_send();
                replies[i] = get16(m + 45);
                begin(7); put16(replies[i]); kp_send();
                kp_say("KP CONNECT: the HMI opened ");
                kp_say(service(i)->name);
                kp_say("\n");
                break;
            }
        }
        break;
    }
}

#ifdef KP_HOST_TEST
/*
 * "msg <hex>" is a message from the broker or the HMI, without its length;
 * "dialed" makes this the link that we opened to the broker; any other line
 * is an input record. Messages to send print as "send <hex>".
 */
int main(void)
{
    char line[4096];

    while (fgets(line, sizeof(line), stdin)) {
        line[strcspn(line, "\n")] = 0;
        if (!strncmp(line, "msg ", 4)) {
            u8 m[2048];
            unsigned n = 0, byte;

            for (const char *p = line + 4; sscanf(p, "%2x", &byte) == 1;
                 p += 2) {
                m[n++] = byte;
            }
            handle(m, n);
        } else if (!strcmp(line, "dialed")) {
            outgoing = 1;
        } else {
            input_record(line);
        }
    }
    return 0;
}
#else

static int dev = -1;            /* the input device */

/* Read records from the input device, one per line. */
static void input_ready(void)
{
    static char buf[64], line[64];
    static unsigned n;
    static int overflow;
    long r = read(dev, buf, sizeof(buf));

    if (r <= 0) {
        sleep(1);
        return;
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
        if (overflow) {
            kp_say("KP bad input record\n");
        } else {
            input_record(line);
        }
        n = 0;
        overflow = 0;
    }
}

static void link_ready(void)
{
    static u8 buf[8192];
    static unsigned have;
    long r = read(fd, buf + have, sizeof(buf) - have);

    if (r <= 0) {
        kp_say("KP link closed\n");
        _exit(0);
    }
    have += r;
    while (have >= 4) {
        u32 len = kp_get32(buf);

        if (len > sizeof(buf) - 4) {
            kp_say("KP oversize message\n");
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

/*
 * Serve one link. The link that answered the key panel subscription also
 * reads the input device, in the same process, so a record reaches every
 * service opened on it.
 */
static void serve(void)
{
    for (;;) {
        u32 set[32];                    /* fd_set: bit n of word n / 32 */
        int tv[4] = {1, 0, 0, 0};       /* 1 s with 32 or 64-bit time_t */
        int top = fd;

        /* Not an initializer: that would call a compiler support function. */
        for (int i = 0; i < 32; i++) {
            set[i] = 0;
        }
        if (want_input && dev < 0) {
            dev = open(INPUT_DEVICE, 0);
            if (dev >= 0) {
                kp_say("KP ready: input records on " INPUT_DEVICE "\n");
            }
        }
        set[fd >> 5] |= 1u << (fd & 31);
        if (dev >= 0) {
            set[dev >> 5] |= 1u << (dev & 31);
            top = dev > fd ? dev : fd;
        }
        if (select(top + 1, set, 0, 0, tv) <= 0) {
            continue;
        }
        if (dev >= 0 && set[dev >> 5] >> (dev & 31) & 1) {
            input_ready();
        }
        if (set[fd >> 5] >> (fd & 31) & 1) {
            link_ready();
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

    kp_say("KP provider start\n");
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
    kp_say("KP connected to the broker at 10.0.0.15:21100\n");
    /* The HMI's comm agent dials agent 402 directly (21000 + agent id). */
    if (fork() == 0) {
        int ls = socket(2, 1, 0);

        me.port = __builtin_bswap16(21000 + AGENT);
        if (ls < 0 || bind(ls, &me, sizeof(me)) != 0 || listen(ls, 4) != 0) {
            kp_say("KP cannot listen on 10.0.0.16:21402\n");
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
    begin(0); kp_put8(5); put16(AGENT); put16(0x1234); kp_send();
    serve();
}
#endif
