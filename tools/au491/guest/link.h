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
 * Called for every frame, 50 ms apart, once the application runs: t is the
 * number of frames since then. Add records with link_add() or link_signal().
 */
void link_extra_records(uint8_t *frame, unsigned t);

/* Called for every record the guest sends, whatever its channel. */
void link_on_record(uint8_t channel, uint8_t id, const uint8_t *data,
                    unsigned len);

/* Append one record to frame; 0 if it does not fit. */
int link_add(uint8_t *frame, uint8_t channel, uint8_t id, const uint8_t *data,
             unsigned len);

/* Append one signal: n (at most 15) value bytes, big-endian; 0 if no room. */
int link_signal(uint8_t *frame, unsigned signal, const uint8_t *value,
                unsigned n);

#endif
