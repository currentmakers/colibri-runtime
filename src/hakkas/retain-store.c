/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * Hakkas' retained values in the carrier's EEPROM. See
 * colibri/retain-store.h.
 *
 * An EEPROM write takes up to 5 ms, and the I2C bus is shared with the I/O
 * modules, so the engine only queues its writes and a thread of its own does
 * them, in order. The EEPROM device is used directly, not through
 * slot_acquire_eeprom(), which would change the slot the I/O thread has
 * selected. The EEPROM and multiplexer drivers have the locks needed.
 */
#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/eeprom.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include "colibri/memory.h"
#include "colibri/retain-store.h"

#define PAGE_SIZE 256
#define WRITE_MAX 64 /* the longest write of hakkas_retain.h */
#define ATTEMPTS 3

/* A queued write of len bytes, or with len 0 a flush, whose number is
 * offset. A longer write takes several entries. */
typedef struct {
	uint16_t offset;
	uint8_t len;
	uint8_t reserved;
	uint8_t data[12];
} entry_t;

/* One record of every one of the 512 values, all due at the same time. */
#define QUEUE_LEN 512

#define WRITER_STACK_SIZE 1024
#define WRITER_PRIORITY K_PRIO_PREEMPT(11) /* below the engine's */

static const struct device *const eeprom = DEVICE_DT_GET(DT_NODELABEL(eeprom0));

static char queue_buffer[QUEUE_LEN * sizeof(entry_t)] COLIBRI_FAST_NOINIT __aligned(4);
static struct k_msgq queue;
static K_THREAD_STACK_DEFINE(writer_stack, WRITER_STACK_SIZE);
static struct k_thread writer_thread;

static K_SEM_DEFINE(flushed, 0, 1);
static atomic_t flushed_number; /* the last flush the writer came to */
static atomic_t failed;		/* a write was lost since the last flush */

static void write_eeprom(uint32_t offset, const uint8_t *data, size_t len)
{
	int rc = 0;

	for (int i = 0; i < ATTEMPTS; i++) {
		rc = eeprom_write(eeprom, RETAIN_STORE_OFFSET + offset, data, len);
		if (rc == 0)
			return;
		k_msleep(10);
	}
	printk("retained values: cannot write the carrier's EEPROM: %d\n", rc);
	atomic_set(&failed, 1);
}

static void writer(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		entry_t e, next;

		k_msgq_get(&queue, &e, K_FOREVER);
		if (e.len == 0) {
			atomic_set(&flushed_number, e.offset);
			k_sem_give(&flushed);
			continue;
		}
		/* The parts of a longer write go in one EEPROM write cycle. */
		uint8_t data[WRITE_MAX];
		size_t len = e.len;

		memcpy(data, e.data, len);
		while (k_msgq_peek(&queue, &next) == 0 && next.len > 0 &&
		       next.offset == e.offset + len && len + next.len <= sizeof(data) &&
		       next.offset / PAGE_SIZE == e.offset / PAGE_SIZE) {
			(void)k_msgq_get(&queue, &next, K_NO_WAIT);
			memcpy(data + len, next.data, next.len);
			len += next.len;
		}
		write_eeprom(e.offset, data, len);
	}
}

/* Waits only when the queue is full, which takes more than a write of every
 * value at once; not for good if the bus hangs. */
static int put(const entry_t *e)
{
	return k_msgq_put(&queue, e, K_SECONDS(2));
}

static int store_read(void *ctx, uint32_t offset, void *buf, uint32_t len)
{
	ARG_UNUSED(ctx);
	return eeprom_read(eeprom, RETAIN_STORE_OFFSET + offset, buf, len);
}

static int store_write(void *ctx, uint32_t offset, const void *buf, uint32_t len)
{
	const uint8_t *p = buf;

	ARG_UNUSED(ctx);
	while (len > 0) {
		entry_t e = {.offset = (uint16_t)offset, .len = MIN(len, sizeof(e.data))};

		memcpy(e.data, p, e.len);
		if (put(&e) != 0)
			return -EIO;
		p += e.len;
		offset += e.len;
		len -= e.len;
	}
	return 0;
}

static int store_flush(void *ctx)
{
	static uint16_t number;
	entry_t e = {.offset = ++number};

	ARG_UNUSED(ctx);
	if (put(&e) != 0)
		return -EIO;
	/* A full queue is written in about 3 s. */
	k_timepoint_t end = sys_timepoint_calc(K_SECONDS(10));

	while (atomic_get(&flushed_number) != number) {
		if (k_sem_take(&flushed, sys_timepoint_timeout(end)) != 0)
			return -ETIMEDOUT;
	}
	return atomic_set(&failed, 0) != 0 ? -EIO : 0;
}

const HakkasRetainStore *retain_store_create(void)
{
	static const HakkasRetainStore store = {
		.size = HAKKAS_RETAIN_AREA_SIZE,
		.read = store_read,
		.write = store_write,
		.flush = store_flush,
	};

	/* The driver is ready also when no chip answers, as on a carrier
	 * without the EEPROM, so read from it. */
	uint8_t probe;

	if (!device_is_ready(eeprom) ||
	    eeprom_get_size(eeprom) < RETAIN_STORE_OFFSET + HAKKAS_RETAIN_AREA_SIZE ||
	    eeprom_read(eeprom, RETAIN_STORE_OFFSET, &probe, 1) != 0) {
		printk("retained values: no EEPROM on the carrier for them\n");
		return NULL;
	}
	k_msgq_init(&queue, queue_buffer, sizeof(entry_t), QUEUE_LEN);
	k_thread_create(&writer_thread, writer_stack, K_THREAD_STACK_SIZEOF(writer_stack), writer,
			NULL, NULL, NULL, WRITER_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&writer_thread, "retain_store");
	return &store;
}
