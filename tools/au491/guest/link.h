/*
 * Extension points of the cluster link stand-in (spislave.c). Both functions
 * have empty weak defaults; build_guest.sh links extra sources that define
 * them.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef AU491_LINK_H
#define AU491_LINK_H

#include <stdint.h>

/*
 * Called for every frame, 50 ms apart, after the stand-in added its own
 * records. t is the number of frames since the application started, or -1
 * before that. Add records with link_add() or link_signal().
 */
void link_extra_records(uint8_t *frame, int t);

/*
 * Called for every record the guest sends, whatever its channel. A long
 * message spans several records; last is 1 on its final one.
 */
void link_on_record(uint8_t channel, uint8_t id, int last,
                    const uint8_t *data, unsigned len);

/* The number of data bytes that one more record in frame can hold. */
unsigned link_room(const uint8_t *frame);

/*
 * Append one record to frame; 0 if it does not fit. last is 0 if more
 * records of the same message follow.
 */
int link_add(uint8_t *frame, uint8_t channel, uint8_t id, int last,
             const uint8_t *data, unsigned len);

/* Append one signal: n (at most 15) value bytes, big-endian; 0 if no room. */
int link_signal(uint8_t *frame, unsigned signal, const uint8_t *value,
                unsigned n);

#endif
