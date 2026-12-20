/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: Apache-2.0
 *
 * seq — Sequence-shape container (seq_ops): a sparse array of slots,
 * addressed by index. A small element lives in its slot; a larger one is
 * spilled to a blob of its own, which the slot names. Built on blob_db.
 *
 * Contract: include/app/lib/containers/shape_seq.h and
 * doc/layers/l2_containers.md §4.1. Design and crash analysis:
 * doc/impl/l2_seq.md.
 *
 * On-flash layout (v2)
 * --------------------
 *   root:  [u32 magic 'CSEQ'] [u8 version] [u8 depth] [u8 slot_bytes = 8]
 *          [u8 leaf_slots] [u32 capacity] [u32 len]                   16 B
 *          (magic 'CSQD' instead: a destroy has committed and the rest is
 *           still being released -- see seq_destroy)
 *     depth 1: then one array of slots, for the whole capacity
 *     depth 2: then [u64 leaf]*ceil(capacity / leaf_slots), each a leaf id
 *              or 0
 *   leaf:  one array of slots, for leaf_slots indexes
 *   array: [u64 pend] [slot]*k, k <= its slot count; the slots after the
 *          last non-empty one are not stored and read as empty
 *   slot:  8 bytes; byte 7 is a tag:
 *     all zero               empty
 *     tag & 0x80 (INL)       inline element: tag & 0x3f bytes at slot[0..]
 *       tag & 0x40 (PEND)    ... unless the array's pend id resolves, in
 *                            which case that blob is the element
 *     otherwise              spilled: slot[0..8) is the element's blob id
 *                            (bit 63 clear); one that does not resolve
 *                            reads empty
 *
 * A slot is occupied when it is below len and does not read empty; slots at
 * or past len read empty whatever they hold. A leaf id that does not resolve
 * is a leaf of empty slots. That encoding gives every mutation one commit
 * point without an intent blob: an id is written into its parent before it
 * is bound (blob_db_alloc_id reserves without writing) and deleted before its
 * parent forgets it, so a crash leaves an id that reads empty, never a blob
 * that nothing names.
 *
 * Slots at or past len may hold elements a crash or an interrupted truncate
 * left behind. They are invisible, and are released before len is raised
 * over them, by the next truncate, and by destroy.
 *
 * Concurrency. Single-threaded, per the blob_db v1 contract: the two
 * payload-sized buffers are the containers' shared scratch
 * (container_scratch.h), so the caller must serialize.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <app/lib/blob_db.h>
#include <app/lib/containers/seq.h>

#include "container_part.h"
#include "container_scratch.h"

LOG_MODULE_REGISTER(seq, CONFIG_BLOB_CONTAINER_SEQ_LOG_LEVEL);

#define SEQ_MAGIC        0x51455343u /* 'CSEQ' little-endian */
#define SEQ_DYING        0x44515343u /* 'CSQD' — destroy committed */
#define SEQ_VERSION      2

#define MAX_PAYLOAD      CONFIG_BLOB_DB_MAX_PAYLOAD_LEN
#define HDR_LEN          16u
#define PEND_LEN         8u
#define SLOT             8u
#define ROOT_LEAVES      ((MAX_PAYLOAD - HDR_LEN) / 8u)
#define ROOT_SLOTS       ((MAX_PAYLOAD - HDR_LEN - PEND_LEN) / SLOT)
#define LEAF_SLOTS       MIN((MAX_PAYLOAD - PEND_LEN) / SLOT, 255u)
#define MAX_CAPACITY     ((uint32_t)ROOT_LEAVES * LEAF_SLOTS)
#define INLINE_MAX       MIN(CONFIG_BLOB_CONTAINER_SEQ_INLINE_MAX, SLOT - 1u)

#define TAG(p)           ((p)[SLOT - 1u])
#define T_INL            0x80u
#define T_PEND           0x40u
#define T_LEN            0x3fu

#if defined(CONFIG_BLOB_DB_LARGE_PAYLOADS)
#define ELEM_LIMIT       ((size_t)CONFIG_BLOB_DB_MAX_OBJECT_LEN)
#else
#define ELEM_LIMIT       ((size_t)MAX_PAYLOAD)
#endif

BUILD_ASSERT(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__,
	     "a slot's tag is the top byte of a spilled id");
BUILD_ASSERT(ROOT_SLOTS >= 2 && LEAF_SLOTS >= 2,
	     "MAX_PAYLOAD too small to hold a seq root");

#define kv_update cpart_update
#define kv_delete cpart_delete

/* The L2 containers' shared scratch (container_scratch.h): valid only within
 * one call. The root currently being worked on, and one leaf. */
#define root_buf (container_scratch.a)
#define leaf_buf (container_scratch.b)

/* The root's header, decoded. Its children stay in root_buf. */
struct sq {
	bool dying;
	uint8_t depth;
	uint8_t ls;           /* depth 2: slots per leaf */
	uint32_t cap;
	uint32_t len;
	uint32_t n;           /* depth 2: leaves in the root */
};

/* Slots in one array: the whole capacity at depth 1, a leaf's at depth 2. */
static inline uint32_t span(const struct sq *q)
{
	return q->depth == 1 ? q->cap : q->ls;
}

static inline size_t arr_max(const struct sq *q)
{
	return PEND_LEN + (size_t)span(q) * SLOT;
}

static inline uint8_t *slot(uint8_t *a, uint32_t s)
{
	return &a[PEND_LEN + (size_t)s * SLOT];
}

static inline bool slot_empty(const uint8_t *p)
{
	return get_u64(p) == 0;
}

static inline uint64_t child(uint32_t li)
{
	return get_u64(&root_buf[HDR_LEN + (size_t)li * 8u]);
}

static inline void set_child(uint32_t li, uint64_t id)
{
	put_u64(&root_buf[HDR_LEN + (size_t)li * 8u], id);
}

/* Bytes of array @a worth storing: the pend word and up to the last
 * non-empty slot. */
static size_t arr_used(const struct sq *q, uint8_t *a)
{
	uint32_t k = span(q);

	while (k > 0 && slot_empty(slot(a, k - 1))) {
		k--;
	}
	return PEND_LEN + (size_t)k * SLOT;
}

static int root_write(uint64_t root, const struct sq *q)
{
	put_u32(&root_buf[0], q->dying ? SEQ_DYING : SEQ_MAGIC);
	root_buf[4] = SEQ_VERSION;
	root_buf[5] = q->depth;
	root_buf[6] = SLOT;
	root_buf[7] = q->depth == 2 ? q->ls : 0;
	put_u32(&root_buf[8], q->cap);
	put_u32(&root_buf[12], q->len);
	return kv_update(root, root_buf,
			 HDR_LEN + (q->depth == 1 ? arr_used(q, &root_buf[HDR_LEN])
						  : (size_t)q->n * 8u));
}

/* Validate an array of @got bytes at @a, and zero the slots not stored. */
static int arr_fill(const struct sq *q, uint8_t *a, size_t got)
{
	if (got < PEND_LEN || got > arr_max(q) || (got - PEND_LEN) % SLOT != 0) {
		return -EIO;
	}
	memset(&a[got], 0, arr_max(q) - got);
	return 0;
}

/*
 * Load and validate the root into root_buf. Anything that is not a seq root
 * this build can hold is -EIO.
 */
static int root_load_raw(uint64_t root, struct sq *q)
{
	size_t got = 0;
	int rc = blob_db_get(root, root_buf, sizeof(root_buf), &got);

	if (rc != 0) {
		return rc == -ENOMEM ? -EIO : rc;
	}
	if (got < HDR_LEN) {
		return -EIO;
	}

	uint32_t magic = get_u32(&root_buf[0]);

	if ((magic != SEQ_MAGIC && magic != SEQ_DYING) ||
	    root_buf[4] != SEQ_VERSION || root_buf[6] != SLOT) {
		return -EIO;
	}
	q->dying = (magic == SEQ_DYING);
	q->depth = root_buf[5];
	q->ls = root_buf[7];
	q->cap = get_u32(&root_buf[8]);
	q->len = get_u32(&root_buf[12]);
	if (q->cap == 0 || q->cap > MAX_CAPACITY || q->len > q->cap) {
		return -EIO;
	}
	if (q->depth == 1) {
		if (q->ls != 0 || q->cap > ROOT_SLOTS) {
			return -EIO;
		}
		return arr_fill(q, &root_buf[HDR_LEN], got - HDR_LEN);
	}
	if (q->depth != 2 || q->ls == 0 || q->ls > LEAF_SLOTS) {
		return -EIO;
	}
	q->n = DIV_ROUND_UP(q->cap, q->ls);
	if (q->n > ROOT_LEAVES || got != HDR_LEN + (size_t)q->n * 8u) {
		return -EIO;
	}
	return 0;
}

/* The data-path load: once a destroy has committed, the sequence is gone for
 * every caller (l2_containers.md §2.4). */
static int root_load(uint64_t root, struct sq *q)
{
	int rc = root_load_raw(root, q);

	return rc != 0 ? rc : (q->dying ? -ENOENT : 0);
}

/* Array @li: the root's own at depth 1, else leaf @li in leaf_buf. *a is NULL
 * when the leaf does not exist (all its slots read empty). */
static int arr_load(const struct sq *q, uint32_t li, uint8_t **a)
{
	*a = NULL;
	if (q->depth == 1) {
		*a = &root_buf[HDR_LEN];
		return 0;
	}

	uint64_t lid = child(li);
	size_t got = 0;
	int rc;

	if (lid == 0) {
		return 0;
	}
	rc = blob_db_get(lid, leaf_buf, sizeof(leaf_buf), &got);
	if (rc == -ENOENT) {
		return 0;
	}
	if (rc != 0) {
		return rc == -ENOMEM ? -EIO : rc;
	}
	rc = arr_fill(q, leaf_buf, got);
	if (rc == 0) {
		*a = leaf_buf;
	}
	return rc;
}

static int arr_write(uint64_t root, const struct sq *q, uint32_t li, uint8_t *a)
{
	return q->depth == 1 ? root_write(root, q)
			     : kv_update(child(li), a, arr_used(q, a));
}

/*
 * Load array @li for a mutation, settling a leftover pend first: when the
 * pend id resolves, the flagged slot becomes that spilled id; otherwise the
 * flag and the reserved, never bound, pend id are dropped. Readers see no
 * change either way. The settled array is written before anything else, so
 * no later step can expose the stale inline bytes.
 */
static int arr_load_mut(uint64_t root, const struct sq *q, uint32_t li,
			uint8_t **a)
{
	int rc = arr_load(q, li, a);
	uint64_t pid;

	if (rc != 0 || *a == NULL || (pid = get_u64(*a)) == 0) {
		return rc;
	}

	size_t sz;

	rc = blob_db_size(pid, &sz);
	if (rc != 0 && rc != -ENOENT) {
		return rc;
	}
	for (uint32_t s = 0; s < span(q); s++) {
		uint8_t *p = slot(*a, s);

		if ((TAG(p) & (T_INL | T_PEND)) != (T_INL | T_PEND)) {
			continue;
		}
		if (rc == 0) {
			put_u64(p, pid);
		} else {
			TAG(p) &= ~T_PEND;
		}
		put_u64(*a, 0);
		return arr_write(root, q, li, *a);
	}
	return -EIO; /* a pend id and no slot waiting for it */
}

/* Copy the element in slot @p of array @a out; -ENOENT when it reads empty. */
static int slot_read(const uint8_t *a, const uint8_t *p,
		     void *out, size_t out_sz, size_t *out_len)
{
	uint8_t t = TAG(p);
	int rc;

	if (!(t & T_INL)) {
		uint64_t id = get_u64(p);

		return id == 0 ? -ENOENT : cpart_read(id, out, out_sz, out_len);
	}
	size_t n = t & T_LEN;

	if (n > SLOT - 1u || ((t & T_PEND) && get_u64(a) == 0)) {
		return -EIO; /* not a slot seq writes */
	}
	if (t & T_PEND) {
		rc = cpart_read(get_u64(a), out, out_sz, out_len);
		if (rc != -ENOENT) {
			return rc;
		}
	}

	if (out_len != NULL) {
		*out_len = n;
	}
	if (n > out_sz) {
		return -ENOMEM;
	}
	if (n != 0) {
		memcpy(out, p, n);
	}
	return 0;
}

/*
 * Release every element in slots [lo, hi), all at or past len: spilled ids
 * before the slots naming them, a leaf after its slots. Used for the gap
 * before len is raised over it, after a shrink, and by destroy.
 *
 * At depth 1 the cleared slots are in root_buf, and a released leaf's child
 * is zeroed in root_buf: *root_dirty tells the caller its root write has
 * something to store. Partially covered leaves are rewritten here.
 */
static int release_range(uint64_t root, struct sq *q, uint32_t lo, uint32_t hi,
			 bool *root_dirty)
{
	uint32_t ls = span(q);
	int first_err = 0;
	int rc;

	for (uint32_t li = lo / ls; lo < hi && li * ls < hi; li++) {
		uint32_t base = li * ls;
		uint32_t s1 = MIN(hi - base, ls);
		bool all = true;
		bool dirty = false;
		uint8_t *a;

		rc = arr_load_mut(root, q, li, &a);
		if (rc != 0) {
			first_err = first_err ? first_err : rc;
			continue;
		}
		if (a == NULL) {
			continue;
		}
		for (uint32_t s = lo > base ? lo - base : 0; s < s1; s++) {
			uint8_t *p = slot(a, s);

			if (slot_empty(p)) {
				continue;
			}
			if (!(TAG(p) & T_INL)) {
				rc = cpart_release(get_u64(p));
				if (rc != 0) {
					first_err = first_err ? first_err : rc;
					all = false;
					continue;
				}
			}
			put_u64(p, 0);
			dirty = true;
		}
		if (q->depth == 1) {
			*root_dirty = *root_dirty || dirty;
			continue;
		}
		if (!all) {
			continue; /* the leaf still names what is left */
		}
		rc = 0;
		if (lo <= base && hi >= MIN(base + ls, q->cap)) {
			rc = cpart_release(child(li));
			if (rc == 0) {
				set_child(li, 0);
				*root_dirty = true;
			}
		} else if (dirty) {
			rc = arr_write(root, q, li, a);
		}
		if (rc != 0) {
			first_err = first_err ? first_err : rc;
		}
	}
	return first_err;
}

/*
 * Store @data in slot @i (below the capacity). Order and commit point:
 *
 *   slot spilled and its id resolves: update that blob in place, whatever
 *     the new length (a spilled slot stays spilled)            COMMIT
 *   small element (<= INLINE_MAX): write the array             COMMIT
 *   large element, slot empty: reserve an id, write the array naming it,
 *     bind the element                                          COMMIT
 *   large element over an inline one: reserve an id, write the array with
 *     it as pend and the slot flagged, bind the element (COMMIT), write the
 *     array moving the id into the slot (tidying)
 *
 * A new leaf is first reserved and named by a root write. When i >= len the
 * commit is instead a final root write of the new len, after the gap
 * [len, i) has been released (at depth 1, an inline element and the new len
 * go in one root write). Until its commit every step is invisible.
 */
static int do_set(uint64_t root, struct sq *q, uint32_t i,
		  const void *data, size_t dlen)
{
	uint32_t ls = span(q);
	uint32_t li = i / ls;
	bool raise = i >= q->len;
	bool root_dirty = false;
	uint8_t *a;
	uint8_t *p;
	int rc;

	if (i > q->len) {
		rc = release_range(root, q, q->len, i, &root_dirty);
		if (rc != 0) {
			return rc;
		}
	}
	rc = arr_load_mut(root, q, li, &a);
	if (rc != 0) {
		return rc;
	}
	if (a == NULL) {
		uint64_t lid = blob_db_alloc_id();

		if (lid == 0) {
			return -ENOSPC;
		}
		set_child(li, lid);
		rc = root_write(root, q);
		if (rc != 0) {
			return rc;
		}
		a = leaf_buf;
		memset(a, 0, arr_max(q));
	}
	p = slot(a, i % ls);

	if (!slot_empty(p) && !(TAG(p) & T_INL)) {
		size_t sz;

		rc = blob_db_size(get_u64(p), &sz);
		if (rc == 0) {
			rc = kv_update(get_u64(p), data, dlen);
			goto commit;
		}
		if (rc != -ENOENT) {
			return rc;
		}
		put_u64(p, 0); /* reads empty: never bind it again (L1 D3) */
	}

	if (dlen <= INLINE_MAX) {
		put_u64(p, 0);
		if (dlen != 0) {
			memcpy(p, data, dlen);
		}
		TAG(p) = T_INL | dlen;
		if (raise && q->depth == 1) {
			q->len = i + 1;
			return root_write(root, q); /* COMMIT: slot and len */
		}
		rc = arr_write(root, q, li, a);
		goto commit;
	}

	uint64_t nid = blob_db_alloc_id();
	bool pend = !raise && (TAG(p) & T_INL);

	if (nid == 0 || (nid >> 63) != 0) {
		return -ENOSPC; /* bit 63 would read as a tag */
	}
	if (pend) {
		put_u64(a, nid);
		TAG(p) |= T_PEND;
	} else {
		put_u64(p, nid);
	}
	rc = arr_write(root, q, li, a);
	if (rc == 0) {
		rc = kv_update(nid, data, dlen);
	}
	if (rc == 0 && pend) {
		put_u64(a, 0);
		put_u64(p, nid);
		(void)arr_write(root, q, li, a); /* tidying: settled on next use */
	}
commit:
	if (rc != 0 || !raise) {
		return rc;
	}
	q->len = i + 1;
	return root_write(root, q);
}

/* ---- seq_ops ---- */

static int seq_create(uint64_t root, const struct seq_config *cfg)
{
	struct sq q = { 0 };

	q.cap = (cfg != NULL && cfg->max_elems != 0) ? cfg->max_elems : ROOT_SLOTS;
	if (q.cap > MAX_CAPACITY) {
		return -EINVAL; /* nothing written: validation is arithmetic */
	}
	q.depth = q.cap <= ROOT_SLOTS ? 1 : 2;
	q.ls = q.depth == 2 ? LEAF_SLOTS : 0;
	q.n = q.depth == 2 ? DIV_ROUND_UP(q.cap, q.ls) : 0;
	memset(root_buf, 0, sizeof(root_buf));
	return root_write(root, &q);
}

static int seq_stat(uint64_t root, struct seq_info *out)
{
	struct sq q;
	int rc;

	if (out == NULL) {
		return -EINVAL;
	}
	rc = root_load(root, &q);
	if (rc == 0) {
		out->depth = q.depth;
		out->capacity = q.cap;
		out->elem_bytes_limit = ELEM_LIMIT;
	}
	return rc;
}

static int seq_len(uint64_t root, uint32_t *out_len)
{
	struct sq q;
	int rc;

	if (out_len == NULL) {
		return -EINVAL;
	}
	rc = root_load(root, &q);
	if (rc == 0) {
		*out_len = q.len;
	}
	return rc;
}

/* Load the root for an op on slot @index: -EINVAL past the capacity. */
static int at_load(uint64_t root, struct sq *q, uint32_t index)
{
	int rc = root_load(root, q);

	return rc != 0 ? rc : (index >= q->cap ? -EINVAL : 0);
}

static int seq_get(uint64_t root, uint32_t index,
		   void *out, size_t out_sz, size_t *out_len)
{
	struct sq q;
	uint8_t *a;
	int rc;

	if (out == NULL && out_sz != 0) {
		return -EINVAL;
	}
	rc = at_load(root, &q, index);
	if (rc != 0) {
		return rc;
	}
	if (index >= q.len) {
		return -ENOENT;
	}
	rc = arr_load(&q, index / span(&q), &a);
	if (rc != 0) {
		return rc;
	}
	return a == NULL ? -ENOENT
			 : slot_read(a, slot(a, index % span(&q)), out, out_sz, out_len);
}

static int seq_set(uint64_t root, uint32_t index, const void *data, size_t len)
{
	struct sq q;
	int rc;

	if ((data == NULL && len != 0) || len > ELEM_LIMIT) {
		return -EINVAL;
	}
	rc = at_load(root, &q, index);
	return rc != 0 ? rc : do_set(root, &q, index, data, len);
}

static int seq_append(uint64_t root, const void *data, size_t len,
		      uint32_t *out_index)
{
	struct sq q;
	uint32_t index;
	int rc;

	if ((data == NULL && len != 0) || len > ELEM_LIMIT) {
		return -EINVAL;
	}
	rc = root_load(root, &q);
	if (rc != 0) {
		return rc;
	}
	if (q.len >= q.cap) {
		return -EFBIG;
	}
	index = q.len;
	rc = do_set(root, &q, index, data, len);
	if (rc == 0 && out_index != NULL) {
		*out_index = index;
	}
	return rc;
}

/*
 * Delete. Inline: the array write is the commit. Spilled: the blob's delete
 * is the commit; clearing the slot afterwards is tidying, and a slot naming
 * a deleted id reads empty anyway.
 */
static int seq_del(uint64_t root, uint32_t index)
{
	struct sq q;
	uint32_t li;
	uint8_t *a;
	uint8_t *p;
	int rc;

	rc = at_load(root, &q, index);
	if (rc != 0) {
		return rc;
	}
	if (index >= q.len) {
		return -ENOENT;
	}
	li = index / span(&q);
	rc = arr_load_mut(root, &q, li, &a);
	if (rc != 0) {
		return rc;
	}
	if (a == NULL) {
		return -ENOENT;
	}
	p = slot(a, index % span(&q));
	if (slot_empty(p)) {
		return -ENOENT;
	}
	if (TAG(p) & T_INL) {
		put_u64(p, 0);
		return arr_write(root, &q, li, a); /* COMMIT */
	}
	rc = kv_delete(get_u64(p));
	if (rc != 0) {
		return rc; /* -ENOENT: the slot was already empty */
	}
	put_u64(p, 0);
	(void)arr_write(root, &q, li, a); /* tidying */
	return 0;
}

/*
 * Truncate. Growing raises len over a gap released first. Shrinking commits
 * the new len with one root write, then releases every slot at or past it. A
 * repeat, at any length, finishes a release that was cut short; so do a set
 * past len (the gap) and destroy.
 */
static int seq_truncate(uint64_t root, uint32_t new_len)
{
	struct sq q;
	bool root_dirty = false;
	int rc;

	rc = root_load(root, &q);
	if (rc != 0) {
		return rc;
	}
	if (new_len > q.cap) {
		return -EINVAL;
	}
	if (new_len > q.len) {
		rc = release_range(root, &q, q.len, new_len, &root_dirty);
		if (rc != 0) {
			return rc;
		}
		q.len = new_len;
		return root_write(root, &q); /* COMMIT */
	}
	bool shrink = new_len < q.len;

	if (shrink) {
		q.len = new_len;
		rc = root_write(root, &q); /* COMMIT */
		if (rc != 0) {
			return rc;
		}
	}
	rc = release_range(root, &q, new_len, q.cap, &root_dirty);
	if (rc == 0 && root_dirty) {
		rc = root_write(root, &q);
	}
	/* Past the commit -ENOSPC no longer means "nothing changed": the length
	 * is new and a repeat finishes the release. */
	return (shrink && rc == -ENOSPC) ? -EIO : rc;
}

static int seq_next(uint64_t root, uint32_t from, uint32_t *out_index,
		    void *out, size_t out_sz, size_t *out_len)
{
	struct sq q;
	int rc;

	if (out_index == NULL || (out == NULL && out_sz != 0)) {
		return -EINVAL;
	}
	rc = root_load(root, &q);
	if (rc != 0) {
		return rc;
	}

	uint32_t ls = span(&q);

	for (uint32_t i = from; i < q.len; ) {
		uint32_t base = i - i % ls;
		uint32_t end = MIN(q.len, base + ls);
		uint8_t *a;

		rc = arr_load(&q, i / ls, &a);
		if (rc != 0) {
			return rc;
		}
		for (; a != NULL && i < end; i++) {
			const uint8_t *p = slot(a, i - base);

			if (slot_empty(p)) {
				continue;
			}
			rc = slot_read(a, p, out, out_sz, out_len);
			if (rc != -ENOENT) {
				*out_index = i;
				return rc;
			}
		}
		i = base + ls;
	}
	return -ENODATA;
}

/*
 * Destroy is resumable. Marking the root 'CSQD' is the commit point: after it
 * every other op answers -ENOENT, and a repeat re-enters here and carries on.
 * Every element the root reaches is released, past len too so crash residue
 * goes with it, then each leaf, and the root last.
 */
static int seq_destroy(uint64_t root)
{
	struct sq q;
	bool root_dirty = false;
	int rc = root_load_raw(root, &q);

	if (rc != 0) {
		return rc;
	}
	if (!q.dying) {
		q.dying = true;
		rc = root_write(root, &q);
		if (rc != 0) {
			return rc; /* nothing released; the sequence is intact */
		}
	}
	rc = release_range(root, &q, 0, q.cap, &root_dirty);
	if (rc == 0) {
		rc = kv_delete(root);
	}
	if (rc == 0) {
		LOG_DBG("destroyed seq root=%llu", (unsigned long long)root);
	}
	/* Still dying, part-way released: the caller repeats. */
	return rc == -ENOSPC ? -EIO : rc;
}

const struct seq_ops seq_array_ops = {
	.create = seq_create,
	.destroy = seq_destroy,
	.stat = seq_stat,
	.len = seq_len,
	.get = seq_get,
	.set = seq_set,
	.del = seq_del,
	.append = seq_append,
	.truncate = seq_truncate,
	.next = seq_next,
};
