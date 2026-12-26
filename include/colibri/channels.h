/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * How the values of an I/O module's channels travel as events
 * (colibri-sdk/module-descriptor.md, "The events").
 */
#ifndef COLIBRI_RUNTIME_CHANNELS_H
#define COLIBRI_RUNTIME_CHANNELS_H

#include <stdbool.h>
#include <stdint.h>

typedef enum
{
    CHANNEL_F32,        /* a float in bits 0-31 */
    CHANNEL_I32,        /* an integer in bits 0-31 */
    CHANNEL_U32,
    CHANNEL_BIT,        /* a bool in bit 0 */
    CHANNEL_UNKNOWN,    /* no channel of the module has the event */
} channel_encoding_t;

/* The most channel groups read from a descriptor. */
#define DESCRIPTOR_CHANNELS_MAX 16

/* A descriptor's names: an event type ("measured_value"), false if unknown;
 * an encoding ("f32"), CHANNEL_UNKNOWN if unknown. */
bool channel_event_type(const char* name, uint16_t* type);
channel_encoding_t channel_encoding_named(const char* name);

/* The encoding of the event (type, parameter) of the module in slot, by its
 * descriptor. The first call for a module parses it; from any thread. */
channel_encoding_t channel_encoding(uint8_t slot, uint16_t type, uint16_t parameter);

#endif
