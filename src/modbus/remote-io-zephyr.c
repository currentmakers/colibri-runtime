/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * The runtime's glue for Modbus remote I/O (include/colibri/remote-io.h):
 * files, the slot's I2C bus, events. The work is in remote-io.c and site.c.
 *
 * Threads: remote_io_initialize() runs at boot on the main thread, whose
 * stack is large enough for the file system and the JSON parser; the I/O
 * work queue only ticks (remote_io_tick); OUTPUT events arrive on the event
 * thread and only queue a write.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/fs/fs.h>
#include <zephyr/kernel.h>

#include "colibri-sdk/colibri-events.h"
#include "colibri/remote-io.h"
#include "colibri/slots.h"
#include "coprocessor/coprocessor.h"
#include "remote-io.h"
#include "site.h"

#define VENDOR_CURRENTMAKERS 1
#define MODEL_RS485U 12
#define FILE_MAX (32 * 1024) /* a longer descriptor is refused */

struct slot_rio {
	struct rio rio;
	uint8_t slot;
	struct k_spinlock lock;
	k_spinlock_key_t key;
	atomic_t stop;
	void **subscriptions;
	uint16_t subscription_count;
};

static struct slot_rio *slots[MAX_SLOTS];

/* ---- Files ---------------------------------------------------------------- */

static char *read_file(const char *path)
{
	struct fs_dirent entry;
	if (fs_stat(path, &entry) != 0 || entry.type != FS_DIR_ENTRY_FILE) {
		return NULL;
	}
	if (entry.size > FILE_MAX) {
		printk("modbus: %s: %zu bytes, at most %u\n", path, entry.size, FILE_MAX);
		return NULL;
	}
	char *text = malloc(entry.size + 1);
	if (text == NULL) {
		printk("modbus: %s: out of memory\n", path);
		return NULL;
	}
	struct fs_file_t file;
	fs_file_t_init(&file);
	ssize_t got = -1;
	if (fs_open(&file, path, FS_O_READ) == 0) {
		got = fs_read(&file, text, entry.size);
		fs_close(&file);
	}
	if (got != (ssize_t)entry.size) {
		printk("modbus: cannot read %s\n", path);
		free(text);
		return NULL;
	}
	text[got] = '\0';
	return text;
}

static char *load_equipment(const char *name, void *context)
{
	(void)context;
	char path[96];
	snprintf(path, sizeof(path), REMOTE_IO_EQUIPMENT_DIRECTORY "/%s.json", name);
	return read_file(path);
}

/* ---- rio_ops ---------------------------------------------------------- */

static int t_write(void *context, uint8_t reg, const uint8_t *data, uint8_t length)
{
	(void)context;
	uint8_t buffer[1 + 32];
	if (length > sizeof(buffer) - 1) {
		return -EINVAL;
	}
	buffer[0] = reg;
	memcpy(&buffer[1], data, length);
	return slot_i2c_write(COPROCESSOR_I2C_ADDRESS, buffer, (uint16_t)(length + 1));
}

static int t_read(void *context, uint8_t reg, uint8_t *data, uint8_t length)
{
	(void)context;
	int ret = slot_i2c_write(COPROCESSOR_I2C_ADDRESS, &reg, 1);
	return ret != 0 ? ret : slot_i2c_read(COPROCESSOR_I2C_ADDRESS, data, length);
}

static void t_pause(void *context)
{
	(void)context;
	k_usleep(200);
}

static uint32_t t_now(void *context)
{
	(void)context;
	return k_uptime_get_32();
}

static void t_publish(void *context, uint16_t type, uint16_t parameter, uint32_t value)
{
	struct slot_rio *s = context;
	event_t event = {.io = 1, .slot = s->slot, .type = type, .parameter = parameter};
	events_publish(event, (int64_t)value);
}

static void t_lock(void *context)
{
	struct slot_rio *s = context;
	s->key = k_spin_lock(&s->lock);
}

static void t_unlock(void *context)
{
	struct slot_rio *s = context;
	k_spin_unlock(&s->lock, s->key);
}

static const struct rio_ops ops = {t_write, t_read, t_pause, t_now, t_publish, t_lock, t_unlock};

/* ---- Events ------------------------------------------------------------ */

static void on_output(event_t event, int64_t value, int32_t user_data)
{
	uint8_t slot = (uint8_t)user_data;
	struct slot_rio *s = slot < MAX_SLOTS ? slots[slot] : NULL;
	if (s != NULL && !atomic_get(&s->stop)) {
		(void)rio_output(&s->rio, event.parameter, (uint32_t)value);
	}
}

static void subscribe_outputs(struct slot_rio *s)
{
	const struct site *site = &s->rio.site;
	uint16_t n = 0;
	for (uint16_t i = 0; i < site->variable_count; i++) {
		n += (site->variables[i].flags & SITE_WRITABLE) ? 1 : 0;
	}
	s->subscriptions = n ? calloc(n, sizeof(void *)) : NULL;
	if (n && s->subscriptions == NULL) {
		printk("modbus: slot %u: out of memory for %u outputs\n", s->slot, n);
		return;
	}
	for (uint16_t i = 0; i < site->variable_count; i++) {
		const struct site_variable *v = &site->variables[i];
		if (v->flags & SITE_WRITABLE) {
			event_t event = {.io = 1, .slot = s->slot, .type = COLIBRI_EVENT_TYPE_OUTPUT,
					 .parameter = v->parameter};
			s->subscriptions[s->subscription_count++] =
				events_subscribe(event, on_output, s->slot);
		}
	}
}

/* ---- Life cycle ------------------------------------------------------- */

static void load(uint8_t slot)
{
	char path[64];
	snprintf(path, sizeof(path), REMOTE_IO_DIRECTORY "/io%u.json", slot);
	char *json = read_file(path);
	if (json == NULL) {
		printk("modbus: slot %u: RS485U without a site descriptor (%s)\n", slot, path);
		return;
	}
	struct site site;
	int ret = site_compile(&site, json, load_equipment, NULL);
	free(json);
	if (ret != 0) {
		printk("modbus: slot %u: %s: %s\n", slot, path, site.error);
		return;
	}
	struct slot_rio *s = calloc(1, sizeof(*s));
	if (s == NULL || rio_init(&s->rio, &site, &ops, s) != 0) {
		printk("modbus: slot %u: out of memory\n", slot);
		site_free(&site);
		free(s);
		return;
	}
	s->slot = slot;
	unsigned devices = s->rio.site.segments[0].device_count + s->rio.site.segments[1].device_count;
	printk("modbus: slot %u: %u devices, %u variables\n", slot, devices,
	       s->rio.site.variable_count);
	slots[slot] = s;
	subscribe_outputs(s);
}

void remote_io_initialize(void)
{
	struct fs_dirent entry;
	if (fs_stat(REMOTE_IO_EQUIPMENT_DIRECTORY, &entry) != 0) {
		(void)fs_mkdir(REMOTE_IO_DIRECTORY);
		(void)fs_mkdir(REMOTE_IO_EQUIPMENT_DIRECTORY);
	}
	for (uint8_t slot = 0; slot < MAX_SLOTS; slot++) {
		const slot_info_t *info = slot_get_info(slot);
		if (info != NULL && info->state == SLOT_MODULE &&
		    info->vendor_id == VENDOR_CURRENTMAKERS && info->vendor_model_id == MODEL_RS485U) {
			load(slot);
		}
	}
}

const struct site *remote_io_site(uint8_t slot)
{
	struct slot_rio *s = slot < MAX_SLOTS ? slots[slot] : NULL;
	return s != NULL ? &s->rio.site : NULL;
}

bool remote_io_active(uint8_t slot)
{
	return slot < MAX_SLOTS && slots[slot] != NULL;
}

void remote_io_tick(uint8_t slot)
{
	struct slot_rio *s = slot < MAX_SLOTS ? slots[slot] : NULL;
	if (s == NULL) {
		return;
	}
	if (atomic_get(&s->stop)) {
		/* Stopped from another thread: freed here, between ticks. */
		slots[slot] = NULL;
		for (uint16_t i = 0; i < s->subscription_count; i++) {
			events_unsubscribe(s->subscriptions[i]);
		}
		free(s->subscriptions);
		rio_free(&s->rio);
		free(s);
		printk("modbus: slot %u: stopped; restart to load the site again\n", slot);
		return;
	}
	rio_tick(&s->rio);
	if (s->rio.log_new) {
		s->rio.log_new = false;
		printk("modbus: slot %u: %s\n", slot, s->rio.log);
	}
}

void remote_io_stop(uint8_t slot)
{
	struct slot_rio *s = slot < MAX_SLOTS ? slots[slot] : NULL;
	if (s != NULL) {
		atomic_set(&s->stop, 1);
	}
}
