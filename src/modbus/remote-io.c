/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * See remote-io.h.
 */
#include "remote-io.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "coprocessor/coprocessor.h"
#include "coprocessor/rs485u.h"

#define MODEL_RS485U 12
#define COMMANDS_PER_TICK 8   /* while configuring */
#define WRITES_PER_TICK 4
#define CHANGES_PER_TICK 4    /* CHANGES rounds per segment */
#define RESPONSE_POLLS 20     /* pauses before a response is given up */
#define CHECK_MS 1000         /* uptime, while running */
#define PROBE_MS 5000         /* presence, while not found or failed */
#define LINK_FAILURES 3       /* consecutive I2C failures before probing again */

_Static_assert(RIO_RESPONSE_SIZE == RS485U_RESPONSE_HEADER + RS485U_RESPONSE_MAX, "response size");

enum phase { P_CLEAR, P_SERIAL, P_DEVICE, P_ITEM, P_POWER_UP, P_START, P_DONE };

static void put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
	put16(p, (uint16_t)v);
	put16(p + 2, (uint16_t)(v >> 16));
}

static uint16_t get16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)get16(p) | (uint32_t)get16(p + 2) << 16;
}

static void logf_(struct rio *rio, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void logf_(struct rio *rio, const char *format, ...)
{
	va_list ap;
	va_start(ap, format);
	vsnprintf(rio->log, sizeof(rio->log), format, ap);
	va_end(ap);
	rio->log_new = true;
}

int rio_init(struct rio *rio, struct site *site, const struct rio_ops *ops, void *context)
{
	memset(rio, 0, sizeof(*rio));
	size_t n = site->variable_count ? site->variable_count : 1;
	rio->last = calloc(n, sizeof(*rio->last));
	rio->pending_value = calloc(n, sizeof(*rio->pending_value));
	rio->flags = calloc(n, sizeof(*rio->flags));
	if (rio->last == NULL || rio->pending_value == NULL || rio->flags == NULL) {
		free(rio->last);
		free(rio->pending_value);
		free(rio->flags);
		memset(rio, 0, sizeof(*rio));
		return -1;
	}
	rio->site = *site;
	memset(site, 0, sizeof(*site)); /* moved */
	rio->ops = ops;
	rio->context = context;
	rio->state = RIO_PROBE;
	return 0;
}

void rio_free(struct rio *rio)
{
	site_free(&rio->site);
	free(rio->last);
	free(rio->pending_value);
	free(rio->flags);
	memset(rio, 0, sizeof(*rio));
}

/* ---- Link ---------------------------------------------------------------- */

static bool link_ok(struct rio *rio, int ret)
{
	if (ret == 0) {
		rio->link_failures = 0;
		return true;
	}
	if (++rio->link_failures >= LINK_FAILURES && rio->state != RIO_PROBE) {
		logf_(rio, "co-processor stopped answering");
		rio->state = RIO_PROBE;
		rio->next_check_ms = rio->ops->now_ms(rio->context) + PROBE_MS;
	}
	return false;
}

/* Sends a command and waits for its response. Returns the status (>= -5),
 * or -100 if the link failed. data/length: the response's data. */
#define LINK_FAILED (-100)

static int command(struct rio *rio, const uint8_t *args, uint8_t length, uint8_t *response)
{
	uint8_t c[RS485U_COMMAND_MAX];
	if (length + 1 > RS485U_COMMAND_MAX) {
		return RS485U_E_ARGUMENT;
	}
	rio->seq = (uint8_t)(rio->seq + 1);
	if (rio->seq == 0) {
		rio->seq = 1; /* 0 is a fresh co-processor's */
	}
	c[0] = rio->seq;
	memcpy(&c[1], args, length);
	if (!link_ok(rio, rio->ops->write(rio->context, RS485U_REG_COMMAND, c, (uint8_t)(length + 1)))) {
		return LINK_FAILED;
	}
	for (int poll = 0; poll < RESPONSE_POLLS; poll++) {
		uint8_t header[RS485U_RESPONSE_HEADER];
		rio->ops->pause(rio->context);
		if (!link_ok(rio, rio->ops->read(rio->context, RS485U_REG_RESPONSE, header,
						 sizeof(header)))) {
			return LINK_FAILED;
		}
		if (header[0] != rio->seq) {
			continue;
		}
		/* The response stays until the next command: read it whole. */
		uint8_t n = header[2] > RS485U_RESPONSE_MAX ? RS485U_RESPONSE_MAX : header[2];
		if (n > 0 && !link_ok(rio, rio->ops->read(rio->context, RS485U_REG_RESPONSE, response,
							  (uint8_t)(RS485U_RESPONSE_HEADER + n)))) {
			return LINK_FAILED;
		}
		if (n == 0) {
			memcpy(response, header, sizeof(header));
		}
		return (int8_t)header[1];
	}
	link_ok(rio, -1);
	return LINK_FAILED;
}

/* ---- Probing and restarts -------------------------------------------- */

static void reconfigure(struct rio *rio)
{
	memset(&rio->cursor, 0, sizeof(rio->cursor));
	rio->state = RIO_CONFIGURE;
	rio->online_known = false;
	memset(rio->item_exception, 0, sizeof(rio->item_exception));
	memset(rio->fault, 0, sizeof(rio->fault));
	for (uint16_t i = 0; i < rio->site.variable_count; i++) {
		rio->flags[i] &= (uint8_t)~RIO_V_KNOWN; /* republish everything */
	}
}

static void probe(struct rio *rio, uint32_t now)
{
	if ((int32_t)(now - rio->next_check_ms) < 0) {
		return;
	}
	rio->next_check_ms = now + PROBE_MS;
	uint8_t id[12];
	if (rio->ops->read(rio->context, COPROCESSOR_REG_PROTOCOL, id, sizeof(id)) != 0) {
		return;
	}
	uint16_t model = get16(&id[COPROCESSOR_REG_MODEL]);
	if (id[0] != COPROCESSOR_PROTOCOL_VERSION || model != MODEL_RS485U) {
		logf_(rio, "co-processor protocol %u model %u: not an RS485U", id[0], model);
		return;
	}
	/* Number commands on from the co-processor's last response, which may
	 * be from before the MCU module restarted: a reused seq would match it. */
	uint8_t header[RS485U_RESPONSE_HEADER];
	if (rio->ops->read(rio->context, RS485U_REG_RESPONSE, header, sizeof(header)) != 0) {
		return;
	}
	rio->seq = header[0];
	rio->uptime = get32(&id[COPROCESSOR_REG_UPTIME]);
	rio->link_failures = 0;
	reconfigure(rio);
}

/* While running: has the co-processor restarted (its uptime went back)? */
static bool restarted(struct rio *rio, uint32_t now)
{
	if ((int32_t)(now - rio->next_check_ms) < 0) {
		return false;
	}
	rio->next_check_ms = now + CHECK_MS;
	uint8_t b[4];
	if (!link_ok(rio, rio->ops->read(rio->context, COPROCESSOR_REG_UPTIME, b, sizeof(b)))) {
		return false;
	}
	uint32_t uptime = get32(b);
	/* Going back is a restart unless the 32-bit milliseconds wrapped. */
	bool back = uptime < rio->uptime && rio->uptime < 0xF0000000u;
	rio->uptime = uptime;
	return back;
}

/* ---- Configuration ---------------------------------------------------- */

/* The next configuration command into args. False when all are sent. */
static bool next_command(struct rio *rio, uint8_t *args, uint8_t *length)
{
	struct rio_cursor *k = &rio->cursor;
	for (;;) {
		if (k->segment >= SITE_SEGMENTS) {
			return false;
		}
		const struct site_segment *s = &rio->site.segments[k->segment];
		args[1] = k->segment;
		uint8_t *a = &args[2];
		switch (k->phase) {
		case P_CLEAR:
			args[0] = RS485U_CLEAR;
			*length = 2;
			return true;
		case P_SERIAL:
			if (!s->used) {
				break; /* a cleared, unused segment */
			}
			args[0] = RS485U_SERIAL;
			put32(a, s->baud);
			a[4] = s->parity;
			a[5] = s->stop_bits;
			put16(&a[6], s->timeout_ms);
			a[8] = s->retries;
			put16(&a[9], s->probe_s);
			*length = 2 + 11;
			return true;
		case P_DEVICE:
			if (k->index >= s->device_count) {
				break;
			}
			args[0] = RS485U_DEVICE;
			a[0] = s->devices[k->index].unit;
			put16(&a[1], s->devices[k->index].resend_after_min);
			*length = 2 + 3;
			return true;
		case P_ITEM:
			if (k->index >= s->item_count) {
				break;
			}
			args[0] = RS485U_ITEM;
			a[0] = s->items[k->index].device;
			a[1] = s->items[k->index].table;
			a[2] = s->items[k->index].group;
			a[3] = s->items[k->index].count;
			put16(&a[4], s->items[k->index].address);
			*length = 2 + 6;
			return true;
		case P_POWER_UP: {
			if (k->index >= s->power_up_count) {
				break;
			}
			const struct site_power_up *p = &s->power_up[k->index];
			args[0] = RS485U_POWER_UP;
			a[0] = p->device;
			a[1] = p->table;
			a[2] = p->count;
			put16(&a[3], p->address);
			for (uint8_t w = 0; w < p->count; w++) {
				put16(&a[5 + 2 * w], p->words[w]);
			}
			*length = (uint8_t)(2 + 5 + 2 * p->count);
			return true;
		}
		case P_START:
			if (!s->used) {
				break;
			}
			args[0] = RS485U_START;
			*length = 2;
			return true;
		default:
			k->segment++;
			k->phase = P_CLEAR;
			k->index = 0;
			continue;
		}
		/* This phase is over (or skipped). */
		k->phase++;
		k->index = 0;
		if (!s->used && k->phase > P_CLEAR) {
			k->phase = P_DONE;
		}
	}
}

static const char *const phase_names[] = {"CLEAR", "SERIAL", "DEVICE", "ITEM", "POWER_UP", "START"};

static void configure(struct rio *rio)
{
	for (int n = 0; n < COMMANDS_PER_TICK; n++) {
		uint8_t args[RS485U_COMMAND_MAX];
		uint8_t length;
		if (!next_command(rio, args, &length)) {
			rio->state = RIO_RUNNING;
			rio->next_check_ms = rio->ops->now_ms(rio->context) + CHECK_MS;
			logf_(rio, "site loaded: %u variables", rio->site.variable_count);
			return;
		}
		int status = command(rio, args, length, rio->response);
		if (status == LINK_FAILED) {
			if (rio->state == RIO_PROBE) {
				return; /* the link gave up: start again when found */
			}
			continue;   /* this command again */
		}
		if (status != RS485U_OK) {
			const struct rio_cursor *k = &rio->cursor;
			logf_(rio, "segment %u: %s %u refused (%d)", k->segment + 1,
			      phase_names[k->phase], k->index, status);
			rio->state = RIO_FAILED;
			rio->next_check_ms = rio->ops->now_ms(rio->context) + PROBE_MS;
			return;
		}
		rio->cursor.index++;
		if (rio->cursor.phase == P_CLEAR || rio->cursor.phase == P_SERIAL ||
		    rio->cursor.phase == P_START) {
			rio->cursor.phase++;
			rio->cursor.index = 0;
		}
	}
}

/* ---- Running ------------------------------------------------------------- */

static void publish(struct rio *rio, uint16_t type, uint16_t parameter, uint32_t value)
{
	rio->ops->publish(rio->context, type, parameter, value);
}

#define EV_MEASURED_VALUE 0x06
#define EV_ALARM_INDICATION 0x0B
#define EV_RUN_INDICATION 0x10

/* An item of device changed its exception: the device's fault again. */
static void fault(struct rio *rio, uint8_t segment, uint8_t device, uint8_t exception)
{
	const struct site_segment *s = &rio->site.segments[segment];
	bool any = false;
	for (uint16_t i = 0; i < s->item_count && !any; i++) {
		any = s->items[i].device == device && rio->item_exception[segment][i] != 0;
	}
	if (exception != 0) {
		logf_(rio, "%s: Modbus exception %u", s->devices[device].name, exception);
	}
	uint32_t bit = 1u << device;
	if (any != ((rio->fault[segment] & bit) != 0)) {
		rio->fault[segment] ^= bit;
		publish(rio, EV_ALARM_INDICATION, s->devices[device].parameter, any);
	}
}

static void record(struct rio *rio, uint8_t segment, uint16_t item, uint8_t count,
		   uint8_t exception, const uint8_t *data)
{
	const struct site_segment *s = &rio->site.segments[segment];
	if (item >= s->item_count) {
		return;
	}
	uint16_t words[SITE_MAX_ITEM_COUNT];
	bool valid = exception == 0 && count == s->items[item].count;
	for (uint8_t w = 0; valid && w < count; w++) {
		words[w] = get16(&data[2 * w]);
	}
	if (rio->item_exception[segment][item] != exception) {
		rio->item_exception[segment][item] = exception;
		fault(rio, segment, s->items[item].device, exception);
	}
	for (uint16_t i = 0; i < rio->site.variable_count; i++) {
		const struct site_variable *v = &rio->site.variables[i];
		if (v->segment != segment || !(v->flags & SITE_SCANNED) || v->item != item) {
			continue;
		}
		if (!valid) {
			continue;
		}
		uint32_t value = site_decode(v, words);
		if (!(rio->flags[i] & RIO_V_KNOWN) || rio->last[i] != value) {
			rio->last[i] = value;
			rio->flags[i] |= RIO_V_KNOWN;
			publish(rio, EV_MEASURED_VALUE, v->parameter, value);
		}
	}
}

static void online(struct rio *rio, uint8_t segment, uint32_t mask, bool all)
{
	const struct site_segment *s = &rio->site.segments[segment];
	uint32_t changed = all ? 0xFFFFFFFFu : mask ^ rio->online[segment];
	rio->online[segment] = mask;
	for (uint8_t d = 0; d < s->device_count; d++) {
		if (changed & (1u << d)) {
			publish(rio, EV_RUN_INDICATION, s->devices[d].parameter, (mask >> d) & 1u);
		}
		if (all) {
			publish(rio, EV_ALARM_INDICATION, s->devices[d].parameter,
				(rio->fault[segment] >> d) & 1u);
		}
	}
}

static void changes(struct rio *rio)
{
	bool all = !rio->online_known; /* publish every device's state once */
	for (uint8_t sg = 0; sg < SITE_SEGMENTS; sg++) {
		if (!rio->site.segments[sg].used) {
			continue;
		}
		for (int round = 0; round < CHANGES_PER_TICK; round++) {
			uint8_t args[2] = {RS485U_CHANGES, sg};
			const uint8_t *r = rio->response;
			if (command(rio, args, 2, rio->response) != RS485U_OK) {
				return;
			}
			const uint8_t *d = &r[RS485U_RESPONSE_HEADER];
			uint8_t length = r[2];
			if (length < 6) {
				return;
			}
			uint32_t mask = get32(d);
			if ((all && round == 0) || mask != rio->online[sg]) {
				online(rio, sg, mask, all && round == 0);
			}
			uint8_t records = d[4];
			bool more = d[5] != 0;
			size_t at = 6;
			for (uint8_t k = 0; k < records && at + 4 <= length; k++) {
				uint16_t item = get16(&d[at]);
				uint8_t count = d[at + 2];
				uint8_t exception = d[at + 3];
				if (at + 4 + 2u * count > length) {
					break;
				}
				record(rio, sg, item, count, exception, &d[at + 4]);
				at += 4 + 2u * count;
			}
			if (!more) {
				break;
			}
		}
	}
	rio->online_known = true;
}

static void writes(struct rio *rio)
{
	int sent = 0;
	for (uint16_t i = 0; i < rio->site.variable_count && sent < WRITES_PER_TICK; i++) {
		if (!(rio->flags[i] & RIO_V_PENDING)) {
			continue;
		}
		const struct site_variable *v = &rio->site.variables[i];
		rio->ops->lock(rio->context);
		uint32_t value = rio->pending_value[i];
		rio->flags[i] &= (uint8_t)~RIO_V_PENDING;
		rio->ops->unlock(rio->context);

		uint16_t words[2];
		uint8_t count = site_encode(v, value, words);
		uint8_t args[2 + 5 + 4] = {RS485U_WRITE, v->segment, v->device, v->table, count};
		put16(&args[5], v->address);
		for (uint8_t w = 0; w < count; w++) {
			put16(&args[7 + 2 * w], words[w]);
		}
		int status = command(rio, args, (uint8_t)(7 + 2 * count), rio->response);
		sent++;
		if (status == RS485U_E_BUSY || status == LINK_FAILED) {
			/* Again next time, unless a newer value came meanwhile. */
			rio->ops->lock(rio->context);
			if (!(rio->flags[i] & RIO_V_PENDING)) {
				rio->pending_value[i] = value;
				rio->flags[i] |= RIO_V_PENDING;
			}
			rio->ops->unlock(rio->context);
			return;
		}
		if (status != RS485U_OK) {
			logf_(rio, "%s: write refused (%d)", v->id, status);
		}
	}
}

bool rio_output(struct rio *rio, uint16_t parameter, uint32_t value)
{
	if (parameter == 0 || parameter > rio->site.variable_count) {
		return false;
	}
	uint16_t i = (uint16_t)(parameter - 1);
	if (!(rio->site.variables[i].flags & SITE_WRITABLE)) {
		return false;
	}
	rio->ops->lock(rio->context);
	rio->pending_value[i] = value;
	rio->flags[i] |= RIO_V_PENDING;
	rio->ops->unlock(rio->context);
	return true;
}

void rio_tick(struct rio *rio)
{
	uint32_t now = rio->ops->now_ms(rio->context);
	switch (rio->state) {
	case RIO_PROBE:
	case RIO_FAILED:
		/* A refused site is tried again after a restart only. */
		if (rio->state == RIO_FAILED) {
			if (restarted(rio, now)) {
				reconfigure(rio);
			}
			return;
		}
		probe(rio, now);
		return;
	case RIO_CONFIGURE:
		configure(rio);
		return;
	case RIO_RUNNING:
		if (restarted(rio, now)) {
			logf_(rio, "co-processor restarted: loading the site again");
			reconfigure(rio);
			return;
		}
		writes(rio);
		if (rio->state == RIO_RUNNING) {
			changes(rio);
		}
		return;
	}
}
