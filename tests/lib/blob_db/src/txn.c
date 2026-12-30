/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: Apache-2.0
 *
 * Transactions (CONFIG_BLOB_DB_TXN): begin, commit, abort, and power cuts at
 * every point of them.
 *
 * The store is compared with a model held in RAM: two copies of what every id
 * should read, the state before the transaction and the state its calls made.
 * After a cut and a remount the store has to equal one of the two in every id,
 * and which one is decided by how far the transaction got:
 *
 *   cut before commit was called, or during abort   the state before
 *   commit returned 0                               the state after
 *   cut during commit                               either, but the same for
 *                                                   every id
 *
 * As in power_cut.c the power is cut beneath the store seam, by the flash
 * simulator's callbacks, so the same cases run on every backend and in every
 * protection mode. The sweeps cut one transaction at every write it makes; the
 * random history mixes transactions, plain calls, remounts and cuts, cuts
 * inside the recovering mount included.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/flash/flash_simulator.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/ztest.h>

#include <app/lib/blob_db.h>
#include <app/lib/blob_db_inspect.h>
#include <app/lib/blob_db_test.h>
#if defined(CONFIG_BLOB_DB_BACKEND_UBI)
#include <app/lib/blob_db_ubi.h>
#endif

#include "master_img.h"

#define TX_PARTITION_ID   PARTITION_ID(storage_partition)
#define TX_PARTITION_SIZE DT_REG_SIZE(DT_NODELABEL(storage_partition))
#define TX_SLOT_F_TXN     0x40
#define TX_FEAT_TXN       BIT(4)

/* A UBI mount attaches the whole device, so the sweeps cut fewer points. */
#if defined(CONFIG_BLOB_DB_BACKEND_UBI)
#define TX_MAX_CUTS     120
#define TX_RANDOM_STEPS 250
#else
#define TX_MAX_CUTS     500
#define TX_RANDOM_STEPS 1500
#endif

/* Power ------------------------------------------------------------------- */

#define TX_MAX_RUNS 1024

static struct {
	bool cut;
	bool write_armed, erase_armed;
	bool erase_untouched;       /* the cut comes before the erase, not in it */
	uint32_t write_budget, erase_budget;

	uint32_t bytes, erases;     /* since the last tx_power_on() */
	off_t last_off;
	uint32_t n_runs;
	uint32_t run_at[TX_MAX_RUNS]; /* byte count where each run starts */
} tp;

static const struct device *tx_sim;
static uint8_t *tx_part;
static uint8_t tx_snap[TX_PARTITION_SIZE];

static int tx_write_byte(const struct device *dev, off_t off, uint8_t data)
{
	ARG_UNUSED(dev);
	if (tp.cut) {
		return -EIO;
	}
	if (tp.write_armed && tp.write_budget-- == 0) {
		tp.cut = true;
		return -EIO;
	}
	if ((tp.bytes == 0 || off != tp.last_off + 1) && tp.n_runs < TX_MAX_RUNS) {
		tp.run_at[tp.n_runs++] = tp.bytes;
	}
	tp.last_off = off;
	tp.bytes++;
	return data;
}

static int tx_erase_unit(const struct device *dev, off_t unit_off)
{
	size_t size;
	uint8_t *mem = flash_simulator_get_memory(dev, &size);
	const uint8_t blank = flash_get_parameters(dev)->erase_value;
	struct flash_pages_info page;

	if (tp.cut) {
		return -EIO;
	}
	(void)flash_get_page_info_by_offs(dev, unit_off, &page);
	if (tp.erase_armed && tp.erase_budget-- == 0) {
		if (!tp.erase_untouched) {
			/* Header gone, data left. */
			memset(&mem[unit_off], blank, page.size / 2);
		}
		tp.cut = true;
		return -EIO;
	}
	memset(&mem[unit_off], blank, page.size);
	tp.erases++;
	return 0;
}

static const struct flash_simulator_cb tx_cb = {
	.write_byte = tx_write_byte,
	.erase_unit = tx_erase_unit,
};

static void tx_power_on(void)
{
	memset(&tp, 0, sizeof(tp));
}

static void tx_power_off(void)
{
	tp.cut = true;
}

static void tx_sim_find(void)
{
	const struct flash_area *fa;
	size_t size;

	zassert_ok(flash_area_open(TX_PARTITION_ID, &fa));
	tx_sim = fa->fa_dev;
	zassert_equal(fa->fa_size, sizeof(tx_snap));
	tx_part = (uint8_t *)flash_simulator_get_memory(tx_sim, &size) + fa->fa_off;
	flash_area_close(fa);
}

/* For protect.c, which has no power of its own to cut. */
void blob_db_test_txn_power(bool on);
void blob_db_test_txn_power(bool on)
{
	tx_sim_find();
	tx_power_on();
	tp.cut = !on;
	flash_simulator_set_callbacks(tx_sim, on ? NULL : &tx_cb);
}

static void tx_save(void)
{
	memcpy(tx_snap, tx_part, sizeof(tx_snap));
}

static void tx_restore(void)
{
	memcpy(tx_part, tx_snap, sizeof(tx_snap));
}

/* Model ------------------------------------------------------------------- */

#define TX_IDS 8
#if defined(CONFIG_BLOB_DB_LARGE_PAYLOADS)
#define TX_LARGE 7                /* the id bound to a large object */
#define TX_MAX   5200
#else
#define TX_LARGE TX_IDS           /* none */
#define TX_MAX   256
#endif
#define TX_SMALL 220              /* longest value of the other ids */

struct tx_obj {
	bool     live;
	uint16_t len;
	uint8_t  v[TX_MAX];
};

struct tx_world {
	struct tx_obj o[TX_IDS];
};

static uint64_t tx_id[TX_IDS];
static uint16_t tx_buckets;
static struct tx_world tx_old, tx_new;    /* before and after the transaction */
static struct tx_world tx_keep_old, tx_keep_new;
static uint8_t tx_buf[TX_MAX + 8];
static uint32_t tx_fill_seq;
static int tx_extra;                      /* live blobs outside the model */

static uint32_t tx_rng_state;

static uint32_t tx_rnd(uint32_t n)
{
	/* xorshift32: the same history on every run. */
	tx_rng_state ^= tx_rng_state << 13;
	tx_rng_state ^= tx_rng_state >> 17;
	tx_rng_state ^= tx_rng_state << 5;
	return tx_rng_state % n;
}

static void tx_fill(uint8_t *p, size_t len)
{
	uint32_t x = 0x9e3779b9u * ++tx_fill_seq;

	for (size_t i = 0; i < len; i++) {
		x = x * 1664525u + 1013904223u;
		p[i] = (uint8_t)(x >> 24);
	}
}

static int tx_update(int i, size_t len)
{
	tx_fill(tx_buf, len);

	const int rc = blob_db_update(tx_id[i], tx_buf, len);

	if (rc == 0) {
		tx_new.o[i].live = true;
		tx_new.o[i].len = (uint16_t)len;
		memcpy(tx_new.o[i].v, tx_buf, len);
	}
	return rc;
}

static int tx_write(int i, size_t off, size_t len)
{
	struct tx_obj *o = &tx_new.o[i];

	zassert_true(o->live && off + len <= TX_MAX);
	tx_fill(tx_buf, len);

	const int rc = blob_db_write(tx_id[i], off, tx_buf, len);

	if (rc == 0) {
		if (off > o->len) {
			memset(o->v + o->len, 0, off - o->len);
		}
		memcpy(o->v + off, tx_buf, len);
		o->len = MAX(o->len, (uint16_t)(off + len));
	}
	return rc;
}

static int tx_delete(int i)
{
	const int rc = blob_db_delete(tx_id[i]);

	if (rc == 0) {
		tx_new.o[i].live = false;
	}
	return rc;
}

static bool tx_same(const struct tx_world *a, const struct tx_world *b)
{
	for (int i = 0; i < TX_IDS; i++) {
		if (a->o[i].live != b->o[i].live ||
		    (a->o[i].live && (a->o[i].len != b->o[i].len ||
				      memcmp(a->o[i].v, b->o[i].v, a->o[i].len)))) {
			return false;
		}
	}
	return true;
}

/* Whether the store reads as @p w in every id; -1, or the first id that does
 * not. */
static int tx_differs(const struct tx_world *w)
{
	for (int i = 0; i < TX_IDS; i++) {
		size_t got = 0;
		const int rc = blob_db_read(tx_id[i], 0, tx_buf, sizeof(tx_buf), &got);

		if (!w->o[i].live) {
			if (rc != -ENOENT || blob_db_exists(tx_id[i])) {
				return i;
			}
		} else if (rc != 0 || got != w->o[i].len ||
			   memcmp(tx_buf, w->o[i].v, got) != 0) {
			return i;
		}
	}
	return -1;
}

static void tx_expect(const struct tx_world *w, const char *what)
{
	const int i = tx_differs(w);

	if (i >= 0) {
		size_t got = 0;
		const int rc = blob_db_read(tx_id[i], 0, tx_buf, sizeof(tx_buf),
					    &got);

		zassert_true(false, "%s: id[%d] is not as expected: read %d, %u B, "
			     "wanted %s %u B", what, i, rc, (unsigned int)got,
			     w->o[i].live ? "live" : "absent", w->o[i].len);
	}
}

static int tx_count(const struct tx_world *w)
{
	int n = 1 + tx_extra;   /* the root */

	for (int i = 0; i < TX_IDS; i++) {
		n += w->o[i].live;
	}
	return n;
}

struct tx_census {
	unsigned int undone;
	unsigned int segments;
	unsigned int in_txn;
};

static int tx_census_cb(const struct blob_db_inspect_slot *s, void *user)
{
	struct tx_census *c = user;

	c->undone += s->state == BLOB_DB_INSPECT_UNDONE;
	c->segments += s->segment && s->state == BLOB_DB_INSPECT_LIVE;
	c->in_txn += (s->flags & TX_SLOT_F_TXN) != 0;
	return 0;
}

static struct tx_census tx_census(void)
{
	struct tx_census c = { 0 };

	for (uint16_t bid = 0; bid < tx_buckets; bid++) {
		struct blob_db_inspect_bucket bs;

		zassert_ok(blob_db_inspect_bucket_get(bid, &bs, tx_census_cb, &c));
	}
	return c;
}

static struct blob_db_inspect_info tx_info(void)
{
	struct blob_db_inspect_info in;

	zassert_ok(blob_db_inspect_info_get(&in));
	return in;
}

/* A mounted store nobody is in the middle of anything in. */
static void tx_expect_settled(const char *what)
{
	const struct blob_db_inspect_info in = tx_info();

	zassert_equal(in.tx_seq & 1, 0, "%s: a transaction is still open", what);
	zassert_false(in.wedged, "%s: wedged", what);
}

static void tx_remount(void)
{
	zassert_ok(blob_db_unmount());
	zassert_ok(blob_db_mount());
}

/* What the calls made so far is the state from here on. */
static void tx_settle(void)
{
	tx_old = tx_new;
}

/* Fixture ----------------------------------------------------------------- */

/* Eight ids: four share a bucket, two another, two a third. All bound but
 * id[6], and id[7] is a large object where there are such. */
static void tx_build(void)
{
	static const uint8_t group[TX_IDS] = { 0, 0, 0, 0, 1, 1, 2, 2 };
	uint16_t bucket[3];
	int have = 0;

	memset(&tx_old, 0, sizeof(tx_old));
	memset(&tx_new, 0, sizeof(tx_new));
	memset(tx_id, 0, sizeof(tx_id));
	tx_extra = 0;
	tx_fill_seq = 0;
	tx_buckets = tx_info().n_buckets;

	uint64_t id = blob_db_alloc_id();

	/* Consecutive ids, so the three buckets are not the root's. */
	for (int g = 0; g < 3; g++) {
		bucket[g] = (uint16_t)((id + 1 + (uint64_t)g) % tx_buckets);
	}
	while (have < TX_IDS) {
		id = blob_db_alloc_id();
		zassert_not_equal(id, 0);
		for (int i = 0; i < TX_IDS; i++) {
			if (tx_id[i] == 0 && id % tx_buckets == bucket[group[i]]) {
				tx_id[i] = id;
				have++;
				break;
			}
		}
	}
	for (int i = 0; i < TX_IDS; i++) {
		if (i != 6 && i != TX_LARGE) {
			zassert_ok(tx_update(i, 60 + 10 * (size_t)i));
		}
	}
#if TX_LARGE < TX_IDS
	zassert_ok(tx_update(TX_LARGE, TX_MAX - 100));
#endif
	tx_settle();
	tx_expect(&tx_old, "as built");
}

static void *tx_setup(void)
{
	tx_sim_find();
	tx_power_on();
	flash_simulator_set_callbacks(tx_sim, &tx_cb);
	return NULL;
}

static void tx_teardown(void *fixture)
{
	ARG_UNUSED(fixture);
	flash_simulator_set_callbacks(tx_sim, NULL);
	/* The cuts tear UBI's own headers too, and UBI reports such a block at
	 * every attach from then on, which mount takes for damage. Leave a
	 * fresh device to the next suite. */
	memset(tx_part, flash_get_parameters(tx_sim)->erase_value, sizeof(tx_snap));
	(void)blob_db_mount();
	(void)blob_db_unmount();
}

static void tx_before(void *fixture)
{
	ARG_UNUSED(fixture);
	tx_power_on();
	tx_rng_state = 0x2545f491;
	blob_db_unmount();
	zassert_ok(blob_db_mount());
	zassert_ok(blob_db_format());
	tx_build();
}

static void tx_after(void *fixture)
{
	ARG_UNUSED(fixture);
	/* A test that fails inside a transaction takes the lock with it: its
	 * thread is gone, so the suite ends here, without a result. */
	tx_power_on();
	blob_db_unmount();
}

ZTEST_SUITE(blob_db_txn, NULL, tx_setup, tx_before, tx_after, tx_teardown);

/* Meaning ------------------------------------------------------------------ */

/* The calls of the sweeps: every kind of mutation, in three buckets; id[0]
 * three times, so the transaction supersedes its own slots; one id created and
 * one deleted. */
static int tx_script(void)
{
	int rc = tx_update(0, 90);

	rc = rc ? rc : tx_update(4, 33);
	rc = rc ? rc : tx_update(0, 100);
	rc = rc ? rc : tx_write(1, 20, 25);
	rc = rc ? rc : tx_delete(5);
	rc = rc ? rc : tx_update(6, 77);
	rc = rc ? rc : tx_write(0, 95, 30);
#if TX_LARGE < TX_IDS
	rc = rc ? rc : tx_write(TX_LARGE, 1500, 200);
	rc = rc ? rc : tx_update(2, TX_MAX - 1000);
#endif
	return rc;
}

ZTEST(blob_db_txn, test_commit_keeps_everything)
{
	const uint32_t seq = tx_info().tx_seq;

	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_script());
	tx_expect(&tx_new, "inside");
	zassert_equal(blob_db_count(), tx_count(&tx_new));
	zassert_true(tx_census().in_txn > 0, "no slot carries a number");
	zassert_ok(blob_db_txn_commit());

	zassert_equal(tx_info().tx_seq, seq + 2);
	tx_expect(&tx_new, "after commit");
	tx_remount();
	tx_expect(&tx_new, "after a remount");
	zassert_equal(blob_db_count(), tx_count(&tx_new));
	zassert_equal(tx_info().tx_seq, seq + 2, "the remount touched the counter");
}

ZTEST(blob_db_txn, test_abort_undoes_everything)
{
	const uint32_t seq = tx_info().tx_seq;
	const struct tx_census before = tx_census();

	zassert_ok(blob_db_txn_begin());

	const uint64_t inside = blob_db_alloc_id();

	zassert_ok(blob_db_update(inside, "gone", 4));
	zassert_ok(tx_script());
	zassert_ok(blob_db_txn_abort());

	tx_expect(&tx_old, "after abort");
	zassert_false(blob_db_exists(inside));
	zassert_equal(blob_db_count(), tx_count(&tx_old));
	zassert_equal(tx_info().tx_seq, seq + 2);

	const struct tx_census after = tx_census();

	zassert_equal(after.in_txn, before.in_txn, "a slot of it was left");
	zassert_equal(after.segments, before.segments, "a segment was left");
	zassert_true(blob_db_alloc_id() > inside, "an id was issued again");
	tx_remount();
	tx_expect(&tx_old, "after a remount");
	zassert_true(blob_db_alloc_id() > inside, "an id was issued again");
}

ZTEST(blob_db_txn, test_nothing_written_costs_nothing)
{
	const uint32_t seq = tx_info().tx_seq;

	tx_power_on();
	zassert_ok(blob_db_txn_begin());
	tx_expect(&tx_old, "inside");
	zassert_ok(blob_db_txn_commit());
	zassert_ok(blob_db_txn_begin());
	zassert_equal(blob_db_delete(tx_id[6]), -ENOENT);
	zassert_ok(blob_db_txn_abort());
	zassert_equal(tp.bytes, 0);
	zassert_equal(tp.erases, 0);
	zassert_equal(tx_info().tx_seq, seq);
}

/* The last update and the commit in one call. */
ZTEST(blob_db_txn, test_commit_update)
{
	const uint32_t records = tx_info().tx_seq;
	uint8_t b[24], out[32];
	size_t got;

	zassert_equal(blob_db_txn_commit_update(tx_id[0], b, sizeof(b)), -EINVAL);

	/* The only write: a plain update, without a transaction number. */
	memset(b, 0x11, sizeof(b));
	zassert_ok(blob_db_txn_begin());
	zassert_ok(blob_db_txn_commit_update(tx_id[0], b, sizeof(b)));
	zassert_false(blob_db_txn_active());
	zassert_equal(tx_info().tx_seq, records);

	/* One of two. */
	zassert_ok(blob_db_txn_begin());
	memset(b, 0x22, sizeof(b));
	zassert_ok(blob_db_update(tx_id[1], b, sizeof(b)));
	zassert_ok(blob_db_txn_commit_update(tx_id[0], b, sizeof(b)));
	zassert_false(blob_db_txn_active());
	zassert_equal(tx_info().tx_seq, records + 2);

	/* On an inner level it ends that level only, and a doomed transaction
	 * takes no update. */
	zassert_ok(blob_db_txn_begin());
	zassert_ok(blob_db_txn_begin());
	memset(b, 0x33, sizeof(b));
	zassert_ok(blob_db_txn_commit_update(tx_id[0], b, sizeof(b)));
	zassert_true(blob_db_txn_active());
	zassert_ok(blob_db_txn_abort());
	zassert_ok(blob_db_txn_begin());
	zassert_ok(blob_db_txn_begin());
	zassert_ok(blob_db_txn_abort());
	zassert_equal(blob_db_txn_commit_update(tx_id[0], b, sizeof(b)),
		      -ECANCELED);
	zassert_false(blob_db_txn_active());

	/* An update that fails ends the transaction all the same. */
	zassert_ok(blob_db_txn_begin());
	zassert_ok(blob_db_update(tx_id[1], b, sizeof(b)));
	zassert_equal(blob_db_txn_commit_update(0, b, sizeof(b)), -EINVAL);
	zassert_false(blob_db_txn_active());
	zassert_ok(blob_db_txn_begin());
	zassert_equal(blob_db_txn_commit_update(0, b, sizeof(b)), -EINVAL);
	zassert_false(blob_db_txn_active());

	for (int pass = 0; pass < 2; pass++) {
		for (int i = 0; i < 2; i++) {
			zassert_ok(blob_db_get(tx_id[i], out, sizeof(out), &got));
			zassert_equal(got, sizeof(b));
			zassert_equal(out[0], 0x22);
		}
		zassert_ok(blob_db_unmount());
		zassert_ok(blob_db_mount());
	}
}

/* The number moves with every outcome that takes writes back, and with no
 * other. */
ZTEST(blob_db_txn, test_undone_number)
{
	uint32_t n = blob_db_txn_undone();

	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(0, 60));
	zassert_ok(blob_db_txn_begin());
	zassert_ok(blob_db_txn_commit());
	zassert_ok(blob_db_txn_commit());
	zassert_ok(tx_update(0, 61));
	zassert_ok(blob_db_txn_begin());
	zassert_ok(blob_db_txn_commit_update(tx_id[0], "x", 1));
	zassert_equal(blob_db_txn_undone(), n);

	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(0, 62));
	zassert_ok(blob_db_txn_abort());
	zassert_not_equal(blob_db_txn_undone(), n);

	n = blob_db_txn_undone();
	zassert_ok(blob_db_txn_begin());
	zassert_ok(blob_db_txn_begin());
	zassert_ok(blob_db_txn_abort());
	zassert_equal(blob_db_txn_commit(), -ECANCELED);
	zassert_not_equal(blob_db_txn_undone(), n);

	/* A commit that failed: what it left is known after the next mount. */
	n = blob_db_txn_undone();
	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(0, 63));
	tx_power_off();
	zassert_not_ok(blob_db_txn_commit());
	zassert_not_equal(blob_db_txn_undone(), n);
	n = blob_db_txn_undone();
	zassert_ok(blob_db_unmount());
	tx_power_on();
	zassert_ok(blob_db_mount());
	zassert_not_equal(blob_db_txn_undone(), n);

	/* An update that was to be the only write, and failed. */
	n = blob_db_txn_undone();
	zassert_ok(blob_db_txn_begin());
	zassert_equal(blob_db_txn_commit_update(0, "x", 1), -EINVAL);
	zassert_not_equal(blob_db_txn_undone(), n);

	/* A new store. */
	n = blob_db_txn_undone();
	zassert_ok(blob_db_erase_all());
	zassert_not_equal(blob_db_txn_undone(), n);
	n = blob_db_txn_undone();
	zassert_ok(blob_db_format());
	zassert_not_equal(blob_db_txn_undone(), n);
}

ZTEST(blob_db_txn, test_nested_levels_commit_together)
{
	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(0, 50));
	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(4, 50));
	zassert_ok(blob_db_txn_commit());
	/* An inner commit makes nothing durable. */
	zassert_equal(tx_info().tx_seq & 1, 1);
	zassert_ok(tx_delete(1));
	zassert_ok(blob_db_txn_commit());
	tx_remount();
	tx_expect(&tx_new, "after commit");

	tx_settle();
	zassert_ok(blob_db_txn_begin());
	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(0, 51));
	zassert_ok(blob_db_txn_commit());
	zassert_ok(blob_db_txn_abort());
	tx_expect(&tx_old, "after the outer abort");
}

ZTEST(blob_db_txn, test_inner_abort_dooms_the_whole)
{
	size_t got;

	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(0, 50));
	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(4, 50));
	zassert_ok(blob_db_txn_abort());

	/* Nothing more goes in, but what it wrote is still read. */
	zassert_equal(blob_db_update(tx_id[1], "x", 1), -ECANCELED);
	zassert_equal(blob_db_write(tx_id[1], 0, "x", 1), -ECANCELED);
	zassert_equal(blob_db_delete(tx_id[1]), -ECANCELED);
	zassert_equal(blob_db_txn_begin(), -ECANCELED);
	zassert_ok(blob_db_size(tx_id[0], &got));
	zassert_equal(got, 50);

	zassert_equal(blob_db_txn_commit(), -ECANCELED);
	tx_expect(&tx_old, "after the refused commit");
	zassert_equal(blob_db_txn_commit(), -EINVAL, "a level was left open");

	/* The next one is not affected. */
	tx_new = tx_old;
	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_script());
	zassert_ok(blob_db_txn_commit());
	tx_expect(&tx_new, "after the next one");
}

ZTEST(blob_db_txn, test_refused_calls)
{
	struct blob_db_maint_result res;

	zassert_equal(blob_db_txn_commit(), -EINVAL);
	zassert_equal(blob_db_txn_abort(), -EINVAL);

	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(0, 50));
	zassert_equal(blob_db_unmount(), -EBUSY);
	zassert_equal(blob_db_format(), -EBUSY);
	zassert_equal(blob_db_erase_all(), -EBUSY);
	zassert_equal(blob_db_maintain(1, &res), -EBUSY);
#if defined(CONFIG_BLOB_DB_BACKEND_UBI)
	zassert_equal(blob_db_ubi_maintenance(UBI_MAINTENANCE_RELOCATE, 1, NULL),
		      -EBUSY);
#endif
	zassert_ok(blob_db_txn_commit());
	tx_expect(&tx_new, "after commit");
	zassert_ok(blob_db_maintain(1, &res));

	zassert_ok(blob_db_unmount());
	zassert_equal(blob_db_txn_begin(), -ENODEV);
	zassert_equal(blob_db_txn_commit(), -EINVAL);
	zassert_ok(blob_db_mount());
}

#define TX_WORKER_STACK 32768
static K_THREAD_STACK_DEFINE(tx_worker_stack, TX_WORKER_STACK);
static struct k_thread tx_worker;
static volatile int tx_worker_step;
static size_t tx_worker_got;

static void tx_worker_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	tx_worker_step = 1;
	(void)blob_db_size(tx_id[0], &tx_worker_got);
	tx_worker_step = 2;
}

/* Another thread sees nothing before the commit: its call waits for it. */
ZTEST(blob_db_txn, test_other_threads_wait_for_the_commit)
{
	tx_worker_step = 0;
	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(0, 50));
	k_thread_create(&tx_worker, tx_worker_stack, TX_WORKER_STACK,
			tx_worker_fn, NULL, NULL, NULL,
			k_thread_priority_get(k_current_get()), 0, K_NO_WAIT);
	k_msleep(20);
	zassert_equal(tx_worker_step, 1, "the other call did not wait");
	zassert_ok(tx_update(0, 51));
	k_msleep(20);
	zassert_equal(tx_worker_step, 1, "the other call did not wait");
	zassert_ok(blob_db_txn_commit());
	zassert_ok(k_thread_join(&tx_worker, K_SECONDS(10)));
	zassert_equal(tx_worker_got, 51);
}

/* Room -------------------------------------------------------------------- */

/* One id rewritten in one transaction until its bucket has compacted several
 * times over: the version before the transaction is kept through all of them,
 * and only the newest of the transaction's own. */
static void tx_churn(void)
{
	struct blob_db_inspect_bucket a, b;
	const uint16_t bid = (uint16_t)(tx_id[0] % tx_buckets);

	zassert_ok(blob_db_inspect_bucket_get(bid, &a, NULL, NULL));
	for (int n = 0; n < 120; n++) {
		zassert_ok(tx_update(0, 100 + (size_t)n % 7), "update %d", n);
	}
	zassert_ok(tx_delete(1));
	zassert_ok(tx_update(2, 200));
	zassert_ok(blob_db_inspect_bucket_get(bid, &b, NULL, NULL));
	zassert_true(b.gen >= a.gen + 2, "the bucket compacted %u times",
		     b.gen - a.gen);
	tx_expect(&tx_new, "inside");
}

ZTEST(blob_db_txn, test_compaction_inside_then_abort)
{
	zassert_ok(blob_db_txn_begin());
	tx_churn();
	zassert_ok(blob_db_txn_abort());
	tx_expect(&tx_old, "after abort");
	tx_remount();
	tx_expect(&tx_old, "after a remount");
}

ZTEST(blob_db_txn, test_compaction_inside_then_commit)
{
	zassert_ok(blob_db_txn_begin());
	tx_churn();
	zassert_ok(blob_db_txn_commit());
	tx_expect(&tx_new, "after commit");
	tx_remount();
	tx_expect(&tx_new, "after a remount");
}

/* What a rollback would bring back takes room until the commit. A call that
 * does not fit says so and leaves the rest of the transaction as it was. */
ZTEST(blob_db_txn, test_no_room_for_both_versions)
{
	static uint8_t v[CONFIG_BLOB_DB_MAX_PAYLOAD_LEN];
	const size_t cap = tx_info().bucket_capacity;
	const size_t over = tx_info().slot_overhead;
	size_t len = MIN((size_t)CONFIG_BLOB_DB_MAX_PAYLOAD_LEN, cap / 5);
	uint64_t id[40];
	size_t got, n;

	/* n ids that leave room for one more version, which a transaction
	 * writes 4 bytes longer, and a small slot, but not for two: not even
	 * once compaction has dropped the 12-byte nonces of an AEAD store. */
	const size_t nonce = IS_ENABLED(CONFIG_BLOB_DB_PROTECT_AEAD) ? 12 : 0;

	for (;; len--) {
		n = (cap - 50 - (len + over + 4)) / (len + over);
		if (cap - n * (len + over - nonce) <
		    2 * (len + over + 4) - nonce) {
			break;
		}
	}
	zassert_true(n >= 2 && n <= ARRAY_SIZE(id));
	memset(v, 'a', sizeof(v));
	/* An empty bucket: tx_build() used three consecutive ones. */
	do {
		id[0] = blob_db_alloc_id();
	} while (id[0] % tx_buckets <= tx_id[6] % tx_buckets);
	for (size_t i = 0; i < n; i++) {
		while (i > 0 && (id[i] = blob_db_alloc_id()) % tx_buckets !=
				id[0] % tx_buckets) {
		}
		zassert_ok(blob_db_update(id[i], v, len));
	}

	/* Outside a transaction each update has room. */
	memset(v, 'b', sizeof(v));
	zassert_ok(blob_db_update(id[0], v, len));
	zassert_ok(blob_db_update(id[1], v, len));

	memset(v, 'c', sizeof(v));
	zassert_ok(blob_db_txn_begin());
	zassert_ok(blob_db_update(id[0], v, len));
	zassert_equal(blob_db_update(id[1], v, len), -ENOSPC);
	/* The same id again needs no third version. */
	v[0] = 'd';
	zassert_ok(blob_db_update(id[0], v, len));
	zassert_ok(blob_db_update(id[1], "e", 1));
	zassert_ok(blob_db_txn_commit());

	tx_remount();
	zassert_ok(blob_db_size(id[1], &got));
	zassert_equal(got, 1);
	zassert_ok(blob_db_read(id[0], 0, tx_buf, 2, &got));
	zassert_mem_equal(tx_buf, "dc", 2);
	/* And the versions the commit replaced give their room back. */
	zassert_ok(blob_db_update(id[1], v, len));
}

/* A bucket full to its last bytes. The rollback has to compact it, and through
 * the scratch sector that needs room for a seal, which is longer than a small
 * slot in a protected store: such a slot is refused, not taken and then
 * impossible to undo. */
ZTEST(blob_db_txn, test_full_bucket_can_be_rolled_back)
{
	const size_t over = tx_info().slot_overhead;
	struct blob_db_inspect_bucket bs;
	static uint8_t v[200];
	uint64_t id[40];
	size_t got, len[ARRAY_SIZE(id)];

	for (size_t spare = over + 4; spare < over + 24; spare += 3) {
		size_t n = 0;
		uint16_t bid;

		do {
			id[0] = blob_db_alloc_id();
			bid = (uint16_t)(id[0] % tx_buckets);
			zassert_ok(blob_db_inspect_bucket_get(bid, &bs, NULL,
							      NULL));
		} while (bs.formatted);
		for (size_t left = bs.capacity; left > spare; n++) {
			while (n > 0 && (id[n] = blob_db_alloc_id()) % tx_buckets !=
					bid) {
			}
			/* The last one takes what is left but for the spare. */
			len[n] = left > 2 * (over + sizeof(v)) + spare
					 ? sizeof(v)
					 : MIN(sizeof(v), (left - spare) / 2);
			if (left - spare <= over + sizeof(v)) {
				len[n] = left - spare - over;
			}
			zassert_ok(blob_db_update(id[n], v, len[n]));
			left -= over + len[n];
		}
		zassert_ok(blob_db_inspect_bucket_get(bid, &bs, NULL, NULL));
		zassert_equal(bs.free_bytes, spare);
		zassert_equal(bs.garbage_bytes, 0);

		zassert_ok(blob_db_txn_begin());

		const int rc = blob_db_delete(id[0]);

		zassert_true(rc == 0 || rc == -ENOSPC, "spare %zu: %d", spare, rc);
		zassert_ok(blob_db_txn_abort(), "spare %zu (delete: %d)", spare, rc);
		for (size_t i = 0; i < n; i++) {
			zassert_ok(blob_db_size(id[i], &got));
			zassert_equal(got, len[i]);
		}
	}
}

/* Ids are handed out inside until the master log has rotated, so the record
 * that opened the transaction is not in the active sector at its end. */
static void tx_rotate_inside(void)
{
	const uint32_t gen = tx_info().rot_gen;

	zassert_ok(tx_update(0, 40));
	while (tx_info().rot_gen < gen + 2) {
		zassert_not_equal(blob_db_alloc_id(), 0);
	}
	zassert_ok(tx_update(4, 41));
}

ZTEST(blob_db_txn, test_master_rotates_inside)
{
	zassert_ok(blob_db_txn_begin());
	tx_rotate_inside();
	zassert_ok(blob_db_txn_abort());
	tx_expect(&tx_old, "after abort");
	tx_remount();
	tx_expect(&tx_old, "after abort and a remount");

	tx_new = tx_old;
	zassert_ok(blob_db_txn_begin());
	tx_rotate_inside();
	zassert_ok(blob_db_txn_commit());
	tx_remount();
	tx_expect(&tx_new, "after commit and a remount");
}

/* Power cuts ---------------------------------------------------------------- */

enum tx_end { TX_COMMIT, TX_ABORT };

/* After a cut and a remount: which of the two states the store is in. */
static bool tx_outcome_is_new(const char *what, uint32_t at)
{
	tx_expect_settled(what);

	const int no_new = tx_differs(&tx_new);
	const int no_old = tx_differs(&tx_old);

	zassert_true(no_new < 0 || no_old < 0,
		     "%s %u: between the two states: id[%d] is not new, id[%d] "
		     "is not old", what, at, no_new, no_old);

	const bool is_new = no_new < 0;

	zassert_equal(blob_db_count(), tx_count(is_new ? &tx_new : &tx_old),
		      "%s %u", what, at);
	return is_new;
}

/* The recovered store is a working one and stays as it now is. */
static void tx_follow_up(bool is_new, const char *what, uint32_t at)
{
	if (is_new) {
		tx_old = tx_new;
	} else {
		tx_new = tx_old;
	}
	zassert_ok(blob_db_txn_begin(), "%s %u", what, at);
	zassert_ok(tx_update(3, 61), "%s %u", what, at);
	zassert_ok(tx_update(4, 62), "%s %u", what, at);
	zassert_ok(blob_db_txn_commit(), "%s %u", what, at);
	zassert_ok(blob_db_unmount());
	zassert_ok(blob_db_mount(), "%s %u: second remount failed", what, at);
	tx_expect_settled(what);
	tx_expect(&tx_new, what);
	zassert_ok(blob_db_unmount());
}

/* Run the calls and end as asked. *@p ended_on: whether the power still held
 * when commit or abort was called. */
static int tx_run(int (*script)(void), enum tx_end end, bool *ended_on)
{
	int rc = blob_db_txn_begin();

	zassert_ok(rc);
	rc = script();
	*ended_on = !tp.cut;
	if (rc != 0 || end == TX_ABORT) {
		zassert_true(rc == 0 || tp.cut, "a call failed uncut (%d)", rc);
		rc = blob_db_txn_abort();
		return rc ? rc : -ECANCELED;
	}
	return blob_db_txn_commit();
}

static bool tx_cut_here(const uint32_t *run_at, uint32_t n_runs, uint32_t k,
			uint32_t step)
{
	if (k % step == 0) {
		return true;
	}
	for (uint32_t r = 0; r < n_runs; r++) {
		if (k == run_at[r] || k + 1 == run_at[r]) {
			return true;
		}
	}
	return false;
}

static uint32_t tx_runs[TX_MAX_RUNS];

/* Arm cut @p n of the erases: before each one, then half way through it. */
static void tx_arm_erase(uint32_t n)
{
	tp.erase_armed = true;
	tp.erase_budget = n / 2;
	tp.erase_untouched = n % 2 == 0;
}

/* Cut one transaction at every write and erase it makes. The store is mounted,
 * and tx_old is what it holds. */
static void tx_sweep(int (*script)(void), enum tx_end end, const char *what)
{
	bool ended_on;

	zassert_ok(blob_db_unmount());
	tx_save();
	tx_new = tx_old;

	const uint32_t fill = tx_fill_seq;

	/* Uncut, for the trace and the two states. */
	zassert_ok(blob_db_mount());
	tx_power_on();
	zassert_equal(tx_run(script, end, &ended_on),
		      end == TX_COMMIT ? 0 : -ECANCELED);

	const uint32_t total = tp.bytes;
	const uint32_t n_erases = tp.erases;
	const uint32_t n_runs = tp.n_runs;
	const uint32_t step = DIV_ROUND_UP(total, TX_MAX_CUTS);

	memcpy(tx_runs, tp.run_at, n_runs * sizeof(tx_runs[0]));
	tx_expect(end == TX_COMMIT ? &tx_new : &tx_old, what);
	zassert_ok(blob_db_unmount());
	tx_keep_old = tx_old;
	tx_keep_new = tx_new;

	uint32_t n_cuts = 0, n_new = 0;
	bool was_new = false;

	for (uint32_t k = 0; k < total + 2 * n_erases; k++) {
		const bool erase = k >= total;

		if (!erase && !tx_cut_here(tx_runs, n_runs, k, step)) {
			continue;
		}
		if (k == total) {
			was_new = false;
		}
		tx_restore();
		tx_old = tx_keep_old;
		tx_new = tx_keep_old;
		tx_fill_seq = fill;
		zassert_ok(blob_db_mount());
		tx_power_on();
		tp.write_armed = !erase;
		tp.write_budget = k;
		if (erase) {
			tx_arm_erase(k - total);
		}

		const int rc = tx_run(script, end, &ended_on);

		zassert_true(tp.cut, "%s %u: the cut never fired", what, k);
		if (!tx_info().wedged) {
			/* What did not commit is not seen meanwhile either. */
			tx_new = tx_keep_new;
			tx_expect(rc == 0 ? &tx_new : &tx_old, "before the remount");
		}
		zassert_ok(blob_db_unmount(), "%s %u: still locked", what, k);
		tx_power_on();
		zassert_ok(blob_db_mount(), "%s %u: mount after the cut failed",
			   what, k);

		tx_new = tx_keep_new;

		const bool is_new = tx_outcome_is_new(what, k);

		if (is_new) {
			zassert_true(end == TX_COMMIT && ended_on,
				     "%s %u: kept without a commit", what, k);
		} else {
			zassert_true(rc != 0, "%s %u: commit reported success, "
				     "nothing kept", what, k);
			zassert_false(was_new, "%s %u: undone after a cut at an "
				      "earlier write had kept it", what, k);
		}
		was_new = is_new;
		n_cuts++;
		n_new += is_new;
		tx_follow_up(is_new, what, k);
	}
	TC_PRINT("%s: %u B, %u erases: %u cuts, %u kept it\n", what, total,
		 n_erases, n_cuts, n_new);
	if (end == TX_COMMIT) {
		zassert_true(n_new > 0 && n_new < n_cuts);
	}
	zassert_ok(blob_db_mount());
}

/* Fill id[0]'s bucket until the script's first update has to compact it. */
static void tx_fill_bucket(void)
{
	const uint16_t bid = (uint16_t)(tx_id[0] % tx_buckets);
	struct blob_db_inspect_bucket bs;

	for (int n = 0;; n++) {
		zassert_ok(blob_db_inspect_bucket_get(bid, &bs, NULL, NULL));
		if (bs.free_bytes < 90 + tx_info().slot_overhead) {
			break;
		}
		zassert_true(n < 1000);
		/* A different length each time, so none is stored as a delta. */
		zassert_ok(tx_update(n % 4, 30 + (size_t)(n % 40)));
	}
	tx_settle();
}

ZTEST(blob_db_txn, test_cut_anywhere_in_a_commit)
{
	tx_sweep(tx_script, TX_COMMIT, "commit");
}

ZTEST(blob_db_txn, test_cut_anywhere_in_an_abort)
{
	tx_sweep(tx_script, TX_ABORT, "abort");
}

ZTEST(blob_db_txn, test_cut_anywhere_with_a_compaction)
{
	tx_fill_bucket();
	tx_sweep(tx_script, TX_COMMIT, "compacting commit");
}

static int tx_rotating_script(void)
{
	const uint32_t gen = tx_info().rot_gen;
	int rc = tx_update(0, 40);

	while (rc == 0 && tx_info().rot_gen == gen) {
		rc = blob_db_alloc_id() == 0 ? -EIO : 0;
	}
	return rc ? rc : tx_update(4, 41);
}

ZTEST(blob_db_txn, test_cut_anywhere_with_a_rotation)
{
	/* From near the end of the log, or the trace is mostly id ceilings. */
	while (tx_info().master_log_cap - tx_info().master_log_used >
	       MIN(12, tx_info().master_log_cap)) {
		zassert_not_equal(blob_db_alloc_id(), 0);
	}
	tx_sweep(tx_rotating_script, TX_COMMIT, "rotating commit");
}

/* Leave the store with a transaction that a power cut ended before its
 * commit: tx_old is what it has to read, tx_new what it wrote. */
static void tx_interrupt(void)
{
	tx_new = tx_old;
	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_script());
	tx_power_off();
	zassert_equal(blob_db_txn_abort(), -EIO);
	zassert_ok(blob_db_unmount());
	tx_power_on();
}

/* The mount that undoes an interrupted transaction is cut in its turn, at
 * every write: the next one starts over. */
ZTEST(blob_db_txn, test_cut_anywhere_in_the_recovery)
{
	tx_fill_bucket();
	tx_interrupt();
	tx_save();

	zassert_ok(blob_db_mount());

	const uint32_t total = tp.bytes;
	const uint32_t n_erases = tp.erases;
	const uint32_t n_runs = tp.n_runs;
	const uint32_t step = DIV_ROUND_UP(total, TX_MAX_CUTS);
	uint32_t n_cuts = 0;

	memcpy(tx_runs, tp.run_at, n_runs * sizeof(tx_runs[0]));
	tx_expect_settled("recovery");
	tx_expect(&tx_old, "recovery");
	zassert_equal(tx_census().undone, 0);
	zassert_ok(blob_db_unmount());
	zassert_true(total > 0);
	tx_keep_old = tx_old;
	tx_keep_new = tx_new;

	for (uint32_t k = 0; k < total + 2 * n_erases; k++) {
		const bool erase = k >= total;

		if (!erase && !tx_cut_here(tx_runs, n_runs, k, step)) {
			continue;
		}
		tx_restore();
		tx_old = tx_keep_old;
		tx_new = tx_keep_new;
		tx_power_on();
		tp.write_armed = !erase;
		tp.write_budget = k;
		if (erase) {
			tx_arm_erase(k - total);
		}
		if (blob_db_mount() == 0) {
			if (!tx_info().wedged) {
				tx_expect(&tx_old, "in the cut mount's session");
			}
			zassert_ok(blob_db_unmount());
		}
		zassert_true(tp.cut, "recovery %u: the cut never fired", k);
		tx_power_on();
		zassert_ok(blob_db_mount(), "recovery %u: second mount failed", k);
		zassert_false(tx_outcome_is_new("recovery", k),
			      "recovery %u: kept without a commit", k);
		tx_follow_up(false, "recovery", k);
		n_cuts++;
	}
	TC_PRINT("recovery: %u B, %u erases: %u cuts\n", total, n_erases, n_cuts);
	zassert_ok(blob_db_mount());
}

/* A rollback that cannot write: what the transaction wrote stays unseen, no
 * new one begins, and a remount puts it right. */
ZTEST(blob_db_txn, test_failed_rollback_is_retried_by_the_next_mount)
{
	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_script());
	tx_power_off();
	zassert_equal(blob_db_txn_abort(), -EIO);
	tx_power_on();

	zassert_equal(blob_db_txn_begin(), -EIO);
	if (!tx_info().wedged) {
		tx_expect(&tx_old, "after the failed abort");
		zassert_true(tx_census().undone > 0);
		/* Plain calls still work, in the buckets it left as well. */
		tx_new = tx_old;

		const int rc = tx_update(0, 70);

		if (rc == -EROFS) {
			/* UBI, once an erase has failed: until it is attached
			 * again it takes no write from anyone. */
			tx_new = tx_old;
		} else {
			zassert_ok(rc);
			zassert_ok(tx_update(6, 71));
			zassert_ok(tx_delete(1));
			tx_settle();
		}
		tx_expect(&tx_old, "after plain calls");
	}

	tx_remount();
	tx_expect_settled("after the remount");
	tx_expect(&tx_old, "after the remount");
	zassert_equal(tx_census().undone, 0);
	tx_new = tx_old;
	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(0, 72));
	zassert_ok(blob_db_txn_commit());
	tx_expect(&tx_new, "after the next one");
}

/* The commit record itself cannot be written: not committed as far as this
 * session goes, and nothing may be written until a remount has decided. */
ZTEST(blob_db_txn, test_failed_commit_refuses_writes_until_remount)
{
	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_script());
	tx_power_off();
	zassert_equal(blob_db_txn_commit(), -EIO);
	tx_power_on();

	tx_expect(&tx_old, "after the failed commit");
	zassert_equal(blob_db_update(tx_id[0], "x", 1), -EIO);
	zassert_equal(blob_db_txn_begin(), -EIO);

	tx_remount();
	tx_expect(&tx_old, "after the remount");
	tx_new = tx_old;
	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(0, 72));
	zassert_ok(blob_db_txn_commit());
}

ZTEST(blob_db_txn, test_erase_all_clears_a_failed_rollback)
{
	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(0, 80));
	tx_power_off();
	zassert_equal(blob_db_txn_abort(), -EIO);
	tx_power_on();
	if (tx_info().wedged) {
		ztest_test_skip();   /* erase_all needs a store that writes */
	}

	const int rc = blob_db_erase_all();

	if (rc == -EROFS) {
		ztest_test_skip();   /* UBI, once an erase has failed */
	}
	zassert_ok(rc);
	tx_expect_settled("after erase_all");
	zassert_ok(blob_db_txn_begin());

	const uint64_t id = blob_db_alloc_id();

	zassert_ok(blob_db_update(id, "x", 1));
	zassert_ok(blob_db_txn_commit());
	tx_remount();
	zassert_true(blob_db_exists(id));
}

/* Random history: transactions, some nested, some aborted; plain calls;
 * remounts; and power cuts in all of them. */
static int tx_random_call(void)
{
	const int i = (int)tx_rnd(TX_IDS);
	const size_t max = i == TX_LARGE ? TX_MAX : TX_SMALL;
	const struct tx_obj *o = &tx_new.o[i];

	switch (tx_rnd(8)) {
	case 0:
		return tx_delete(i);
	case 1:
	case 2:
	case 3:
		if (o->live && o->len > 0) {
			const size_t off = tx_rnd(o->len);

			return tx_write(i, off, 1 + tx_rnd((uint32_t)MIN(max - off,
									 60)));
		}
		__fallthrough;
	default:
		return tx_update(i, i == TX_LARGE && tx_rnd(2) == 0
					    ? 2200 + tx_rnd(TX_MAX - 2200)
					    : tx_rnd(TX_SMALL));
	}
}

ZTEST(blob_db_txn, test_random_history)
{
	uint32_t n_cut = 0, n_kept = 0, n_undone = 0, n_nospace = 0, n_ok = 0;

	for (int step = 0; step < TX_RANDOM_STEPS; step++) {
		const bool plain = tx_rnd(4) == 0;
		const bool abort = tx_rnd(5) == 0;
		bool committed = false, may_be_new = false;
		int rc;

		tx_new = tx_old;
		tx_power_on();
		if (tx_rnd(3) == 0) {
			if (tx_rnd(4) == 0) {
				tp.erase_armed = true;
				tp.erase_budget = tx_rnd(5);
			} else {
				tp.write_armed = true;
				tp.write_budget = tx_rnd(1500);
			}
		}

		if (plain) {
			rc = tx_random_call();
			if (tp.cut && rc != 0) {
				/* Redo the call on the model only: it may have
				 * landed. Nothing to compare with but "one of
				 * the two", so settle for either below. */
				may_be_new = true;
			}
			committed = rc == 0;
		} else {
			const uint32_t n = 1 + tx_rnd(9);
			const uint32_t nest = tx_rnd(4);

			zassert_ok(blob_db_txn_begin(), "step %d", step);
			rc = 0;
			for (uint32_t c = 0; c < n && (rc == 0 || rc == -ENOENT); c++) {
				if (c == nest) {
					zassert_ok(blob_db_txn_begin());
				}
				rc = tx_random_call();
				if (c == nest) {
					/* A large object left half written has
					 * doomed it. */
					const int inner = blob_db_txn_commit();

					zassert_true(inner == 0 ||
						     (inner == -ECANCELED &&
						      (rc != 0 || tp.cut)),
						     "step %d: inner commit %d",
						     step, inner);
					rc = inner ? inner : rc;
				}
			}
			if ((rc != 0 && rc != -ENOENT) || abort) {
				zassert_true(rc == 0 || rc == -ENOENT || tp.cut ||
					     rc == -ENOSPC || rc == -ECANCELED,
					     "step %d: %d", step, rc);
				n_nospace += !tp.cut && (rc == -ENOSPC ||
							 rc == -ECANCELED);
				rc = blob_db_txn_abort();
				zassert_true(rc == 0 || (rc == -EIO && tp.cut),
					     "step %d: abort %d", step, rc);
			} else {
				const bool on = !tp.cut;

				rc = blob_db_txn_commit();
				zassert_true(rc == 0 || tp.cut, "step %d: commit %d",
					     step, rc);
				committed = rc == 0;
				may_be_new = rc != 0 && on;
			}
		}

		if (!tp.cut) {
			tx_expect(committed ? &tx_new : &tx_old, "uncut");
			if (committed) {
				tx_settle();
			}
			n_ok++;
			if (tx_rnd(16) == 0) {
				tx_power_on();
				tx_remount();
				tx_expect(&tx_old, "after a clean remount");
			}
			continue;
		}

		n_cut++;
		zassert_ok(blob_db_unmount());
		tx_power_on();
		if (tx_rnd(2) == 0) {
			tp.write_armed = true;
			tp.write_budget = tx_rnd(1200);
			if (blob_db_mount() == 0) {
				zassert_ok(blob_db_unmount());
			}
			tx_power_on();
		}
		zassert_ok(blob_db_mount(), "step %d: mount after the cut", step);
		tx_expect_settled("random history");
		if (plain && may_be_new) {
			/* A single call: every other id as before, and this one
			 * whole. What it now reads is the state from here on. */
			int changed = 0;

			for (int i = 0; i < TX_IDS; i++) {
				struct tx_obj *o = &tx_old.o[i];
				size_t got = 0;

				rc = blob_db_read(tx_id[i], 0, tx_buf,
						  sizeof(tx_buf), &got);
				zassert_true(rc == 0 || rc == -ENOENT, "step %d", step);
				if (o->live != (rc == 0) ||
				    (o->live && (o->len != got ||
						 memcmp(o->v, tx_buf, got)))) {
					changed++;
					o->live = rc == 0;
					o->len = (uint16_t)got;
					memcpy(o->v, tx_buf, got);
				}
			}
			zassert_true(changed <= 1, "step %d: one call changed %d ids",
				     step, changed);
			continue;
		}

		const bool is_new = tx_differs(&tx_new) < 0 &&
				    !tx_same(&tx_new, &tx_old);

		if (is_new) {
			zassert_true(committed || may_be_new,
				     "step %d: kept without a commit", step);
			tx_settle();
			n_kept++;
		} else {
			tx_expect(&tx_old, "after a cut");
			zassert_true(!committed || tx_same(&tx_new, &tx_old),
				     "step %d: committed and lost", step);
			n_undone++;
		}
	}
	zassert_equal(blob_db_count(), tx_count(&tx_old));
	zassert_equal(tx_census().undone, 0);
	TC_PRINT("%u uncut, %u cut (%u kept, %u undone), %u without room\n", n_ok,
		 n_cut, n_kept, n_undone, n_nospace);
	zassert_true(n_kept > 0 && n_undone > 0);
}

/* Large objects ------------------------------------------------------------- */

#if defined(CONFIG_BLOB_DB_LARGE_PAYLOADS)
ZTEST(blob_db_txn, test_large_objects)
{
	const unsigned int segs = tx_census().segments;

	zassert_true(segs > 0);
	/* Replaced, then deleted, then bound again, with small calls between. */
	for (int pass = 0; pass < 2; pass++) {
		tx_new = tx_old;
		zassert_ok(blob_db_txn_begin());
		zassert_ok(tx_update(TX_LARGE, TX_MAX - 700));
		zassert_ok(tx_write(TX_LARGE, 100, 50));
		zassert_ok(tx_update(3, TX_MAX - 900));
		zassert_ok(tx_delete(3));
		zassert_ok(tx_update(2, 20));
		tx_expect(&tx_new, "inside");
		if (pass == 0) {
			zassert_ok(blob_db_txn_abort());
			tx_expect(&tx_old, "after abort");
			zassert_equal(tx_census().segments, segs, "segments leaked");
		} else {
			zassert_ok(blob_db_txn_commit());
			tx_expect(&tx_new, "after commit");
			tx_settle();
		}
		tx_remount();
		tx_expect(&tx_old, "after a remount");
	}
	/* One object of about the same size, and no segment of the others. */
	zassert_true(tx_census().segments <= segs, "segments leaked");
	zassert_equal(tx_info().seg_owner, 0);
}

#if defined(CONFIG_BLOB_DB_TEST_CRASH_HOOKS)
/* A call that stops with an object half written leaves nothing a commit could
 * keep. */
ZTEST(blob_db_txn, test_half_written_object_dooms_the_transaction)
{
	static const enum blob_db_test_cut cuts[] = {
		BLOB_DB_CUT_AFTER_OWNER_SET, BLOB_DB_CUT_MID_SEGMENTS,
		BLOB_DB_CUT_AFTER_SEGMENTS, BLOB_DB_CUT_AFTER_COMMIT,
		BLOB_DB_CUT_AFTER_RELEASE,
	};
	const unsigned int segs = tx_census().segments;

	for (size_t k = 0; k < ARRAY_SIZE(cuts); k++) {
		zassert_ok(blob_db_txn_begin());
		zassert_ok(tx_update(0, 44));
		blob_db_test_cut = cuts[k];
		tx_fill(tx_buf, TX_MAX - 300);
		zassert_equal(blob_db_update(tx_id[TX_LARGE], tx_buf, TX_MAX - 300),
			      -EINTR, "cut %u", (unsigned int)k);
		zassert_equal(blob_db_update(tx_id[1], "x", 1), -ECANCELED);
		zassert_equal(blob_db_txn_commit(), -ECANCELED);
		tx_expect(&tx_old, "after the refused commit");
		zassert_equal(tx_census().segments, segs, "cut %u: segments leaked",
			      (unsigned int)k);
	}
	blob_db_test_cut = BLOB_DB_CUT_NONE;
}
#endif
#endif /* CONFIG_BLOB_DB_LARGE_PAYLOADS */

/* Damaged master records ----------------------------------------------------- */

#if defined(CONFIG_BLOB_DB_BACKEND_FLASH_AREA)
/* Rot the last @p n records of the active master sector, unmounted. */
static void tx_rot_records(const struct blob_db_inspect_info *in, uint16_t n)
{
	zassert_true(in->master_log_used >= n);
	mi_sector_read(in->active_master);
	for (uint16_t i = 1; i <= n; i++) {
		mi_sec[MI_LOG_OFF + (size_t)(in->master_log_used - i) *
				    in->master_rec_size + 9] ^= 0x5a;
	}
	mi_sector_write(in->active_master);
}

/* A fresh rotation, so that a transaction's three records share a sector with
 * an older one. */
static void tx_new_sector(void)
{
	const uint32_t gen = tx_info().rot_gen;

	while (tx_info().rot_gen == gen) {
		zassert_not_equal(blob_db_alloc_id(), 0);
	}
}

/* One bad record costs a commit nothing, and nor do both of its closing ones:
 * an open record with two bad ones behind it was closed. */
ZTEST(blob_db_txn, test_commit_survives_bad_closing_records)
{
	if (tx_info().master_log_cap < 8) {
		ztest_test_skip();   /* the records are not in one sector */
	}
	for (uint16_t n = 1; n <= 3; n++) {
		tx_new_sector();

		const uint32_t seq = tx_info().tx_seq;

		zassert_ok(blob_db_txn_begin());
		zassert_ok(tx_update(0, 90 + n));
		zassert_ok(tx_update(4, 80 + n));
		zassert_ok(tx_delete(1));
		zassert_ok(tx_update(1, 70 + n));
		zassert_ok(blob_db_txn_commit());

		const struct blob_db_inspect_info in = tx_info();

		zassert_true(in.master_log_used >= 4);
		zassert_ok(blob_db_unmount());
		tx_rot_records(&in, n);
		zassert_ok(blob_db_mount(), "%u bad", n);
		tx_expect_settled("bad records");
		tx_expect(&tx_new, "bad records");
		/* Whatever the counter reads now, no number is used twice. */
		zassert_true(tx_info().tx_seq >= seq + 2, "%u bad: counter %u after "
			     "%u", n, tx_info().tx_seq, seq + 2);
		tx_settle();

		/* Mount has written the copy that was lost, so the next bad
		 * record costs nothing either. */
		const struct blob_db_inspect_info again = tx_info();

		zassert_ok(blob_db_unmount());
		tx_rot_records(&again, 1);
		zassert_ok(blob_db_mount(), "%u bad, then one", n);
		tx_expect_settled("bad records, then one");
		tx_expect(&tx_old, "bad records, then one");

		/* And it stays so through a transaction that is undone. */
		zassert_ok(blob_db_txn_begin());
		zassert_ok(tx_script());
		zassert_ok(blob_db_txn_abort());
		tx_remount();
		tx_expect(&tx_old, "after another one");
		tx_new = tx_old;
	}
}

/* The power goes exactly between the two closing records. That is a commit, and
 * the mount after it writes the copy that is missing. */
ZTEST(blob_db_txn, test_mount_completes_the_closing_pair)
{
	if (tx_info().master_log_cap < 8) {
		ztest_test_skip();   /* the records are not in one sector */
	}
	tx_new_sector();
	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(0, 91));
	tx_power_on();
	zassert_ok(blob_db_txn_commit());

	const uint32_t both = tp.bytes;

	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(0, 92));
	zassert_ok(tx_update(4, 93));
	tx_power_on();
	tp.write_armed = true;
	tp.write_budget = both / 2;
	zassert_ok(blob_db_txn_commit());
	zassert_true(tp.cut);
	zassert_ok(blob_db_unmount());
	tx_power_on();

	zassert_ok(blob_db_mount());

	const struct blob_db_inspect_info in = tx_info();

	tx_expect(&tx_new, "after the cut");
	zassert_ok(blob_db_unmount());
	tx_rot_records(&in, 1);
	zassert_ok(blob_db_mount());
	tx_expect_settled("one of the pair bad");
	tx_expect(&tx_new, "one of the pair bad");
}

/* Lose the active master sector, unmounted. */
static void tx_lose_master(const struct blob_db_inspect_info *in)
{
	mi_sector_read(in->active_master);
	memset(mi_sec, 0, MI_LOG_OFF);
	mi_sector_write(in->active_master);
}

/* The same cut after the log rotated inside. The other sector then still ends
 * on the transaction's open state, and the one that says "closed" may be the
 * next thing to be lost: mount has to replace the other sector, not only add a
 * copy beside the first. */
ZTEST(blob_db_txn, test_mount_completes_the_pair_in_the_other_sector)
{
	struct blob_db_inspect_info in;

	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_update(0, 94));
	for (const uint32_t gen = tx_info().rot_gen;
	     tx_info().rot_gen == gen;) {
		zassert_not_equal(blob_db_alloc_id(), 0);
	}
	zassert_ok(tx_update(4, 95));

	/* The first erase from here on is the second closing record's. */
	tx_power_on();
	tx_arm_erase(0);
	zassert_ok(blob_db_txn_commit());
	zassert_true(tp.cut);
	zassert_ok(blob_db_unmount());
	tx_power_on();
	zassert_ok(blob_db_mount());
	tx_expect(&tx_new, "after the cut");

	for (int i = 0; i < 3; i++) {
		in = tx_info();
		zassert_ok(blob_db_unmount());
		tx_lose_master(&in);
		zassert_ok(blob_db_mount());
		tx_expect_settled("newest sector lost");
		tx_expect(&tx_new, "newest sector lost");
	}
}

/* One bad record behind an open one is a commit that a power cut tore. */
ZTEST(blob_db_txn, test_torn_closing_record_is_no_commit)
{
	struct blob_db_inspect_info in;

	tx_new_sector();
	zassert_ok(blob_db_txn_begin());
	zassert_ok(tx_script());
	in = tx_info();
	if (in.master_log_used == in.master_log_cap) {
		ztest_test_skip();   /* the closing record would rotate */
	}
	tx_power_off();
	zassert_equal(blob_db_txn_abort(), -EIO);
	zassert_ok(blob_db_unmount());
	tx_power_on();

	/* Half a record. */
	mi_sector_read(in.active_master);
	memset(mi_sec + MI_LOG_OFF + (size_t)in.master_log_used * in.master_rec_size,
	       0x11, in.master_rec_size / 2);
	mi_sector_write(in.active_master);

	zassert_ok(blob_db_mount());
	tx_expect_settled("torn record");
	tx_expect(&tx_old, "torn record");
}

#if !defined(CONFIG_BLOB_DB_PROTECTED)
/* A store formatted without the feature takes every call but begin. */
ZTEST(blob_db_txn, test_store_without_the_feature)
{
	zassert_ok(blob_db_unmount());
	for (uint8_t slot = 0; slot < 2; slot++) {
		struct mhdr_img h;

		master_hdr_read_raw(slot, &h);
		zassert_true(h.incompat & TX_FEAT_TXN, "formatted without TXN");
		h.incompat &= ~(uint32_t)TX_FEAT_TXN;
		mhdr_seal(&h);
		master_hdr_rewrite_raw(slot, &h);
	}
	zassert_ok(blob_db_mount());
	tx_expect(&tx_old, "without the feature");
	zassert_equal(blob_db_txn_begin(), -ENOTSUP);
	zassert_equal(blob_db_txn_commit(), -EINVAL);
	zassert_ok(tx_update(0, 50));
	tx_expect(&tx_new, "after a plain call");
	zassert_equal(tx_info().tx_seq, 0);
}
#endif
#endif /* CONFIG_BLOB_DB_BACKEND_FLASH_AREA */
