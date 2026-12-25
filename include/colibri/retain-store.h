/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 */
#ifndef COLIBRI_RUNTIME_RETAIN_STORE_H
#define COLIBRI_RUNTIME_RETAIN_STORE_H

#include "hakkas_retain.h"

/*
 * The store of Hakkas' retained values (hakkas/specifications/
 * 05-app-lifecycle-persistence.md §2.4): the last 32 KB of the carrier's
 * 128 KB EEPROM. The module layout (colibri-sdk/colibri-io-eeprom.h) uses the
 * first 24 KB.
 */
#define RETAIN_STORE_OFFSET 0x18000

/*
 * Starts the store's writer thread. Returns NULL (logged) if the carrier's
 * EEPROM is not there or too small: Hakkas then runs without keeping values.
 * Call it once. The store's functions are for the engine thread only.
 */
const HakkasRetainStore *retain_store_create(void);

#endif
