/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * What a Lua script sends to and gets from the I/O modules: src/lua/lua.c with
 * the real event system and the modules' descriptors, without the slots.
 */
#include <zephyr/ztest.h>

#include "../../../src/lua/lua.c"

/* ---- What the scripts' host needs ---------------------------------------- */

static slot_info_t modules[MAX_SLOTS];

const slot_info_t* slot_get_info(uint8_t slot) { return &modules[slot]; }
void supervisor_timing_start(int index) { ARG_UNUSED(index); }
void supervisor_timing_stop(int index) { ARG_UNUSED(index); }
int lua_load_script(lua_State* L, const char* path) { return -ENOENT; }
void environment_path_read(char* name, env_callback_t callback, void* user_data) {}

static void module(uint8_t slot, const char* descriptor)
{
    static uint32_t serial;
    modules[slot].descriptor = (char*)descriptor;
    modules[slot].descriptor_len = descriptor != NULL ? strlen(descriptor) : 0;
    modules[slot].serial_number = ++serial;
}

/* The last event an output module's driver got (slots/host-api.c). */
static event_t driven;
static int64_t driven_value;
static int driven_count;

static void driver(event_t event, int64_t value, int32_t user_data)
{
    driven = event;
    driven_value = value;
    driven_count++;
}

static void run(const char* script)
{
    zassert_equal(luaL_dostring(lua_state, script), LUA_OK, "%s", lua_tostring(lua_state, -1));
    k_msleep(10);       /* the event thread */
}

static void refused(const char* script, const char* why)
{
    int before = driven_count;
    zassert_not_equal(luaL_dostring(lua_state, script), LUA_OK, "%s", script);
    zassert_not_null(strstr(lua_tostring(lua_state, -1), why), "%s", lua_tostring(lua_state, -1));
    lua_pop(lua_state, 1);
    k_msleep(10);
    zassert_equal(driven_count, before);
}

static int64_t f32(float f)
{
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

/* A module's driver publishes (slots/host-api.c). */
static void measured(uint8_t slot, uint16_t type, uint16_t parameter, int64_t value)
{
    events_publish((event_t){.io = 1, .slot = slot, .type = type, .parameter = parameter}, value);
    k_msleep(10);
}

static void* setup(void)
{
    module(2, "{\"type\":\"colibri_relay\",\"channels\":[{\"id\":\"dq\",\"direction\":\"output\",\"type\":\"bool\"}]}");
    module(3, "{\"type\":\"colibri_aiv\",\"description\":\"x\",\"channels\":[{\"id\":\"ai\",\"direction\":\"input\","
              "\"type\":\"number\",\"count\":4,\"unit\":\"V\",\"min\":0,\"max\":10.5}],\"picture\":{\"url\":\"https://x\","
              "\"crop\":{\"x\":0.5,\"y\":0.25,\"w\":0.1,\"h\":0.1}},\"positions\":[{\"channel\":\"ai\",\"index\":1,\"x\":0.3,\"y\":0.8}]}");
    module(5, "{\"type\":\"colibri_diu\",\"channels\":[{\"id\":\"di\",\"direction\":\"input\",\"type\":\"bool\",\"count\":2},"
              "{\"id\":\"count\",\"direction\":\"input\",\"type\":\"number\",\"count\":2,\"event\":{\"type\":\"counter\","
              "\"parameter\":5,\"encoding\":\"u32\"}},{\"id\":\"trim\",\"direction\":\"output\",\"type\":\"number\","
              "\"event\":{\"type\":\"setpoint\",\"encoding\":\"i32\"}}]}");
    module(6, "{\"type\":\"colibri_aqv\",\"channels\":[{\"id\":\"aq\",\"direction\":\"output\",\"type\":\"number\",\"count\":2}]}");
    zassert_ok(events_initialize());
    zassert_ok(lua_initialize());
    for (uint8_t slot = 1; slot < MAX_SLOTS; slot++)
    {
        events_subscribe((event_t){.io = 1, .slot = slot, .type = COLIBRI_EVENT_TYPE_OUTPUT, .parameter = 1}, driver, 0);
        events_subscribe((event_t){.io = 1, .slot = slot, .type = COLIBRI_EVENT_TYPE_OUTPUT, .parameter = 2}, driver, 0);
        events_subscribe((event_t){.io = 1, .slot = slot, .type = COLIBRI_EVENT_TYPE_SETPOINT, .parameter = 1}, driver, 0);
        events_subscribe((event_t){.io = 1, .slot = slot, .type = COLIBRI_EVENT_TYPE_RGB_INDICATOR, .parameter = 0}, driver, 0);
    }
    run("got = {} n = 0 function event(t, p, v, s) n = n + 1 got = {t, p, v, s} end");
    return NULL;
}

static void check_driven(const char* script, uint8_t slot, uint16_t parameter, int64_t value)
{
    int before = driven_count;
    run(script);
    zassert_equal(driven_count, before + 1, "%s: %d events", script, driven_count - before);
    zassert_equal(driven.slot, slot, "%s", script);
    zassert_equal(driven.parameter, parameter, "%s", script);
    zassert_equal(driven_value, value, "%s: %llx", script, (long long)driven_value);
}

ZTEST(lua, test_outputs)
{
    check_driven("publish(events.OUTPUT, 2, 5.5, 6)", 6, 2, f32(5.5f));
    check_driven("publish(events.OUTPUT, 1, 5, 6)", 6, 1, f32(5));      /* an integer too */
    check_driven("publish(events.OUTPUT, 1, true, 2)", 2, 1, 1);
    check_driven("publish(events.OUTPUT, 1, 0, 2)", 2, 1, 0);
    check_driven("publish(events.OUTPUT, 1, 1, 2)", 2, 1, 1);
    check_driven("publish(events.SETPOINT, 1, -3, 5)", 5, 1, (uint32_t)-3);
    check_driven("publish(events.OUTPUT, 1, 2.5, 4)", 4, 1, f32(2.5f));  /* no descriptor */
    check_driven("publish(events.RGB_SET, 0, -4, 6)", 6, 0, -4);         /* not a channel: as it is */
}

ZTEST(lua, test_refusals)
{
    refused("publish(events.OUTPUT, 1, 5, 8)", "no such slot");
    refused("publish(events.OUTPUT, 1, 5, -1)", "no such slot");
    refused("publish(events.OUTPUT, 1, 'on', 6)", "number expected");
    refused("publish(events.OUTPUT, 1, 0/0, 6)", "not a finite number");
    refused("publish(events.SETPOINT, 1, 3e9, 5)", "out of range");
    refused("subscribe(events.OUTPUT, 1, 8)", "no such slot");
    refused("subscribe(events.OUTPUT)", "expected 2 or 3 arguments");
}

ZTEST(lua, test_without_a_slot)
{
    /* As before: not to a module, an integer. */
    int before = driven_count;
    run("publish(events.OUTPUT, 1, 5)");
    zassert_equal(driven_count, before);
    run("s = subscribe(events.RGB_SET, 9) publish(events.RGB_SET, 9, -7)");
    run("assert(got[1] == events.RGB_SET and got[2] == 9 and got[3] == -7 and got[4] == nil) unsubscribe(s)");
}

ZTEST(lua, test_inputs)
{
    run("n = 0 s = subscribe(events.MEASURED_VALUE, 1, 3)");
    measured(3, COLIBRI_EVENT_TYPE_MEASURED_VALUE, 1, f32(5.25f));
    run("assert(n == 1 and got[2] == 1 and got[3] == 5.25 and got[4] == 3)");
    measured(4, COLIBRI_EVENT_TYPE_MEASURED_VALUE, 1, f32(1));           /* another slot's */
    measured(3, COLIBRI_EVENT_TYPE_MEASURED_VALUE, 2, f32(1));
    run("assert(n == 1) unsubscribe(s)");

    /* Every slot's: told apart. */
    run("n = 0 s = subscribe(events.MEASURED_VALUE, 1)");
    measured(5, COLIBRI_EVENT_TYPE_MEASURED_VALUE, 1, 1);
    run("assert(n == 1 and got[3] == true and got[4] == 5)");
    measured(4, COLIBRI_EVENT_TYPE_MEASURED_VALUE, 1, f32(-2.5f));
    run("assert(n == 2 and got[3] == -2.5 and got[4] == 4) unsubscribe(s)");

    run("s = subscribe(events.COUNTER, 6, 5)");
    measured(5, COLIBRI_EVENT_TYPE_COUNTER, 6, 4000000000);
    run("assert(got[3] == 4000000000 and got[4] == 5) unsubscribe(s)");
}

ZTEST(lua, test_another_module)
{
    module(7, NULL);
    check_driven("publish(events.OUTPUT, 1, 1, 7)", 7, 1, f32(1));
    module(7, modules[2].descriptor);                                   /* a relay put there */
    check_driven("publish(events.OUTPUT, 1, 1, 7)", 7, 1, 1);
    module(7, "{not json");
    check_driven("publish(events.OUTPUT, 1, 1, 7)", 7, 1, f32(1));
}

/* samples/loopback: its output in slot 6 wired to its input in slot 3. */
ZTEST(lua, test_z_sample)
{
    static const char loopback[] = {
#include "loopback.lua.inc"
        0};
    check_driven(loopback, 6, 2, f32(0));
    for (int volts = 1; volts <= 3; volts++)
    {
        measured(3, COLIBRI_EVENT_TYPE_MEASURED_VALUE, 1, driven_value);
        events_publish((event_t){.type = COLIBRI_EVENT_TYPE_TIME_PERIOD, .parameter = 100}, volts * 1100);
        k_msleep(10);
        zassert_equal(driven_value, f32(volts));
    }
}

/* An updated script does not get the old one's subscriptions. */
ZTEST(lua, test_updated)
{
    run("subscribe(events.TIME_PERIOD, 1000)");
    events_publish((event_t){.type = COLIBRI_EVENT_TYPE_LUA_UPDATED}, 0);
    k_msleep(10);
    run("n = 0 function event(t, p, v, s) n = n + 1 got = {t, p, v, s} end subscribe(events.TIME_PERIOD, 1000)");
    events_publish((event_t){.type = COLIBRI_EVENT_TYPE_TIME_PERIOD, .parameter = 1000}, 1);
    k_msleep(10);
    run("assert(n == 1)");
}

ZTEST_SUITE(lua, NULL, setup, NULL, NULL, NULL);
