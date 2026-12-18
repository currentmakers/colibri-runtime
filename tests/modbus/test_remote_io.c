/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * Host test of the MCU module's RS485U client (src/modbus/remote-io.c)
 * against the co-processor's own protocol and scheduler (colibri-drivers/
 * firmware/rs485u/src/proto.c, scan.c), joined by a simulated register file,
 * with simulated Modbus devices on the bus. Run by run.sh, or from this directory:
 *   C=../../../hakkas/third_party/cjson F=../../../colibri-drivers/firmware/rs485u/src
 *   cc -std=c11 -Wall -Wextra -I../../src/modbus -I$C -I$F -I../../../colibri-drivers/include \
 *      test_remote_io.c ../../src/modbus/remote-io.c ../../src/modbus/site.c $C/cJSON.c \
 *      $F/proto.c $F/scan.c -lm && ./a.out
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "coprocessor/coprocessor.h"
#include "coprocessor/rs485u.h"
#include "proto.h"
#include "remote-io.h"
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

/* ---- The simulated co-processor -------------------------------------- */

static uint32_t now = 1000;
static uint8_t regs[256];
static struct scan_segment seg0, seg1;
static struct scan_segment *segs[PROTO_SEGMENTS] = {&seg0, &seg1};
static bool answering = true;
static int commands;

static void p_lock(int s) { (void)s; }
static void p_unlock(int s) { (void)s; }
static int p_serial(int s, const struct proto_serial *p)
{
	(void)s;
	return p->baud == 4800 ? RS485U_E_SERIAL : 0; /* pretend 4800 cannot be set */
}
static uint32_t p_now(void) { return now; }
static const struct proto_ops pops = {p_lock, p_unlock, p_serial, p_now};

static uint8_t pending[RS485U_COMMAND_MAX];
static uint8_t pending_length;
static int pending_pauses;

static void coprocessor_boot(uint32_t uptime)
{
	pending_length = 0;
	memset(regs, 0, sizeof(regs));
	regs[COPROCESSOR_REG_PROTOCOL] = COPROCESSOR_PROTOCOL_VERSION;
	regs[COPROCESSOR_REG_MODEL] = 12;
	regs[COPROCESSOR_REG_UPTIME] = (uint8_t)uptime;
	regs[COPROCESSOR_REG_UPTIME + 1] = (uint8_t)(uptime >> 8);
	regs[COPROCESSOR_REG_UPTIME + 2] = (uint8_t)(uptime >> 16);
	regs[COPROCESSOR_REG_UPTIME + 3] = (uint8_t)(uptime >> 24);
	scan_init(&seg0);
	scan_init(&seg1);
}

static int t_write(void *c, uint8_t reg, const uint8_t *data, uint8_t length)
{
	(void)c;
	if (!answering) {
		return -5;
	}
	if (reg == RS485U_REG_COMMAND) {
		/* Like the real one, the co-processor answers a little later: a
		 * read before then still sees the previous response. */
		commands++;
		memcpy(pending, data, length);
		pending_length = length;
		pending_pauses = 0;
	}
	return 0;
}

static int t_read(void *c, uint8_t reg, uint8_t *data, uint8_t length)
{
	(void)c;
	if (!answering || reg + length > 256) {
		return -5;
	}
	memcpy(data, &regs[reg], length);
	return 0;
}

static void t_pause(void *c)
{
	(void)c;
	if (pending_length > 0 && ++pending_pauses == 2) {
		proto_handle(segs, &pops, pending, pending_length, &regs[RS485U_REG_RESPONSE]);
		pending_length = 0;
	}
}
static uint32_t t_now(void *c) { (void)c; return now; }
static int locked;
static void t_lock(void *c) { (void)c; locked++; }
static void t_unlock(void *c) { (void)c; locked--; }

/* Published events: the last value and a count, by type and parameter. */
#define EVENT_TYPES 0x20
#define PARAMETERS 64
static uint32_t ev_value[EVENT_TYPES][PARAMETERS];
static int ev_count[EVENT_TYPES][PARAMETERS];

static void t_publish(void *c, uint16_t type, uint16_t parameter, uint32_t value)
{
	(void)c;
	if (type < EVENT_TYPES && parameter < PARAMETERS) {
		ev_value[type][parameter] = value;
		ev_count[type][parameter]++;
	}
}

static const struct rio_ops ops = {t_write, t_read, t_pause, t_now, t_publish, t_lock, t_unlock};

/* ---- Simulated devices ------------------------------------------------ */

#define UNITS 4
static uint16_t memory[2][UNITS][4][512]; /* segment, unit, table, address */
static bool present[2][UNITS];
static int exception_at = -1; /* a holding register of segment 0 unit 2 that raises 2 */

static void bus(struct scan_segment *s, int sg, int n)
{
	for (int i = 0; i < n; i++) {
		struct scan_action a;
		scan_next(s, now, &a);
		now += 10;
		if (a.kind == SCAN_IDLE) {
			continue;
		}
		if (a.unit >= UNITS || !present[sg][a.unit]) {
			now += 100;
			scan_done(s, &a, SCAN_FAILED, 0, NULL, now);
			continue;
		}
		uint16_t *m = memory[sg][a.unit][a.table];
		if (a.kind == SCAN_READ) {
			if (sg == 0 && a.unit == 2 && a.table == SCAN_HOLDING && exception_at >= a.address &&
			    exception_at < a.address + a.count) {
				scan_done(s, &a, SCAN_EXCEPTION, 2, NULL, now);
			} else {
				scan_done(s, &a, SCAN_OK, 0, &m[a.address], now);
			}
		} else {
			memcpy(&m[a.address], a.data, a.count * 2u);
			scan_done(s, &a, SCAN_OK, 0, NULL, now);
		}
	}
}

/* The bus runs a while, then the MCU module's tick, n times. */
static void run(struct rio *rio, int n)
{
	for (int i = 0; i < n; i++) {
		bus(&seg0, 0, 20);
		bus(&seg1, 1, 20);
		rio_tick(rio);
		now += 80;
		CHECK(locked == 0, "lock balanced");
	}
}

/* ---- The test ------------------------------------------------------------ */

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
	" {\"port\": 1, \"timeout_ms\": 100, \"retries\": 0, \"probe_s\": 1, \"resend_after_min\": 1,"
	"  \"devices\": ["
	"   {\"name\": \"meter\", \"equipment\": \"eastron_sdm630\", \"address\": 1,"
	"    \"power_up\": {\"demand_period\": 15},"
	"    \"scan\": {\"high\": [\"total_power\"], \"normal\": [\"l1_voltage\", \"l2_voltage\"],"
	"             \"low\": [\"demand_period\"]}, \"write\": [\"demand_period\"]},"
	"   {\"name\": \"io\", \"equipment\": \"advantech_adam4050\", \"address\": 2,"
	"    \"power_up\": {\"do0\": true, \"setpoint\": 21.5},"
	"    \"scan\": {\"high\": [\"di0\", \"di1\", \"do0\"], \"normal\": [\"status\", \"counter\"]},"
	"    \"write\": [\"do0\", \"do1\", \"setpoint\"]}"
	"  ]},"
	" {\"port\": 2, \"devices\": ["
	"   {\"name\": \"meter_b\", \"equipment\": \"eastron_sdm630\", \"address\": 1,"
	"    \"scan\": {\"high\": [\"l1_voltage\"]}}"
	" ]}"
	"]}";

static uint16_t param(const struct rio *rio, const char *id)
{
	for (uint16_t i = 0; i < rio->site.variable_count; i++) {
		if (strcmp(rio->site.variables[i].id, id) == 0) {
			return rio->site.variables[i].parameter;
		}
	}
	printf("no variable %s\n", id);
	failures++;
	return 0;
}

static uint32_t bits(float f)
{
	uint32_t b;
	memcpy(&b, &f, sizeof(b));
	return b;
}

static void set_f32(uint16_t *m, float f)
{
	uint32_t b = bits(f);
	m[0] = (uint16_t)(b >> 16);
	m[1] = (uint16_t)b;
}

#define MV 0x06
#define ALARM 0x0B
#define RUN 0x10

int main(void)
{
	struct site site;
	if (site_compile(&site, site_json, load, NULL) != 0) {
		printf("FAIL compile: %s\n", site.error);
		return EXIT_FAILURE;
	}
	struct rio rio;
	CHECK(rio_init(&rio, &site, &ops, NULL) == 0 && site.variables == NULL, "init moves the site");

	present[0][1] = present[0][2] = present[1][1] = true;
	set_f32(&memory[0][1][SCAN_INPUT][0], 230.0f);
	set_f32(&memory[0][1][SCAN_INPUT][2], 231.0f);
	set_f32(&memory[0][1][SCAN_INPUT][52], 1500.0f);
	set_f32(&memory[1][1][SCAN_INPUT][0], 228.5f);
	memory[0][2][SCAN_COIL][1] = 1;
	memory[0][2][SCAN_HOLDING][10] = 0x0008;
	memory[0][2][SCAN_HOLDING][30] = 0x0002; /* counter, low word first: 0x00010002 */
	memory[0][2][SCAN_HOLDING][31] = 0x0001;

	/* A co-processor that has been up a while, with an old response whose
	 * seq the client must not reuse. */
	coprocessor_boot(50000);
	regs[RS485U_REG_RESPONSE] = 1;
	regs[RS485U_REG_RESPONSE + 1] = (uint8_t)RS485U_E_ARGUMENT;

	now = 10000; /* the first probe */
	run(&rio, 60);
	CHECK(rio.state == RIO_RUNNING, "running (state %d: %s)", rio.state, rio.log);
	CHECK(seg0.device_count == 2 && seg0.item_count == rio.site.segments[0].item_count &&
	      seg1.device_count == 1 && seg0.power_up_count == 3,
	      "configured: %u devices, %u items, %u power-up", seg0.device_count, seg0.item_count,
	      seg0.power_up_count);

	/* Power-up values reached the devices. */
	uint16_t *meter_h = memory[0][1][SCAN_HOLDING];
	CHECK(((uint32_t)meter_h[2] << 16 | meter_h[3]) == bits(15.0f), "demand period power-up");
	CHECK(memory[0][2][SCAN_COIL][16] == 1 && memory[0][2][SCAN_HOLDING][20] == 215,
	      "ADAM power-up");

	/* Values and online state. */
	CHECK(ev_value[MV][param(&rio, "meter.l1_voltage")] == bits(230.0f), "l1 voltage");
	CHECK(ev_value[MV][param(&rio, "meter.total_power")] == bits(1500.0f), "total power");
	CHECK(ev_value[MV][param(&rio, "meter_b.l1_voltage")] == bits(228.5f), "segment 2, same unit");
	CHECK(ev_value[MV][param(&rio, "io.di1")] == 1 && ev_count[MV][param(&rio, "io.di0")] == 1,
	      "coils");
	CHECK(ev_value[MV][param(&rio, "io.do0")] == 1, "do0 read back after power-up");
	CHECK(ev_value[MV][param(&rio, "io.status")] == 1, "register bit");
	CHECK(ev_value[MV][param(&rio, "io.counter")] == bits(65538.0f), "u32 low word first");
	CHECK(ev_value[MV][param(&rio, "meter.demand_period")] == bits(15.0f), "low group read");
	const struct site_segment *s0 = &rio.site.segments[0];
	CHECK(ev_value[RUN][s0->devices[0].parameter] == 1 && ev_value[RUN][s0->devices[1].parameter] == 1 &&
	      ev_value[RUN][rio.site.segments[1].devices[0].parameter] == 1,
	      "devices online");

	/* A change is published once; an unchanged value is not published again. */
	int power_count = ev_count[MV][param(&rio, "meter.total_power")];
	set_f32(&memory[0][1][SCAN_INPUT][52], 1750.0f);
	run(&rio, 5);
	CHECK(ev_value[MV][param(&rio, "meter.total_power")] == bits(1750.0f) &&
	      ev_count[MV][param(&rio, "meter.total_power")] == power_count + 1,
	      "change published once (%d -> %d)", power_count,
	      ev_count[MV][param(&rio, "meter.total_power")]);

	/* Writes: an output event reaches the device. Several values before a
	 * tick: only the last goes out. */
	CHECK(rio_output(&rio, param(&rio, "io.setpoint"), bits(18.0f)), "setpoint writable");
	CHECK(rio_output(&rio, param(&rio, "io.setpoint"), bits(-4.5f)), "setpoint again");
	CHECK(rio_output(&rio, param(&rio, "io.do1"), 1), "do1 writable");
	CHECK(!rio_output(&rio, param(&rio, "meter.l1_voltage"), 0), "a read-only is refused");
	CHECK(!rio_output(&rio, 999, 0), "an unknown parameter is refused");
	run(&rio, 3);
	CHECK((int16_t)memory[0][2][SCAN_HOLDING][20] == -45, "setpoint written: %d",
	      (int16_t)memory[0][2][SCAN_HOLDING][20]);
	CHECK(memory[0][2][SCAN_COIL][17] == 1, "do1 written");

	/* A Modbus exception, then the read works again. */
	uint16_t io_device = s0->devices[1].parameter;
	CHECK(ev_value[ALARM][io_device] == 0 && ev_count[ALARM][io_device] == 1, "no fault at first");
	exception_at = 31;
	run(&rio, 20);
	CHECK(ev_value[ALARM][io_device] == 1 && ev_count[ALARM][io_device] == 2, "device fault");
	CHECK(ev_count[ALARM][s0->devices[0].parameter] == 1, "the other device has none");
	CHECK(strstr(rio.log, "io: Modbus exception 2") != NULL, "exception logged: '%s'", rio.log);
	exception_at = -1;
	run(&rio, 20);
	CHECK(ev_value[ALARM][io_device] == 0, "fault cleared");

	/* A device goes away, and comes back. */
	present[0][2] = false;
	run(&rio, 20);
	CHECK(ev_value[RUN][s0->devices[1].parameter] == 0, "io offline");
	CHECK(ev_value[RUN][s0->devices[0].parameter] == 1, "meter still online");
	present[0][2] = true;
	run(&rio, 40);
	CHECK(ev_value[RUN][s0->devices[1].parameter] == 1, "io online again");

	/* The co-processor restarts: the client loads the site again and the
	 * power-up values go out again. */
	memory[0][1][SCAN_HOLDING][2] = memory[0][1][SCAN_HOLDING][3] = 0;
	int before = commands;
	coprocessor_boot(200);
	run(&rio, 60);
	CHECK(rio.state == RIO_RUNNING && commands - before > 10, "reloaded after a restart (%s)",
	      rio.log);
	CHECK(((uint32_t)meter_h[2] << 16 | meter_h[3]) == bits(15.0f), "power-up after a restart");

	/* The I2C link fails: the client probes until it answers again. */
	answering = false;
	run(&rio, 10);
	CHECK(rio.state == RIO_PROBE, "probing when the link failed (state %d)", rio.state);
	answering = true;
	run(&rio, 100);
	CHECK(rio.state == RIO_RUNNING, "running again (state %d)", rio.state);

	rio_free(&rio);

	/* A site the co-processor refuses stays refused, with the reason. */
	CHECK(site_compile(&site, "{\"segments\": [{\"port\": 2, \"serial\": {\"baud\": 4800}}]}",
			   load, NULL) == 0, "4800 site: %s", site.error);
	CHECK(rio_init(&rio, &site, &ops, NULL) == 0, "init");
	coprocessor_boot(300);
	before = commands;
	run(&rio, 100);
	CHECK(rio.state == RIO_FAILED && strstr(rio.log, "segment 2: SERIAL 0 refused (-5)") != NULL,
	      "refused: state %d '%s'", rio.state, rio.log);
	CHECK(commands - before == 3, "no retries of a refused site (%d commands)", commands - before);
	rio_free(&rio);
	printf(failures ? "%d failures\n" : "all remote-io tests passed\n", failures);
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
