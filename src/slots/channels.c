/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * See colibri/channels.h.
 */
#include "colibri/channels.h"

#include <stdlib.h>
#include <string.h>

#include <zephyr/data/json.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include "colibri-sdk/colibri-events.h"
#include "colibri/slots.h"

/* COLIBRI_EVENT_TYPE_<NAME>. */
static const struct
{
    const char* name;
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

bool channel_event_type(const char* name, uint16_t* type)
{
    for (size_t i = 0; i < ARRAY_SIZE(event_types); i++)
    {
        if (strcmp(event_types[i].name, name) == 0)
        {
            *type = event_types[i].type;
            return true;
        }
    }
    return false;
}

channel_encoding_t channel_encoding_named(const char* name)
{
    static const char* const names[] = {"f32", "i32", "u32", "bit"};
    for (size_t i = 0; i < ARRAY_SIZE(names); i++)
    {
        if (strcmp(names[i], name) == 0)
            return (channel_encoding_t)i;
    }
    return CHANNEL_UNKNOWN;
}

/* ---- The part of a descriptor that says how the values travel ----------- */

struct d_event
{
    const char* type;
    int32_t parameter;
    const char* encoding;
};

struct d_channel
{
    const char* direction;
    const char* type;
    int32_t count;
    struct d_event event;
};

struct d_module
{
    struct d_channel channels[DESCRIPTOR_CHANNELS_MAX];
    size_t channels_len;
};

static const struct json_obj_descr event_descr[] = {
    JSON_OBJ_DESCR_PRIM(struct d_event, type, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct d_event, parameter, JSON_TOK_NUMBER),
    JSON_OBJ_DESCR_PRIM(struct d_event, encoding, JSON_TOK_STRING),
};

static const struct json_obj_descr channel_descr[] = {
    JSON_OBJ_DESCR_PRIM(struct d_channel, direction, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct d_channel, type, JSON_TOK_STRING),
    JSON_OBJ_DESCR_PRIM(struct d_channel, count, JSON_TOK_NUMBER),
    JSON_OBJ_DESCR_OBJECT(struct d_channel, event, event_descr),
};

static const struct json_obj_descr module_descr[] = {
    JSON_OBJ_DESCR_OBJ_ARRAY(struct d_module, channels, DESCRIPTOR_CHANNELS_MAX, channels_len,
                             channel_descr, ARRAY_SIZE(channel_descr)),
};

/* ---- The channel groups by slot ------------------------------------------ */

typedef struct
{
    uint16_t type;
    uint16_t first;
    uint16_t count;
    uint8_t encoding;
} group_t;

static struct
{
    /* The module they are of: slots_reinit_one() may find another. */
    const char* descriptor;
    uint32_t serial_number;
    uint8_t count;
    group_t groups[DESCRIPTOR_CHANNELS_MAX];
} slots[MAX_SLOTS];

static struct d_module parsed;
static K_MUTEX_DEFINE(lock);

static void read_groups(uint8_t slot, const slot_info_t* info)
{
    slots[slot].descriptor = info->descriptor;
    slots[slot].serial_number = info->serial_number;
    slots[slot].count = 0;
    if (info->descriptor == NULL)
        return;
    char* json = malloc(info->descriptor_len + 1);      /* the parser writes into it */
    if (json == NULL)
    {
        printk("Slot %d: no memory to read its channels\n", slot);
        slots[slot].descriptor = NULL;                  /* tried again */
        return;
    }
    memcpy(json, info->descriptor, info->descriptor_len);
    json[info->descriptor_len] = '\0';
    memset(&parsed, 0, sizeof(parsed));
    for (size_t i = 0; i < DESCRIPTOR_CHANNELS_MAX; i++)
        parsed.channels[i].event.parameter = -1;
    if (json_obj_parse(json, info->descriptor_len, module_descr, ARRAY_SIZE(module_descr), &parsed) < 0)
        parsed.channels_len = 0;
    for (size_t i = 0; i < parsed.channels_len; i++)
    {
        const struct d_channel* c = &parsed.channels[i];
        if (c->direction == NULL || c->type == NULL)
            continue;
        group_t g = {
            .type = strcmp(c->direction, "output") == 0 ? COLIBRI_EVENT_TYPE_OUTPUT
                                                        : COLIBRI_EVENT_TYPE_MEASURED_VALUE,
            .first = c->event.parameter < 0 ? 1 : (uint16_t)c->event.parameter,
            .count = c->count <= 0 ? 1 : (uint16_t)c->count,
            .encoding = strcmp(c->type, "bool") == 0 ? CHANNEL_BIT : CHANNEL_F32,
        };
        if (c->event.type != NULL && !channel_event_type(c->event.type, &g.type))
            continue;
        if (c->event.encoding != NULL)
            g.encoding = channel_encoding_named(c->event.encoding);
        slots[slot].groups[slots[slot].count++] = g;
    }
    free(json);
}

channel_encoding_t channel_encoding(uint8_t slot, uint16_t type, uint16_t parameter)
{
    const slot_info_t* info = slot < MAX_SLOTS ? slot_get_info(slot) : NULL;
    if (info == NULL)
        return CHANNEL_UNKNOWN;
    channel_encoding_t encoding = CHANNEL_UNKNOWN;
    k_mutex_lock(&lock, K_FOREVER);
    if (slots[slot].descriptor != info->descriptor || slots[slot].serial_number != info->serial_number)
        read_groups(slot, info);
    for (size_t i = 0; i < slots[slot].count; i++)
    {
        const group_t* g = &slots[slot].groups[i];
        if (g->type == type && parameter >= g->first && parameter - g->first < g->count)
        {
            encoding = g->encoding;
            break;
        }
    }
    k_mutex_unlock(&lock);
    return encoding;
}
