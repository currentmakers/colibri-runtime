/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * Host test of the site descriptor compiler (src/modbus/site.c) with the
 * example equipment in equipment/. Run by run.sh, or from this directory:
 *   C=../../../hakkas/third_party/cjson
 *   cc -std=c11 -Wall -Wextra -I../../src/modbus -I$C test_site.c ../../src/modbus/site.c \
 *      $C/cJSON.c -lm && ./a.out
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "site.h"

static int failures;

#define CHECK(cond, ...)                                                                           \
	do {                                                                                       \
		if (!(cond)) {                                                                     \
			printf("FAIL %s:%d: ", __FILE__, __LINE__);                                \
			printf(__VA_ARGS__);                                                       \
			printf("\n");                                                              \
			failures++;                                                                \
		}                                                                                  \
	} while (0)

static char *load(const char *name, void *context)
{
	(void)context;
	char path[128];
	snprintf(path, sizeof(path), "equipment/%s.json", name);
	FILE *f = fopen(path, "rb");
	if (f == NULL) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	char *text = malloc((size_t)n + 1);
	size_t got = fread(text, 1, (size_t)n, f);
	text[got] = 0;
	fclose(f);
	return text;
}

static const char *site_json =
	"{\"segments\": ["
	" {\"port\": 1, \"serial\": {\"baud\": 19200, \"parity\": \"even\"}, \"resend_after_min\": 15,"
	"  \"devices\": ["
	"   {\"name\": \"meter_main\", \"equipment\": \"eastron_sdm630\", \"address\": 1,"
	"    \"description\": \"Main incomer\", \"location\": \"A1\","
	"    \"power_up\": {\"demand_period\": 15},"
	"    \"scan\": {\"high\": [\"total_power\"],"
	"             \"normal\": [\"l1_voltage\", \"l3_voltage\", \"l2_voltage\"],"
	"             \"low\": [\"total_kwh\", \"demand_period\"]},"
	"    \"write\": [\"demand_period\"]},"
	"   {\"name\": \"io1\", \"equipment\": \"advantech_adam4050\", \"address\": 2,"
	"    \"resend_after_min\": 1,"
	"    \"power_up\": {\"do0\": true, \"setpoint\": 21.5},"
	"    \"scan\": {\"high\": [\"di0\", \"di1\", \"di2\", \"do0\"], \"normal\": [\"status\", \"counter\"]},"
	"    \"write\": [\"do0\", \"do1\", \"setpoint\"]}"
	"  ]},"
	" {\"port\": 2, \"devices\": ["
	"   {\"name\": \"meter_2\", \"equipment\": \"eastron_sdm630\", \"address\": 1,"
	"    \"scan\": {\"high\": [\"l1_voltage\"]}}"
	" ]}"
	"]}";

static const struct site_variable *var(const struct site *s, const char *id)
{
	for (uint16_t i = 0; i < s->variable_count; i++) {
		if (strcmp(s->variables[i].id, id) == 0) {
			return &s->variables[i];
		}
	}
	return NULL;
}

static float as_float(uint32_t bits)
{
	float f;
	memcpy(&f, &bits, sizeof(f));
	return f;
}

static uint32_t bits_of(float f)
{
	uint32_t b;
	memcpy(&b, &f, sizeof(b));
	return b;
}

static void compiles(void)
{
	struct site s;
	int ret = site_compile(&s, site_json, load, NULL);
	CHECK(ret == 0, "compile: %s", s.error);
	if (ret != 0) {
		return;
	}
	const struct site_segment *p1 = &s.segments[0], *p2 = &s.segments[1];
	CHECK(p1->used && p2->used && p1->baud == 19200 && p1->parity == 2 && p2->baud == 9600,
	      "serial");
	CHECK(p1->device_count == 2 && p1->devices[0].unit == 1 && p1->devices[1].unit == 2 &&
	      p2->devices[0].unit == 1,
	      "devices (same unit on both segments)");
	CHECK(p1->devices[0].resend_after_min == 15 && p1->devices[1].resend_after_min == 1,
	      "resend default and override");
	CHECK(p1->devices[0].parameter == 1 && p1->devices[1].parameter == 2 &&
	      p2->devices[0].parameter == 3,
	      "device parameters");

	/* Meter: power (high) one item; voltages (normal) merged 0..5; kWh and
	 * the demand period (low) in different tables: two items. */
	const struct site_variable *l1 = var(&s, "meter_main.l1_voltage");
	const struct site_variable *l2 = var(&s, "meter_main.l2_voltage");
	const struct site_variable *l3 = var(&s, "meter_main.l3_voltage");
	CHECK(l1 && l2 && l3 && l1->item == l2->item && l2->item == l3->item, "voltages merged");
	if (l1 && l2 && l3) {
		const struct site_item *it = &p1->items[l1->item];
		CHECK(it->address == 0 && it->count == 6 && it->group == SITE_NORMAL &&
		      it->table == SITE_INPUT,
		      "voltage item %u+%u", it->address, it->count);
		CHECK(l1->word == 0 && l2->word == 2 && l3->word == 4, "words in the item");
		CHECK(l1->parameter == 2 && l3->parameter == 3 && l2->parameter == 4,
		      "parameters in scan-list order");
	}
	const struct site_variable *dp = var(&s, "meter_main.demand_period");
	CHECK(dp && (dp->flags & SITE_SCANNED) && (dp->flags & SITE_WRITABLE), "demand period in/out");
	CHECK(p1->power_up_count == 3, "power-up count %u", p1->power_up_count);
	const struct site_power_up *pu = &p1->power_up[0];
	CHECK(pu->table == SITE_HOLDING && pu->address == 2 && pu->count == 2 &&
	      ((uint32_t)pu->words[0] << 16 | pu->words[1]) == bits_of(15.0f),
	      "demand period power-up words %04x %04x", pu->words[0], pu->words[1]);

	/* ADAM: coils 0-2 merged, do0 at 16 separate; the register bit and the
	 * low-first counter in the normal group, not merged (10 vs 30). */
	const struct site_variable *di0 = var(&s, "io1.di0"), *di2 = var(&s, "io1.di2");
	const struct site_variable *do0 = var(&s, "io1.do0"), *do1 = var(&s, "io1.do1");
	CHECK(di0 && di2 && di0->item == di2->item && p1->items[di0->item].count == 3, "coils merged");
	CHECK(do0 && di0 && do0->item != di0->item, "coil 16 not merged with 0-2");
	CHECK(do1 && !(do1->flags & SITE_SCANNED) && (do1->flags & SITE_WRITABLE), "do1 write-only");
	CHECK(p1->power_up[1].table == SITE_COIL && p1->power_up[1].words[0] == 1, "do0 power-up");
	CHECK(p1->power_up[2].count == 1 && p1->power_up[2].words[0] == 215,
	      "setpoint power-up raw %u", p1->power_up[2].words[0]);
	CHECK(s.variable_count == 6 + 8 + 1, "variable count %u", s.variable_count);

	/* What the user interface gets. */
	CHECK(l1 && l1->unit && strcmp(l1->unit, "V") == 0 && isnan(l1->min), "unit, no min");
	CHECK(dp && dp->min == 0 && dp->max == 60, "min, max");
	CHECK(strcmp(p1->devices[0].equipment, "Eastron SDM630 Modbus V2 (test data: check addresses "
						"against the manual before use)") == 0,
	      "equipment name '%s'", p1->devices[0].equipment);
	CHECK(p1->devices[0].description && strcmp(p1->devices[0].description, "Main incomer") == 0 &&
	      strcmp(p1->devices[0].location, "A1") == 0 && p1->devices[1].location == NULL,
	      "description, location");

	/* Decoding. */
	float volts = 231.5f;
	uint32_t b = bits_of(volts);
	uint16_t words[6] = {0, 0, 0, 0, (uint16_t)(b >> 16), (uint16_t)b};
	CHECK(l3 && as_float(site_decode(l3, words)) == volts, "f32 high word first");
	const struct site_variable *status = var(&s, "io1.status");
	uint16_t sw = 0x0008;
	CHECK(status && site_decode(status, &sw - status->word) == 1, "register bit 3");
	const struct site_variable *counter = var(&s, "io1.counter");
	uint16_t cw[2] = {0x5678, 0x1234};
	CHECK(counter && as_float(site_decode(counter, cw - counter->word)) == (float)0x12345678,
	      "u32 low word first");
	const struct site_variable *sp = var(&s, "io1.setpoint");
	uint16_t enc[2];
	CHECK(sp && site_encode(sp, bits_of(-12.3f), enc) == 1 && (int16_t)enc[0] == -123,
	      "i16 scale 0.1 encode %d", (int16_t)enc[0]);
	CHECK(sp && fabsf(as_float(site_decode(sp, enc - sp->word)) + 12.3f) < 1e-4f, "i16 decode");
	site_free(&s);
}

static void rejects(const char *what, const char *json, const char *expect)
{
	struct site s;
	int ret = site_compile(&s, json, load, NULL);
	CHECK(ret < 0 && strstr(s.error, expect) != NULL, "%s: got %d '%s', expected '%s'", what,
	      ret, s.error, expect);
	CHECK(s.variables == NULL, "%s: variables left allocated", what);
}

#define SEG(devices) "{\"segments\": [{\"port\": 1, \"devices\": [" devices "]}]}"
#define DEV(name, eq, addr, rest)                                                                \
	"{\"name\": \"" name "\", \"equipment\": \"" eq "\", \"address\": " #addr rest "}"

static void errors(void)
{
	rejects("not JSON", "{", "not valid JSON");
	rejects("unknown equipment", SEG(DEV("a", "nothing_here", 1, "")),
		"no equipment descriptor 'nothing_here'");
	rejects("unknown variable",
		SEG(DEV("a", "eastron_sdm630", 1, ", \"scan\": {\"high\": [\"nope\"]}")),
		"'nope' is not a variable");
	rejects("write to an input register",
		SEG(DEV("a", "eastron_sdm630", 1, ", \"write\": [\"total_kwh\"]")), "cannot be written");
	rejects("power-up of a read-only",
		SEG(DEV("a", "eastron_sdm630", 1, ", \"power_up\": {\"l1_voltage\": 1}")),
		"cannot be written");
	rejects("same address", SEG(DEV("a", "eastron_sdm630", 1, "") "," DEV("b", "eastron_sdm630", 1, "")),
		"used twice on the segment");
	rejects("same name",
		"{\"segments\": [{\"port\": 1, \"devices\": [" DEV("a", "eastron_sdm630", 1, "")
		"]}, {\"port\": 2, \"devices\": [" DEV("a", "eastron_sdm630", 1, "") "]}]}",
		"used twice in the site");
	rejects("long device name",
		SEG(DEV("a_device_name_of_thirty_one_chs", "eastron_sdm630", 1, "")), "must be 1-30");
	rejects("long id", /* 16 + 1 + 32 = 49 */
		SEG(DEV("sixteen_chars_xx", "test_names", 1,
			", \"scan\": {\"low\": [\"a_variable_name_of_thirty_two_ch\"]}")),
		"longer than 48");
	struct site ok;
	CHECK(site_compile(&ok, SEG(DEV("fifteen_chars_x", "test_names", 1,
					", \"scan\": {\"low\": [\"a_variable_name_of_thirty_two_ch\"]}")),
			   load, NULL) == 0,
	      "an id of 48: %s", ok.error);
	site_free(&ok);
	rejects("reserved name",
		SEG(DEV("a", "eastron_sdm630", 1, ", \"scan\": {\"low\": [\"online\"]}")),
		"the device's own status");
	rejects("bad variable name",
		SEG(DEV("a", "eastron_sdm630", 1, ", \"write\": [\"Demand\"]")), "not 1-32 of");
	rejects("scanned twice",
		SEG(DEV("a", "eastron_sdm630", 1,
			", \"scan\": {\"high\": [\"l1_voltage\"], \"low\": [\"l1_voltage\"]}")),
		"scanned twice");
	rejects("bad unit", SEG(DEV("a", "eastron_sdm630", 248, "")), "integer 1-247");
	rejects("port 3", "{\"segments\": [{\"port\": 3}]}", "integer 1-2");
	rejects("bad parity", "{\"segments\": [{\"port\": 1, \"serial\": {\"parity\": \"mark\"}}]}",
		"parity");
	rejects("register bit written",
		SEG(DEV("a", "advantech_adam4050", 1, ", \"write\": [\"status\"]")), "cannot be written");
}

int main(void)
{
	compiles();
	errors();
	printf(failures ? "%d failures\n" : "all site tests passed\n", failures);
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
