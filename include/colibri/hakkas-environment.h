/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 */
#ifndef COLIBRI_RUNTIME_HAKKAS_ENVIRONMENT_H
#define COLIBRI_RUNTIME_HAKKAS_ENVIRONMENT_H

#include "hakkas_env.h"
#include "system/config.h"

/*
 * The Colibri environment (hakkas/specifications/04-drivers.md §1): the
 * carrier, its MCU and comm modules, and the I/O modules slot enumeration
 * found, each with the channels of its EEPROM's module descriptor
 * (colibri-sdk/module-descriptor.md). Sensor values come from the drivers'
 * events; actuator writes go out as events to the drivers.
 *
 * Built once, from the slots as they are when it is called (after
 * slots_initialize()); cfg gives the comm module's address parameters.
 * Returns NULL (logged) if there is no memory for it. The description does
 * not change afterwards.
 */
const HakkasEnvironment* hakkas_environment_create(const Config* cfg);

#endif
