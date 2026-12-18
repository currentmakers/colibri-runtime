/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * The MCU module's side of a Colibri RS485U: loads a compiled site (site.h)
 * into the module's co-processor over the command channel (colibri-drivers/
 * include/coprocessor/rs485u.h), then turns the values it reports into
 * events and output events into Modbus writes. Portable C: the transport,
 * the clock, the lock and the events come through rio_ops, so that
 * tests/modbus/test_remote_io.c can run it against the co-processor's own
 * protocol code. remote-io-zephyr.c is the runtime's glue.
 *
 * Events (the Colibri environment for Hakkas makes ports of them:
 * colibri-manifest/modbus-remote-io.md, "How the variables appear"):
 *   MEASURED_VALUE  parameter = the variable's parameter, value as f32 bits
 *                   (a bool as 0/1), when it changes
 *   OUTPUT (in)     the variable's parameter: written to the device
 *   RUN_INDICATION  parameter = the device's parameter: 1 online, 0 offline
 *   ALARM_INDICATION  the device's parameter: 1 while any of its reads gets a
 *                   Modbus exception (the code goes to the log)
 */
#ifndef COLIBRI_MODBUS_REMOTE_IO_H
#define COLIBRI_MODBUS_REMOTE_IO_H

#include <stdbool.h>
#include <stdint.h>

#include "site.h"

struct rio_ops {
	/* Register writes and reads on the co-processor: 0 or negative. */
	int (*write)(void *context, uint8_t reg, const uint8_t *data, uint8_t length);
	int (*read)(void *context, uint8_t reg, uint8_t *data, uint8_t length);
	/* A short pause while the co-processor prepares a response. */
	void (*pause)(void *context);
	uint32_t (*now_ms)(void *context);
	void (*publish)(void *context, uint16_t type, uint16_t parameter, uint32_t value);
	/* Around the pending writes, which rio_output() fills from another
	 * thread. */
	void (*lock)(void *context);
	void (*unlock)(void *context);
};

#define RIO_RESPONSE_SIZE 128 /* RS485U_RESPONSE_HEADER + RS485U_RESPONSE_MAX */

enum rio_state {
	RIO_PROBE,     /* looking for the co-processor */
	RIO_CONFIGURE, /* sending the site */
	RIO_RUNNING,
	RIO_FAILED,    /* the co-processor refused the site: see the log */
};

struct rio_cursor {
	uint8_t segment;
	uint8_t phase;  /* CLEAR, SERIAL, DEVICE, ITEM, POWER_UP, START */
	uint16_t index;
};

struct rio {
	struct site site;
	const struct rio_ops *ops;
	void *context;
	enum rio_state state;
	struct rio_cursor cursor;
	uint8_t seq;
	uint32_t uptime;          /* the co-processor's, last read */
	uint32_t next_check_ms;   /* of uptime, and of presence when not found */
	uint8_t link_failures;    /* consecutive */
	uint32_t online[SITE_SEGMENTS];
	bool online_known;
	uint8_t item_exception[SITE_SEGMENTS][SITE_MAX_ITEMS];
	uint32_t fault[SITE_SEGMENTS]; /* bit d: device d has an exception */
	/* Per variable, in site.variables order (malloc'd). */
	uint32_t *last;           /* last published value */
	uint32_t *pending_value;  /* to write */
	uint8_t *flags;           /* RIO_V_* */
	/* The last command's response: here, not on the I/O work queue's small
	 * stack. */
	uint8_t response[RIO_RESPONSE_SIZE];
	char log[96];             /* the last error, for the glue to print */
	bool log_new;
};

#define RIO_V_KNOWN 0x01
#define RIO_V_PENDING 0x02

/* Takes over a compiled site (moved into rio). 0, or -1 out of memory. */
int rio_init(struct rio *rio, struct site *site, const struct rio_ops *ops, void *context);
void rio_free(struct rio *rio);

/* One step: called from the slot's I/O tick, with the slot selected. */
void rio_tick(struct rio *rio);

/* An OUTPUT event for parameter (f32 bits, or 0/1): queued for the next
 * tick. Any thread. False if the parameter is no writable variable. */
bool rio_output(struct rio *rio, uint16_t parameter, uint32_t value);

#endif
