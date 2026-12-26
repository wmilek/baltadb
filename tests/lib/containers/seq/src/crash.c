/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: Apache-2.0
 *
 * Power loss inside every seq mutation (doc/impl/l2_seq.md, "Crash
 * analysis").
 *
 * seq_test_cut_after cuts power after N of seq's flash writes: that write and
 * every later one do nothing. blob_db makes each write atomic, so sweeping N
 * from 0 until the operation completes untouched visits every state a real
 * power cut can leave. After each cut the store is remounted and must show:
 *
 *   - the sequence wholly old or wholly new: len and every slot -- never a
 *     mix, a slot naming the wrong bytes, or -EIO;
 *   - monotonic progress: once a cut point shows the new state, every later
 *     one does too, and the uncut run ends in it;
 *   - a retry from the old state reaching the new one, and a further
 *     mutation succeeding -- itself cut at every point, since it is what
 *     settles a pending inline-to-spilled replace;
 *   - after destroy, exactly the blobs there were before the sequence was
 *     created: seq never leaves a blob that nothing names.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/ztest.h>

#include <app/lib/blob_db.h>
#include <app/lib/containers/seq.h>

#define PAYLOAD    CONFIG_BLOB_DB_MAX_PAYLOAD_LEN
#define LS         MIN((PAYLOAD - 8) / 8, 255) /* slots per leaf at depth 2 */
#define D1         6                    /* a one-level sequence */
#define D2         (2 * LS + 3)         /* two levels, three leaves */
#define MAX_CAP    D2
#define MAX_CUTS   64

static const struct seq_ops *ops = &seq_array_ops;

/* What a sequence should hold: its len, and per slot 0 (empty) or the tag
 * its value was made from. */
struct model {
	uint32_t cap;
	uint32_t len;
	uint8_t tag[MAX_CAP];
};

static void crash_before(void *fixture)
{
	ARG_UNUSED(fixture);
	blob_db_unmount();
	zassert_ok(blob_db_mount());
	seq_test_cut_after = -1;
	seq_test_cut_fired = false;
}

static void crash_after(void *fixture)
{
	ARG_UNUSED(fixture);
	seq_test_cut_after = -1;
	seq_test_cut_fired = false;
	blob_db_unmount();
}

ZTEST_SUITE(seq_crash, NULL, NULL, crash_before, crash_after, NULL);

/* Values differ in length as well as content, so a slot naming the wrong
 * element shows either way. Lengths 3..9: at the default inline limit of 7, a
 * tag whose value is 8 or 9 bytes (tag % 7 is 5 or 6) is spilled, any other
 * is inline; scenario names assume that limit. */
static size_t vlen(uint8_t tag)
{
	return 3u + tag % 7u;
}

static void value(uint8_t *v, uint8_t tag)
{
	for (size_t i = 0; i < vlen(tag); i++) {
		v[i] = (uint8_t)(tag * 3u + i);
	}
}

static void remount(void)
{
	blob_db_unmount();
	zassert_ok(blob_db_mount());
}

/* ---- operations, applied to the store and to a model together ---- */

static int s_set(uint64_t root, struct model *m, uint32_t i, uint8_t tag)
{
	uint8_t v[16];

	value(v, tag);
	m->tag[i] = tag;
	m->len = MAX(m->len, i + 1);
	return ops->set(root, i, v, vlen(tag));
}

static int s_append(uint64_t root, struct model *m, uint8_t tag)
{
	uint8_t v[16];
	uint32_t idx;
	uint32_t want = m->len;
	int rc;

	value(v, tag);
	m->tag[m->len++] = tag;
	rc = ops->append(root, v, vlen(tag), &idx);
	if (rc == 0) {
		zassert_equal(idx, want);
	}
	return rc;
}

static int s_del(uint64_t root, struct model *m, uint32_t i)
{
	m->tag[i] = 0;
	return ops->del(root, i);
}

static int s_truncate(uint64_t root, struct model *m, uint32_t n)
{
	for (uint32_t i = n; i < m->cap; i++) {
		m->tag[i] = 0;
	}
	m->len = n;
	return ops->truncate(root, n);
}

/* Read the sequence back into @m: len, then every occupied slot via next(). */
static int observe(uint64_t root, struct model *m)
{
	uint8_t got[16], want[16];
	uint32_t idx;
	size_t n;
	int rc;

	memset(m->tag, 0, sizeof(m->tag));
	rc = ops->len(root, &m->len);
	if (rc != 0) {
		return rc;
	}
	for (uint32_t from = 0;; from = idx + 1) {
		rc = ops->next(root, from, &idx, got, sizeof(got), &n);
		if (rc == -ENODATA) {
			return 0;
		}
		zassert_ok(rc, "next from %u", from);
		zassert_true(idx >= from && idx < m->len, "next index %u", idx);
		zassert_true(n >= 3, "slot %u: length %zu", idx, n);
		/* Recover the tag from the first byte, then check the rest. */
		uint8_t tag = 0;

		for (unsigned int t = 1; t < 256; t++) {
			if ((uint8_t)(t * 3u) == got[0] && vlen((uint8_t)t) == n) {
				tag = (uint8_t)t;
				break;
			}
		}
		zassert_not_equal(tag, 0, "slot %u: unrecognised value", idx);
		value(want, tag);
		zassert_mem_equal(got, want, n, "slot %u: torn value", idx);
		m->tag[idx] = tag;

		/* get() must agree with next(). */
		size_t gl = 0;

		zassert_ok(ops->get(root, idx, got, sizeof(got), &gl));
		zassert_equal(gl, n);
	}
}

static bool same(const struct model *a, const struct model *b)
{
	return a->len == b->len && memcmp(a->tag, b->tag, a->cap) == 0;
}

/* ---- scenarios ---- */

struct scenario {
	const char *name;
	uint32_t cap;
	void (*setup)(uint64_t root, struct model *m);
	int (*op)(uint64_t root, struct model *m);
};

#define CAP(m) ((m)->cap)

static void fill3(uint64_t root, struct model *m)
{
	for (uint8_t t = 1; t <= 3; t++) {
		zassert_ok(s_append(root, m, t));
	}
}

static void spread(uint64_t root, struct model *m)
{
	/* Elements in every leaf at depth 2; every other slot at depth 1. */
	if (CAP(m) == D1) {
		for (uint32_t i = 0; i < D1; i += 2) {
			zassert_ok(s_set(root, m, i, (uint8_t)(10 + i)));
		}
		return;
	}
	uint32_t at[] = { 0, 1, LS - 1, LS, LS + 5, 2 * LS, 2 * LS + 2 };

	for (size_t k = 0; k < ARRAY_SIZE(at); k++) {
		zassert_ok(s_set(root, m, at[k], (uint8_t)(10 + k)));
	}
}

/* Slot 1 spilled, its neighbours inline. */
static void mixed(uint64_t root, struct model *m)
{
	zassert_ok(s_append(root, m, 1));
	zassert_ok(s_append(root, m, 5));
	zassert_ok(s_append(root, m, 3));
}

static void holes(uint64_t root, struct model *m)
{
	zassert_ok(s_set(root, m, 0, 1));
	zassert_ok(s_set(root, m, 3, 2));
}

static void up_to_leaf_end(uint64_t root, struct model *m)
{
	zassert_ok(s_set(root, m, 0, 1));
	zassert_ok(s_set(root, m, LS - 1, 2));
}

static void shrunk(uint64_t root, struct model *m)
{
	spread(root, m);
	zassert_ok(s_truncate(root, m, 1));
}

/* Tags: 40, 41, 47, 48 spill (8 or 9 bytes); 42, 43, 44 are inline. */
static int op_to_spilled(uint64_t root, struct model *m)
{
	return s_set(root, m, 1, 40);
}

static int op_to_inline(uint64_t root, struct model *m)
{
	return s_set(root, m, 1, 44);
}

static int op_spill_hole(uint64_t root, struct model *m)
{
	return s_set(root, m, 1, 41);
}

static int op_inline_hole(uint64_t root, struct model *m)
{
	return s_set(root, m, 1, 43);
}

static int op_append(uint64_t root, struct model *m)
{
	return s_append(root, m, 42);
}

static int op_append_spilled(uint64_t root, struct model *m)
{
	return s_append(root, m, 47);
}

static int op_set_far(uint64_t root, struct model *m)
{
	return s_set(root, m, CAP(m) - 1, 43);
}

static int op_set_far_spilled(uint64_t root, struct model *m)
{
	return s_set(root, m, CAP(m) - 1, 48);
}

static int op_del(uint64_t root, struct model *m)
{
	return s_del(root, m, 1);
}

static int op_shrink(uint64_t root, struct model *m)
{
	return s_truncate(root, m, 1);
}

static int op_clear(uint64_t root, struct model *m)
{
	return s_truncate(root, m, 0);
}

static int op_grow(uint64_t root, struct model *m)
{
	return s_truncate(root, m, CAP(m));
}

#define BOTH(name, setup, op) \
	{ "d1 " name, D1, setup, op }, { "d2 " name, D2, setup, op }

static const struct scenario scenarios[] = {
	BOTH("inline -> inline",              fill3,  op_to_inline),
	BOTH("inline -> spilled (pend)",      fill3,  op_to_spilled),
	BOTH("spilled -> inline (sticky)",    mixed,  op_to_inline),
	BOTH("spilled -> spilled",            mixed,  op_to_spilled),
	BOTH("inline into a hole",            holes,  op_inline_hole),
	BOTH("spilled into a hole",           holes,  op_spill_hole),
	BOTH("append inline",                 fill3,  op_append),
	BOTH("append spilled",                fill3,  op_append_spilled),
	BOTH("set past len, inline",          holes,  op_set_far),
	BOTH("set past len, spilled",         holes,  op_set_far_spilled),
	BOTH("del inline",                    fill3,  op_del),
	BOTH("del spilled",                   mixed,  op_del),
	BOTH("truncate shrink",               spread, op_shrink),
	BOTH("truncate to 0",                 spread, op_clear),
	BOTH("truncate grow",                 shrunk, op_grow),
	{ "d2 append opening a leaf",         D2, up_to_leaf_end, op_append },
	{ "d2 append spilled opening a leaf", D2, up_to_leaf_end, op_append_spilled },
};

static uint64_t build(const struct scenario *sc, struct model *m)
{
	struct seq_config cfg = { .max_elems = sc->cap };
	uint64_t root = blob_db_alloc_id();

	memset(m, 0, sizeof(*m));
	m->cap = sc->cap;
	zassert_ok(ops->create(root, &cfg));
	sc->setup(root, m);
	return root;
}

/* Build @sc's sequence, run its operation with power cut after @n writes,
 * and remount. *fired says whether the cut happened, *rc what the op said. */
static uint64_t cut_op(const struct scenario *sc, int n, struct model *old,
		       struct model *want, bool *fired, int *rc)
{
	uint64_t root = build(sc, old);

	*want = *old;
	seq_test_cut_fired = false;
	seq_test_cut_after = n;
	*rc = sc->op(root, want);
	seq_test_cut_after = -1;
	*fired = seq_test_cut_fired;
	seq_test_cut_fired = false;
	remount();
	return root;
}

/*
 * Whatever a cut at @n left pending, the next mutation must cope with. It is
 * also what settles a pending inline-to-spilled replace, so it is itself cut
 * at every point. The follow-up writes slot 0 with @ftag: inline (99), or
 * spilled (40), which over an inline slot 0 takes the pend path again.
 */
static void sweep_follow_up(const struct scenario *sc, int n, uint8_t ftag)
{
	static struct model old, want, at, after, seen;
	int n2;

	for (n2 = 0; n2 < MAX_CUTS; n2++) {
		size_t base = blob_db_count();
		bool fired, f2;
		int rc;
		uint64_t root = cut_op(sc, n, &old, &want, &fired, &rc);

		zassert_ok(observe(root, &at), "%s cut %d: unreadable", sc->name, n);
		after = at;
		seq_test_cut_fired = false;
		seq_test_cut_after = n2;
		rc = s_set(root, &after, 0, ftag);
		seq_test_cut_after = -1;
		f2 = seq_test_cut_fired;
		seq_test_cut_fired = false;
		remount();

		zassert_ok(observe(root, &seen), "%s cuts %d/%d: unreadable",
			   sc->name, n, n2);
		zassert_true(same(&seen, &at) || same(&seen, &after),
			     "%s cuts %d/%d, follow-up %u: torn", sc->name, n, n2, ftag);
		if (!f2) {
			zassert_ok(rc, "%s cut %d: follow-up %u", sc->name, n, ftag);
			zassert_true(same(&seen, &after));
		} else if (!same(&seen, &after)) {
			static struct model again;

			again = at;
			zassert_ok(s_set(root, &again, 0, ftag),
				   "%s cuts %d/%d: follow-up retry", sc->name, n, n2);
			zassert_ok(observe(root, &seen));
			zassert_true(same(&seen, &after), "%s cuts %d/%d: retry state",
				     sc->name, n, n2);
		}

		zassert_ok(ops->destroy(root), "%s cuts %d/%d: destroy", sc->name, n, n2);
		zassert_equal(blob_db_count(), base,
			      "%s cuts %d/%d: %d blob(s) left behind", sc->name, n, n2,
			      (int)(blob_db_count() - base));
		if (!f2) {
			break;
		}
	}
	zassert_true(n2 < MAX_CUTS, "%s cut %d: follow-up never completed",
		     sc->name, n);
}

static void run(const struct scenario *sc)
{
	static struct model old, want, seen, tmp;
	bool reached_new = false;
	int n;

	for (n = 0; n < MAX_CUTS; n++) {
		size_t base = blob_db_count();
		bool fired;
		int rc;
		uint64_t root = cut_op(sc, n, &old, &want, &fired, &rc);

		if (!fired) {
			zassert_ok(rc, "%s: uncut run failed: %d", sc->name, rc);
		}
		zassert_ok(observe(root, &seen), "%s cut %d: unreadable", sc->name, n);
		bool is_old = same(&seen, &old);
		bool is_new = same(&seen, &want);

		zassert_true(is_old || is_new,
			     "%s cut %d: neither old nor new (len %u)", sc->name, n,
			     seen.len);
		if (reached_new) {
			zassert_true(is_new, "%s cut %d: went back to old", sc->name, n);
		}
		reached_new = is_new;
		if (!fired) {
			zassert_true(is_new, "%s: uncut run not in new state", sc->name);
		}

		/* From the old state the operation can simply be run again. */
		if (!is_new) {
			tmp = old;
			zassert_ok(sc->op(root, &tmp), "%s cut %d: retry", sc->name, n);
			zassert_ok(observe(root, &seen));
			zassert_true(same(&seen, &want), "%s cut %d: retry state",
				     sc->name, n);
		}

		zassert_ok(ops->destroy(root), "%s cut %d: destroy", sc->name, n);
		zassert_equal(blob_db_count(), base,
			      "%s cut %d: %d blob(s) left behind", sc->name, n,
			      (int)(blob_db_count() - base));

		sweep_follow_up(sc, n, 99);
		sweep_follow_up(sc, n, 40);
		if (!fired) {
			break;
		}
	}
	zassert_true(n < MAX_CUTS, "%s: never completed", sc->name);
	TC_PRINT("%-36s %d write(s)\n", sc->name, n);
}

ZTEST(seq_crash, test_every_mutation)
{
	for (size_t i = 0; i < ARRAY_SIZE(scenarios); i++) {
		run(&scenarios[i]);
	}
}

/*
 * A shrink cut after its commit leaves elements past len unreleased. A repeat
 * truncate finishes the release; it can itself be cut, at every point, and
 * neither cut may lose, expose or leak anything. Once a repeat completes,
 * only what the remaining slots need is left: the root, at depth 2 leaf 0,
 * and slot 0's element if it is too large to be inline.
 */
ZTEST(seq_crash, test_repeat_truncate_finishes_a_shrink)
{
	static const uint32_t caps[] = { D1, D2 };
	static struct model old, want, seen, tmp;

	for (size_t c = 0; c < ARRAY_SIZE(caps); c++) {
		struct scenario sc = { "shrink", caps[c], spread, op_shrink };
		size_t live = 1 + (caps[c] == D2 ? 1 : 0) +
			      (vlen(10) > CONFIG_BLOB_CONTAINER_SEQ_INLINE_MAX ? 1 : 0);

		for (int n1 = 1; n1 < MAX_CUTS; n1++) {
			size_t base = blob_db_count();
			bool fired;
			int rc;
			uint64_t root = cut_op(&sc, n1, &old, &want, &fired, &rc);

			zassert_ok(observe(root, &seen));
			if (same(&seen, &want)) {
				int n2;

				/* Committed: sweep a cut over the repeat. */
				for (n2 = 0; n2 < MAX_CUTS; n2++) {
					tmp = want;
					seq_test_cut_after = n2;
					rc = s_truncate(root, &tmp, 1);
					seq_test_cut_after = -1;
					bool f2 = seq_test_cut_fired;

					seq_test_cut_fired = false;
					remount();
					zassert_ok(observe(root, &seen));
					zassert_true(same(&seen, &want),
						     "cap %u cuts %d/%d: torn", caps[c], n1, n2);
					if (!f2) {
						zassert_ok(rc);
						break;
					}
				}
				zassert_true(n2 < MAX_CUTS);
				zassert_equal(blob_db_count(), base + live,
					      "cap %u cut %d: release not finished",
					      caps[c], n1);
			}

			zassert_ok(ops->destroy(root));
			zassert_equal(blob_db_count(), base,
				      "cap %u cut %d: blobs left behind", caps[c], n1);
			if (!fired) {
				break;
			}
		}
	}
}

/*
 * Destroy cut at every point: before its mark the sequence is intact; after
 * it, every op answers -ENOENT and repeating destroy finishes the job.
 */
ZTEST(seq_crash, test_destroy)
{
	static const uint32_t caps[] = { D1, D2 };
	static struct model old, seen;

	for (size_t c = 0; c < ARRAY_SIZE(caps); c++) {
		struct scenario sc = { "destroy", caps[c], spread, NULL };
		bool gone_before = false;
		int n;

		for (n = 0; n < MAX_CUTS; n++) {
			size_t base = blob_db_count();
			uint64_t root = build(&sc, &old);
			uint32_t len;
			int rc;

			seq_test_cut_after = n;
			rc = ops->destroy(root);
			seq_test_cut_after = -1;
			bool fired = seq_test_cut_fired;

			seq_test_cut_fired = false;
			remount();

			rc = ops->len(root, &len);
			if (rc == 0) {
				zassert_false(gone_before, "cap %u cut %d: came back",
					      caps[c], n);
				zassert_ok(observe(root, &seen));
				zassert_true(same(&seen, &old), "cap %u cut %d: torn",
					     caps[c], n);
			} else {
				zassert_equal(rc, -ENOENT, "cap %u cut %d", caps[c], n);
				gone_before = true;
				zassert_equal(ops->set(root, 0, "x", 1), -ENOENT);
			}

			int tries = 0;

			do {
				rc = ops->destroy(root);
			} while (rc != 0 && rc != -ENOENT && ++tries < 4);
			if (fired) {
				zassert_true(rc == 0 || rc == -ENOENT, "cap %u cut %d: %d",
					     caps[c], n, rc);
			}
			zassert_equal(blob_db_count(), base,
				      "cap %u cut %d: blobs left behind", caps[c], n);
			if (!fired) {
				break;
			}
		}
		zassert_true(n < MAX_CUTS);
		TC_PRINT("destroy cap %-5u %d write(s)\n", caps[c], n);
	}
}
