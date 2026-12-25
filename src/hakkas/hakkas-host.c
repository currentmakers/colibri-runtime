/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * colibri-runtime as the Hakkas host (hakkas plan task 25, 05 §1.3/§1.4):
 * the engine runs on a thread of its own, single-threaded as the core
 * requires. Configuration: /carrier/config/hakkas.json (all defaults when
 * missing), users: /carrier/config/users.json (made on a PC with
 * `hakkas user add` and uploaded with MCUmgr), frontend: /mcu/web.
 * The environment is the Colibri environment of the slots enumeration found
 * (colibri/hakkas-environment.h), and retained values are kept in the
 * carrier's EEPROM (colibri/retain-store.h).
 */
#include <zephyr/kernel.h>
#include <zephyr/linker/section_tags.h>

#include "colibri/hakkas-environment.h"
#include "colibri/hakkas-host.h"
#include "colibri/retain-store.h"

#include "platform/pal.h"
#include "platform/zephyr/log_console.h"
#include "platform/zephyr/zephyr_host.h"
#include "system/config.h"
#include "system/log.h"
#include "colibri/memory.h"

#define HAKKAS_STACK_SIZE 16384
#define HAKKAS_PRIORITY K_PRIO_PREEMPT(10)

/*
 * The stack stays in the main SRAM: placed in DTCM right after the event
 * thread's stack, the engine thread's MPU stack guard (larger for an FPU
 * thread) covered the top of that stack, and the kernel's write into the
 * event thread's saved frame faulted. The configuration is in DTCM, leaving
 * more of the main SRAM to the C library heap the engine allocates from.
 */
K_THREAD_STACK_DEFINE(hakkas_stack, HAKKAS_STACK_SIZE);
static struct k_thread hakkas_thread;

/* Large (paths of PAL_PATH_MAX bytes each): kept off the stack. */
static Config cfg COLIBRI_FAST_BSS;

static void hakkas_main(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	enum pal_err err = pal_init();
	if (err != PAL_OK) {
		log_error("cannot initialize the platform: %s", pal_err_str(err));
		return;
	}
	if (hakkas_zephyr_config(&cfg) != CONFIG_OK) {
		log_error("the engine did not start: configuration");
		return;
	}
	if (!hakkas_zephyr_net_up(&cfg)) {
		log_error("the engine did not start: network");
		return;
	}
	HakkasParams params = {.environment = hakkas_environment_create(&cfg)};
	if (params.environment == NULL) {
		log_error("the engine did not start: environment");
		return;
	}
	params.retain_store = retain_store_create();
	if (!hakkas_zephyr_run(&cfg, &params))
		log_error("the engine did not start");
}

int hakkas_host_initialize(void)
{
	log_add_sink(zephyr_log_console, NULL);
	k_thread_create(&hakkas_thread, hakkas_stack, K_THREAD_STACK_SIZEOF(hakkas_stack),
			hakkas_main, NULL, NULL, NULL, HAKKAS_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&hakkas_thread, "hakkas");
	return 0;
}
