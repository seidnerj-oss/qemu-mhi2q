/*
 * Host checks of spislave.c, built and run by test_guest.py: the default
 * sweep, the fixed schedule with -DLINK_MOTION_STEPS, and the signals left
 * out with -DLINK_NO_TACHO_RANGE_LAMPS.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#define LINK_HOST_TEST
#include "spislave.c"

#define FRAMES (100 * FRAMES_PER_SECOND)

static unsigned seen[0x800];
static uint8_t last[0x800][16];
static unsigned speed_min, speed_max, extra_calls, early_calls;
static unsigned records_seen, parts_seen;

void link_extra_records(uint8_t *frame, int t)
{
    static const uint8_t data[2] = { 0x12, 0x34 };

    if (t < 0) {
        assert(t == -1 && state != RUNNING);
        early_calls++;
        return;
    }
    extra_calls++;
    if (t == 7) {
        assert(link_add(frame, 0x20, 0x05, 1, data, sizeof(data)));
    } else if (t == 9) {
        assert(link_add(frame, 0x20, 0x05, 0, data, sizeof(data)));
    }
}

void link_on_record(uint8_t channel, uint8_t id, int last,
                    const uint8_t *data, unsigned len)
{
    (void)data;
    assert(!(id & LAST_FRAGMENT) && len == 1);
    records_seen += channel;
    parts_seen += !last;
}

static void check_signal(const uint8_t *p, unsigned n)
{
    unsigned len = (p[2] << 8 | p[3]) >> 2;
    unsigned id = (p[4] << 8 | p[5]) >> 4;

    assert(n == 7 + len && len <= 16);
    assert(p[0] == 0xba && p[1] == 0xbe);
    assert(crc8(p + 7, len) == p[6]);
    assert(p[7 + len - 1] == 0);
    seen[id]++;
    memcpy(last[id], p + 7, len);
    if (id == SIGNAL_SPEED) {
        unsigned v = p[7] << 8 | p[8];

        speed_min = v < speed_min ? v : speed_min;
        speed_max = v > speed_max ? v : speed_max;
    }
}

/* One received frame; returns the number of records. */
static unsigned receive(uint8_t *f)
{
    unsigned sum = 0, records = 0, end, at;

    build_frame(f);
    frame_no++;
    end = 1 + f[0];
    for (int i = 0; i < FRAME_BYTES - 1; i++) {
        sum += f[i];
    }
    assert(f[FRAME_BYTES - 1] == (uint8_t)~sum);
    assert(end <= FRAME_BYTES - 1);
    for (unsigned i = end; i < FRAME_BYTES - 1; i++) {
        assert(f[i] == 0xff);
    }
    for (at = 1; at < end; at += 3 + f[at]) {
        assert(at + 3 + f[at] <= end);
        assert(f[at + 2] & LAST_FRAGMENT || f[at + 1] == 0x20);
        if (f[at + 1] == CHANNEL_SIGNALS) {
            check_signal(f + at + 3, f[at]);
        }
        records++;
    }
    return records;
}

static void guest_sends(uint8_t channel, uint8_t id, int last_part)
{
    uint8_t f[FRAME_BYTES];

    frame_clear(f);
    link_add(f, channel, id, last_part, (const uint8_t *)"\1", 1);
    frame_seal(f);
    assert(NvSpiSlaveSetTxData(f, 0) == 0);
}

static void check_api(void)
{
    uint8_t f[FRAME_BYTES] = { 0 }, ack, sent = ACK;

    assert(NvSpiSlaveTransferData(f) == ERR_NOT_INITIALIZED);
    assert(NvSpiSlaveTransferAck(&ack, &sent) == ERR_NOT_INITIALIZED);
    assert(NvSpiSlaveInit(NULL) == 0);
    assert(NvSpiSlaveTransferData(NULL) == ERR_ARGUMENT);
    assert(NvSpiSlaveTransferData(f) == 0 && f[0] == 0);
    assert(NvSpiSlaveTransferAck(&ack, &sent) == 0 && ack == ACK);
    assert(NvSpiSlaveDeinit() == 0);
    assert(NvSpiSlaveTransferData(f) == ERR_NOT_INITIALIZED);
}

static void check_records(void)
{
    static const uint8_t clamp_15[] = {
        12 - 3, 0x11, 0x80, 0xba, 0xbe, 0x00, 0x08, 0x07, 0x90, 0x4c, 0x01, 0x00
    };
    uint8_t f[FRAME_BYTES], big[FRAME_BYTES] = { 0 };

    frame_clear(f);
    signal_u8(f, SIGNAL_CLAMP_15, 1);
    assert(f[0] == sizeof(clamp_15));
    assert(!memcmp(f + 1, clamp_15, sizeof(clamp_15)));
    /* Records that do not fit, and frames that lie, change nothing. */
    assert(link_room(f) == FRAME_BYTES - 2 - 3 - sizeof(clamp_15));
    assert(!link_add(f, 1, 1, 1, big, link_room(f) + 1));
    assert(f[0] == sizeof(clamp_15));
    assert(!link_signal(f, 1, big, 16));
    assert(link_add(f, 1, 1, 1, big, link_room(f)) && link_room(f) == 0);
    f[0] = 200;
    assert(link_room(f) == 0);
    read_frame(f);
    f[0] = 4;
    f[1] = 100;
    read_frame(f);
    assert(records_seen == 0);
}

static void check_start(void)
{
    static const uint8_t request[] = { 5, 2, 0x07, 0x83, 1, 2 };
    uint8_t f[FRAME_BYTES];

    assert(NvSpiSlaveInit(NULL) == 0);
    assert(receive(f) == 0);
    guest_sends(CHANNEL_MANAGER, ID_STATUS, 1);
    assert(receive(f) == 1 && !memcmp(f, request, sizeof(request)));
    for (int i = 1; i < MODE_RETRY_FRAMES; i++) {
        assert(receive(f) == 0);
    }
    assert(receive(f) == 1 && !memcmp(f, request, sizeof(request)));
    guest_sends(CHANNEL_SIGNALS, ID_MODE_RESPONSE, 0);  /* another channel */
    assert(state == WAIT_MODE);
    guest_sends(CHANNEL_MANAGER, ID_MODE_RESPONSE, 1);
    assert(state == RUNNING);
    assert(records_seen == 2 * CHANNEL_MANAGER + CHANNEL_SIGNALS);
    assert(parts_seen == 1);
    assert(early_calls == 1 + 2 + MODE_RETRY_FRAMES);
}

int main(void)
{
    static const unsigned every_second[] = {
        SIGNAL_FUEL, SIGNAL_COOLANT_TEMP, SIGNAL_OUTSIDE_TEMP, SIGNAL_ODOMETER,
        SIGNAL_DATE_TIME, SIGNAL_GEAR,
    };
#ifdef LINK_NO_TACHO_RANGE_LAMPS
    const unsigned optional = 0;
#else
    const unsigned optional = FRAMES / 20;
    static const uint8_t range[] = { 0x1b, 0x58, 0 }, lamps[] = { 0, 1, 0 };
#endif
    static const uint8_t odometer[] = {
        0, 0x01, 0x65, 0xea, 0xf4, 0x00, 0x01, 0xe2, 0x3a, 0
    };
    /* 1 min 39 s after 08:00:00 on 18 Nov 2026: second, minute, hour. */
    static const uint8_t clock[] = { 0x07, 0xea, 39, 1, 8, 18, 11, 0, 0 };
    uint8_t f[FRAME_BYTES];

    check_api();
    check_records();
    check_start();

    speed_min = ~0u;
    for (unsigned t = 0; t < FRAMES; t++) {
        unsigned records = receive(f);

        if (t == 7) {
            assert(records == 1 && f[2] == 0x20 && f[3] == 0x85);
        } else if (t == 9) {
            assert(records == 1 && f[2] == 0x20 && f[3] == 0x05);
        }
    }
    assert(extra_calls == FRAMES);
    assert(seen[SIGNAL_ENGINE_SPEED] == FRAMES / 2);
    assert(seen[SIGNAL_SPEED] == FRAMES / 2);
    assert(seen[SIGNAL_WHEEL_SPEED] == FRAMES / 2);
    for (unsigned i = 0; i < sizeof(every_second) / sizeof(*every_second); i++) {
        assert(seen[every_second[i]] == FRAMES / 20);
    }
    assert(seen[SIGNAL_TACHO_RANGE] == optional);
    assert(seen[SIGNAL_LAMPS] == optional);
#ifndef LINK_NO_TACHO_RANGE_LAMPS
    assert(!memcmp(last[SIGNAL_TACHO_RANGE], range, sizeof(range)));
    assert(!memcmp(last[SIGNAL_LAMPS], lamps, sizeof(lamps)));
#endif
    assert(seen[SIGNAL_CLAMP_15] == FRAMES / 100);
    assert(seen[SIGNAL_CLUSTER_FAULT] == FRAMES / 100);
    assert(seen[SIGNAL_BLINK] == FRAMES / 8);
    assert(!memcmp(last[SIGNAL_ODOMETER], odometer, sizeof(odometer)));
    assert(!memcmp(last[SIGNAL_DATE_TIME], clock, sizeof(clock)));

#ifdef LINK_MOTION_STEPS
    assert(speed_min == 0 && speed_max == 200 * 100);
    assert(motion_at(5 * MOTION_FRAMES).rpm == 5800);
    assert(motion_at(10 * MOTION_FRAMES + 1).gear == GEAR_P);
    assert(motion_at(13 * MOTION_FRAMES).gear == GEAR_D);
#else
    assert(speed_min == 0 && speed_max == 120 * 100);
    for (unsigned t = 0; t < 1000; t++) {
        unsigned rpm = motion_at(t).rpm;

        assert(rpm >= 800 && rpm < 6000);
    }
#endif
    puts("ok");
    return 0;
}
