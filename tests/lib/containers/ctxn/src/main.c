/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: Apache-2.0
 *
 * Container transactions (<app/lib/containers/ctxn.h>).
 *
 * The world is what an application that registers items keeps: two maps,
 * a counter in a blob of its own and a log. One group adds several items and
 * touches all four. The store is compared with a model in RAM, before and after
 * the group: after a power cut and a remount it has to equal one of the two,
 * whole, and the open log handle has to agree with the flash whatever became of
 * the group. The power is cut beneath blob_db, by the flash simulator.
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
#include <app/lib/blob_db_iostats.h>
#include <app/lib/containers/ctxn.h>
#include <app/lib/containers/kvhash.h>
#include <app/lib/containers/logring.h>

#define PART      PARTITION_ID(storage_partition)
#define PART_SIZE DT_REG_SIZE(DT_NODELABEL(storage_partition))
#define BUFFER    CONFIG_BLOB_CONTAINERS_TXN_BUF_SIZE

static const struct map_ops *ops = &kvhash_map_ops;

/* Power ------------------------------------------------------------------- */

static struct {
	bool cut;
	bool write_armed, erase_armed;
	uint32_t write_budget, erase_budget;
	uint32_t bytes, erases;
} pw;

static const struct device *sim;
static uint8_t *part;
static uint8_t snap[PART_SIZE];

static int cb_write_byte(const struct device *dev, off_t off, uint8_t data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(off);
	if (pw.cut || (pw.write_armed && pw.write_budget-- == 0)) {
		pw.cut = true;
		return -EIO;
	}
	pw.bytes++;
	return data;
}

static int cb_erase_unit(const struct device *dev, off_t unit_off)
{
	size_t size;
	uint8_t *mem = flash_simulator_get_memory(dev, &size);
	struct flash_pages_info page;

	(void)flash_get_page_info_by_offs(dev, unit_off, &page);
	if (pw.cut || (pw.erase_armed && pw.erase_budget-- == 0)) {
		if (!pw.cut) {
			memset(&mem[unit_off], 0xff, page.size / 2);
		}
		pw.cut = true;
		return -EIO;
	}
	memset(&mem[unit_off], 0xff, page.size);
	pw.erases++;
	return 0;
}

static const struct flash_simulator_cb cb = {
	.write_byte = cb_write_byte,
	.erase_unit = cb_erase_unit,
};

static void power_on(void)
{
	memset(&pw, 0, sizeof(pw));
}

/* World and model --------------------------------------------------------- */

#define MAX_ITEMS 96
#define KEY_LEN   8
#define VAL_LEN   12
#define STATE_LEN 64
#define REC_LEN   32

struct model {
	uint32_t next;              /* the counter blob */
	uint8_t gen[MAX_ITEMS];     /* value written last, 0 = absent */
	uint32_t n_recs;            /* records ever appended */
};

static uint64_t map_a, map_b, counter_id;
static uint64_t log_root;
static logring_t log_h;
static struct model now, before;

static uint32_t rng = 1;

static uint32_t rnd(uint32_t n)
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	return rng % n;
}

static void item_key(uint8_t k[KEY_LEN], int i)
{
	for (int j = 0; j < KEY_LEN; j++) {
		k[j] = (uint8_t)(i * 31 + j * 7);
	}
	k[0] = (uint8_t)i;
}

static void item_val(uint8_t v[VAL_LEN], int i, uint8_t gen)
{
	memset(v, gen, VAL_LEN);
	v[0] = (uint8_t)i;
}

/* One item: the counter, then both maps. */
static int item_put(int i, uint8_t gen)
{
	uint8_t k[KEY_LEN], v[VAL_LEN], c[STATE_LEN] = { 0 };
	const uint16_t ref = (uint16_t)i;
	uint32_t next = now.next + 1;
	int rc;

	memcpy(&c[8], &next, sizeof(next));
	rc = ctxn_update(counter_id, c, sizeof(c));
	if (rc != 0) {
		return rc;
	}
	now.next = next;
	item_key(k, i);
	item_val(v, i, gen);
	rc = ops->set(map_a, k, sizeof(k), v, sizeof(v));
	if (rc == 0) {
		rc = ops->set(map_b, &ref, sizeof(ref), v, sizeof(v));
	}
	if (rc == 0) {
		now.gen[i] = gen;
	}
	return rc;
}

static int item_del(int i)
{
	uint8_t k[KEY_LEN];
	const uint16_t ref = (uint16_t)i;
	int rc;

	item_key(k, i);
	rc = ops->del(map_a, k, sizeof(k));
	if (rc == 0) {
		rc = ops->del(map_b, &ref, sizeof(ref));
	}
	if (rc == 0) {
		now.gen[i] = 0;
	}
	return rc;
}

static int note(void)
{
	uint8_t r[REC_LEN];

	memset(r, (uint8_t)now.n_recs, sizeof(r));
	memcpy(r, &now.n_recs, sizeof(now.n_recs));

	const int rc = logring_append(&log_h, r, sizeof(r), NULL);

	if (rc == 0) {
		now.n_recs++;
	}
	return rc;
}

static void world_make(void)
{
	const struct map_config a = {
		.expected_entries = MAX_ITEMS, .typical_entry_bytes = 16,
	};
	const struct logring_cfg lc = { .capacity_bytes = REC_LEN * 24 };
	const uint8_t c[STATE_LEN] = { 0 };

	map_a = blob_db_alloc_id();
	map_b = blob_db_alloc_id();
	counter_id = blob_db_alloc_id();
	zassert_ok(ops->create(map_a, &a));
	zassert_ok(ops->create(map_b, &a));
	zassert_ok(blob_db_update(counter_id, c, sizeof(c)));
	zassert_ok(logring_create(&lc, &log_root));
	zassert_ok(logring_open(log_root, &log_h));
	memset(&now, 0, sizeof(now));
}

/* The number of entries a walk of a map meets, or -1 if one is not as in @p m. */
static int walked(uint64_t map, const struct model *m)
{
	uint8_t k[KEY_LEN], v[VAL_LEN];
	size_t klen = 0, vlen;
	int n = 0, rc;

	while ((rc = ops->next(map, k, klen, k, sizeof(k), &klen, v, sizeof(v),
			       &vlen)) == 0) {
		if (vlen != VAL_LEN || k[0] >= MAX_ITEMS || v[0] != k[0] ||
		    v[1] != m->gen[k[0]]) {
			return -1;
		}
		n++;
	}
	return rc == -ENODATA ? n : -1;
}

/* Whether the store, read through the containers, equals @p m; else why. */
static const char *differs(const struct model *m, logring_t *h)
{
	uint8_t c[STATE_LEN], v[16], k[KEY_LEN], want[VAL_LEN];
	size_t got, n = 0, count;

	if (ctxn_get(counter_id, c, sizeof(c), &got) != 0 || got != sizeof(c) ||
	    memcmp(&c[8], &m->next, 4) != 0) {
		return "counter";
	}
	for (int i = 0; i < MAX_ITEMS; i++) {
		const uint16_t ref = (uint16_t)i;
		const int want_rc = m->gen[i] ? 0 : -ENOENT;

		n += m->gen[i] != 0;
		item_key(k, i);
		item_val(want, i, m->gen[i]);
		if (ops->get(map_a, k, sizeof(k), v, sizeof(v), &got) != want_rc ||
		    (want_rc == 0 && (got != VAL_LEN || memcmp(v, want, VAL_LEN) != 0))) {
			return "map A";
		}
		if (ops->get(map_b, &ref, sizeof(ref), v, sizeof(v), &got) != want_rc ||
		    (want_rc == 0 && (got != VAL_LEN || memcmp(v, want, VAL_LEN) != 0))) {
			return "map B";
		}
	}
	if (ops->count(map_a, &count) != 0 || count != n ||
	    ops->count(map_b, &count) != 0 || count != n) {
		return "count";
	}
	if (walked(map_a, m) != (int)n || walked(map_b, m) != (int)n) {
		return "walk";
	}

	/* The records that are left are the newest, without a gap. */
	uint8_t r[64];
	logring_cursor cur;
	uint32_t no = 0, seen = 0, prev = 0;

	if (logring_seek_oldest(h, &cur) != 0) {
		return "log seek";
	}
	int rc;

	while ((rc = logring_next(h, &cur, r, sizeof(r), &got, NULL)) == 0) {
		memcpy(&no, r, sizeof(no));
		if (got != REC_LEN || r[REC_LEN - 1] != (uint8_t)no || (seen > 0 && no != prev + 1)) {
			return "log record";
		}
		prev = no;
		seen++;
	}
	if (rc != -ENOENT) {
		return "log walk";
	}
	if (m->n_recs != (seen > 0 ? prev + 1 : 0)) {
		return "log end";
	}

	struct logring_stats st;

	if (logring_stats(h, &st) != 0 || st.count != seen || st.bytes != seen * REC_LEN) {
		return "log stats";
	}
	return NULL;
}

static void expect(const struct model *m, logring_t *h, const char *where)
{
	const char *d = differs(m, h);

	zassert_is_null(d, "%s: %s is not as expected", where, d);
}

static void remount(void)
{
	power_on();
	(void)blob_db_unmount();
	zassert_ok(blob_db_mount());
	zassert_ok(logring_open(log_root, &log_h));
}

static void before_each(void *fixture)
{
	const struct flash_area *fa;
	size_t size;

	ARG_UNUSED(fixture);
	zassert_ok(flash_area_open(PART, &fa));
	sim = fa->fa_dev;
	part = (uint8_t *)flash_simulator_get_memory(sim, &size) + fa->fa_off;
	zassert_equal(fa->fa_size, sizeof(snap));
	flash_area_close(fa);
	power_on();
	flash_simulator_set_callbacks(sim, &cb);
	(void)blob_db_unmount();
	(void)blob_db_mount();
	zassert_ok(blob_db_format());
	world_make();
	rng = 0x2f6e2b1;
}

static K_THREAD_STACK_DEFINE(peer_stack, 16384);
static struct k_thread peer;

static void lock_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	(void)blob_db_txn_undone();
}

static void after_each(void *fixture)
{
	ARG_UNUSED(fixture);
	power_on();
	flash_simulator_set_callbacks(sim, NULL);

	/* This is not the thread that ran the case. If that one ended inside a
	 * transaction, it took the lock with it: say so, and do not hang. */
	k_thread_create(&peer, peer_stack, K_THREAD_STACK_SIZEOF(peer_stack),
			lock_fn, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	zassert_ok(k_thread_join(&peer, K_SECONDS(5)),
		   "the case ended inside a transaction; no other can run");
	(void)blob_db_unmount();
}

ZTEST_SUITE(ctxn, NULL, NULL, before_each, after_each, NULL);

/* The group every case uses: @p n items from @p first and one record. */
static int group(int first, int n, uint8_t gen)
{
	int rc = ctxn_begin();

	if (rc != 0) {
		return rc;
	}
	for (int i = 0; i < n && rc == 0; i++) {
		rc = item_put(first + i, gen);
	}
	if (rc == 0) {
		rc = note();
	}
	return ctxn_end(rc);
}

/* Cases ------------------------------------------------------------------- */

ZTEST(ctxn, test_commit_is_seen_and_kept)
{
	zassert_ok(group(0, 10, 1));
	expect(&now, &log_h, "after the commit");
	zassert_ok(group(5, 10, 2));
	expect(&now, &log_h, "after the second");
	remount();
	expect(&now, &log_h, "after a remount");
}

ZTEST(ctxn, test_reads_inside_see_the_writes)
{
	zassert_ok(group(0, 6, 1));
	zassert_ok(ctxn_begin());
	zassert_ok(item_put(3, 7));
	zassert_ok(item_put(8, 7));
	zassert_ok(item_del(0));
	zassert_ok(note());
	expect(&now, &log_h, "inside");
	zassert_ok(ctxn_commit());
	expect(&now, &log_h, "after the commit");
}

ZTEST(ctxn, test_abort_restores_maps_and_handle)
{
	zassert_ok(group(0, 10, 1));

	for (int round = 0; round < 3; round++) {
		before = now;
		zassert_ok(ctxn_begin());
		for (int i = 0; i < 12; i++) {
			zassert_ok(item_put(i, 9));
		}
		zassert_ok(item_del(2));
		for (int i = 0; i < 6; i++) {
			zassert_ok(note());   /* past a checkpoint */
		}
		zassert_ok(ctxn_abort());
		now = before;
		expect(&now, &log_h, "after the abort");
	}
	/* The handle goes on where it was. */
	zassert_ok(group(10, 3, 2));
	expect(&now, &log_h, "after the next group");
	remount();
	expect(&now, &log_h, "after a remount");
}

ZTEST(ctxn, test_reset_of_a_log_is_undone)
{
	for (int i = 0; i < 9; i++) {
		zassert_ok(note());
	}
	before = now;
	zassert_ok(ctxn_begin());
	zassert_ok(logring_reset(&log_h));
	zassert_ok(note());
	zassert_ok(ctxn_abort());
	now = before;
	expect(&now, &log_h, "after the abort");
	remount();
	expect(&now, &log_h, "after a remount");
}

ZTEST(ctxn, test_inner_abort_dooms_the_group)
{
	zassert_ok(group(0, 4, 1));
	before = now;

	zassert_ok(ctxn_begin());
	zassert_ok(item_put(1, 5));
	zassert_ok(note());
	zassert_ok(ctxn_begin());
	zassert_ok(item_put(2, 5));
	zassert_ok(ctxn_abort());
	zassert_equal(item_put(3, 5), -ECANCELED);
	zassert_equal(ctxn_commit(), -ECANCELED);
	now = before;
	expect(&now, &log_h, "after the doomed commit");

	/* The level in between is told, too. */
	zassert_ok(ctxn_begin());
	zassert_ok(ctxn_begin());
	zassert_ok(item_put(1, 5));
	zassert_ok(ctxn_begin());
	zassert_ok(ctxn_abort());
	zassert_equal(ctxn_commit(), -ECANCELED);
	zassert_equal(ctxn_commit(), -ECANCELED);
	now = before;
	expect(&now, &log_h, "after three levels");

	/* An inner commit alone makes nothing durable. */
	zassert_ok(ctxn_begin());
	zassert_ok(group(20, 3, 6));
	zassert_ok(ctxn_abort());
	now = before;
	expect(&now, &log_h, "after the outer abort");
	remount();
	expect(&now, &log_h, "after a remount");
}

ZTEST(ctxn, test_calls_outside)
{
	uint8_t b[4] = { 1, 2, 3, 4 };
	size_t got;

	zassert_false(ctxn_active());
	zassert_equal(ctxn_commit(), -EINVAL);
	zassert_equal(ctxn_abort(), -EINVAL);

	const uint64_t id = blob_db_alloc_id();

	zassert_ok(ctxn_update(id, b, sizeof(b)));
	zassert_ok(blob_db_get(id, b, sizeof(b), &got));
	zassert_ok(ctxn_delete(id));
	zassert_equal(ctxn_get(id, b, sizeof(b), &got), -ENOENT);
	zassert_ok(ctxn_begin());
	zassert_true(ctxn_active());
	zassert_ok(ctxn_commit());
}

/* ctxn_* answers as blob_db would, from the buffer. */
ZTEST(ctxn, test_blob_calls_inside)
{
	const uint64_t id = blob_db_alloc_id(), other = blob_db_alloc_id();
	uint8_t b[32], o[32];
	size_t got = 99;

	for (size_t i = 0; i < sizeof(b); i++) {
		b[i] = (uint8_t)i;
	}
	zassert_ok(ctxn_begin());
	zassert_equal(ctxn_update(0, b, 4), -EINVAL);
	zassert_equal(ctxn_update(id, NULL, 4), -EINVAL);
	zassert_equal(ctxn_get(id, o, sizeof(o), &got), -ENOENT);
	zassert_equal(ctxn_delete(id), -ENOENT);
	zassert_ok(ctxn_update(id, b, 20));
	zassert_equal(ctxn_get(id, o, 19, &got), -ENOMEM);
	zassert_ok(ctxn_get(id, o, sizeof(o), &got));
	zassert_equal(got, 20);
	zassert_mem_equal(o, b, 20);
	zassert_ok(ctxn_read(id, 15, o, 10, &got));
	zassert_equal(got, 5);
	zassert_mem_equal(o, &b[15], 5);
	zassert_ok(ctxn_read(id, 20, o, 10, &got));
	zassert_equal(got, 0);
	zassert_ok(ctxn_read(id, 500, o, 10, &got));
	zassert_equal(got, 0);
	zassert_ok(ctxn_update(id, NULL, 0));
	zassert_ok(ctxn_get(id, o, sizeof(o), &got));
	zassert_equal(got, 0);
	/* Never on the flash, and gone again. */
	zassert_ok(ctxn_delete(id));
	zassert_equal(ctxn_get(id, o, sizeof(o), &got), -ENOENT);
	zassert_equal(ctxn_delete(id), -ENOENT);
	zassert_ok(ctxn_update(other, b, 7));
	zassert_ok(ctxn_commit());
	zassert_false(blob_db_exists(id));
	zassert_ok(blob_db_get(other, o, sizeof(o), &got));
	zassert_equal(got, 7);

	/* A delete of what is on the flash hides it at once, and a later
	 * update brings it back. */
	zassert_ok(ctxn_begin());
	zassert_ok(ctxn_update(other, b, 9));
	zassert_ok(ctxn_delete(other));
	zassert_equal(ctxn_get(other, o, sizeof(o), &got), -ENOENT);
	zassert_ok(ctxn_update(other, b, 11));
	zassert_ok(ctxn_commit());
	zassert_ok(blob_db_get(other, o, sizeof(o), &got));
	zassert_equal(got, 11);
}

/* A copy that was only read goes with the blob: the same bytes written again
 * are a new blob, not an unchanged one. */
ZTEST(ctxn, test_delete_after_a_load)
{
	const uint64_t id = blob_db_alloc_id();
	uint8_t b[20], o[32];
	size_t got;

	memset(b, 0x3c, sizeof(b));
	zassert_ok(blob_db_update(id, b, sizeof(b)));
	zassert_ok(ctxn_begin());
	zassert_ok(ctxn_load(id, o, sizeof(o), &got));
	zassert_ok(ctxn_delete(id));
	zassert_equal(ctxn_load(id, o, sizeof(o), &got), -ENOENT);
	zassert_ok(ctxn_update(id, b, sizeof(b)));
	zassert_ok(ctxn_commit());
	zassert_ok(blob_db_get(id, o, sizeof(o), &got));
	zassert_equal(got, sizeof(b));
	zassert_mem_equal(o, b, sizeof(b));
}

/* A payload of any legal length is taken, whatever the buffer holds. */
ZTEST(ctxn, test_long_payloads)
{
	static uint8_t b[CONFIG_BLOB_DB_MAX_PAYLOAD_LEN + 1], o[sizeof(b)];
	uint64_t id[6];
	size_t got;

	zassert_ok(ctxn_begin());
	for (int i = 0; i < 6; i++) {
		id[i] = blob_db_alloc_id();
		memset(b, 0x40 + i, sizeof(b));
		zassert_ok(ctxn_update(id[i], b, 10));
		zassert_ok(ctxn_update(id[i], b, CONFIG_BLOB_DB_MAX_PAYLOAD_LEN));
	}
	for (int i = 0; i < 6; i++) {
		memset(b, 0x40 + i, sizeof(b));
		zassert_ok(ctxn_get(id[i], o, sizeof(o), &got));
		zassert_equal(got, CONFIG_BLOB_DB_MAX_PAYLOAD_LEN);
		zassert_mem_equal(o, b, got);
	}
#if !defined(CONFIG_BLOB_DB_LARGE_PAYLOADS)
	zassert_equal(ctxn_update(id[0], b, sizeof(b)), -EINVAL);
#endif
	zassert_ok(ctxn_commit());
	for (int i = 0; i < 6; i++) {
		memset(b, 0x40 + i, sizeof(b));
		zassert_ok(blob_db_get(id[i], o, sizeof(o), &got));
		zassert_equal(got, CONFIG_BLOB_DB_MAX_PAYLOAD_LEN);
		zassert_mem_equal(o, b, got);
	}
}

/* What a group costs: each blob once, and three records only when there is
 * more than one. */
ZTEST(ctxn, test_cost)
{
	struct blob_db_iostats a, b;
	struct ctxn_stats s0, s1;
	uint8_t c[STATE_LEN] = { 0 };

	if (BUFFER < 4096) {
		ztest_test_skip();
	}
	zassert_ok(group(0, 20, 1));   /* both maps have their buckets */

	blob_db_iostats_get(&a);
	zassert_ok(ctxn_begin());
	for (int i = 1; i <= 10; i++) {
		c[0] = (uint8_t)i;
		zassert_ok(ctxn_update(counter_id, c, sizeof(c)));
	}
	zassert_ok(ctxn_commit());
	blob_db_iostats_get(&b);
	zassert_equal(b.master_records, a.master_records);
	zassert_true(b.bytes_written - a.bytes_written < 2 * sizeof(c),
		     "%u B for one blob",
		     (unsigned int)(b.bytes_written - a.bytes_written));

	/* The counter ten times and the rest: held 10 times, written once. */
	ctxn_stats_get(&s0);
	blob_db_iostats_get(&a);
	zassert_ok(group(0, 10, 2));
	blob_db_iostats_get(&b);
	ctxn_stats_get(&s1);
	zassert_equal(b.master_records - a.master_records, 3);
	zassert_true(s1.merged - s0.merged >= 9);
	zassert_equal(s1.early, s0.early);

	/* Nothing changed, nothing written. */
	blob_db_iostats_get(&a);
	zassert_ok(ctxn_begin());
	expect(&now, &log_h, "inside");
	zassert_ok(ctxn_commit());
	blob_db_iostats_get(&b);
	zassert_equal(b.writes, a.writes);
}

/* What the counters say, and that a copy never displaces a write that waits. */
ZTEST(ctxn, test_counters)
{
	const int fit = BUFFER / 120;   /* items of 100 bytes */
	static uint64_t id[MAX(BUFFER / 120, 1) + 1];
	struct ctxn_stats s0, s1;
	uint8_t b[200], o[200];
	size_t got;

	if (BUFFER < 256) {
		ztest_test_skip();
	}
	memset(b, 0x21, sizeof(b));
	for (int i = 0; i <= fit; i++) {
		id[i] = blob_db_alloc_id();
		zassert_ok(blob_db_update(id[i], b, sizeof(b)));
	}

	ctxn_stats_get(&s0);
	zassert_ok(ctxn_begin());
	zassert_ok(ctxn_update(id[0], b, 100));
	zassert_ok(ctxn_commit());
	ctxn_stats_get(&s1);
	zassert_equal(s1.commits - s0.commits, 1);
	zassert_equal(s1.single - s0.single, 1);

	s0 = s1;
	zassert_ok(ctxn_begin());
	for (int i = 0; i < fit; i++) {
		zassert_ok(ctxn_update(id[i], b, 100));
	}
	zassert_ok(ctxn_load(id[fit], o, sizeof(o), &got));
	zassert_ok(ctxn_commit());
	ctxn_stats_get(&s1);
	zassert_equal(s1.held - s0.held, fit);
	zassert_equal(s1.early, s0.early, "a copy displaced a write");
	zassert_equal(s1.commits - s0.commits, 1);
	zassert_equal(s1.single, s0.single);

	/* One that waits at the end, but not the only write. */
	if (BUFFER < 2 * (sizeof(b) + 16)) {
		s0 = s1;
		b[0] = 1;
		zassert_ok(ctxn_begin());
		zassert_ok(ctxn_update(id[0], b, sizeof(b)));
		zassert_ok(ctxn_update(id[1], b, sizeof(b)));
		zassert_ok(ctxn_commit());
		ctxn_stats_get(&s1);
		zassert_equal(s1.early - s0.early, 1);
		zassert_equal(s1.commits - s0.commits, 1);
		zassert_equal(s1.single, s0.single);
	}
}

/* Append @p n records of one byte. */
static int fill(logring_t *h, int n)
{
	int rc = 0;

	for (int i = 0; i < n && rc == 0; i++) {
		rc = logring_append(h, "x", 1, NULL);
	}
	return rc;
}

/* The records a fresh handle finds, or an error of the walk. */
static int reopened(uint64_t root)
{
	logring_t h;
	logring_cursor c;
	uint8_t r[8];
	int n = 0, rc = logring_open(root, &h);

	if (rc != 0 || (rc = logring_seek_oldest(&h, &c)) != 0) {
		return rc;
	}
	while ((rc = logring_next(&h, &c, r, sizeof(r), NULL, NULL)) == 0) {
		n++;
	}
	return rc == -ENOENT ? n : rc;
}

static const struct logring_cfg small_log = { .capacity_bytes = 4000 };

/* Any number of logs, also ones created or opened inside. */
ZTEST(ctxn, test_handles_after_an_undo)
{
	static logring_t h[8], second, born;
	uint64_t root[8], born_root;
	struct logring_stats st;

	for (int i = 0; i < 8; i++) {
		zassert_ok(logring_create(&small_log, &root[i]));
		zassert_ok(logring_open(root[i], &h[i]));
		zassert_ok(fill(&h[i], 3));
	}

	/* With a ctxn, and with a blob_db transaction alone. */
	for (int raw = 0; raw < 2; raw++) {
		zassert_ok(raw ? blob_db_txn_begin() : ctxn_begin());
		for (int i = 0; i < 8; i++) {
			zassert_ok(fill(&h[i], 2));
		}
		zassert_ok(logring_open(root[0], &second));
		zassert_ok(fill(&second, 5));
		zassert_ok(logring_create(&small_log, &born_root));
		zassert_ok(logring_open(born_root, &born));
		zassert_ok(fill(&born, 5));
		zassert_ok(raw ? blob_db_txn_abort() : ctxn_abort());

		const int had = 3 + 20 * raw;

		zassert_ok(logring_stats(&h[7], &st));
		zassert_equal(st.count, had);
		zassert_ok(fill(&second, 10));
		zassert_equal(reopened(root[0]), 3 + 10 + 30 * raw);
		zassert_ok(logring_open(root[0], &h[0]));
		zassert_ok(fill(&h[0], 20));
		zassert_equal(reopened(root[0]), 3 + 30 + 30 * raw);
		for (int i = 1; i < 8; i++) {
			zassert_ok(fill(&h[i], 20));
			zassert_equal(reopened(root[i]), had + 20);
		}
		zassert_equal(fill(&born, 1), -ENOENT);
		zassert_equal(logring_stats(&born, &st), -ENOENT);
		zassert_equal(logring_reset(&born), -ENOENT);
	}
}

/* Whichever call comes first after an undo. */
ZTEST(ctxn, test_each_log_call_follows_an_undo)
{
	struct logring_stats st;
	logring_cursor c;
	logring_t stale, h;
	uint8_t r[REC_LEN];
	uint32_t no;

	for (int i = 0; i < 5; i++) {
		zassert_ok(note());
	}
	before = now;
	zassert_ok(ctxn_begin());
	for (int i = 0; i < 3; i++) {
		zassert_ok(note());
	}
	zassert_ok(ctxn_abort());
	now = before;
	stale = log_h;

	h = stale;
	zassert_ok(logring_stats(&h, &st));
	zassert_equal(st.count, 5);
	h = stale;
	zassert_ok(logring_seek_newest(&h, &c));
	zassert_ok(logring_next(&h, &c, r, sizeof(r), NULL, NULL));
	memcpy(&no, r, sizeof(no));
	zassert_equal(no, 4);
	zassert_equal(logring_next(&h, &c, r, sizeof(r), NULL, NULL), -ENOENT);
	h = stale;
	zassert_ok(logring_seek_oldest(&h, &c));
	for (int i = 0; i < 5; i++) {
		zassert_ok(logring_next(&h, &c, r, sizeof(r), NULL, NULL));
	}
	zassert_equal(logring_next(&h, &c, r, sizeof(r), NULL, NULL), -ENOENT);
	zassert_ok(note());
	expect(&now, &log_h, "after an append");
}

/* Reading the handle's state again, after an undo or by an open, does not put
 * off the next checkpoint: a log keeps its size beside requests that fail. */
ZTEST(ctxn, test_log_keeps_its_size)
{
	const struct logring_cfg cfg = { .capacity_bytes = 10 * REC_LEN };
	const uint32_t most = cfg.capacity_bytes +
			      CONFIG_BLOB_CONTAINER_LOGRING_CHECKPOINT * REC_LEN;
	uint8_t r[REC_LEN] = { 0 };

	for (int reopen = 0; reopen < 2; reopen++) {
		struct logring_stats st;
		uint64_t root;
		logring_t h;

		zassert_ok(logring_create(&cfg, &root));
		zassert_ok(logring_open(root, &h));
		for (int i = 0; i < 200; i++) {
			zassert_ok(logring_append(&h, r, sizeof(r), NULL));
			if (i % 3 != 2) {
				continue;
			}
			if (reopen) {
				zassert_ok(logring_open(root, &h));
			} else {
				zassert_ok(ctxn_begin());
				zassert_ok(ctxn_abort());
			}
			zassert_ok(logring_stats(&h, &st));
			zassert_true(st.bytes <= most, "append %d: %u B", i, st.bytes);
		}
	}
}

/* Whatever became of the log, a destroy leaves nothing of it behind and touches
 * nothing else. */
ZTEST(ctxn, test_destroy_of_a_log)
{
	const size_t had = blob_db_count();
	uint8_t b[20], o[20];
	uint64_t root, last, other[40];
	size_t got;
	logring_t h;

	/* The handle says the log is empty; the flash has three records. */
	zassert_ok(logring_create(&small_log, &root));
	zassert_ok(logring_open(root, &h));
	zassert_ok(fill(&h, 3));
	zassert_ok(ctxn_begin());
	zassert_ok(logring_reset(&h));
	zassert_ok(ctxn_abort());
	zassert_ok(logring_destroy(&h));
	zassert_equal(blob_db_count(), had);

	/* A record that cannot be read: the log is of no use, but can go. */
	zassert_ok(logring_create(&small_log, &root));
	zassert_ok(logring_open(root, &h));
	zassert_ok(fill(&h, 2));
	zassert_ok(logring_append(&h, "x", 1, &last));
	zassert_ok(blob_db_update(last, "?", 1));
	zassert_ok(ctxn_begin());
	zassert_ok(ctxn_abort());
	zassert_equal(logring_append(&h, "x", 1, NULL), -EIO);
	zassert_ok(logring_destroy(&h));
	zassert_equal(logring_open(root, &h), -ENOENT);
	zassert_equal(blob_db_count(), had + 1, "the damaged record alone is left");

	/* In a new store the ids of the old handle are somebody else's. */
	h = log_h;
	zassert_ok(blob_db_format());
	memset(b, 0x44, sizeof(b));
	for (int i = 0; i < 40; i++) {
		other[i] = blob_db_alloc_id();
		zassert_ok(blob_db_update(other[i], b, sizeof(b)));
	}
	zassert_equal(logring_append(&h, "x", 1, NULL), -ENOTSUP);
	zassert_equal(logring_destroy(&h), -ENOTSUP);
	for (int i = 0; i < 40; i++) {
		zassert_ok(blob_db_get(other[i], o, sizeof(o), &got));
		zassert_equal(got, sizeof(b));
		zassert_mem_equal(o, b, sizeof(b));
	}
}

/* What a group makes and removes again leaves no blob behind. */
ZTEST(ctxn, test_no_orphans)
{
	const struct map_config cfg = { 0 };
	static const char key[] = "a key of its own", val[] = "a value of its own";
	struct logring_stats st;

	/* More records than the log holds. */
	zassert_ok(note());

	const size_t rest = blob_db_count() - 1;

	zassert_ok(ctxn_begin());
	for (int i = 0; i < 40; i++) {
		zassert_ok(note());
	}
	zassert_ok(ctxn_commit());
	expect(&now, &log_h, "after 40 records");
	zassert_ok(logring_stats(&log_h, &st));
	zassert_true(st.count < 40);
	zassert_equal(blob_db_count(), rest + st.count);

	/* Keys and values in blobs of their own. */
	kvhash_set_inline_max(4, 4);
	zassert_ok(ops->set(map_a, key, sizeof(key), val, sizeof(val)));
	zassert_ok(ops->del(map_a, key, sizeof(key)));

	const size_t had = blob_db_count();   /* with the bucket */

	zassert_ok(ctxn_begin());
	zassert_ok(ops->set(map_a, key, sizeof(key), val, sizeof(val)));
	zassert_ok(ops->set(map_a, key, sizeof(key), val, 9));
	zassert_ok(ops->del(map_a, key, sizeof(key)));
	zassert_ok(ctxn_commit());
	zassert_equal(blob_db_count(), had);

	/* A whole map. */
	const uint64_t map = blob_db_alloc_id();

	zassert_ok(ctxn_begin());
	zassert_ok(ops->create(map, &cfg));
	zassert_ok(ops->set(map, key, sizeof(key), val, sizeof(val)));
	zassert_ok(ops->destroy(map));
	zassert_ok(ctxn_commit());
	zassert_equal(blob_db_count(), had);
	kvhash_set_inline_max(CONFIG_BLOB_CONTAINER_KVHASH_KEY_INLINE_MAX,
			      CONFIG_BLOB_CONTAINER_KVHASH_VAL_INLINE_MAX);
}

/* An undo writes to no memory but its own: the handle may be gone by then. */
static int append_through_a_local_handle(uint64_t root, logring_t *room)
{
	int rc = logring_open(root, room);

	rc = rc != 0 ? rc : fill(room, 3);
	memset(room, 0xa5, sizeof(*room));   /* its memory has another use now */
	return rc;
}

ZTEST(ctxn, test_undo_leaves_foreign_memory_alone)
{
	logring_t room;
	uint8_t want[sizeof(room)];

	memset(want, 0xa5, sizeof(want));
	zassert_ok(ctxn_begin());
	zassert_ok(append_through_a_local_handle(log_root, &room));
	zassert_ok(ctxn_abort());
	zassert_mem_equal(&room, want, sizeof(want));
	expect(&now, &log_h, "after the abort");
}

/* A ctxn inside a blob_db transaction, and the other way round. */
ZTEST(ctxn, test_mixed_with_blob_db_transactions)
{
	zassert_ok(group(0, 4, 1));

	before = now;
	zassert_ok(blob_db_txn_begin());
	zassert_ok(group(0, 6, 2));
	zassert_ok(blob_db_txn_abort());
	now = before;
	expect(&now, &log_h, "outer blob_db abort");

	zassert_ok(blob_db_txn_begin());
	zassert_ok(group(0, 6, 3));
	zassert_ok(blob_db_txn_commit());
	expect(&now, &log_h, "outer blob_db commit");

	before = now;
	zassert_ok(ctxn_begin());
	zassert_ok(item_put(1, 4));
	zassert_ok(blob_db_txn_begin());
	zassert_ok(note());
	zassert_ok(blob_db_txn_abort());
	zassert_equal(ctxn_commit(), -ECANCELED);
	now = before;
	expect(&now, &log_h, "inner blob_db abort");

	/* An answer such as "not there" ends nothing. */
	zassert_ok(blob_db_txn_begin());
	zassert_equal(ops->del(map_a, "nothing", 7), -ENOENT);
	zassert_ok(item_put(2, 5));
	zassert_ok(blob_db_txn_commit());
	expect(&now, &log_h, "after a miss");
	remount();
	expect(&now, &log_h, "after a remount");
}

/* Another thread waits for the commit, and sees all of it. */
static volatile int peer_rc = 1;
static volatile uint8_t peer_byte;

static void peer_fn(void *a, void *b, void *c)
{
	uint8_t v[STATE_LEN];
	size_t got;

	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	peer_rc = ctxn_active() ? -EBUSY : ctxn_get(counter_id, v, sizeof(v), &got);
	peer_byte = v[0];
}

ZTEST(ctxn, test_other_thread_waits)
{
	uint8_t c[STATE_LEN] = { 0x5a };

	peer_rc = 1;
	zassert_ok(ctxn_begin());
	zassert_ok(ctxn_update(counter_id, c, sizeof(c)));
	k_thread_create(&peer, peer_stack, K_THREAD_STACK_SIZEOF(peer_stack),
			peer_fn, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_sleep(K_MSEC(20));
	zassert_equal(peer_rc, 1, "it did not wait");
	zassert_ok(ctxn_commit());
	zassert_ok(k_thread_join(&peer, K_SECONDS(5)));
	zassert_ok(peer_rc);
	zassert_equal(peer_byte, 0x5a);
}

/* Fill the store until next to no blob of @p len bytes fits. */
static void fill_store(size_t len)
{
	static uint8_t big[240];
	int failed = 0;

	memset(big, 0x77, sizeof(big));
	for (int i = 0; i < 8000 && failed < 200; i++) {
		failed += blob_db_update(blob_db_alloc_id(), big, len) == -ENOSPC;
	}
	zassert_true(failed >= 200, "the store never filled");
}

/* A group that does not fit changes nothing. */
ZTEST(ctxn, test_full_store)
{
	int refused = 0;

	zassert_ok(group(0, 20, 1));
	fill_store(240);
	for (int i = 0; i < 40; i++) {
		before = now;

		const int rc = group((int)rnd(MAX_ITEMS - 20), 20, (uint8_t)(2 + i));

		if (rc != 0) {
			zassert_equal(rc, -ENOSPC, "%d", rc);
			now = before;
			refused++;
		}
		expect(&now, &log_h, "in a full store");
	}
	zassert_true(refused > 0, "every group fitted");
	remount();
	expect(&now, &log_h, "after a remount");
}

/* A group of one record, which is one update, that is refused: the handle does
 * not count it. */
ZTEST(ctxn, test_full_store_one_record)
{
	struct ctxn_stats s0, s1;
	int refused = 0, single = 0;

	zassert_ok(note());
	fill_store(240);
	fill_store(REC_LEN);
	for (int i = 0; i < 300 && refused < 5; i++) {
		before = now;
		ctxn_stats_get(&s0);
		zassert_ok(ctxn_begin());

		const int rc = ctxn_end(note());

		ctxn_stats_get(&s1);
		if (rc != 0) {
			zassert_equal(rc, -ENOSPC, "%d", rc);
			now = before;
			refused++;
			single += s1.single != s0.single;
		}
		expect(&now, &log_h, "one record in a full store");
	}
	zassert_true(refused > 0, "every record fitted");
	zassert_true(single > 0 || BUFFER < 256, "none was the only write");
}

/* A write that waited and then failed: whoever asks next is told, and so is the
 * commit, even when the call that met the error was ignored. */
ZTEST(ctxn, test_late_error_stays)
{
	uint8_t b[200], c[STATE_LEN] = { 0xff };
	int rc = 0;

	if (BUFFER < 256) {
		ztest_test_skip();
	}
	memset(b, 0x66, sizeof(b));
	zassert_ok(group(0, 5, 1));
	fill_store(240);

	const size_t had = blob_db_count();

	zassert_ok(ctxn_begin());
	for (int i = 0; i < 1000 && rc == 0; i++) {
		rc = ctxn_update(blob_db_alloc_id(), b, sizeof(b));
	}
	zassert_equal(rc, -ENOSPC, "%d", rc);
	zassert_equal(ctxn_update(counter_id, c, sizeof(c)), -ENOSPC);
	zassert_equal(ctxn_delete(counter_id), -ENOSPC);
	zassert_ok(ctxn_begin());
	zassert_equal(ctxn_commit(), -ENOSPC);
	zassert_equal(ctxn_commit(), -ENOSPC);
	zassert_equal(blob_db_count(), had);
	expect(&now, &log_h, "after the failed commit");
}

/* What the flash says about a log, whatever an open handle thinks. */
static uint32_t records_on_flash(uint64_t root)
{
	logring_t h;
	struct logring_stats st;

	zassert_ok(logring_open(root, &h));
	zassert_ok(logring_stats(&h, &st));
	return st.count;
}

/* Append records to a new log until it has to drop some for want of room. */
static uint64_t fill_with_log(logring_t *h, const uint8_t *rec, size_t len)
{
	const struct logring_cfg endless = { .capacity_bytes = UINT32_MAX };
	struct logring_stats st = { 0 }, was;
	uint64_t root;

	zassert_ok(logring_create(&endless, &root));
	zassert_ok(logring_open(root, h));
	do {
		was = st;
		zassert_ok(logring_append(h, rec, len, NULL));
		zassert_ok(logring_stats(h, &st));
	} while (st.count > was.count);
	zassert_true(was.count > 300, "only %u records", was.count);
	return root;
}

/* A store that a log has filled. Outside a transaction the log makes room by
 * dropping its oldest records; inside, that frees nothing before the commit, so
 * a record that is refused must not cost the log another one, even when the
 * caller commits all the same. */
ZTEST(ctxn, test_full_of_log_commit_all_the_same)
{
	static logring_t h;
	const uint8_t rec[200] = { 0 };
	const uint64_t root = fill_with_log(&h, rec, sizeof(rec));
	uint32_t refused = 0;

	for (int i = 0; i < 400 && refused < 10; i++) {
		const uint32_t before_it = records_on_flash(root);

		zassert_ok(blob_db_txn_begin());

		const int rc = logring_append(&h, rec, sizeof(rec), NULL);

		zassert_ok(blob_db_txn_commit());
		zassert_true(rc == 0 || rc == -ENOSPC, "%d", rc);
		zassert_equal(records_on_flash(root), before_it + (rc == 0));
		refused += rc != 0;
	}
	zassert_true(refused > 0, "every record fitted");
}

/* The same with groups that are undone, for longer. */
ZTEST(ctxn, test_full_of_log)
{
	static logring_t h;
	uint8_t rec[200] = { 0 }, c[STATE_LEN] = { 0 };
	const uint64_t root = fill_with_log(&h, rec, sizeof(rec));
	uint32_t refused = 0, taken = 0, alone = 0;

	for (int i = 0; i < 400; i++) {
		int rc;

		c[0] = (uint8_t)i;
		const uint32_t before_it = records_on_flash(root);

		zassert_ok(ctxn_begin());
		rc = logring_append(&h, rec, sizeof(rec), NULL);
		if (rc == 0) {
			rc = ctxn_update(counter_id, c, sizeof(c));
		}
		rc = ctxn_end(rc);

		const uint32_t after_it = records_on_flash(root);

		if (rc == 0) {
			zassert_equal(after_it, before_it + 1);
			taken++;
			continue;
		}
		zassert_equal(rc, -ENOSPC, "request %d: %d", i, rc);
		zassert_equal(after_it, before_it, "request %d: %u records of %u", i,
			      after_it, before_it);
		refused++;
		/* Not certain to succeed: a bucket with nothing but live blobs
		 * refuses the deletes too, transactions or not. */
		rc = logring_append(&h, rec, sizeof(rec), NULL);
		zassert_true(rc == 0 || rc == -ENOSPC, "%d", rc);
		alone += rc == 0;
	}
	zassert_true(refused > 0, "every group fitted");
	TC_PRINT("%u groups taken, %u refused, of these %u taken without a group\n",
		 taken, refused, alone);
}

/* The state a sweep starts every run from: the snapshot, mounted again, so
 * that each run allocates the same ids and makes the same writes. */
static void sweep_start(const struct model *m, const logring_t *h)
{
	power_on();
	(void)blob_db_unmount();
	memcpy(part, snap, sizeof(snap));
	zassert_ok(blob_db_mount());
	log_h = *h;
	now = *m;
	power_on();
}

static int sweep_run(int first, int n, uint8_t gen, bool abort_it)
{
	if (!abort_it) {
		return group(first, n, gen);
	}

	/* The group's commit ends an inner level and writes everything, so that
	 * the abort has something to undo whatever the buffer holds. */
	if (blob_db_txn_begin() == 0) {
		(void)group(first, n, gen);
		(void)blob_db_txn_abort();
	}
	return -ECANCELED;
}

/* Cut the power at every erase of one group, and at every byte it writes or at
 * some 400 of them. After the remount the world is the old one or the new one,
 * the new one if the commit said so, and it goes on working. */
static void sweep(int first, int n, uint8_t gen, bool abort_it)
{
	const struct model old_m = now;
	const logring_t h = log_h;
	struct model new_m;
	uint32_t olds = 0, news = 0;

	memcpy(snap, part, sizeof(snap));
	sweep_start(&old_m, &h);

	const size_t old_blobs = blob_db_count();

	(void)sweep_run(first, n, gen, abort_it);
	new_m = abort_it ? old_m : now;

	const size_t new_blobs = blob_db_count();

	const uint32_t bytes = pw.bytes, erases = pw.erases;
	const uint32_t step = MAX(1u, bytes / 400);

	for (uint32_t p = 0; p < DIV_ROUND_UP(bytes, step) + erases; p++) {
		const bool on_erase = p >= DIV_ROUND_UP(bytes, step);

		sweep_start(&old_m, &h);
		pw.write_armed = !on_erase;
		pw.write_budget = p * step;
		pw.erase_armed = on_erase;
		pw.erase_budget = p - DIV_ROUND_UP(bytes, step);

		const int rc = sweep_run(first, n, gen, abort_it);

		zassert_true(pw.cut, "cut %u was not reached", p);
		/* The handle stays open: the mount makes it look again. */
		power_on();
		(void)blob_db_unmount();
		zassert_ok(blob_db_mount());

		const char *d_old = differs(&old_m, &log_h);
		const char *d_new = differs(&new_m, &log_h);

		zassert_true(d_old == NULL || d_new == NULL,
			     "cut %u (%s): neither old (%s) nor new (%s)", p,
			     on_erase ? "erase" : "write", d_old, d_new);
		zassert_true(rc != 0 || d_new == NULL,
			     "cut %u: the commit returned 0 and is lost (%s)", p, d_new);
		zassert_equal(blob_db_count(), d_new == NULL ? new_blobs : old_blobs,
			      "cut %u: blobs that nothing refers to", p);
		olds += d_new != NULL;
		news += d_new == NULL;
		now = d_new == NULL ? new_m : old_m;

		zassert_ok(group(30, 3, 0x33));
		expect(&now, &log_h, "a group after the cut");
	}
	TC_PRINT("%u bytes and %u erases, %u cuts: %u old, %u new\n", bytes, erases,
		 olds + news, olds, news);
	if (abort_it) {
		zassert_true(erases > 2, "nothing was undone on the flash");
	} else {
		zassert_true(olds > 0 && news > 0);
	}
	sweep_start(&old_m, &h);
}

/* Rewrite items until the next group will compact a bucket. */
static void age(int first, int n)
{
	for (int i = 0; i < 400; i++) {
		const struct model m = now;
		const logring_t h = log_h;

		memcpy(snap, part, sizeof(snap));
		sweep_start(&m, &h);
		zassert_ok(group(first, n, 0xee));

		const uint32_t erases = pw.erases;

		sweep_start(&m, &h);
		if (erases >= 2) {
			return;
		}
		zassert_ok(group((int)rnd(MAX_ITEMS - 16), 16, (uint8_t)(1 + i % 200)));
	}
	zassert_true(false, "no bucket ever filled up");
}

ZTEST(ctxn, test_power_cut_fresh)
{
	sweep(0, 10, 1, false);
}

ZTEST(ctxn, test_power_cut_compaction)
{
	age(4, 10);
	sweep(4, 10, 0xee, false);
}

ZTEST(ctxn, test_power_cut_abort)
{
	age(4, 10);
	sweep(4, 10, 0xee, true);
}

/* A random history: groups, calls without one, aborts, failing calls, remounts
 * and power cuts. */
ZTEST(ctxn, test_random_history)
{
	uint32_t cuts = 0, kept = 0, aborted = 0;

	for (int step = 0; step < 2500; step++) {
		const uint32_t what = rnd(100);

		if (what < 5) {
			remount();
			continue;
		}
		if (what < 25) {
			/* No group: each call by itself. */
			if (rnd(2)) {
				zassert_ok(note());
			} else {
				zassert_ok(item_put((int)rnd(MAX_ITEMS),
						    (uint8_t)(1 + rnd(250))));
			}
			continue;
		}

		const bool cut = what >= 70;
		const bool give_up = rnd(8) == 0;
		const int n = 1 + (int)rnd(8);
		bool asked = false;   /* to commit, after calls that all worked */
		int rc;

		before = now;
		if (cut) {
			power_on();
			if (rnd(8) == 0) {
				pw.erase_armed = true;
				pw.erase_budget = rnd(3);
			} else {
				pw.write_armed = true;
				pw.write_budget = rnd(1 + 90 * (uint32_t)n);
			}
		}
		rc = ctxn_begin();
		for (int i = 0; i < n && rc == 0; i++) {
			const int item = (int)rnd(MAX_ITEMS);

			switch (rnd(6)) {
			case 0:
				rc = now.gen[item] ? item_del(item) : 0;
				break;
			case 1:
				rc = note();
				break;
			case 2:
				rc = item_put(item, now.gen[item] ? now.gen[item] : 1);
				break;
			default:
				rc = item_put(item, (uint8_t)(1 + rnd(250)));
			}
		}
		if (ctxn_active()) {
			if (give_up) {
				(void)ctxn_abort();
				rc = -ECANCELED;
			} else {
				asked = rc == 0;
				rc = ctxn_end(rc);
			}
		}
		if (!cut) {
			zassert_true(rc == 0 || give_up, "step %d: %d", step, rc);
			if (give_up) {
				now = before;
				aborted++;
			}
		} else {
			power_on();
			(void)blob_db_unmount();
			zassert_ok(blob_db_mount());
			cuts++;
			/* Only a commit that failed may have been kept. */
			if (rc != 0 &&
			    (!asked || differs(&now, &log_h) != NULL)) {
				now = before;
			} else {
				kept++;
			}
			power_on();
		}
		if (cut || step % 16 == 0) {
			const char *d = differs(&now, &log_h);

			zassert_is_null(d, "step %d (cut %d, rc %d): %s", step, cut,
					rc, d);
		}
	}
	remount();
	expect(&now, &log_h, "at the end");
	TC_PRINT("%u cuts (%u after the commit), %u aborted\n", cuts, kept, aborted);
}
