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
 *     mutation succeeding (it finishes whatever the cut left pending);
 *   - after destroy, exactly the blobs there were before the sequence was
 *     created: seq never leaves a blob that nothing names.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/ztest.h>

#include <app/lib/blob_db.h>
#include <app/lib/containers/seq.h>

#define PAYLOAD    CONFIG_BLOB_DB_MAX_PAYLOAD_LEN
#define LS         (PAYLOAD / 8)        /* slots per leaf at depth 2 */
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
 * element shows either way. */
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

static int op_replace(uint64_t root, struct model *m)
{
	return s_set(root, m, 1, 40);
}

static int op_fill_hole(uint64_t root, struct model *m)
{
	return s_set(root, m, 1, 41);
}

static int op_append(uint64_t root, struct model *m)
{
	return s_append(root, m, 42);
}

static int op_set_far(uint64_t root, struct model *m)
{
	return s_set(root, m, CAP(m) - 1, 43);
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

static const struct scenario scenarios[] = {
	{ "d1 replace below len",        D1, fill3,  op_replace },
	{ "d1 fill a hole below len",    D1, holes,  op_fill_hole },
	{ "d1 append",                   D1, fill3,  op_append },
	{ "d1 set past len over a gap",  D1, holes,  op_set_far },
	{ "d1 del",                      D1, fill3,  op_del },
	{ "d1 truncate shrink",          D1, spread, op_shrink },
	{ "d1 truncate to 0",            D1, spread, op_clear },
	{ "d1 truncate grow",            D1, shrunk, op_grow },
	{ "d2 replace below len",        D2, fill3,  op_replace },
	{ "d2 fill a hole below len",    D2, holes,  op_fill_hole },
	{ "d2 append",                   D2, fill3,  op_append },
	{ "d2 append opening a leaf",    D2, up_to_leaf_end, op_append },
	{ "d2 set into an absent leaf",  D2, holes,  op_set_far },
	{ "d2 del",                      D2, fill3,  op_del },
	{ "d2 truncate shrink",          D2, spread, op_shrink },
	{ "d2 truncate to 0",            D2, spread, op_clear },
	{ "d2 truncate grow",            D2, shrunk, op_grow },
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

static void run(const struct scenario *sc)
{
	static struct model old, want, seen, tmp;
	bool reached_new = false;
	int n;

	for (n = 0; n < MAX_CUTS; n++) {
		size_t base = blob_db_count();
		uint64_t root = build(sc, &old);
		int rc;

		want = old;
		seq_test_cut_fired = false;
		seq_test_cut_after = n;
		rc = sc->op(root, &want);
		seq_test_cut_after = -1;
		bool fired = seq_test_cut_fired;

		seq_test_cut_fired = false;
		if (!fired) {
			zassert_ok(rc, "%s: uncut run failed: %d", sc->name, rc);
		}

		remount();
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

		/* Whatever the cut left pending, the next mutation finishes. */
		tmp = want;
		zassert_ok(s_set(root, &tmp, 0, 99), "%s cut %d: follow-up", sc->name, n);
		zassert_ok(observe(root, &seen));
		zassert_true(same(&seen, &tmp), "%s cut %d: follow-up state",
			     sc->name, n);

		zassert_ok(ops->destroy(root), "%s cut %d: destroy", sc->name, n);
		zassert_equal(blob_db_count(), base,
			      "%s cut %d: %d blob(s) left behind", sc->name, n,
			      (int)(blob_db_count() - base));
		if (!fired) {
			break;
		}
	}
	zassert_true(n < MAX_CUTS, "%s: never completed", sc->name);
	TC_PRINT("%-30s %d write(s)\n", sc->name, n);
}

ZTEST(seq_crash, test_every_mutation)
{
	for (size_t i = 0; i < ARRAY_SIZE(scenarios); i++) {
		run(&scenarios[i]);
	}
}

/*
 * A shrink cut after its commit leaves releases pending; the mutation that
 * finishes them can itself be cut, at every point. Neither cut may lose,
 * expose or leak anything.
 */
ZTEST(seq_crash, test_cut_while_finishing_a_shrink)
{
	static const uint32_t caps[] = { D1, D2 };
	static struct model old, want, seen, tmp;

	for (size_t c = 0; c < ARRAY_SIZE(caps); c++) {
		struct scenario sc = { "shrink", caps[c], spread, op_shrink };

		for (int n1 = 1; n1 < MAX_CUTS; n1++) {
			size_t base = blob_db_count();
			uint64_t root = build(&sc, &old);
			bool fired;

			want = old;
			seq_test_cut_after = n1;
			(void)op_shrink(root, &want);
			seq_test_cut_after = -1;
			fired = seq_test_cut_fired;
			seq_test_cut_fired = false;
			remount();
			zassert_ok(observe(root, &seen));

			if (same(&seen, &want)) {
				int n2;

				/* Committed: sweep a cut over the follow-up. */
				for (n2 = 0; n2 < MAX_CUTS; n2++) {
					tmp = want;
					seq_test_cut_after = n2;
					int rc = s_set(root, &tmp, 0, 77);

					seq_test_cut_after = -1;
					bool f2 = seq_test_cut_fired;

					seq_test_cut_fired = false;
					remount();
					zassert_ok(observe(root, &seen));
					zassert_true(same(&seen, &want) || same(&seen, &tmp),
						     "cap %u cuts %d/%d: torn", caps[c], n1, n2);
					if (!f2) {
						zassert_ok(rc);
						break;
					}
				}
				zassert_true(n2 < MAX_CUTS);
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
