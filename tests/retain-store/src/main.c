/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright CurrentMakers
 *
 * src/hakkas/retain-store.c on a simulated 128 KB EEPROM with a write time of
 * 4 ms.
 */
#include <string.h>

#include <zephyr/drivers/eeprom.h>
#include <zephyr/ztest.h>

#include "colibri/retain-store.h"

#ifdef CONFIG_TEST_ABSENT

/* The driver is ready, but no chip answers: no store. */
ZTEST(retain_store, test_absent)
{
	zassert_true(device_is_ready(DEVICE_DT_GET(DT_NODELABEL(eeprom0))));
	zassert_is_null(retain_store_create());
}

ZTEST_SUITE(retain_store, NULL, NULL, NULL, NULL, NULL);

#else

static const struct device *const eeprom = DEVICE_DT_GET(DT_NODELABEL(eeprom0));
static const HakkasRetainStore *store;

static void *setup(void)
{
	store = retain_store_create();
	zassert_not_null(store);
	return NULL;
}

ZTEST(retain_store, test_place)
{
	uint8_t buf[64], out[64];

	zassert_equal(store->size, 32768);
	for (size_t i = 0; i < sizeof(buf); i++)
		buf[i] = (uint8_t)(i + 1);
	/* The first and the last ring; nothing before the area changes. */
	uint8_t before[256], after[256];

	zassert_ok(eeprom_read(eeprom, 0x17F00, before, sizeof(before)));
	zassert_ok(store->write(store->ctx, 0, buf, 64));
	zassert_ok(store->write(store->ctx, 32768 - 64, buf, 64));
	zassert_ok(store->flush(store->ctx));
	zassert_ok(eeprom_read(eeprom, 0x18000, out, 64));
	zassert_mem_equal(buf, out, 64);
	zassert_ok(eeprom_read(eeprom, 0x20000 - 64, out, 64));
	zassert_mem_equal(buf, out, 64);
	zassert_ok(store->read(store->ctx, 32768 - 64, out, 64));
	zassert_mem_equal(buf, out, 64);
	zassert_ok(eeprom_read(eeprom, 0x17F00, after, sizeof(after)));
	zassert_mem_equal(before, after, sizeof(before));
}

/* All 512 values due at once: the caller does not wait for the EEPROM, and
 * each arrives. */
ZTEST(retain_store, test_batch)
{
	uint8_t rec[12], out[12];
	int64_t start = k_uptime_get();

	for (int i = 0; i < 512; i++) {
		memset(rec, i & 0xFF, sizeof(rec));
		rec[0] = (uint8_t)(i >> 8);
		zassert_ok(store->write(store->ctx, i * 64 + 24, rec, sizeof(rec)));
	}
	int64_t queued = k_uptime_get() - start;

	zassert_ok(store->flush(store->ctx));
	int64_t stored = k_uptime_get() - start;

	TC_PRINT("queued in %lld ms, stored in %lld ms\n", queued, stored);
	zassert_true(queued < 20);
	zassert_true(stored >= 512 * 4 - 20); /* the EEPROM is as slow as it should be (10 ms ticks) */
	for (int i = 0; i < 512; i++) {
		zassert_ok(store->read(store->ctx, i * 64 + 24, out, sizeof(out)));
		memset(rec, i & 0xFF, sizeof(rec));
		rec[0] = (uint8_t)(i >> 8);
		zassert_mem_equal(rec, out, sizeof(rec), "ring %d", i);
	}
}

/* 512 whole rings, as a save of as many new values: more than the queue
 * holds, and one write cycle each. */
ZTEST(retain_store, test_rings)
{
	uint8_t ring[64], out[64];
	int64_t start = k_uptime_get();

	for (int i = 0; i < 512; i++) {
		memset(ring, i * 7 & 0xFF, sizeof(ring));
		zassert_ok(store->write(store->ctx, i * 64, ring, sizeof(ring)));
	}
	zassert_ok(store->flush(store->ctx));
	int64_t stored = k_uptime_get() - start;

	TC_PRINT("stored in %lld ms\n", stored);
	zassert_true(stored < 2 * 512 * 5);
	for (int i = 0; i < 512; i++) {
		memset(ring, i * 7 & 0xFF, sizeof(ring));
		zassert_ok(store->read(store->ctx, i * 64, out, sizeof(out)));
		zassert_mem_equal(ring, out, sizeof(ring), "ring %d", i);
	}
}

/* The same place twice: the later write counts. */
ZTEST(retain_store, test_order)
{
	uint8_t rec[12], out[12];

	for (int i = 0; i < 20; i++) {
		memset(rec, i, sizeof(rec));
		zassert_ok(store->write(store->ctx, 128, rec, sizeof(rec)));
	}
	zassert_ok(store->flush(store->ctx));
	zassert_ok(store->read(store->ctx, 128, out, sizeof(out)));
	zassert_mem_equal(rec, out, sizeof(rec));
}

/* A write the EEPROM refuses (here: past its end) makes the next flush fail,
 * and only that one. */
ZTEST(retain_store, test_failure)
{
	uint8_t b = 1;

	zassert_ok(store->write(store->ctx, 32768, &b, 1));
	zassert_not_ok(store->flush(store->ctx));
	zassert_ok(store->flush(store->ctx));
}

ZTEST_SUITE(retain_store, NULL, setup, NULL, NULL, NULL);

#endif
