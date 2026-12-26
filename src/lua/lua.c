#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/fs/fs.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "colibri-sdk/colibri-events.h"
#include "colibri/boot.h"
#include "colibri/channels.h"
#include "colibri/environment.h"
#include "colibri/events.h"
#include "colibri/luaInterface.h"
#include "colibri/slots.h"
#include "colibri/strings.h"
#include "colibri/supervisor.h"

static lua_State* lua_state = NULL;

static volatile bool initialized = false;

/* How a slot's event carries its value: as the module's descriptor says, and without one as the
 * drivers do by default (colibri-sdk/module-descriptor.md): a float for a channel, else an integer. */
static channel_encoding_t event_encoding(event_t event)
{
    channel_encoding_t encoding = channel_encoding(event.slot, event.type, event.parameter);
    if (encoding == CHANNEL_UNKNOWN
        && (event.type == COLIBRI_EVENT_TYPE_MEASURED_VALUE || event.type == COLIBRI_EVENT_TYPE_OUTPUT))
        encoding = CHANNEL_F32;
    return encoding;
}

/* A slot's value as a script sees it: a number in the channel's unit, or true/false. */
static void push_slot_value(lua_State* L, event_t event, int64_t value)
{
    uint32_t bits = (uint32_t)value;
    float f;
    switch (event_encoding(event))
    {
    case CHANNEL_F32:
        memcpy(&f, &bits, sizeof(f));
        lua_pushnumber(L, (lua_Number)f);
        break;
    case CHANNEL_I32:
        lua_pushinteger(L, (int32_t)bits);
        break;
    case CHANNEL_U32:
        lua_pushinteger(L, bits);
        break;
    case CHANNEL_BIT:
        lua_pushboolean(L, bits & 1);
        break;
    default:
        lua_pushinteger(L, value);
        break;
    }
}

/* A script's value (argument arg) as the slot's event carries it: a number, or true/false (1/0). */
static int64_t check_slot_value(lua_State* L, int arg, event_t event)
{
    bool is_bool = lua_isboolean(L, arg);
    channel_encoding_t encoding = event_encoding(event);
    if (encoding == CHANNEL_UNKNOWN)
        return is_bool ? lua_toboolean(L, arg) : luaL_checkinteger(L, arg);
    lua_Number n = is_bool ? lua_toboolean(L, arg) : luaL_checknumber(L, arg);
    luaL_argcheck(L, isfinite(n), arg, "not a finite number");
    uint32_t bits;
    float f = (float)n;
    switch (encoding)
    {
    case CHANNEL_F32:
        memcpy(&bits, &f, sizeof(bits));
        return bits;
    case CHANNEL_BIT:
        return n != 0;
    case CHANNEL_I32:
        luaL_argcheck(L, n >= INT32_MIN && n <= INT32_MAX, arg, "out of range");
        return (uint32_t)(int32_t)n;
    default:
        luaL_argcheck(L, n >= 0 && n <= UINT32_MAX, arg, "out of range");
        return (uint32_t)n;
    }
}

/* The optional argument arg: a slot as printed on the carrier (IO1-IO7; 0: the carrier's own). */
static uint8_t check_slot(lua_State* L, int arg)
{
    lua_Integer slot = luaL_checkinteger(L, arg);
    luaL_argcheck(L, slot >= 0 && slot < MAX_SLOTS, arg, "no such slot");
    return (uint8_t)slot;
}

/* event(type, parameter, value, slot): slot is nil for an event that is not a module's. */
static void lua_event(const event_t event, const int64_t value, int32_t user_data)
{
    supervisor_timing_start(SUPERVISOR_TIMING_LUA);
    lua_getglobal(lua_state, "event");

    if (!lua_isfunction(lua_state, -1))
    {
        printk("Error: 'event' is not a defined Lua function\n");
        lua_pop(lua_state, 1);
        return;
    }

    lua_pushinteger(lua_state, event.type);
    lua_pushinteger(lua_state, event.parameter);
    if (event.io)
    {
        push_slot_value(lua_state, event, value);
        lua_pushinteger(lua_state, event.slot);
    }
    else
    {
        lua_pushinteger(lua_state, value);
        lua_pushnil(lua_state);
    }

    if (lua_pcall(lua_state, 4, 0, 0) != LUA_OK)
    {
        printk("Lua Error: %s\n", lua_tostring(lua_state, -1));
        lua_pop(lua_state, 1);
    }

    lua_gc(lua_state, LUA_GCCOLLECT, 0);
    supervisor_timing_stop(SUPERVISOR_TIMING_LUA);
}

/* publish(type, parameter, value [, slot]): with a slot to its module, e.g. an output's value. */
int lua_publish(lua_State* L)
{
    int32_t event = (int32_t)luaL_checkinteger(L, 1); // event_type
    int32_t parameter = (int32_t)luaL_checkinteger(L, 2); // event parameter
    event_t ev = {.slot = 0, .type = event, .io = false, .parameter = parameter};
    if (lua_isnoneornil(L, 4))
    {
        events_publish(ev, luaL_checkinteger(L, 3));
        return 0;
    }
    ev.slot = check_slot(L, 4);
    ev.io = true;
    events_publish(ev, check_slot_value(L, 3, ev));
    return 0;
}

int lua_event_get(lua_State* L)
{
    int32_t event = (int32_t)luaL_checknumber(L, 1);
    event_t ev;
    ev.value = event;
    int64_t value = events_get(ev);
    // TODO/NOTE/WARNING: lua_Number is a floating point type, which may not be suitable for representing large integer values. We need to be very aware of this. Update documentation.
    lua_pushnumber(L, (lua_Number)value);
    return 1;
}


/* subscribe(type, parameter [, slot]): with a slot only its module's events, else every slot's. */
int lua_subscribe(lua_State* L)
{
    int n = lua_gettop(L);
    if (n != 2 && n != 3)
        return luaL_error(L, "subscribe(event_type, parameter [, slot]): expected 2 or 3 arguments, got %d", n);

    uint16_t event_type = ((uint16_t)luaL_checkinteger(L, 1)) & 0x03FF; // mask out 10 bits
    uint16_t event_parameter = (uint16_t)luaL_checkinteger(L, 2);
    event_t event;
    if (lua_isnoneornil(L, 3))
        event = (event_t){.type = event_type, .parameter = event_parameter, .io = 0, .slot = 0};
    else
        event = (event_t){.type = event_type, .parameter = event_parameter, .io = 1, .slot = check_slot(L, 3)};
    int32_t index = (int32_t)events_subscribe(event, lua_event, 0);
    if (index == -1)
        return luaL_error(L, "subscribe failed. Too many subscriptions");
    lua_pushinteger(L, index);
    return 1;
}

int lua_print(lua_State* L)
{
    int n = lua_gettop(L);
    lua_getglobal(L, "tostring");
    for (int i = 1; i <= n; i++)
    {
        lua_pushvalue(L, -1); // tostring
        lua_pushvalue(L, i); // value
        lua_call(L, 1, 1);
        size_t len;
        const char* s = lua_tolstring(L, -1, &len);
        if (s == NULL)
            return luaL_error(L, "'tostring' must return a string to 'print'");
        if (i > 1)
            printk("\t");
        printk("%s", s);
        lua_pop(L, 1); // pop result
    }
    printk("\n");
    lua_pop(L, 1); // pop tostring
    return 0;
}

int lua_unsubscribe(lua_State* L)
{
    int n = lua_gettop(L);
    if (n != 1)
        return luaL_error(L, "unsubscribe(subscription): expected 1 argument, got %d", n);

    int32_t index = (int32_t)luaL_checkinteger(L, 1);
    events_unsubscribe((void*)index);
    return 0;
}

static const luaL_Reg system_api[] = {
    {"publish", lua_publish},
    {"subscribe", lua_subscribe},
    {"unsubscribe", lua_unsubscribe},
    {"event_value", lua_event_get},
    {"print", lua_print},
    {NULL, NULL}
};


// This function is called by Lua if it cannot handle an error that occurred.

void luaAbort()
{
    lua_writestringerror("luaAbort", sizeof("luaAbort"));
    printk("luaAbort\n");
}

static void lua_install_uc_globals(lua_State* L)
{
    for (const luaL_Reg* r = system_api; r->name != NULL; r++)
    {
        lua_pushcfunction(L, r->func);
        lua_setglobal(L, r->name);
    }
}

LUAMOD_API int luaopen_uc(lua_State* L)
{
    luaL_newlib(L, system_api);
    return 1;
}

static void lua_register_event_constants(lua_State* L)
{
    lua_newtable(L);

    lua_pushstring(L, "UNKNOWN");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_UNKNOWN);
    lua_settable(L, -3);

    lua_pushstring(L, "TIME_PERIOD");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_TIME_PERIOD);
    lua_settable(L, -3);

    lua_pushstring(L, "TIME");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_TIME);
    lua_settable(L, -3);

    lua_pushstring(L, "OUTPUT");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_OUTPUT);
    lua_settable(L, -3);

    lua_pushstring(L, "COUNTER");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_COUNTER);
    lua_settable(L, -3);

    lua_pushstring(L, "ERROR_CODE");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_ERROR_CODE);
    lua_settable(L, -3);

    lua_pushstring(L, "MEASURED_VALUE");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_MEASURED_VALUE);
    lua_settable(L, -3);

    lua_pushstring(L, "COMPUTED_VALUE");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_COMPUTED_VALUE);
    lua_settable(L, -3);

    lua_pushstring(L, "SETPOINT");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_SETPOINT);
    lua_settable(L, -3);

    lua_pushstring(L, "MIN_VALUE");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_MIN_VALUE);
    lua_settable(L, -3);

    lua_pushstring(L, "MAX_VALUE");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_MAX_VALUE);
    lua_settable(L, -3);

    lua_pushstring(L, "LOW_THRESHOLD");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_LOW_THRESHOLD);
    lua_settable(L, -3);

    lua_pushstring(L, "HIGH_THRESHOLD");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_HIGH_THRESHOLD);
    lua_settable(L, -3);

    lua_pushstring(L, "RUN_INDICATION");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_RUN_INDICATION);
    lua_settable(L, -3);

    lua_pushstring(L, "ALARM_INDICATION");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_ALARM_INDICATION);
    lua_settable(L, -3);

    lua_pushstring(L, "RGB_SET");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_RGB_INDICATOR);
    lua_settable(L, -3);

    lua_pushstring(L, "MODBUS_UPDATE");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_MODBUS_UPDATE);
    lua_settable(L, -3);

    lua_pushstring(L, "MQTT");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_MQTT);
    lua_settable(L, -3);

    lua_pushstring(L, "CONFIG");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_CONFIG);
    lua_settable(L, -3);

    lua_pushstring(L, "ALL");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_ALL);
    lua_settable(L, -3);

    lua_pushstring(L, "NONE");
    lua_pushinteger(L, COLIBRI_EVENT_TYPE_NONE);
    lua_settable(L, -3);

    lua_setglobal(L, "events");
}

static void load_lua_file_if_present(char* file, size_t length)
{
    // char tmp[50];
    // strncpy(tmp, file, length);
    // tmp[length] = '\0';
    defer_alloc(f, 40)
    {
        char* filename = f;
        strncpy(filename, file, length);
        filename[length] = '\0';
        struct fs_dirent ent;
        int error = fs_stat(filename, &ent);
        if (error)
        {
            // file does not exist.
            printk("lua: script not present/found: %s\n", filename);
            return;
        }
        printk("lua: loading script %s\n", filename);
        error = lua_load_script(lua_state, filename);
        if (error != 0)
        {
            printk("lua: failed to load %s: %d\n", filename, error);
        }
    }
}

static void parse_lua_path(char* path_element, size_t length, void* lua_file)
{
    char tmp[50];
    strncpy(tmp, path_element, length);
    tmp[length] = '\0';
    printk("parse_lua_path: %d, %s\n", length, tmp);
    size_t size = length + strlen(path_element);
    defer_alloc(buffer, size + 2) // fit a possible '/' and a '\0'
    {
        char* filename = buffer; // cast buffer to char*
        strncpy(filename, path_element, length);
        filename[length] = '\0'; // end of path element copied
        filename[size] = '\0'; // end the full staring if '/' is at the end of path element
        filename[size + 1] = '\0'; // end the full staring if '/' is not at the end of path element
        char last_char = filename[strlen(filename) - 1];
        if (last_char != '/')
        {
            strcat(filename, "/");
            size++;
        }
        string_t* lua = lua_file;
        strncat(filename, lua->data, lua->size);
        load_lua_file_if_present(filename, strlen(filename));
    }
}

static void parse_lua_init(char* lua_filename, size_t length, void* user_data)
{
    char tmp[50];
    strncpy(tmp, lua_filename, length);
    tmp[length] = '\0';
    // printk("parse_lua_init: %d, %s\n", length, tmp);
    if (lua_filename[0] == '/')
    {
        // Absolute path, don't parse LUA_PATH
        load_lua_file_if_present(lua_filename, length);
    }
    else
    {
        string_t lua_file;
        lua_file.data = lua_filename;
        lua_file.size = length;
        environment_path_read("LUA_PATH", parse_lua_path, &lua_file);
    }
}

static int lua_restart()
{
    initialized = false;
    lua_state = luaL_newstate();
    if (lua_state == NULL)
    {
        printk("lua: cannot create state: not enough memory\n");
        return -ENOMEM;
    }
    luaL_openlibs(lua_state);
    lua_register_event_constants(lua_state);
    lua_install_uc_globals(lua_state);
    environment_path_read("LUA_INIT", parse_lua_init, NULL);
    return 0;
}

static void lua_script_updated(event_t event, int64_t value, int32_t user_data)
{
    events_unsubscribe_all(lua_event);      /* the old script's: the new one makes its own */
    if ( lua_state != NULL )
    {
        lua_close(lua_state);
        lua_state = NULL;
    }
    lua_restart();
}

int lua_initialize()
{
    events_subscribe((event_t){.type = COLIBRI_EVENT_TYPE_LUA_UPDATED, .parameter = 0, .io = 0, .slot = 0}, lua_script_updated, 0);
    return lua_restart();
}

bool lua_is_initialized()
{
    return initialized;
}
