/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * See site.h.
 */
#include "site.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

#define DEVICE_NAME_MAX 30 /* so that "ioN-<device>.<variable>.set" fits Hakkas' 64 */

#define MAX_EQUIPMENT 16 /* different equipment descriptors in one site */
#define GROUPS 3

static const char *const group_names[GROUPS] = {"high", "normal", "low"};

struct equipment {
	char name[SITE_NAME_MAX + 1];
	cJSON *json;
	bool low_word_first;
	bool byte_swap;
	int max_gap;
};

struct compiler {
	struct site *site;
	site_load_fn load;
	void *context;
	struct equipment equipment[MAX_EQUIPMENT];
	int equipment_count;
	uint16_t capacity;      /* of site->variables */
	uint16_t next_device_parameter;
	char where[64];         /* "segment 1, device meter_main" */
};

static int fail(struct compiler *c, const char *format, ...)
{
	char message[96];
	va_list ap;
	va_start(ap, format);
	vsnprintf(message, sizeof(message), format, ap);
	va_end(ap);
	snprintf(c->site->error, sizeof(c->site->error), "%s%s%s", c->where,
		 c->where[0] ? ": " : "", message);
	return -1;
}

static bool valid_name(const char *s, size_t max)
{
	size_t n = strlen(s);
	if (n == 0 || n > max) {
		return false;
	}
	for (size_t i = 0; i < n; i++) {
		char ch = s[i];
		if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_')) {
			return false;
		}
	}
	return true;
}

/* An integer member, its default if absent. -1 on a wrong type or range. */
static int integer(struct compiler *c, const cJSON *o, const char *key, long dflt, long lo,
		   long hi, long *out)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
	if (v == NULL) {
		*out = dflt;
		return 0;
	}
	if (!cJSON_IsNumber(v) || v->valuedouble != floor(v->valuedouble) || v->valuedouble < lo ||
	    v->valuedouble > hi) {
		return fail(c, "'%s' must be an integer %ld-%ld", key, lo, hi);
	}
	*out = (long)v->valuedouble;
	return 0;
}

static int number(struct compiler *c, const cJSON *o, const char *key, double dflt, double *out)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
	if (v == NULL) {
		*out = dflt;
		return 0;
	}
	if (!cJSON_IsNumber(v)) {
		return fail(c, "'%s' must be a number", key);
	}
	*out = v->valuedouble;
	return 0;
}

static const char *string(const cJSON *o, const char *key)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
	return cJSON_IsString(v) ? v->valuestring : NULL;
}

/* The index of s in names, or -1. NULL s gives dflt. */
static int choice(const char *s, const char *const *names, int n, int dflt)
{
	if (s == NULL) {
		return dflt;
	}
	for (int i = 0; i < n; i++) {
		if (strcmp(s, names[i]) == 0) {
			return i;
		}
	}
	return -1;
}

/* A copy of s (NULL for NULL); false only without memory. */
static bool copy(struct compiler *c, const char *s, char **out)
{
	*out = NULL;
	if (s == NULL) {
		return true;
	}
	size_t n = strlen(s) + 1;
	*out = malloc(n);
	if (*out == NULL) {
		fail(c, "out of memory");
		return false;
	}
	memcpy(*out, s, n);
	return true;
}

/* A variable name of a scan, write or power-up list. */
static int variable_name(struct compiler *c, const char *device, const char *name)
{
	if (!valid_name(name, SITE_NAME_MAX)) {
		return fail(c, "'%s' is not 1-32 of a-z, 0-9, _", name);
	}
	if (strcmp(name, "online") == 0 || strcmp(name, "fault") == 0) {
		return fail(c, "'%s' is the name of the device's own status", name);
	}
	if (strlen(device) + 1 + strlen(name) > SITE_ID_MAX) {
		return fail(c, "'%s.%s' is longer than %d", device, name, SITE_ID_MAX);
	}
	return 0;
}

/* ---- Equipment -------------------------------------------------------- */

static struct equipment *equipment(struct compiler *c, const char *name)
{
	for (int i = 0; i < c->equipment_count; i++) {
		if (strcmp(c->equipment[i].name, name) == 0) {
			return &c->equipment[i];
		}
	}
	if (!valid_name(name, SITE_NAME_MAX)) {
		fail(c, "equipment name '%s' is not 1-32 of a-z, 0-9, _", name);
		return NULL;
	}
	if (c->equipment_count >= MAX_EQUIPMENT) {
		fail(c, "more than %d kinds of equipment", MAX_EQUIPMENT);
		return NULL;
	}
	char *text = c->load(name, c->context);
	if (text == NULL) {
		fail(c, "no equipment descriptor '%s'", name);
		return NULL;
	}
	cJSON *json = cJSON_Parse(text);
	free(text);
	if (!cJSON_IsObject(json) || !cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(json, "variables"))) {
		cJSON_Delete(json);
		fail(c, "equipment descriptor '%s' is not valid JSON with a 'variables' list", name);
		return NULL;
	}
	struct equipment *e = &c->equipment[c->equipment_count];
	memset(e, 0, sizeof(*e));
	strcpy(e->name, name);
	e->json = json;
	static const char *const word_orders[] = {"high_first", "low_first"};
	static const char *const byte_orders[] = {"big", "little"};
	int w = choice(string(json, "word_order"), word_orders, 2, 0);
	int b = choice(string(json, "byte_order"), byte_orders, 2, 0);
	long gap;
	if (w < 0 || b < 0) {
		cJSON_Delete(json);
		fail(c, "equipment '%s': word_order high_first|low_first, byte_order big|little", name);
		return NULL;
	}
	if (integer(c, json, "max_gap", 0, 0, SITE_MAX_ITEM_COUNT, &gap) < 0) {
		cJSON_Delete(json);
		return NULL;
	}
	e->low_word_first = w == 1;
	e->byte_swap = b == 1;
	e->max_gap = (int)gap;
	c->equipment_count++;
	return e;
}

static const cJSON *equipment_variable(const struct equipment *e, const char *id)
{
	const cJSON *v;
	cJSON_ArrayForEach(v, cJSON_GetObjectItemCaseSensitive(e->json, "variables")) {
		const char *vid = string(v, "id");
		if (vid != NULL && strcmp(vid, id) == 0) {
			return v;
		}
	}
	return NULL;
}

static uint8_t words_of(const struct site_variable *v)
{
	if (v->table == SITE_COIL || v->table == SITE_DISCRETE) {
		return 1;
	}
	return v->type == SITE_U32 || v->type == SITE_I32 || v->type == SITE_F32 ? 2 : 1;
}

static bool writable_table(uint8_t table)
{
	return table == SITE_COIL || table == SITE_HOLDING;
}

/* Fills v (all but id, segment, device, parameter, flags) from the
 * equipment's variable id. */
static int describe(struct compiler *c, const struct equipment *e, const char *id,
		    struct site_variable *v, bool *may_write)
{
	static const char *const tables[] = {"coil", "discrete", "input", "holding"};
	static const char *const types[] = {"bool", "u16", "i16", "u32", "i32", "f32"};
	static const char *const accesses[] = {"r", "rw", "w"};
	static const char *const word_orders[] = {"high_first", "low_first"};
	const cJSON *d = equipment_variable(e, id);
	if (d == NULL) {
		return fail(c, "'%s' is not a variable of equipment '%s'", id, e->name);
	}
	int table = choice(string(d, "table"), tables, 4, -1);
	if (table < 0) {
		return fail(c, "'%s': table must be coil, discrete, input or holding", id);
	}
	bool bits = table == SITE_COIL || table == SITE_DISCRETE;
	int type = choice(string(d, "type"), types, 6, bits ? SITE_BOOL : SITE_U16);
	if (type < 0 || (bits && type != SITE_BOOL)) {
		return fail(c, "'%s': type must be %s", id,
			    bits ? "bool" : "bool, u16, i16, u32, i32 or f32");
	}
	int access = choice(string(d, "access"), accesses, 3, 0);
	if (access < 0) {
		return fail(c, "'%s': access must be r, rw or w", id);
	}
	int order = choice(string(d, "word_order"), word_orders, 2, e->low_word_first ? 1 : 0);
	long address, bit;
	double scale, offset;
	if (integer(c, d, "address", -1, 0, 65535, &address) < 0 ||
	    integer(c, d, "bit", -1, -1, 15, &bit) < 0 || number(c, d, "scale", 1.0, &scale) < 0 ||
	    number(c, d, "offset", 0.0, &offset) < 0) {
		return -1;
	}
	if (address < 0) {
		return fail(c, "'%s' has no address", id);
	}
	if (order < 0 || scale == 0.0 || (bit >= 0 && (bits || type != SITE_BOOL))) {
		return fail(c, "'%s': bad word_order, scale 0, or a bit on other than a bool register",
			    id);
	}
	v->table = (uint8_t)table;
	v->type = (uint8_t)type;
	v->bit = (int8_t)bit;
	v->address = (uint16_t)address;
	v->scale = (float)scale;
	v->offset = (float)offset;
	v->flags = (uint8_t)((order == 1 ? SITE_LOW_WORD_FIRST : 0) |
			     (e->byte_swap ? SITE_BYTE_SWAP : 0));
	if ((uint32_t)v->address + words_of(v) > 0x10000u) {
		return fail(c, "'%s' runs past address 65535", id);
	}
	double min, max;
	if (number(c, d, "min", NAN, &min) < 0 || number(c, d, "max", NAN, &max) < 0) {
		return -1;
	}
	v->min = (float)min;
	v->max = (float)max;
	v->unit = (char *)string(d, "unit");               /* borrowed: see keep() */
	v->description = (char *)string(d, "description");
	*may_write = access != 0 && writable_table(v->table) && v->bit < 0;
	return 0;
}

/* Makes the borrowed strings describe() left in v the variable's own. */
static bool keep(struct compiler *c, struct site_variable *v)
{
	const char *unit = v->unit, *description = v->description;
	v->unit = v->description = NULL;
	return copy(c, unit, &v->unit) && copy(c, description, &v->description);
}

/* ---- Variables ---------------------------------------------------------- */

static struct site_variable *add_variable(struct compiler *c)
{
	struct site *s = c->site;
	if (s->variable_count >= c->capacity) {
		uint16_t capacity = c->capacity ? (uint16_t)(c->capacity * 2) : 32;
		struct site_variable *grown = realloc(s->variables, capacity * sizeof(*grown));
		if (grown == NULL) {
			fail(c, "out of memory");
			return NULL;
		}
		s->variables = grown;
		c->capacity = capacity;
	}
	struct site_variable *v = &s->variables[s->variable_count++];
	memset(v, 0, sizeof(*v));
	v->parameter = s->variable_count;
	return v;
}

/* The variable of a device by its equipment id, or NULL. */
static struct site_variable *find(struct site *s, uint8_t segment, uint8_t device, const char *id,
				  size_t prefix)
{
	for (uint16_t i = 0; i < s->variable_count; i++) {
		struct site_variable *v = &s->variables[i];
		if (v->segment == segment && v->device == device && strcmp(v->id + prefix, id) == 0) {
			return v;
		}
	}
	return NULL;
}

/* ---- Read items ---------------------------------------------------------- */

/* Merges a device's scanned variables of one group and table into read
 * items: consecutive (or within max_gap) and at most SITE_MAX_ITEM_COUNT long. */
static int merge(struct compiler *c, struct site_segment *seg, uint8_t segment, uint8_t device,
		 uint8_t group, uint8_t table, const uint8_t *groups, uint16_t first, int max_gap)
{
	struct site *s = c->site;
	uint16_t order[256];
	uint16_t n = 0;
	for (uint16_t i = first; i < s->variable_count; i++) {
		struct site_variable *v = &s->variables[i];
		if (v->segment == segment && v->device == device && (v->flags & SITE_SCANNED) &&
		    groups[i - first] == group && v->table == table) {
			if (n >= 256) {
				return fail(c, "more than 256 variables in one scan group and table");
			}
			/* Insertion sort by address. */
			uint16_t k = n++;
			while (k > 0 && s->variables[order[k - 1]].address > v->address) {
				order[k] = order[k - 1];
				k--;
			}
			order[k] = i;
		}
	}
	uint16_t run = 0;
	while (run < n) {
		const struct site_variable *v0 = &s->variables[order[run]];
		uint32_t start = v0->address;
		uint32_t end = start + words_of(v0);
		uint16_t next = (uint16_t)(run + 1);
		while (next < n) {
			const struct site_variable *v = &s->variables[order[next]];
			uint32_t v_end = v->address + words_of(v);
			uint32_t new_end = v_end > end ? v_end : end;
			if (v->address > end + (uint32_t)max_gap || new_end - start > SITE_MAX_ITEM_COUNT) {
				break;
			}
			end = new_end;
			next++;
		}
		if (seg->item_count >= SITE_MAX_ITEMS) {
			return fail(c, "more than %d read requests on the segment", SITE_MAX_ITEMS);
		}
		struct site_item *it = &seg->items[seg->item_count];
		it->device = device;
		it->table = table;
		it->group = group;
		it->count = (uint8_t)(end - start);
		it->address = (uint16_t)start;
		for (uint16_t k = run; k < next; k++) {
			struct site_variable *v = &s->variables[order[k]];
			v->item = seg->item_count;
			v->word = (uint8_t)(v->address - start);
		}
		seg->item_count++;
		run = next;
	}
	return 0;
}

/* ---- Devices ---------------------------------------------------------- */

static uint32_t f32_bits(float f)
{
	uint32_t bits;
	memcpy(&bits, &f, sizeof(bits));
	return bits;
}

static int device(struct compiler *c, struct site_segment *seg, uint8_t segment,
		  const cJSON *d, long default_resend)
{
	struct site *s = c->site;
	const char *name = string(d, "name");
	const char *kind = string(d, "equipment");
	snprintf(c->where, sizeof(c->where), "segment %u, device %s", segment + 1,
		 name ? name : "(no name)");
	if (name == NULL || !valid_name(name, DEVICE_NAME_MAX)) {
		return fail(c, "'name' must be 1-%d of a-z, 0-9, _", DEVICE_NAME_MAX);
	}
	for (uint8_t sg = 0; sg < SITE_SEGMENTS; sg++) {
		for (uint8_t i = 0; i < s->segments[sg].device_count; i++) {
			if (strcmp(s->segments[sg].devices[i].name, name) == 0) {
				return fail(c, "the name is used twice in the site");
			}
		}
	}
	if (kind == NULL) {
		return fail(c, "no 'equipment'");
	}
	struct equipment *e = equipment(c, kind);
	if (e == NULL) {
		return -1;
	}
	long unit, resend;
	if (integer(c, d, "address", -1, 1, 247, &unit) < 0 ||
	    integer(c, d, "resend_after_min", default_resend, 0, 65535, &resend) < 0) {
		return -1;
	}
	if (unit < 0) {
		return fail(c, "no Modbus 'address'");
	}
	for (uint8_t i = 0; i < seg->device_count; i++) {
		if (seg->devices[i].unit == unit) {
			return fail(c, "Modbus address %ld is used twice on the segment", unit);
		}
	}
	if (seg->device_count >= SITE_MAX_DEVICES) {
		return fail(c, "more than %d devices on the segment", SITE_MAX_DEVICES);
	}
	uint8_t index = seg->device_count++;
	struct site_device *sd = &seg->devices[index];
	strcpy(sd->name, name);
	sd->unit = (uint8_t)unit;
	sd->resend_after_min = (uint16_t)resend;
	sd->parameter = ++c->next_device_parameter;
	const char *equipment_name = string(e->json, "name");
	if (!copy(c, equipment_name ? equipment_name : e->name, &sd->equipment) ||
	    !copy(c, string(d, "description"), &sd->description) ||
	    !copy(c, string(d, "location"), &sd->location)) {
		return -1;
	}
	size_t prefix = strlen(name) + 1;

	/* Scanned variables, in the order of the scan lists. */
	uint16_t first = s->variable_count;
	uint8_t groups[256];
	const cJSON *scan = cJSON_GetObjectItemCaseSensitive(d, "scan");
	for (uint8_t g = 0; g < GROUPS; g++) {
		const cJSON *id;
		cJSON_ArrayForEach(id, cJSON_GetObjectItemCaseSensitive(scan, group_names[g])) {
			if (!cJSON_IsString(id)) {
				return fail(c, "scan.%s must list variable names", group_names[g]);
			}
			if (variable_name(c, name, id->valuestring) < 0) {
				return -1;
			}
			if (find(s, segment, index, id->valuestring, prefix) != NULL) {
				return fail(c, "'%s' is scanned twice", id->valuestring);
			}
			if (s->variable_count - first >= 256) {
				return fail(c, "more than 256 variables");
			}
			struct site_variable *v = add_variable(c);
			bool may_write;
			if (v == NULL || describe(c, e, id->valuestring, v, &may_write) < 0 ||
			    !keep(c, v)) {
				return -1;
			}
			snprintf(v->id, sizeof(v->id), "%s.%s", name, id->valuestring);
			v->segment = segment;
			v->device = index;
			v->flags |= SITE_SCANNED;
			groups[v - &s->variables[first]] = g;
		}
	}
	/* Written variables: scanned ones become outputs too. */
	const cJSON *id;
	cJSON_ArrayForEach(id, cJSON_GetObjectItemCaseSensitive(d, "write")) {
		if (!cJSON_IsString(id)) {
			return fail(c, "write must list variable names");
		}
		struct site_variable probe = {0};
		bool may_write;
		if (variable_name(c, name, id->valuestring) < 0 ||
		    describe(c, e, id->valuestring, &probe, &may_write) < 0) {
			return -1;
		}
		if (!may_write) {
			return fail(c, "'%s' cannot be written (access, table, or a register bit)",
				    id->valuestring);
		}
		struct site_variable *v = find(s, segment, index, id->valuestring, prefix);
		if (v == NULL) {
			v = add_variable(c);
			if (v == NULL) {
				return -1;
			}
			uint16_t parameter = v->parameter;
			*v = probe;
			v->parameter = parameter;
			if (!keep(c, v)) {
				return -1;
			}
			snprintf(v->id, sizeof(v->id), "%s.%s", name, id->valuestring);
			v->segment = segment;
			v->device = index;
		}
		v->flags |= SITE_WRITABLE;
	}
	/* Power-up values. */
	const cJSON *p;
	cJSON_ArrayForEach(p, cJSON_GetObjectItemCaseSensitive(d, "power_up")) {
		struct site_variable v = {0};
		bool may_write;
		if (describe(c, e, p->string, &v, &may_write) < 0) {
			return -1;
		}
		if (!may_write) {
			return fail(c, "power_up: '%s' cannot be written", p->string);
		}
		if (!cJSON_IsNumber(p) && !cJSON_IsBool(p)) {
			return fail(c, "power_up: '%s' must be a number or true/false", p->string);
		}
		if (seg->power_up_count >= SITE_MAX_POWER_UP) {
			return fail(c, "more than %d power-up values on the segment", SITE_MAX_POWER_UP);
		}
		uint32_t value = v.type == SITE_BOOL
					 ? (uint32_t)(cJSON_IsTrue(p) || (cJSON_IsNumber(p) && p->valuedouble != 0))
					 : f32_bits((float)(cJSON_IsBool(p) ? cJSON_IsTrue(p) : p->valuedouble));
		struct site_power_up *pu = &seg->power_up[seg->power_up_count++];
		pu->device = index;
		pu->table = v.table;
		pu->address = v.address;
		pu->count = site_encode(&v, value, pu->words);
	}
	/* Read items. */
	for (uint8_t g = 0; g < GROUPS; g++) {
		for (uint8_t t = 0; t < 4; t++) {
			if (merge(c, seg, segment, index, g, t, groups, first, e->max_gap) < 0) {
				return -1;
			}
		}
	}
	return 0;
}

static int segment(struct compiler *c, const cJSON *j)
{
	static const char *const parities[] = {"none", "odd", "even"};
	long port, baud, stop, timeout, retries, probe, resend;
	snprintf(c->where, sizeof(c->where), "segment");
	if (integer(c, j, "port", -1, 1, SITE_SEGMENTS, &port) < 0) {
		return -1;
	}
	if (port < 0) {
		return fail(c, "no 'port' (1 or 2)");
	}
	snprintf(c->where, sizeof(c->where), "segment %ld", port);
	struct site_segment *seg = &c->site->segments[port - 1];
	if (seg->used) {
		return fail(c, "port %ld is described twice", port);
	}
	const cJSON *serial = cJSON_GetObjectItemCaseSensitive(j, "serial");
	int parity = choice(string(serial, "parity"), parities, 3, 2);
	if (integer(c, serial, "baud", 9600, 1200, 115200, &baud) < 0 ||
	    integer(c, serial, "stop_bits", 1, 1, 2, &stop) < 0 ||
	    integer(c, j, "timeout_ms", 200, 10, 2000, &timeout) < 0 ||
	    integer(c, j, "retries", 1, 0, 3, &retries) < 0 ||
	    integer(c, j, "probe_s", 10, 1, 3600, &probe) < 0 ||
	    integer(c, j, "resend_after_min", 10, 0, 65535, &resend) < 0) {
		return -1;
	}
	if (parity < 0) {
		return fail(c, "parity must be none, odd or even");
	}
	seg->used = true;
	seg->baud = (uint32_t)baud;
	seg->parity = (uint8_t)parity;
	seg->stop_bits = (uint8_t)stop;
	seg->timeout_ms = (uint16_t)timeout;
	seg->retries = (uint8_t)retries;
	seg->probe_s = (uint16_t)probe;
	const cJSON *d;
	cJSON_ArrayForEach(d, cJSON_GetObjectItemCaseSensitive(j, "devices")) {
		if (device(c, seg, (uint8_t)(port - 1), d, resend) < 0) {
			return -1;
		}
	}
	return 0;
}

int site_compile(struct site *site, const char *json, site_load_fn load, void *context)
{
	memset(site, 0, sizeof(*site));
	struct compiler *c = calloc(1, sizeof(*c));
	if (c == NULL) {
		snprintf(site->error, sizeof(site->error), "out of memory");
		return -1;
	}
	c->site = site;
	c->load = load;
	c->context = context;
	int ret = 0;
	cJSON *root = cJSON_Parse(json);
	const cJSON *segments = cJSON_GetObjectItemCaseSensitive(root, "segments");
	if (!cJSON_IsArray(segments)) {
		ret = fail(c, "the site descriptor is not valid JSON with a 'segments' list");
	} else {
		const cJSON *j;
		cJSON_ArrayForEach(j, segments) {
			if ((ret = segment(c, j)) < 0) {
				break;
			}
		}
	}
	cJSON_Delete(root);
	for (int i = 0; i < c->equipment_count; i++) {
		cJSON_Delete(c->equipment[i].json);
	}
	free(c);
	if (ret < 0) {
		char error[sizeof(site->error)];
		memcpy(error, site->error, sizeof(error));
		site_free(site);
		memcpy(site->error, error, sizeof(error));
	}
	return ret;
}

void site_free(struct site *site)
{
	for (uint16_t i = 0; i < site->variable_count; i++) {
		free(site->variables[i].unit);
		free(site->variables[i].description);
	}
	for (uint8_t sg = 0; sg < SITE_SEGMENTS; sg++) {
		for (uint8_t d = 0; d < site->segments[sg].device_count; d++) {
			free(site->segments[sg].devices[d].equipment);
			free(site->segments[sg].devices[d].description);
			free(site->segments[sg].devices[d].location);
		}
	}
	free(site->variables);
	memset(site, 0, sizeof(*site));
}

/* ---- Values ------------------------------------------------------------ */

static uint16_t swap(uint16_t w)
{
	return (uint16_t)(w << 8 | w >> 8);
}

uint32_t site_decode(const struct site_variable *v, const uint16_t *item_words)
{
	const uint16_t *w = &item_words[v->word];
	if (v->table == SITE_COIL || v->table == SITE_DISCRETE) {
		return w[0] ? 1u : 0u;
	}
	uint16_t r0 = v->flags & SITE_BYTE_SWAP ? swap(w[0]) : w[0];
	if (v->type == SITE_BOOL) {
		return v->bit >= 0 ? (r0 >> v->bit) & 1u : r0 != 0;
	}
	float x;
	if (words_of(v) == 2) {
		uint16_t r1 = v->flags & SITE_BYTE_SWAP ? swap(w[1]) : w[1];
		uint32_t raw = v->flags & SITE_LOW_WORD_FIRST ? (uint32_t)r1 << 16 | r0
							      : (uint32_t)r0 << 16 | r1;
		if (v->type == SITE_F32) {
			memcpy(&x, &raw, sizeof(x));
		} else if (v->type == SITE_I32) {
			x = (float)(int32_t)raw;
		} else {
			x = (float)raw;
		}
	} else {
		x = v->type == SITE_I16 ? (float)(int16_t)r0 : (float)r0;
	}
	return f32_bits(x * v->scale + v->offset);
}

static double clamp(double x, double lo, double hi)
{
	return x < lo ? lo : x > hi ? hi : x;
}

uint8_t site_encode(const struct site_variable *v, uint32_t value, uint16_t words[2])
{
	if (v->type == SITE_BOOL) {
		words[0] = value & 1u;
		return 1;
	}
	float f;
	memcpy(&f, &value, sizeof(f));
	double raw = ((double)f - (double)v->offset) / (double)v->scale;
	if (isnan(raw)) {
		raw = 0;
	}
	uint32_t bits = 0;
	switch (v->type) {
	case SITE_U16:
		words[0] = (uint16_t)lround(clamp(raw, 0, 65535));
		break;
	case SITE_I16:
		words[0] = (uint16_t)(int16_t)lround(clamp(raw, -32768, 32767));
		break;
	case SITE_U32:
		bits = (uint32_t)llround(clamp(raw, 0, 4294967295.0));
		break;
	case SITE_I32:
		bits = (uint32_t)(int32_t)llround(clamp(raw, -2147483648.0, 2147483647.0));
		break;
	default: /* SITE_F32 */
		bits = f32_bits((float)raw);
		break;
	}
	uint8_t n = words_of(v);
	if (n == 2) {
		uint16_t hi = (uint16_t)(bits >> 16), lo = (uint16_t)bits;
		words[0] = v->flags & SITE_LOW_WORD_FIRST ? lo : hi;
		words[1] = v->flags & SITE_LOW_WORD_FIRST ? hi : lo;
	}
	if (v->flags & SITE_BYTE_SWAP) {
		for (uint8_t i = 0; i < n; i++) {
			words[i] = swap(words[i]);
		}
	}
	return n;
}
