/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * The Modbus remote I/O of a Colibri RS485U: its site descriptor and the
 * equipment descriptors it names, compiled into what the module's
 * co-processor needs (devices, read items, power-up writes; colibri-drivers/
 * include/coprocessor/rs485u.h) and what the runtime needs to decode and
 * encode values (variables). Formats: colibri-manifest/modbus-remote-io.md.
 * Portable C over cJSON; tests/modbus/test_site.c runs it on a PC.
 */
#ifndef COLIBRI_MODBUS_SITE_H
#define COLIBRI_MODBUS_SITE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SITE_SEGMENTS 2
#define SITE_MAX_DEVICES 32   /* per segment, as the co-processor's tables */
#define SITE_MAX_ITEMS 128
#define SITE_MAX_POWER_UP 48
#define SITE_MAX_ITEM_COUNT 56
#define SITE_NAME_MAX 32      /* a device's or a variable's name */
#define SITE_ID_MAX 48        /* a variable's id: <device>.<variable> */

enum site_table { SITE_COIL, SITE_DISCRETE, SITE_INPUT, SITE_HOLDING };
enum site_group { SITE_HIGH, SITE_NORMAL, SITE_LOW };
enum site_type { SITE_BOOL, SITE_U16, SITE_I16, SITE_U32, SITE_I32, SITE_F32 };

#define SITE_SCANNED 0x01      /* read in a scan group: an input channel */
#define SITE_WRITABLE 0x02     /* in the device's write list: an output channel */
#define SITE_LOW_WORD_FIRST 0x04
#define SITE_BYTE_SWAP 0x08

struct site_variable {
	char id[SITE_ID_MAX + 1]; /* <device>.<variable> */
	uint8_t segment;
	uint8_t device;     /* index in its segment */
	uint8_t table;
	uint8_t type;
	uint8_t flags;
	int8_t bit;         /* a bool in a register: its bit, else -1 */
	uint16_t address;
	float scale, offset;
	uint16_t item;      /* scanned: its read item in the segment */
	uint8_t word;       /* scanned: its first word in that item */
	uint16_t parameter; /* its event parameter (1..), MEASURED_VALUE and OUTPUT */
	/* From the equipment descriptor, for the user interface (malloc'd or NULL;
	 * min and max NAN when not given). */
	char *unit;
	char *description;
	float min, max;
};

struct site_device {
	char name[SITE_NAME_MAX + 1];
	uint8_t unit;
	uint16_t resend_after_min;
	uint16_t parameter; /* its event parameter (1..): RUN_INDICATION online,
	                     * ALARM_INDICATION fault */
	char *equipment;    /* the equipment's own "name", else its id (malloc'd) */
	char *description;  /* from the site descriptor (malloc'd or NULL) */
	char *location;
};

struct site_item {
	uint8_t device, table, group, count;
	uint16_t address;
};

struct site_power_up {
	uint8_t device, table, count;
	uint16_t address;
	uint16_t words[2];
};

struct site_segment {
	bool used;
	uint32_t baud;
	uint8_t parity;    /* 0 none, 1 odd, 2 even */
	uint8_t stop_bits;
	uint16_t timeout_ms;
	uint8_t retries;
	uint16_t probe_s;
	struct site_device devices[SITE_MAX_DEVICES];
	uint8_t device_count;
	struct site_item items[SITE_MAX_ITEMS];
	uint16_t item_count;
	struct site_power_up power_up[SITE_MAX_POWER_UP];
	uint16_t power_up_count;
};

struct site {
	struct site_segment segments[SITE_SEGMENTS];
	struct site_variable *variables; /* malloc'd */
	uint16_t variable_count;
	char error[176];                 /* why site_compile failed */
};

/* Returns the equipment descriptor named name (malloc'd, NUL-terminated
 * JSON), or NULL if there is none. */
typedef char *(*site_load_fn)(const char *name, void *context);

/* Compiles a site descriptor. 0, or negative with site->error set. */
int site_compile(struct site *site, const char *json, site_load_fn load, void *context);
void site_free(struct site *site);

/* The variable's value from the words of its read item (at least its own
 * words): f32 bits, or 0/1 for a bool. */
uint32_t site_decode(const struct site_variable *v, const uint16_t *item_words);

/* The words to write for a value (f32 bits, or bit 0 for a bool). Returns
 * the number of words (1 or 2). */
uint8_t site_encode(const struct site_variable *v, uint32_t value, uint16_t words[2]);

#endif
