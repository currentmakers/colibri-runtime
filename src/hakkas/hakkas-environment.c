/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * The Colibri environment for Hakkas (hakkas/specifications/04-drivers.md
 * §0, §1). See colibri/hakkas-environment.h.
 *
 * Ports are named per slot, io<n>-<channel group> (04 §1: the label printed on the carrier, IO1-IO7), from each
 * module's descriptor in its EEPROM (colibri-sdk/module-descriptor.md). An
 * RS485U's Modbus devices add theirs from its site descriptor (add_site_ports,
 * colibri-manifest/modbus-remote-io.md): io<n>-<device>.<variable> for a
 * value read, ...<variable>.set for a write, <device>.online and .fault.
 * Sensor values: the environment subscribes to each sensor channel's event
 * and pushes the value into Hakkas' sink from the event thread. Actuator
 * writes: published as the channel's event without waiting, which the
 * event thread hands to the driver.
 *
 * The carrier is a Colibri 8 rev B, hard-coded until the carrier has an
 * identity store of its own (zephyr-cm/specifications/tasks.md T3.7); its
 * pictures and slot places are those of the Colibri emulator's carrier
 * definition (hakkas/emulators/colibri/data/carriers/colibri_8), so the
 * device view matches the emulator's.
 */
#include "colibri/hakkas-environment.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/data/json.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/sys/util.h>

#include "colibri-sdk/colibri-events.h"
#include "colibri/events.h"
#include "colibri/slots.h"
#ifdef COLIBRI_REMOTE_IO
#include "colibri/remote-io.h"
#include "../modbus/site.h"
#endif

#include "system/log.h"

/* ---- The module descriptor (colibri-sdk/module-descriptor.md) ----------- */

#define DESCRIPTOR_CHANNELS_MAX 16
#define DESCRIPTOR_POSITIONS_MAX 32

/* Numbers as double: as float, 0.2415 became 0.24150000512599945. */
struct d_crop {
	double x, y, w, h;
};

struct d_picture {
	const char *url;
	int32_t rotation;
	struct d_crop crop;
};

struct d_event {
	const char *type;
	int32_t parameter;
	const char *encoding;
};

struct d_channel {
	const char *id;
	const char *direction;
	const char *type;
	int32_t count;
	const char *unit;
	double min, max;
	const char *description;
	struct d_event event;
};

struct d_position {
	const char *channel;
	int32_t index;
	double x, y;
};

struct d_module {
	const char *type;
	const char *description;
	struct d_channel channels[DESCRIPTOR_CHANNELS_MAX];
	size_t channels_len;
	struct d_picture picture;
	struct d_position positions[DESCRIPTOR_POSITIONS_MAX];
	size_t positions_len;
};

static const struct json_obj_descr crop_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct d_crop, x, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct d_crop, y, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct d_crop, w, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct d_crop, h, JSON_TOK_DOUBLE_FP),
};

static const struct json_obj_descr picture_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct d_picture, url, JSON_TOK_STRING),
	JSON_OBJ_DESCR_PRIM(struct d_picture, rotation, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_OBJECT(struct d_picture, crop, crop_descr),
};

static const struct json_obj_descr event_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct d_event, type, JSON_TOK_STRING),
	JSON_OBJ_DESCR_PRIM(struct d_event, parameter, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct d_event, encoding, JSON_TOK_STRING),
};

static const struct json_obj_descr channel_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct d_channel, id, JSON_TOK_STRING),
	JSON_OBJ_DESCR_PRIM(struct d_channel, direction, JSON_TOK_STRING),
	JSON_OBJ_DESCR_PRIM(struct d_channel, type, JSON_TOK_STRING),
	JSON_OBJ_DESCR_PRIM(struct d_channel, count, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct d_channel, unit, JSON_TOK_STRING),
	JSON_OBJ_DESCR_PRIM(struct d_channel, min, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct d_channel, max, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct d_channel, description, JSON_TOK_STRING),
	JSON_OBJ_DESCR_OBJECT(struct d_channel, event, event_descr),
};

static const struct json_obj_descr position_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct d_position, channel, JSON_TOK_STRING),
	JSON_OBJ_DESCR_PRIM(struct d_position, index, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct d_position, x, JSON_TOK_DOUBLE_FP),
	JSON_OBJ_DESCR_PRIM(struct d_position, y, JSON_TOK_DOUBLE_FP),
};

static const struct json_obj_descr module_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct d_module, type, JSON_TOK_STRING),
	JSON_OBJ_DESCR_PRIM(struct d_module, description, JSON_TOK_STRING),
	JSON_OBJ_DESCR_OBJ_ARRAY(struct d_module, channels, DESCRIPTOR_CHANNELS_MAX, channels_len,
				 channel_descr, ARRAY_SIZE(channel_descr)),
	JSON_OBJ_DESCR_OBJECT(struct d_module, picture, picture_descr),
	JSON_OBJ_DESCR_OBJ_ARRAY(struct d_module, positions, DESCRIPTOR_POSITIONS_MAX, positions_len,
				 position_descr, ARRAY_SIZE(position_descr)),
};
#define MODULE_TYPE_DECODED BIT(0)
#define MODULE_PICTURE_DECODED BIT(3)

/* The event type names of a descriptor: COLIBRI_EVENT_TYPE_<NAME>. */
static const struct {
	const char *name;
	uint16_t type;
} event_types[] = {
	{"error_code", COLIBRI_EVENT_TYPE_ERROR_CODE},
	{"config", COLIBRI_EVENT_TYPE_CONFIG},
	{"time_period", COLIBRI_EVENT_TYPE_TIME_PERIOD},
	{"measured_value", COLIBRI_EVENT_TYPE_MEASURED_VALUE},
	{"output", COLIBRI_EVENT_TYPE_OUTPUT},
	{"setpoint", COLIBRI_EVENT_TYPE_SETPOINT},
	{"computed_value", COLIBRI_EVENT_TYPE_COMPUTED_VALUE},
	{"counter", COLIBRI_EVENT_TYPE_COUNTER},
	{"alarm_indication", COLIBRI_EVENT_TYPE_ALARM_INDICATION},
	{"min_value", COLIBRI_EVENT_TYPE_MIN_VALUE},
	{"max_value", COLIBRI_EVENT_TYPE_MAX_VALUE},
	{"low_threshold", COLIBRI_EVENT_TYPE_LOW_THRESHOLD},
	{"high_threshold", COLIBRI_EVENT_TYPE_HIGH_THRESHOLD},
	{"run_indication", COLIBRI_EVENT_TYPE_RUN_INDICATION},
	{"rgb_indicator", COLIBRI_EVENT_TYPE_RGB_INDICATOR},
	{"time", COLIBRI_EVENT_TYPE_TIME},
	{"modbus_update", COLIBRI_EVENT_TYPE_MODBUS_UPDATE},
	{"mqtt", COLIBRI_EVENT_TYPE_MQTT},
	{"lua_updated", COLIBRI_EVENT_TYPE_LUA_UPDATED},
};

enum encoding {
	ENC_F32,
	ENC_I32,
	ENC_U32,
	ENC_BIT,
};

/* ---- The environment ---------------------------------------------------- */

/* How one port's channels travel as events. */
typedef struct {
	uint8_t slot;
	uint16_t event_type;
	uint16_t first; /* the event parameter of channel 1 */
	uint8_t encoding;
	uint32_t channels; /* 1 for a port that is not addressable */
} Route;

typedef struct {
	HakkasEnvironment env;
	HakkasEnvDescription d;
	HakkasEnvCarrier carrier;
	HakkasEnvMcu mcu;
	HakkasEnvComm comm;
	HakkasEnvIp ip;
	char ip_address[NET_IPV4_ADDR_LEN];
	char mac[18];
	HakkasEnvPort *in_ports, *out_ports;
	Route *in_routes, *out_routes;
	size_t in_cap, out_cap;
	HakkasEnvModule modules[MAX_SLOTS];
	char serials[MAX_SLOTS][11];
	char revisions[MAX_SLOTS][5];
	char carrier_serial[11];

	/* Sensor delivery: the sink between start and stop, guarded by lock
	 * (the event thread pushes, the engine thread stops). */
	struct k_mutex lock;
	HakkasEnvSink *sink;
	void **subscriptions;
	size_t subscription_count;
	uint32_t dropped_writes; /* the event queue was full */
} Colibri;

static Colibri colibri;
static struct d_module parsed; /* one descriptor at a time, at create */

static const uint32_t builtin_slots[] = {0};

static const HakkasEnvPower power = {
	.has_voltage_min = true, .voltage_min = 7,
	.has_voltage_max = true, .voltage_max = 30,
	.ac = true, .dc = true,
	.has_current = true, .current = 2.0,
};

static const HakkasEnvPlace io_places[] = {
	{.slot = 1, .x = 0.2639, .y = 0.3249, .w = 0.0879, .h = 0.3695},
	{.slot = 2, .x = 0.3566, .y = 0.3249, .w = 0.0879, .h = 0.3695},
	{.slot = 3, .x = 0.4494, .y = 0.3249, .w = 0.0879, .h = 0.3695},
	{.slot = 4, .x = 0.542, .y = 0.3249, .w = 0.0879, .h = 0.3695},
	{.slot = 5, .x = 0.6349, .y = 0.3249, .w = 0.0879, .h = 0.3695},
	{.slot = 6, .x = 0.7275, .y = 0.3249, .w = 0.0879, .h = 0.3695},
	{.slot = 7, .x = 0.8202, .y = 0.3249, .w = 0.0879, .h = 0.3695},
};
static const HakkasEnvPlace comm_places[] = {
	{.slot = 1, .x = 0.0593, .y = 0.3249, .w = 0.0879, .h = 0.3695},
};
static const HakkasEnvPlace mcu_place = {.x = 0.1711, .y = 0.3249, .w = 0.0879, .h = 0.3695};

/* The MCU modules (04 §1), by board name. */
static const struct {
	const char *type, *name, *url;
} mcus[] = {
	{"colibri_mcu2", "Colibri MCU2",
	 "https://currentmakers.com/data/products/colibri/renders/colibri_mcu2-rev_C_top_render.png"},
	{"colibri_mcu6", "Colibri MCU6",
	 "https://currentmakers.com/data/products/colibri/renders/colibri_mcu6-rev_A_top_render.png"},
	{"colibri_mcu7", "Colibri MCU7",
	 "https://currentmakers.com/data/products/colibri/renders/colibri_mcu7-rev_A_top_render.png"},
};

/* ---- Building the description ------------------------------------------- */

static bool grow(void **array, size_t *cap, size_t count, size_t size)
{
	if (count < *cap)
		return true;
	size_t n = *cap == 0 ? 16 : *cap * 2;
	void *p = realloc(*array, n * size);
	if (p == NULL)
		return false;
	*array = p;
	*cap = n;
	return true;
}

static char *format(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	char *s = malloc(n + 1);
	if (s == NULL)
		return NULL;
	va_start(ap, fmt);
	vsnprintf(s, n + 1, fmt, ap);
	va_end(ap);
	return s;
}

static bool event_type(const char *name, uint16_t *out)
{
	for (size_t i = 0; i < ARRAY_SIZE(event_types); i++) {
		if (strcmp(event_types[i].name, name) == 0) {
			*out = event_types[i].type;
			return true;
		}
	}
	return false;
}

/* "Colibri AIV" -> "colibri_aiv": the type of a module without a descriptor. */
static char *type_from_name(const char *name)
{
	char *s = strdup(name);
	if (s == NULL)
		return NULL;
	for (char *p = s; *p; p++)
		*p = *p == ' ' ? '_' : (char)tolower((unsigned char)*p);
	return s;
}

static void revision_text(uint32_t revision, char out[5])
{
	memcpy(out, &revision, 4);
	out[4] = '\0';
	for (int i = 0; i < 4; i++) {
		if (out[i] != '\0' && !isprint((unsigned char)out[i]))
			out[i] = '?';
	}
}

/* Parses a slot's descriptor into `parsed`, defaults filled in. False
 * (logged) if it does not parse. */
static bool parse_descriptor(uint8_t slot, char *json, size_t len, int64_t *decoded)
{
	memset(&parsed, 0, sizeof(parsed));
	parsed.picture.crop.w = NAN;
	for (size_t i = 0; i < DESCRIPTOR_CHANNELS_MAX; i++) {
		parsed.channels[i].min = NAN;
		parsed.channels[i].max = NAN;
		parsed.channels[i].event.parameter = -1;
	}
	for (size_t i = 0; i < DESCRIPTOR_POSITIONS_MAX; i++) {
		parsed.positions[i].x = NAN;
		parsed.positions[i].y = NAN;
	}
	*decoded = json_obj_parse(json, len, module_descr, ARRAY_SIZE(module_descr), &parsed);
	if (*decoded < 0 || !(*decoded & MODULE_TYPE_DECODED)) {
		log_warn("environment: slot %u: module descriptor does not parse (%lld): no channels",
			 slot, (long long)*decoded);
		return false;
	}
	return true;
}

/* Adds the descriptor's channel c of slot as a port; false only without
 * memory. A channel the description cannot take is skipped (logged). */
static bool add_port(Colibri *e, uint8_t slot, const struct d_channel *c, HakkasEnvModule *m,
		     const char **ids)
{
	bool output = c->direction != NULL && strcmp(c->direction, "output") == 0;
	bool input = c->direction != NULL && strcmp(c->direction, "input") == 0;
	bool is_bool = c->type != NULL && strcmp(c->type, "bool") == 0;
	bool is_number = c->type != NULL && strcmp(c->type, "number") == 0;
	if (c->id == NULL || (!input && !output) || (!is_bool && !is_number)) {
		log_warn("environment: slot %u: channel %s: expected an id, a direction and a type: skipped",
			 slot, c->id != NULL ? c->id : "?");
		return true;
	}
	uint32_t count = c->count <= 0 ? 1 : (uint32_t)c->count;
	uint16_t type = output ? COLIBRI_EVENT_TYPE_OUTPUT : COLIBRI_EVENT_TYPE_MEASURED_VALUE;
	if (c->event.type != NULL && !event_type(c->event.type, &type)) {
		log_warn("environment: slot %u: channel %s: unknown event type %s: skipped", slot, c->id,
			 c->event.type);
		return true;
	}
	uint8_t encoding = is_bool ? ENC_BIT : ENC_F32;
	if (c->event.encoding != NULL) {
		if (strcmp(c->event.encoding, "f32") == 0)
			encoding = ENC_F32;
		else if (strcmp(c->event.encoding, "i32") == 0)
			encoding = ENC_I32;
		else if (strcmp(c->event.encoding, "u32") == 0)
			encoding = ENC_U32;
		else if (strcmp(c->event.encoding, "bit") == 0)
			encoding = ENC_BIT;
		else {
			log_warn("environment: slot %u: channel %s: unknown encoding %s: skipped", slot,
				 c->id, c->event.encoding);
			return true;
		}
	}
	int32_t first = c->event.parameter < 0 ? 1 : c->event.parameter;
	if (first + count - 1 > UINT16_MAX) {
		log_warn("environment: slot %u: channel %s: event parameters beyond 65535: skipped", slot,
			 c->id);
		return true;
	}

	char *id = format("io%u-%s", slot, c->id);
	if (id == NULL)
		return false;
	HakkasEnvPort **ports = output ? &e->in_ports : &e->out_ports;
	Route **routes = output ? &e->in_routes : &e->out_routes;
	size_t *n = output ? &e->d.in_port_count : &e->d.out_port_count;
	size_t *cap = output ? &e->in_cap : &e->out_cap;
	size_t old_cap = *cap;
	if (!grow((void **)ports, cap, *n, sizeof(HakkasEnvPort)))
		return false;
	if (*cap != old_cap) {
		size_t route_cap = old_cap;
		if (!grow((void **)routes, &route_cap, *n, sizeof(Route)))
			return false;
	}
	(*ports)[*n] = (HakkasEnvPort){
		.id = id,
		.type = is_bool ? HAKKAS_ENV_BOOL : HAKKAS_ENV_NUMBER,
		.description = c->description,
		.unit = c->unit,
		.has_min = !isnan(c->min),
		.min = c->min,
		.has_max = !isnan(c->max),
		.max = c->max,
		.addressable = count > 1,
		.count = count > 1 ? count : 0,
	};
	(*routes)[*n] = (Route){.slot = slot, .event_type = type, .first = (uint16_t)first,
				.encoding = encoding, .channels = count};
	(*n)++;
	ids[m->port_count++] = id;
	return true;
}

#ifdef COLIBRI_REMOTE_IO
/* The ports of an RS485U's Modbus devices (none without a site). */
static size_t site_port_count(const struct site *site)
{
	size_t n = 0;
	for (uint8_t sg = 0; site != NULL && sg < SITE_SEGMENTS; sg++)
		n += 2u * site->segments[sg].device_count;
	for (uint16_t i = 0; site != NULL && i < site->variable_count; i++) {
		n += (site->variables[i].flags & SITE_SCANNED) ? 1 : 0;
		n += (site->variables[i].flags & SITE_WRITABLE) ? 1 : 0;
	}
	return n;
}

/* "Main incomer, Cabinet A1" or less: what says where a device is. */
static char *device_text(const struct site_device *d)
{
	return format("%s%s%s%s%s", d->equipment, d->description ? ", " : "",
		      d->description ? d->description : "", d->location ? ", " : "",
		      d->location ? d->location : "");
}

/* add_port() for a channel whose id was made for it (and is freed here:
 * add_port() makes its own, io<n>-<id>). The rest of c stays referenced. */
static bool add_site_port(Colibri *e, uint8_t slot, HakkasEnvModule *m, const char **ids,
			  struct d_channel *c)
{
	bool ok = c->id != NULL && add_port(e, slot, c, m, ids);
	free((char *)c->id);
	c->id = NULL;
	return ok;
}

/* Adds the site's ports to the module; false only without memory. Every
 * string is copied: remote_io_stop() frees the site. */
static bool add_site_ports(Colibri *e, uint8_t slot, const struct site *site, HakkasEnvModule *m,
			   const char **ids)
{
	for (uint8_t sg = 0; sg < SITE_SEGMENTS; sg++) {
		const struct site_segment *s = &site->segments[sg];
		for (uint8_t dv = 0; dv < s->device_count; dv++) {
			const struct site_device *d = &s->devices[dv];
			char *where = device_text(d);
			if (where == NULL)
				return false;
			struct d_channel status[2] = {
				{.id = format("%s.online", d->name), .direction = "input", .type = "bool",
				 .min = NAN, .max = NAN,
				 .description = format("%s answers (%s)", d->name, where),
				 .event = {.type = "run_indication", .parameter = d->parameter,
					   .encoding = "bit"}},
				{.id = format("%s.fault", d->name), .direction = "input", .type = "bool",
				 .min = NAN, .max = NAN,
				 .description = format("%s answers a read with a Modbus exception (%s)",
						       d->name, where),
				 .event = {.type = "alarm_indication", .parameter = d->parameter,
					   .encoding = "bit"}},
			};
			for (int k = 0; k < 2; k++) {
				if (status[k].id == NULL || status[k].description == NULL ||
				    !add_site_port(e, slot, m, ids, &status[k])) {
					free(where);
					return false;
				}
			}
			for (uint16_t i = 0; i < site->variable_count; i++) {
				const struct site_variable *v = &site->variables[i];
				if (v->segment != sg || v->device != dv)
					continue;
				const char *what = v->description != NULL ? v->description : v->id;
				bool is_bool = v->type == SITE_BOOL;
				struct d_channel c = {
					.type = is_bool ? "bool" : "number",
					.unit = v->unit != NULL ? format("%s", v->unit) : NULL,
					.min = isnan(v->min) ? NAN : v->min,
					.max = isnan(v->max) ? NAN : v->max,
					.description = format("%s (%s)", what, where),
					.event = {.parameter = v->parameter,
						  .encoding = is_bool ? "bit" : "f32"},
				};
				if ((v->unit != NULL && c.unit == NULL) || c.description == NULL) {
					free(where);
					return false;
				}
				if (v->flags & SITE_SCANNED) {
					c.id = format("%s", v->id);
					c.direction = "input";
					c.event.type = "measured_value";
					if (!add_site_port(e, slot, m, ids, &c)) {
						free(where);
						return false;
					}
				}
				if (v->flags & SITE_WRITABLE) {
					c.id = format("%s.set", v->id);
					c.direction = "output";
					c.event.type = "output";
					if (!add_site_port(e, slot, m, ids, &c)) {
						free(where);
						return false;
					}
				}
			}
			free(where);
		}
	}
	return true;
}
#endif

/* The module in slot, from its EEPROM and descriptor; false only without
 * memory. */
static bool add_module(Colibri *e, uint8_t slot, const slot_info_t *info)
{
	HakkasEnvModule *m = &e->modules[e->d.module_count];
	*m = (HakkasEnvModule){.has_slot = true, .slot = slot, .builtin = slot == 0};

	if (info->state == SLOT_MODULE) {
		if (slot == 0) {
			/* The built-in module has no name (04 §1); the EEPROM's
			 * serial number is the carrier's. */
			snprintf(e->carrier_serial, sizeof(e->carrier_serial), "%u", info->serial_number);
			e->carrier.serial = e->carrier_serial;
		} else {
			m->name = info->model_name;
			m->vendor = info->vendor_name;
			revision_text(info->revision, e->revisions[slot]);
			m->revision = e->revisions[slot];
			snprintf(e->serials[slot], sizeof(e->serials[slot]), "%u", info->serial_number);
			m->serial = e->serials[slot];
			m->documentation = info->doc_link;
		}
	}

	int64_t decoded = 0;
	char *json = NULL;
	if (info->state == SLOT_MODULE && info->descriptor != NULL) {
		/* Parsed in place: the copy holds the strings from now on. */
		json = malloc(info->descriptor_len + 1);
		if (json == NULL)
			return false;
		memcpy(json, info->descriptor, info->descriptor_len + 1);
		if (!parse_descriptor(slot, json, info->descriptor_len, &decoded))
			decoded = 0;
	} else if (info->state == SLOT_MODULE && slot != 0) {
		log_warn("environment: slot %u: %s has no module descriptor: no channels", slot,
			 info->model_name != NULL ? info->model_name : "the module");
	}

	if (decoded & MODULE_TYPE_DECODED)
		m->type = parsed.type;
	else if (slot == 0)
		m->type = "carrier";
	else if (info->model_name != NULL && (m->type = type_from_name(info->model_name)) == NULL)
		return false;

	if (decoded & MODULE_PICTURE_DECODED && parsed.picture.url != NULL && slot != 0) {
		m->picture.url = parsed.picture.url;
		m->picture.rotation = parsed.picture.rotation > 0 ? parsed.picture.rotation : 0;
		if (!isnan(parsed.picture.crop.w)) {
			m->picture.has_crop = true;
			m->picture.x = parsed.picture.crop.x;
			m->picture.y = parsed.picture.crop.y;
			m->picture.w = parsed.picture.crop.w;
			m->picture.h = parsed.picture.crop.h;
		}
	}

	size_t channels = decoded & MODULE_TYPE_DECODED ? parsed.channels_len : 0;
	size_t extra = 0;
#ifdef COLIBRI_REMOTE_IO
	const struct site *site = remote_io_site(slot);
	extra = site_port_count(site);
#endif
	if (channels + extra > 0) {
		const char **ids = calloc(channels + extra, sizeof(*ids));
		if (ids == NULL)
			return false;
		m->ports = ids;
		for (size_t i = 0; i < channels; i++) {
			if (!add_port(e, slot, &parsed.channels[i], m, ids))
				return false;
		}
#ifdef COLIBRI_REMOTE_IO
		if (site != NULL && !add_site_ports(e, slot, site, m, ids))
			return false;
#endif
	}

	if (decoded & MODULE_TYPE_DECODED && parsed.positions_len > 0) {
		HakkasEnvPosition *pos = calloc(parsed.positions_len, sizeof(*pos));
		if (pos == NULL)
			return false;
		m->positions = pos;
		for (size_t i = 0; i < parsed.positions_len; i++) {
			const struct d_position *p = &parsed.positions[i];
			if (p->channel == NULL || isnan(p->x) || isnan(p->y))
				continue;
			/* The port of the position's channel: io<n>-<channel>. */
			const char *port = NULL;
			for (size_t k = 0; k < m->port_count && port == NULL; k++) {
				const char *id = m->ports[k];
				const char *dash = strchr(id, '-');
				if (dash != NULL && strcmp(dash + 1, p->channel) == 0)
					port = id;
			}
			if (port == NULL)
				continue;
			pos[m->position_count++] = (HakkasEnvPosition){
				.port = port, .index = p->index > 0 ? p->index : 0, .x = p->x, .y = p->y};
		}
	}

	e->d.module_count++;
	return true;
}

/* The comm module: Colibri Comm Ethernet when there is a network interface. */
static void add_comm(Colibri *e, const Config *cfg)
{
	struct net_if *iface = net_if_get_default();
	if (iface == NULL)
		return;
	e->ip.mode = cfg->net.dhcp ? "dhcp" : "static";
	if (!cfg->net.dhcp && cfg->net.address[0] != '\0') {
		strncpy(e->ip_address, cfg->net.address, sizeof(e->ip_address) - 1);
		e->ip.address = e->ip_address;
		struct net_in_addr mask;
		if (net_addr_pton(NET_AF_INET, cfg->net.netmask, &mask) == 0) {
			e->ip.has_prefix = true;
			e->ip.prefix = __builtin_popcount(mask.s_addr);
		}
		if (cfg->net.gateway[0] != '\0')
			e->ip.gateway = cfg->net.gateway;
	}
	struct net_linkaddr *link = net_if_get_link_addr(iface);
	if (link != NULL && link->len == 6) {
		snprintf(e->mac, sizeof(e->mac), "%02x:%02x:%02x:%02x:%02x:%02x", link->addr[0],
			 link->addr[1], link->addr[2], link->addr[3], link->addr[4], link->addr[5]);
		e->ip.mac = e->mac;
	}
	e->comm = (HakkasEnvComm){.slot = 1, .type = "colibri_ethernet", .name = "Colibri Ethernet",
				  .ip = &e->ip};
	e->carrier.comm = &e->comm;
	e->carrier.comm_count = 1;
}

/* ---- The SPI ------------------------------------------------------------- */

static const HakkasEnvDescription *env_describe(void *ctx)
{
	return &((Colibri *)ctx)->d;
}

/* The event thread: a sensor channel's event. user_data is port << 16 | index. */
static void on_sensor_event(event_t event, int64_t value, int32_t user_data)
{
	ARG_UNUSED(event);
	Colibri *e = &colibri;
	int port = (int)((uint32_t)user_data >> 16);
	int index = (int)(user_data & 0xFFFF);
	const Route *r = &e->out_routes[port];
	HakkasValue v;
	uint32_t bits = (uint32_t)value;
	switch (r->encoding) {
	case ENC_F32: {
		float f;
		memcpy(&f, &bits, sizeof(f));
		v = linkable_from_f64(f);
		break;
	}
	case ENC_I32:
		v = linkable_from_i64((int32_t)bits);
		break;
	case ENC_U32:
		v = linkable_from_i64(bits);
		break;
	default:
		v = linkable_from_bool(bits & 1);
		break;
	}
	k_mutex_lock(&e->lock, K_FOREVER);
	if (e->sink != NULL)
		(void)hakkas_env_sink_push(e->sink, port, index, &v);
	k_mutex_unlock(&e->lock);
}

static int env_start(void *ctx, HakkasEnvSink *sink)
{
	Colibri *e = ctx;
	size_t channels = 0;
	for (size_t p = 0; p < e->d.out_port_count; p++)
		channels += e->out_routes[p].channels;
	e->subscriptions = calloc(channels > 0 ? channels : 1, sizeof(void *));
	if (e->subscriptions == NULL)
		return -ENOMEM;

	k_mutex_lock(&e->lock, K_FOREVER);
	e->sink = sink;
	k_mutex_unlock(&e->lock);

	for (size_t p = 0; p < e->d.out_port_count; p++) {
		const Route *r = &e->out_routes[p];
		bool addressable = e->out_ports[p].addressable;
		for (uint32_t i = 0; i < r->channels; i++) {
			event_t ev = {.slot = r->slot, .io = 1, .type = r->event_type,
				      .parameter = (uint16_t)(r->first + i)};
			int index = addressable ? (int)i + 1 : 0;
			void *s = events_subscribe(ev, on_sensor_event, (int32_t)(p << 16 | index));
			if (s == (void *)-1) {
				log_error("environment: no free event subscription for %s",
					  e->out_ports[p].id);
				return -ENOMEM;
			}
			e->subscriptions[e->subscription_count++] = s;
		}
	}
	log_info("environment: %zu sensor channels subscribed", e->subscription_count);
	return 0;
}

static void env_stop(void *ctx)
{
	Colibri *e = ctx;
	k_mutex_lock(&e->lock, K_FOREVER);
	e->sink = NULL;
	k_mutex_unlock(&e->lock);
	for (size_t i = 0; i < e->subscription_count; i++)
		events_unsubscribe(e->subscriptions[i]);
	e->subscription_count = 0;
}

static void env_write(void *ctx, int port, int index, const HakkasValue *value)
{
	Colibri *e = ctx;
	const Route *r = &e->in_routes[port];
	uint32_t channel = index > 0 ? (uint32_t)index : 1;
	uint32_t bits;
	if (value->type == LINKABLE_BOOL) {
		bits = value->as.b ? 1 : 0;
	} else if (r->encoding == ENC_F32) {
		float f = (float)value->as.f64;
		memcpy(&bits, &f, sizeof(bits));
	} else if (r->encoding == ENC_BIT) {
		bits = value->as.f64 != 0;
	} else {
		bits = (uint32_t)(int32_t)value->as.f64;
	}
	event_t ev = {.slot = r->slot, .io = 1, .type = r->event_type,
		      .parameter = (uint16_t)(r->first + channel - 1)};
	/* Never waits (04 §0 rule 1): a full event queue drops the write. */
	if (events_publish_isr(ev, (int64_t)bits) != 0) {
		if (e->dropped_writes++ == 0)
			log_warn("environment: event queue full: write to %s dropped",
				 e->in_ports[port].id);
	}
}

const HakkasEnvironment *hakkas_environment_create(const Config *cfg)
{
	Colibri *e = &colibri;
	k_mutex_init(&e->lock);

	e->carrier = (HakkasEnvCarrier){
		.type = "colibri_8",
		.name = "Colibri 8",
		.vendor = "CurrentMakers",
		.revision = "B",
		.documentation = "https://currentmakers.com/products/colibri/colibri_8/",
		.picture = {.url = "https://currentmakers.com/data/products/colibri/renders/"
				   "colibri_8-rev_B_top_render.png",
			    .has_crop = true, .x = 0.2253, .y = 0.3036, .w = 0.5494, .h = 0.4051},
		.slots = 7,
		.builtin = builtin_slots,
		.builtin_count = ARRAY_SIZE(builtin_slots),
		.power = &power,
		.io_places = io_places,
		.io_place_count = ARRAY_SIZE(io_places),
		.comm_places = comm_places,
		.comm_place_count = ARRAY_SIZE(comm_places),
		.mcu_place = &mcu_place,
	};
	for (size_t i = 0; i < ARRAY_SIZE(mcus); i++) {
		if (strcmp(mcus[i].type, CONFIG_BOARD) == 0) {
			e->mcu = (HakkasEnvMcu){
				.type = mcus[i].type, .name = mcus[i].name, .vendor = "CurrentMakers",
				.picture = {.url = mcus[i].url, .rotation = 90, .has_crop = true,
					    .x = 0.2243, .y = 0.2415, .w = 0.4986, .h = 0.5169}};
			e->carrier.mcu = &e->mcu;
		}
	}
	add_comm(e, cfg);

	e->d = (HakkasEnvDescription){
		.name = "colibri",
		.description = "Colibri 8",
		.icon = "chip",
		.modules = e->modules,
		.carrier = &e->carrier,
	};
	/* Slot 0 is built in: listed with or without a module in it (04 §1). */
	for (uint8_t slot = 0; slot < MAX_SLOTS; slot++) {
		const slot_info_t *info = slot_get_info(slot);
		if (slot != 0 && info->state != SLOT_MODULE)
			continue;
		if (!add_module(e, slot, info)) {
			log_error("environment: out of memory");
			return NULL;
		}
	}
	e->d.in_ports = e->in_ports;
	e->d.out_ports = e->out_ports;
	log_info("environment: %zu modules, %zu sensor and %zu actuator ports", e->d.module_count,
		 e->d.out_port_count, e->d.in_port_count);

	e->env = (HakkasEnvironment){
		.describe = env_describe,
		.start = env_start,
		.stop = env_stop,
		.write = env_write,
		.ctx = e,
	};
	return &e->env;
}
