/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: Apache-2.0
 *
 * ztest suite for the seq container: the Sequence shape's contract
 * (include/app/lib/containers/shape_seq.h) and what follows from seq's
 * one- or two-level layout (doc/impl/l2_seq.md). Power cuts are in crash.c.
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/ztest.h>

#include <app/lib/blob_db.h>
#include <app/lib/containers/seq.h>

/* seq's geometry, from doc/impl/l2_seq.md: a 16 B root header, an 8 B pend
 * word per array, 8 B slots and leaf ids. */
#define PAYLOAD     CONFIG_BLOB_DB_MAX_PAYLOAD_LEN
#define ROOT_SLOTS  ((PAYLOAD - 16 - 8) / 8)
#define ROOT_LEAVES ((PAYLOAD - 16) / 8)
#define LEAF_SLOTS  MIN((PAYLOAD - 8) / 8, 255)
#define MAX_CAP     ((uint32_t)ROOT_LEAVES * LEAF_SLOTS)
#define INLINE      CONFIG_BLOB_CONTAINER_SEQ_INLINE_MAX

static const struct seq_ops *ops = &seq_array_ops;

static void seq_before(void *fixture)
{
	ARG_UNUSED(fixture);
	blob_db_unmount();
	zassert_ok(blob_db_mount());
	zassert_ok(blob_db_format());
}

static void seq_after(void *fixture)
{
	ARG_UNUSED(fixture);
	blob_db_unmount();
}

ZTEST_SUITE(seq, NULL, NULL, seq_before, seq_after, NULL);

static uint64_t mk(uint32_t cap)
{
	struct seq_config cfg = { .max_elems = cap };
	uint64_t root = blob_db_alloc_id();

	zassert_not_equal(root, 0);
	zassert_ok(ops->create(root, &cfg));
	return root;
}

static void value(uint8_t *v, size_t len, uint8_t tag)
{
	for (size_t i = 0; i < len; i++) {
		v[i] = (uint8_t)(tag + i);
	}
}

static void put(uint64_t root, uint32_t i, uint8_t tag, size_t len)
{
	uint8_t v[64];

	zassert_true(len <= sizeof(v));
	value(v, len, tag);
	zassert_ok(ops->set(root, i, v, len), "set %u", i);
}

static void expect(uint64_t root, uint32_t i, uint8_t tag, size_t len)
{
	uint8_t v[64], got[64];
	size_t n = 0;

	value(v, len, tag);
	zassert_ok(ops->get(root, i, got, sizeof(got), &n), "get %u", i);
	zassert_equal(n, len, "slot %u length", i);
	zassert_mem_equal(got, v, len, "slot %u value", i);
}

static void expect_empty(uint64_t root, uint32_t i)
{
	uint8_t got[8];

	zassert_equal(ops->get(root, i, got, sizeof(got), NULL), -ENOENT,
		      "slot %u should be empty", i);
}

static uint32_t len_of(uint64_t root)
{
	uint32_t n = 0;

	zassert_ok(ops->len(root, &n));
	return n;
}

/* Capacities that land on each depth: one level, and two levels whose slots
 * span three leaves. */
static const uint32_t caps[] = { 8, 3 * LEAF_SLOTS };

ZTEST(seq, test_create_is_empty)
{
	uint64_t root = blob_db_alloc_id();
	struct seq_info info;
	uint32_t idx;

	zassert_ok(ops->create(root, NULL));
	zassert_ok(ops->stat(root, &info));
	zassert_equal(info.depth, 1);
	zassert_equal(info.capacity, ROOT_SLOTS, "default capacity is one level");
	zassert_true(info.elem_bytes_limit >= PAYLOAD);

	zassert_equal(len_of(root), 0);
	expect_empty(root, 0);
	zassert_equal(ops->next(root, 0, &idx, NULL, 0, NULL), -ENODATA);
	zassert_equal(ops->get(root, info.capacity, NULL, 0, NULL), -EINVAL);
}

ZTEST(seq, test_capacity_picks_depth)
{
	struct seq_info info;
	size_t before;

	zassert_ok(ops->stat(mk(1), &info));
	zassert_equal(info.depth, 1);
	zassert_equal(info.capacity, 1);

	zassert_ok(ops->stat(mk(ROOT_SLOTS), &info));
	zassert_equal(info.depth, 1);
	zassert_equal(info.capacity, ROOT_SLOTS);

	zassert_ok(ops->stat(mk(ROOT_SLOTS + 1), &info));
	zassert_equal(info.depth, 2);
	zassert_equal(info.capacity, ROOT_SLOTS + 1, "capacity is exact");

	zassert_ok(ops->stat(mk(MAX_CAP), &info));
	zassert_equal(info.depth, 2);
	zassert_equal(info.capacity, MAX_CAP);

	/* Past two levels: refused, and nothing written. */
	struct seq_config cfg = { .max_elems = MAX_CAP + 1 };
	uint64_t root = blob_db_alloc_id();

	before = blob_db_count();
	zassert_equal(ops->create(root, &cfg), -EINVAL);
	zassert_equal(blob_db_count(), before);
	zassert_equal(ops->len(root, &(uint32_t){0}), -ENOENT);
}

ZTEST(seq, test_sparse_set_get)
{
	for (size_t c = 0; c < ARRAY_SIZE(caps); c++) {
		uint32_t cap = caps[c];
		uint64_t root = mk(cap);
		uint32_t order[] = { cap - 1, 0, cap / 2, 1 };

		for (size_t k = 0; k < ARRAY_SIZE(order); k++) {
			put(root, order[k], (uint8_t)(0x10 * k), 5 + k);
		}
		zassert_equal(len_of(root), cap, "len is one past the highest set");
		for (size_t k = 0; k < ARRAY_SIZE(order); k++) {
			expect(root, order[k], (uint8_t)(0x10 * k), 5 + k);
		}
		expect_empty(root, 2);
		expect_empty(root, cap - 2);

		/* Replace with another length; neighbours untouched. */
		put(root, cap / 2, 0xA0, 40);
		expect(root, cap / 2, 0xA0, 40);
		expect(root, 0, 0x10, 6);
		expect(root, cap - 1, 0x00, 5);

		/* An empty element is an element, not an empty slot. */
		zassert_ok(ops->set(root, 2, NULL, 0));
		size_t n = 99;

		zassert_ok(ops->get(root, 2, NULL, 0, &n));
		zassert_equal(n, 0);

		zassert_equal(ops->set(root, cap, "x", 1), -EINVAL);
		zassert_equal(ops->set(root, 0, NULL, 1), -EINVAL);
	}
}

ZTEST(seq, test_get_buffer_too_small)
{
	uint64_t root = mk(4);
	uint8_t small[4];
	size_t n = 0;

	put(root, 1, 0x30, 20);
	zassert_equal(ops->get(root, 1, small, sizeof(small), &n), -ENOMEM);
	zassert_equal(n, 20, "true length reported");
	n = 0;
	zassert_equal(ops->get(root, 1, NULL, 0, &n), -ENOMEM, "probe");
	zassert_equal(n, 20);
	zassert_equal(ops->get(root, 1, NULL, 4, &n), -EINVAL);
	zassert_equal(ops->get(root, 0, NULL, 0, &n), -ENOENT);
}

ZTEST(seq, test_append_until_full)
{
	for (size_t c = 0; c < ARRAY_SIZE(caps); c++) {
		uint32_t cap = caps[c];
		uint64_t root = mk(cap);

		for (uint32_t i = 0; i < cap; i++) {
			uint8_t v = (uint8_t)i;
			uint32_t idx = UINT32_MAX;

			zassert_ok(ops->append(root, &v, 1, &idx));
			zassert_equal(idx, i);
		}
		zassert_equal(ops->append(root, "x", 1, NULL), -EFBIG);
		zassert_equal(len_of(root), cap);
		for (uint32_t i = 0; i < cap; i++) {
			uint8_t got;

			zassert_ok(ops->get(root, i, &got, 1, NULL));
			zassert_equal(got, (uint8_t)i);
		}

		/* A hole below len does not make room: append goes at len. */
		zassert_ok(ops->del(root, 0));
		zassert_equal(ops->append(root, "x", 1, NULL), -EFBIG);
	}
}

ZTEST(seq, test_len_and_truncate)
{
	for (size_t c = 0; c < ARRAY_SIZE(caps); c++) {
		uint32_t cap = caps[c];
		uint64_t root = mk(cap);
		size_t base = blob_db_count();

		/* Spilled elements, so releases show in blob_db_count(). */
		put(root, 0, 1, 9);
		put(root, cap - 1, 2, 9);
		zassert_equal(len_of(root), cap);

		/* del leaves len alone. */
		zassert_ok(ops->del(root, cap - 1));
		zassert_equal(len_of(root), cap);
		expect_empty(root, cap - 1);

		/* Shrink empties and releases. */
		put(root, cap - 2, 3, 9);
		zassert_ok(ops->truncate(root, 1));
		zassert_equal(len_of(root), 1);
		expect(root, 0, 1, 9);
		zassert_equal(ops->get(root, cap - 2, NULL, 0, NULL), -ENOENT);
		zassert_equal(blob_db_count(), base + 1 + (c == 1 ? 1 : 0),
			      "only slot 0 (and its leaf) remain");

		/* Grow: the new slots are empty. */
		zassert_ok(ops->truncate(root, cap));
		zassert_equal(len_of(root), cap);
		for (uint32_t i = 1; i < cap; i += cap / 4) {
			expect_empty(root, i);
		}

		zassert_ok(ops->truncate(root, cap), "same length is a no-op");
		zassert_equal(ops->truncate(root, cap + 1), -EINVAL);
		zassert_ok(ops->truncate(root, 0));
		zassert_equal(len_of(root), 0);
		zassert_equal(blob_db_count(), base, "truncate(0) releases all");
	}
}

/* Elements of up to INLINE bytes live in their slot, larger ones in a blob
 * of their own; a slot that holds a blob keeps it. */
ZTEST(seq, test_inline_and_spilled)
{
	for (size_t c = 0; c < ARRAY_SIZE(caps); c++) {
		uint32_t cap = caps[c];
		uint64_t root = mk(cap);
		size_t base = blob_db_count();
		size_t leaf = (c == 1) ? 1 : 0;

		put(root, 2, 0x10, INLINE);
		zassert_ok(ops->set(root, 3, NULL, 0));
		zassert_equal(blob_db_count(), base + leaf, "inline: no blob");
		expect(root, 2, 0x10, INLINE);

		/* Small -> large: the slot gets a blob. */
		put(root, 2, 0x20, INLINE + 1);
		zassert_equal(blob_db_count(), base + leaf + 1);
		expect(root, 2, 0x20, INLINE + 1);

		/* Large -> small: the blob stays, rewritten. */
		put(root, 2, 0x30, 1);
		zassert_equal(blob_db_count(), base + leaf + 1, "spill is sticky");
		expect(root, 2, 0x30, 1);

		/* del releases the blob; the slot is then inline again. */
		zassert_ok(ops->del(root, 2));
		zassert_equal(blob_db_count(), base + leaf);
		put(root, 2, 0x40, INLINE);
		zassert_equal(blob_db_count(), base + leaf);
		expect(root, 2, 0x40, INLINE);

		/* The probe reports an inline element's length too. */
		size_t n = 0;

		zassert_equal(ops->get(root, 2, NULL, 0, &n),
			      INLINE > 0 ? -ENOMEM : 0);
		zassert_equal(n, INLINE);
		zassert_ok(ops->get(root, 3, NULL, 0, &n));
		zassert_equal(n, 0);

		/* A full sequence of small elements costs its arrays only. */
		for (uint32_t i = 0; i < cap; i++) {
			put(root, i, (uint8_t)i, MIN(INLINE, 4));
		}
		size_t arrays = c == 0 ? 0 : DIV_ROUND_UP(cap, LEAF_SLOTS);

		if (INLINE > 0) {
			zassert_equal(blob_db_count(), base + arrays,
				      "%u small elements, no blobs", cap);
		}
		zassert_ok(ops->destroy(root));
		zassert_equal(blob_db_count(), base - 1);
	}
}

ZTEST(seq, test_del)
{
	for (size_t c = 0; c < ARRAY_SIZE(caps); c++) {
		uint32_t cap = caps[c];
		uint64_t root = mk(cap);

		put(root, cap - 1, 7, 3);
		zassert_ok(ops->del(root, cap - 1));
		zassert_equal(ops->del(root, cap - 1), -ENOENT);
		zassert_equal(ops->del(root, 0), -ENOENT, "never set");
		zassert_equal(ops->del(root, cap), -EINVAL);
		zassert_ok(ops->truncate(root, 1));
		zassert_equal(ops->del(root, cap - 1), -ENOENT, "past len");
	}
}

ZTEST(seq, test_next_walk)
{
	for (size_t c = 0; c < ARRAY_SIZE(caps); c++) {
		uint32_t cap = caps[c];
		uint64_t root = mk(cap);
		uint32_t set_at[] = { 1, 3, cap / 2, cap / 2 + 1, cap - 1 };
		uint32_t idx = 0;
		uint8_t buf[16];
		size_t n;
		int got = 0;

		for (size_t k = 0; k < ARRAY_SIZE(set_at); k++) {
			put(root, set_at[k], (uint8_t)set_at[k], 2);
		}

		/* With buffers: every occupied slot once, ascending. */
		for (uint32_t from = 0;
		     ops->next(root, from, &idx, buf, sizeof(buf), &n) == 0;
		     from = idx + 1) {
			zassert_true(got < (int)ARRAY_SIZE(set_at));
			zassert_equal(idx, set_at[got]);
			zassert_equal(n, 2);
			zassert_equal(buf[0], (uint8_t)idx);
			got++;
		}
		zassert_equal(got, ARRAY_SIZE(set_at));

		/* Indexes only: a probe, so a non-empty element answers -ENOMEM
		 * with its index, as get() does. */
		got = 0;
		for (uint32_t from = 0;
		     ops->next(root, from, &idx, NULL, 0, NULL) != -ENODATA;
		     from = idx + 1) {
			zassert_equal(idx, set_at[got]);
			got++;
		}
		zassert_equal(got, ARRAY_SIZE(set_at));

		/* Mutation between calls: a slot emptied ahead of the cursor
		 * is skipped, one filled behind it is not revisited. */
		zassert_equal(ops->next(root, 0, &idx, NULL, 0, NULL), -ENOMEM);
		zassert_equal(idx, 1);
		zassert_ok(ops->del(root, 3));
		put(root, 0, 0, 2);
		zassert_equal(ops->next(root, idx + 1, &idx, NULL, 0, NULL), -ENOMEM);
		zassert_equal(idx, cap / 2);

		/* Too small a buffer: the index and length still come back. */
		zassert_equal(ops->next(root, 2, &idx, buf, 1, &n), -ENOMEM);
		zassert_equal(idx, cap / 2);
		zassert_equal(n, 2);

		zassert_equal(ops->next(root, cap, &idx, NULL, 0, NULL), -ENODATA);
		zassert_equal(ops->next(root, 0, NULL, NULL, 0, NULL), -EINVAL);
	}
}

ZTEST(seq, test_survives_remount)
{
	uint64_t roots[ARRAY_SIZE(caps)];

	for (size_t c = 0; c < ARRAY_SIZE(caps); c++) {
		roots[c] = mk(caps[c]);
		put(roots[c], 0, 0x11, 9);
		put(roots[c], caps[c] - 1, 0x22, 10);
	}

	blob_db_unmount();
	zassert_ok(blob_db_mount());

	for (size_t c = 0; c < ARRAY_SIZE(caps); c++) {
		zassert_equal(len_of(roots[c]), caps[c]);
		expect(roots[c], 0, 0x11, 9);
		expect(roots[c], caps[c] - 1, 0x22, 10);
		expect_empty(roots[c], 1);
	}
}

ZTEST(seq, test_destroy_releases_everything)
{
	for (size_t c = 0; c < ARRAY_SIZE(caps); c++) {
		uint32_t cap = caps[c];
		size_t base = blob_db_count();
		uint64_t root = mk(cap);
		struct seq_info info;
		uint32_t n;

		for (uint32_t i = 0; i < cap; i += 3) {
			put(root, i, (uint8_t)i, 8);
		}
		zassert_ok(ops->del(root, 3));
		zassert_true(blob_db_count() > base + 1);

		zassert_ok(ops->destroy(root));
		zassert_equal(blob_db_count(), base, "every blob released");

		zassert_equal(ops->len(root, &n), -ENOENT);
		zassert_equal(ops->stat(root, &info), -ENOENT);
		zassert_equal(ops->get(root, 0, NULL, 0, NULL), -ENOENT);
		zassert_equal(ops->set(root, 0, "x", 1), -ENOENT);
		zassert_equal(ops->destroy(root), -ENOENT, "already gone");
	}
}

ZTEST(seq, test_element_naming_a_container_is_a_value)
{
	size_t base = blob_db_count();
	uint64_t outer = mk(4);
	uint64_t inner = mk(4);

	put(inner, 0, 0x55, 4);
	zassert_ok(ops->set(outer, 0, &inner, sizeof(inner)));
	zassert_ok(ops->destroy(outer));

	expect(inner, 0, 0x55, 4);
	zassert_ok(ops->destroy(inner));
	zassert_equal(blob_db_count(), base);
}

ZTEST(seq, test_not_a_seq_root)
{
	uint64_t id = blob_db_alloc_id();
	uint8_t junk[40];
	uint32_t n;

	memset(junk, 0x5a, sizeof(junk));
	zassert_ok(blob_db_update(id, junk, sizeof(junk)));
	zassert_equal(ops->len(id, &n), -EIO);
	zassert_equal(ops->get(id, 0, NULL, 0, NULL), -EIO);
	zassert_equal(ops->set(id, 0, "x", 1), -EIO);
	zassert_equal(ops->destroy(id), -EIO);
	zassert_equal(ops->len(blob_db_alloc_id(), &n), -ENOENT, "never built");
}

/* A root that parses but holds what seq never writes is -EIO, not a read
 * outside the slot or past the root. */
ZTEST(seq, test_damaged_root)
{
	uint64_t root = mk(4);
	uint8_t buf[64];
	size_t got = 0;
	uint32_t n;
	struct seq_info info;

	/* Depth 1: header 16 B, pend 8 B, slot 0's tag at byte 31. */
	zassert_ok(ops->set(root, 0, NULL, 0));
	zassert_ok(blob_db_get(root, buf, sizeof(buf), &got));
	zassert_equal(got, 32);

	buf[31] = 0xbf; /* inline, 63 bytes */
	zassert_ok(blob_db_update(root, buf, got));
	zassert_equal(ops->get(root, 0, buf + 32, 32, NULL), -EIO);

	zassert_ok(blob_db_get(root, buf, sizeof(buf), &got));
	buf[31] = 0xc0; /* inline, pend flagged, but no pend id */
	zassert_ok(blob_db_update(root, buf, got));
	zassert_equal(ops->get(root, 0, NULL, 0, NULL), -EIO);

	/* Depth 2 with a capacity past what two levels hold: the leaf count
	 * must not wrap to 0 and pass a header-only root. */
	static const uint8_t wrap[16] = {
		'C', 'S', 'E', 'Q', 2, 2, 8, 2,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	};

	zassert_ok(blob_db_update(root, wrap, sizeof(wrap)));
	zassert_equal(ops->len(root, &n), -EIO);
	zassert_equal(ops->stat(root, &info), -EIO);
	zassert_equal(ops->get(root, 0xf0000000u, NULL, 0, NULL), -EIO);
}

ZTEST(seq, test_element_size_limit)
{
	uint64_t root = mk(4);
	struct seq_info info;
	static uint8_t big[PAYLOAD + 512];
	static uint8_t back[PAYLOAD + 512];
	size_t n = 0;

	zassert_ok(ops->stat(root, &info));
	zassert_equal(ops->set(root, 0, big, info.elem_bytes_limit + 1), -EINVAL);
	zassert_equal(ops->append(root, big, info.elem_bytes_limit + 1, NULL), -EINVAL);

	/* A full-payload element fits; with large payloads one larger than a
	 * slot does too. */
	size_t len = MIN(info.elem_bytes_limit, sizeof(big));

	for (size_t i = 0; i < len; i++) {
		big[i] = (uint8_t)(i * 7);
	}
	zassert_ok(ops->set(root, 1, big, len));
	zassert_ok(ops->get(root, 1, back, sizeof(back), &n));
	zassert_equal(n, len);
	zassert_mem_equal(back, big, len);
	if (IS_ENABLED(CONFIG_BLOB_DB_LARGE_PAYLOADS)) {
		zassert_true(len > PAYLOAD, "segmented element exercised");
	}
}
