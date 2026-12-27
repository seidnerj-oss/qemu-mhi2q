/*
 * Stand-in for the cockpit's libnvspislave.so (emulation only).
 *
 * On the board the Tegra talks to the cluster's microcontroller over an SPI
 * link on which the Tegra is the slave. Nothing drives that link in QEMU, so
 * the firmware would wait forever for the cluster's state. This library
 * keeps the driver's API and plays the microcontroller in software.
 *
 * Every 50 ms it delivers one 128-byte frame and acknowledges what the guest
 * sent. A frame is: the number of record bytes, the records, 0xff fill, and
 * the inverted 8-bit sum of the first 127 bytes. A record is
 *   length | channel | id, bit 7 set on the last fragment | data
 *
 * After the guest's first status record it asks for the application mode,
 * and once the guest confirms it sends signals as a running car would:
 * ignition on, speed and engine speed, fuel, temperatures, odometer, clock,
 * gear and lamps. A signal message is
 *   ba be | length << 2 (16) | signal id << 4 (16) | CRC-8 | value | status 0
 * with the CRC (polynomial 0x1d, initial value 0) over value and status.
 *
 * By default the speed sweeps 0-120-0 km/h over 48 s. With
 * -DLINK_MOTION_STEPS it follows a fixed schedule instead (motion below) and
 * logs each step on the console, so a frame can be checked against known
 * values.
 *
 * -DLINK_NO_TACHO_RANGE_LAMPS leaves out the tachometer range and the lamps,
 * so that an extra source (link.h) can send its own.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stddef.h>
#include "link.h"

#define FRAME_BYTES 128
#define FRAME_US 50000
#define FRAMES_PER_SECOND 20
#define ACK 0xd0

#define ERR_NOT_INITIALIZED 6
#define ERR_ARGUMENT 1

#define CHANNEL_MANAGER 0x07
#define ID_STATUS 0x01
#define ID_MODE_REQUEST 0x03
#define ID_MODE_RESPONSE 0x04
#define CHANNEL_SIGNALS 0x11
#define ID_SIGNALS 0x00
#define LAST_FRAGMENT 0x80

/* Send the mode request again if it is not answered within 2 s. */
#define MODE_RETRY_FRAMES 40

#define SIGNAL_ENGINE_SPEED 0x003
#define SIGNAL_TACHO_RANGE 0x004
#define SIGNAL_OUTSIDE_TEMP 0x007
#define SIGNAL_COOLANT_TEMP 0x008
#define SIGNAL_ODOMETER 0x015
#define SIGNAL_LAMPS 0x01b
#define SIGNAL_SPEED 0x021
#define SIGNAL_GEAR 0x023
#define SIGNAL_CLAMP_15 0x079
#define SIGNAL_CLAMP_S 0x07a
#define SIGNAL_CLAMP_15_TIMEOUT 0x07b
#define SIGNAL_BLINK 0x0e2
#define SIGNAL_FUEL 0x16e
#define SIGNAL_DATE_TIME 0x1e5
#define SIGNAL_CLUSTER_FAULT 0x2a6
#define SIGNAL_WHEEL_SPEED 0x7d9

#define GEAR_P 1
#define GEAR_R 2
#define GEAR_N 3
#define GEAR_D 4

#ifdef LINK_HOST_TEST
#include <unistd.h>
#else
int usleep(unsigned int usec);
long write(int fd, const void *buf, size_t n);
#endif

static enum {
    WAIT_STATUS,
    SEND_MODE,
    WAIT_MODE,
    RUNNING,
} state;
static int initialized;
static unsigned frame_no;
static unsigned mode_sent;      /* frame of the last mode request */
static unsigned running_since;

static void say(const char *s)
{
    size_t n = 0;

    while (s[n]) {
        n++;
    }
    write(2, s, n);
}

#ifndef LINK_HOST_TEST              /* the test defines them */
__attribute__((weak)) void link_extra_records(uint8_t *frame, int t)
{
    (void)frame;
    (void)t;
}

__attribute__((weak)) void link_on_record(uint8_t channel, uint8_t id,
                                          int last, const uint8_t *data,
                                          unsigned len)
{
    (void)channel;
    (void)id;
    (void)last;
    (void)data;
    (void)len;
}
#endif

/*
 * Unused bytes are 0xff, as on an idle bus; zeros would read as empty
 * records.
 */
static void frame_clear(uint8_t *f)
{
    f[0] = 0;
    for (int i = 1; i < FRAME_BYTES; i++) {
        f[i] = 0xff;
    }
}

static void frame_seal(uint8_t *f)
{
    unsigned sum = 0;

    for (int i = 0; i < FRAME_BYTES - 1; i++) {
        sum += f[i];
    }
    f[FRAME_BYTES - 1] = (uint8_t)~sum;
}

unsigned link_room(const uint8_t *f)
{
    unsigned used = 1 + f[0] + 3;

    return used < FRAME_BYTES - 1 ? FRAME_BYTES - 1 - used : 0;
}

int link_add(uint8_t *f, uint8_t channel, uint8_t id, int last,
             const uint8_t *data, unsigned len)
{
    unsigned at = 1 + f[0];

    if (at + 3 + len > FRAME_BYTES - 1) {
        return 0;
    }
    f[at] = (uint8_t)len;
    f[at + 1] = channel;
    f[at + 2] = last ? id | LAST_FRAGMENT : id;
    for (unsigned i = 0; i < len; i++) {
        f[at + 3 + i] = data[i];
    }
    f[0] = (uint8_t)(f[0] + 3 + len);
    return 1;
}

static uint8_t crc8(const uint8_t *p, unsigned n)
{
    uint8_t crc = 0;

    for (unsigned i = 0; i < n; i++) {
        crc ^= p[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (uint8_t)(crc & 0x80 ? crc << 1 ^ 0x1d : crc << 1);
        }
    }
    return crc;
}

int link_signal(uint8_t *f, unsigned signal, const uint8_t *value, unsigned n)
{
    uint8_t m[7 + 16] = {
        0xba, 0xbe,
        (uint8_t)((n + 1) << 2 >> 8), (uint8_t)((n + 1) << 2),
        (uint8_t)(signal << 4 >> 8), (uint8_t)(signal << 4),
    };

    if (n > 15) {
        return 0;
    }
    for (unsigned i = 0; i < n; i++) {
        m[7 + i] = value[i];
    }
    m[7 + n] = 0;
    m[6] = crc8(m + 7, n + 1);
    return link_add(f, CHANNEL_SIGNALS, ID_SIGNALS, 1, m, 7 + n + 1);
}

static void signal_u8(uint8_t *f, unsigned signal, unsigned value)
{
    uint8_t v = (uint8_t)value;

    link_signal(f, signal, &v, 1);
}

static void signal_u16(uint8_t *f, unsigned signal, unsigned value)
{
    uint8_t v[2] = { (uint8_t)(value >> 8), (uint8_t)value };

    link_signal(f, signal, v, 2);
}

static void put_be32(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* What the car does at t frames after the application started. */
struct motion {
    uint8_t kmh;
    uint8_t gear;
    uint16_t rpm;
};

#ifdef LINK_MOTION_STEPS
#define MOTION_FRAMES (8 * FRAMES_PER_SECOND)

static const struct motion motion[] = {
    { 0, GEAR_D, 800 },
    { 40, GEAR_D, 1800 },
    { 80, GEAR_D, 2800 },
    { 120, GEAR_D, 3800 },
    { 160, GEAR_D, 4800 },
    { 200, GEAR_D, 5800 },
    { 160, GEAR_D, 4800 },
    { 120, GEAR_D, 3800 },
    { 80, GEAR_D, 2800 },
    { 40, GEAR_D, 1800 },
    { 0, GEAR_P, 800 },
    { 0, GEAR_R, 800 },
    { 0, GEAR_N, 800 },
};

static void say_number(const char *what, unsigned v)
{
    char digits[11];
    int at = sizeof(digits) - 1;

    digits[at] = 0;
    do {
        digits[--at] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    say(what);
    say(digits + at);
}

static struct motion motion_at(unsigned t)
{
    unsigned step = t / MOTION_FRAMES % (sizeof(motion) / sizeof(motion[0]));

    if (t % MOTION_FRAMES == 0) {
        say_number("link: motion step ", step);
        say_number(" km/h ", motion[step].kmh);
        say_number(" rpm ", motion[step].rpm);
        say_number(" gear ", motion[step].gear);
        say("\n");
    }
    return motion[step];
}
#else
/* One km/h every 4 frames, up to 120 and back; the engine shifts every 40. */
static struct motion motion_at(unsigned t)
{
    unsigned step = t / 4 % 240;
    unsigned kmh = step <= 120 ? step : 240 - step;

    return (struct motion) {
        .kmh = (uint8_t)kmh,
        .gear = GEAR_D,
        .rpm = (uint16_t)(800 + kmh % 40 * 70 + (kmh >= 40 ? 600 : 0)),
    };
}
#endif

/*
 * Values. Scales marked "assumed" fit what the displays show but were not
 * checked against a car.
 */
#define FUEL_CAPACITY 580               /* only the ratio is used */
#define FUEL_LEVEL 420
#define COOLANT_C 90                    /* 1 degree C, assumed */
#define OUTSIDE_DECI_C 210              /* 0.1 degree C */
#define ODOMETER_M 23456500
#define TRIP_M 123450
#define TACHO_RANGE_RPM 7000
/* The clock starts at 2026-11-18 08:00:00 and counts frames. */
#define YEAR 2026
#define MONTH 11
#define DAY 18
#define START_SECONDS (8 * 3600)

static void add_clamps(uint8_t *f)
{
    signal_u8(f, SIGNAL_CLAMP_15, 1);
    signal_u8(f, SIGNAL_CLAMP_S, 1);
    signal_u8(f, SIGNAL_CLAMP_15_TIMEOUT, 0);
    signal_u8(f, SIGNAL_CLUSTER_FAULT, 0);
}

static void add_motion(uint8_t *f, const struct motion *m)
{
    /* Bits 14-15: 1 needle ready, 2 engine running. */
    signal_u16(f, SIGNAL_ENGINE_SPEED, 2u << 14 | m->rpm);
    signal_u16(f, SIGNAL_SPEED, m->kmh * 100u);         /* 0.01 km/h, assumed */
    signal_u16(f, SIGNAL_WHEEL_SPEED, m->kmh * 100u);
}

static void add_levels(uint8_t *f)
{
    uint8_t v[9];

    put_be32(v, FUEL_CAPACITY | FUEL_LEVEL << 12);
    link_signal(f, SIGNAL_FUEL, v, 4);
    v[0] = 3;                           /* available, shown */
    v[1] = COOLANT_C >> 8;
    v[2] = COOLANT_C & 0xff;
    link_signal(f, SIGNAL_COOLANT_TEMP, v, 3);
    v[0] = 1;                           /* available */
    v[1] = OUTSIDE_DECI_C >> 8;
    v[2] = OUTSIDE_DECI_C & 0xff;
    link_signal(f, SIGNAL_OUTSIDE_TEMP, v, 3);
    v[0] = 0;                           /* no error */
    put_be32(v + 1, ODOMETER_M);
    put_be32(v + 5, TRIP_M);
    link_signal(f, SIGNAL_ODOMETER, v, 9);
}

static void add_clock_and_gear(uint8_t *f, unsigned t, const struct motion *m)
{
    unsigned s = START_SECONDS + t / FRAMES_PER_SECOND;
    const uint8_t clock[8] = {
        YEAR >> 8, YEAR & 0xff,
        (uint8_t)(s % 60), (uint8_t)(s / 60 % 60), (uint8_t)(s / 3600 % 24),
        DAY, MONTH, 0,                  /* no daylight saving time */
    };
    const uint8_t gear[4] = { m->gear, 0x40 };          /* 0x40: show it */

    link_signal(f, SIGNAL_DATE_TIME, clock, sizeof(clock));
    link_signal(f, SIGNAL_GEAR, gear, sizeof(gear));
#ifndef LINK_NO_TACHO_RANGE_LAMPS
    signal_u16(f, SIGNAL_TACHO_RANGE, TACHO_RANGE_RPM);
    signal_u16(f, SIGNAL_LAMPS, 0x0001);                /* low beam */
#endif
}

/* Signals repeat, so an application that starts late sees them too. */
static void add_vehicle(uint8_t *f, unsigned t)
{
    const struct motion m = motion_at(t);

    if (t % 100 == 1) {
        add_clamps(f);
    }
    if (t % 2 == 0) {
        add_motion(f, &m);
    }
    if (t % 20 == 5) {
        add_levels(f);
    } else if (t % 20 == 15) {
        add_clock_and_gear(f, t, &m);
    }
    if (t % 8 == 3) {
        signal_u8(f, SIGNAL_BLINK, t / 8 % 2);
    }
}

/* One record the guest sent. */
static void on_record(uint8_t channel, uint8_t id, int last,
                      const uint8_t *data, unsigned len)
{
    link_on_record(channel, id, last, data, len);
    if (channel != CHANNEL_MANAGER) {
        return;
    }
    if (state == WAIT_STATUS && id == ID_STATUS) {
        state = SEND_MODE;
    } else if (state == WAIT_MODE && id == ID_MODE_RESPONSE) {
        state = RUNNING;
        running_since = frame_no;
        say("link: application running\n");
    }
}

static void read_frame(const uint8_t *f)
{
    unsigned end = 1 + f[0];

    if (end > FRAME_BYTES - 1) {
        return;
    }
    for (unsigned at = 1; at + 3 <= end && at + 3 + f[at] <= end;
         at += 3 + f[at]) {
        on_record(f[at + 1], f[at + 2] & ~LAST_FRAGMENT,
                  f[at + 2] >> 7, f + at + 3, f[at]);
    }
}

static void build_frame(uint8_t *f)
{
    frame_clear(f);
    if (state == WAIT_MODE && frame_no - mode_sent >= MODE_RETRY_FRAMES) {
        state = SEND_MODE;
    }
    if (state == SEND_MODE) {
        static const uint8_t application[2] = { 1, 2 };

        link_add(f, CHANNEL_MANAGER, ID_MODE_REQUEST, 1, application,
                 sizeof(application));
        say("link: application mode requested\n");
        state = WAIT_MODE;
        mode_sent = frame_no;
    } else if (state == RUNNING) {
        add_vehicle(f, frame_no - running_since);
    }
    link_extra_records(f, state == RUNNING ? (int)(frame_no - running_since)
                                           : -1);
    frame_seal(f);
}

int NvSpiSlaveInit(void *config)
{
    (void)config;
    initialized = 1;
    frame_no = 0;
    state = WAIT_STATUS;
    say("link: cluster stand-in active\n");
    return 0;
}

int NvSpiSlaveDeinit(void)
{
    initialized = 0;
    return 0;
}

int NvSpiSlaveSetTxData(const void *frame, int flags)
{
    (void)flags;
    if (!initialized) {
        return ERR_NOT_INITIALIZED;
    }
    if (frame) {
        read_frame(frame);
    }
    return 0;
}

int NvSpiSlaveTransferData(uint8_t *rx)
{
    if (!initialized) {
        return ERR_NOT_INITIALIZED;
    }
    if (!rx) {
        return ERR_ARGUMENT;
    }
    usleep(FRAME_US);
    build_frame(rx);
    frame_no++;
    return 0;
}

int NvSpiSlaveTransferAck(uint8_t *rx_ack, const uint8_t *tx_ack)
{
    if (!initialized) {
        return ERR_NOT_INITIALIZED;
    }
    if (!rx_ack || !tx_ack) {
        return ERR_ARGUMENT;
    }
    *rx_ack = ACK;
    return 0;
}
