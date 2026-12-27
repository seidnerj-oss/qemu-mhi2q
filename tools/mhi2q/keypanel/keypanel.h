/*
 * Extension point of the guest service provider (keypanel.c): serve more
 * services to the HMI from the same agent. build.sh links extra sources; one
 * of them defines kp_extra_services.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef KEYPANEL_H
#define KEYPANEL_H

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

struct kp_service {
    const char *name;                   /* for the console */
    u8 uuid[16];                        /* the service's IPL_COMM_UUID */
    u8 key[16];                         /* its IPL_COMM_INTERFACE_KEY */
    /*
     * The HMI called method with len argument bytes. reply addresses the
     * HMI's reply interface; pass it to kp_begin().
     */
    void (*call)(u16 reply, unsigned method, const u8 *args, unsigned len);
    /*
     * An input record (one text line) that the key panel does not know:
     * return 1 to take it, 0 to leave it to the next service. Called only
     * once the HMI opened this service. May be null.
     */
    int (*record)(u16 reply, const char *line);
};

/* Ends with a null pointer. The default is empty. */
extern const struct kp_service *const kp_extra_services[];

/* Send one method call to the HMI: kp_begin(), its arguments, kp_send(). */
void kp_begin(u16 reply, unsigned method);
void kp_put8(u8 v);
void kp_put32(u32 v);
void kp_send(void);

/* Big-endian fields of a call's arguments. */
u32 kp_get32(const u8 *p);

/* Read a signed decimal at *p, after spaces, and move *p; 0 if none. */
int kp_parse_int(const char **p, int *out);

/* Console text; it is written when a string ends with a newline. */
void kp_say(const char *s);
void kp_say_int(int value);

#endif
