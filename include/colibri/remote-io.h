/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * Modbus remote I/O through Colibri RS485U modules (src/modbus/remote-io.h,
 * colibri-manifest/modbus-remote-io.md). The site descriptor of the RS485U
 * in slot N is /carrier/modbus/ioN.json (IO<N> as printed on the carrier;
 * slot N in the boot log), and the
 * equipment it names are /carrier/modbus/equipment/<equipment>.json.
 */
#ifndef COLIBRI_REMOTE_IO_H
#define COLIBRI_REMOTE_IO_H

#include <stdbool.h>
#include <stdint.h>

#define REMOTE_IO_DIRECTORY "/carrier/modbus"
#define REMOTE_IO_EQUIPMENT_DIRECTORY "/carrier/modbus/equipment"

/* Loads the site descriptor of every RS485U found by slot enumeration.
 * At boot, after the file systems, before the I/O thread. */
void remote_io_initialize(void);

/* True if slot has a loaded site; then its I/O tick goes to
 * remote_io_tick(). */
bool remote_io_active(uint8_t slot);

/* The slot's I/O tick, with the slot selected (slots.c). */
void remote_io_tick(uint8_t slot);

struct site;

/* The compiled site of slot, or NULL: for the Colibri environment for
 * Hakkas, at boot (it copies what it keeps; remote_io_stop frees it). */
const struct site *remote_io_site(uint8_t slot);

/* The module in slot was swapped or reset (slots_reinit_one): stops its
 * remote I/O. A restart loads it again. */
void remote_io_stop(uint8_t slot);

#endif
