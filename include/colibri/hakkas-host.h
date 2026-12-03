/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 */
#ifndef COLIBRI_RUNTIME_HAKKAS_HOST_H
#define COLIBRI_RUNTIME_HAKKAS_HOST_H

/* Starts the Hakkas engine on its own thread (src/hakkas/hakkas-host.c).
 * Needs /mcu and /carrier mounted. A failure to start is logged and never
 * aborts the boot. */
int hakkas_host_initialize(void);

#endif
