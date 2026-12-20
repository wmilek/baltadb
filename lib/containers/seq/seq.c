/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: Apache-2.0
 *
 * seq — Sequence-shape container (seq_ops): a sparse array of slots, each
 * empty or naming one element blob, addressed by index. Built on blob_db.
 *
 * Contract: include/app/lib/containers/shape_seq.h and
 * doc/layers/l2_containers.md §4.1. Design and crash analysis:
 * doc/impl/l2_seq.md.
 *
 * On-flash layout (v1)
 * --------------------
 *   root blob:
 *     [u32 magic 'CSEQ'] [u8 version] [u8 depth] [u16 leaf_slots]
 *     [u32 capacity] [u32 len] [u32 trim_from] [u32 reserved]
 *     [u64 child]*n
 *     (magic 'CSQD' instead means a destroy has committed and the children
 *      are still being released -- see seq_destroy)
 *   depth 1: n = capacity, child[i] is slot i: an element id, or 0
 *   depth 2: n = ceil(capacity / leaf_slots), child[j] is a leaf, or 0
 *   leaf blob:   [u64 slot_id]*leaf_slots
 *   element:     the caller's bytes, verbatim
 *
 * A slot is occupied when it is below len and its id resolves. Id 0, an id
 * reserved but never bound, and a deleted id all read as empty; so does any
 * slot at or past len, whatever it holds. A leaf id that does not resolve is
 * a leaf of empty slots. That encoding is what lets every mutation keep one
 * commit point without an intent blob: ids are written into their parent
 * *before* they are bound (blob_db_alloc_id reserves without writing), and
 * deleted *before* their parent forgets them, so a crash leaves either an id
 * that reads empty or a blob still named by its parent — never a blob that
 * nothing names.
 *
 * Two rules keep the slots at or past len harmless:
 *
 *   - trim_from (when not TRIM_NONE) marks a truncate whose release did not
 *     finish. Every mutation first releases every id at or past it and then
 *     clears the mark, so an interrupted truncate is finished by whatever
 *     mutation comes next.
 *   - A fill at or past len binds its element before the root write that
 *     raises len, so a crash between the two leaves a bound element past len.
 *     Whenever len is raised over a gap (a set further out, a growing
 *     truncate), the gap is cleared first, so such residue can never become
 *     visible; and a set at its own index reuses it.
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

#include "container_scratch.h"

LOG_MODULE_REGISTER(seq, CONFIG_BLOB_CONTAINER_SEQ_LOG_LEVEL);

#define SEQ_MAGIC        0x51455343u /* 'CSEQ' little-endian */
#define SEQ_DYING        0x44515343u /* 'CSQD' — destroy committed */
#define SEQ_VERSION      1

#define MAX_PAYLOAD      CONFIG_BLOB_DB_MAX_PAYLOAD_LEN
#define HDR_LEN          24u
#define ROOT_SLOTS       ((MAX_PAYLOAD - HDR_LEN) / 8u)
#define LEAF_SLOTS       (MAX_PAYLOAD / 8u)
#define MAX_CAPACITY     ((uint32_t)ROOT_SLOTS * LEAF_SLOTS)
#define TRIM_NONE        0xffffffffu

#if defined(CONFIG_BLOB_DB_LARGE_PAYLOADS)
#define ELEM_LIMIT       ((size_t)CONFIG_BLOB_DB_MAX_OBJECT_LEN)
#else
#define ELEM_LIMIT       ((size_t)MAX_PAYLOAD)
#endif

BUILD_ASSERT(ROOT_SLOTS >= 2, "MAX_PAYLOAD too small to hold a seq root");
BUILD_ASSERT(LEAF_SLOTS <= 0xffffu, "leaf_slots is a u16 on flash");

/*
 * Every flash write seq makes goes through these two, so a test can cut power
 * between any two of them (seq_test_cut_after). blob_db makes each write
 * atomic, so "between writes" is every state a power cut can leave.
 */
#if defined(CONFIG_BLOB_CONTAINER_SEQ_TEST_HOOKS)
int seq_test_cut_after = -1;
bool seq_test_cut_fired;

static int power_cut(void)
{
	if (seq_test_cut_after < 0) {
		return 0;
	}
	if (seq_test_cut_after == 0) {
		seq_test_cut_fired = true;
		return -EINTR; /* power is off: this and every later write */
	}
	seq_test_cut_after--;
	return 0;
}
#else
static inline int power_cut(void)
{
	return 0;
}
#endif

static int kv_update(uint64_t id, const void *payload, size_t len)
{
	int rc = power_cut();

	return rc != 0 ? rc : blob_db_update(id, payload, len);
}

static int kv_delete(uint64_t id)
{
	int rc = power_cut();

	return rc != 0 ? rc : blob_db_delete(id);
}

/* Delete a blob that may already be gone: gone is the resumed case. */
static int release(uint64_t id)
{
	int rc = kv_delete(id);

	return rc == -ENOENT ? 0 : rc;
}

/* The L2 containers' shared scratch (container_scratch.h): valid only within
 * one call. The root currently being worked on, and one leaf. */
#define root_buf (container_scratch.a)
#define leaf_buf (container_scratch.b)

/* Host-order packed accessors, as in kvhash and blob_db. */
static inline uint16_t get_u16(const uint8_t *p)
{
	uint16_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static inline void put_u16(uint8_t *p, uint16_t v)
{
	memcpy(p, &v, sizeof(v));
}

static inline uint32_t get_u32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static inline void put_u32(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

static inline uint64_t get_u64(const uint8_t *p)
{
	uint64_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static inline void put_u64(uint8_t *p, uint64_t v)
{
	memcpy(p, &v, sizeof(v));
}

/* The root's header, decoded. Its children stay in root_buf. */
struct sq {
	bool dying;
	uint8_t depth;
	uint16_t leaf_slots;  /* depth 2 only */
	uint32_t cap;
	uint32_t len;
	uint32_t trim;        /* TRIM_NONE, or the first slot still to release */
	uint32_t n;           /* children in the root */
};

static inline size_t root_len(const struct sq *q)
{
	return HDR_LEN + (size_t)q->n * 8u;
}

static inline size_t leaf_len(const struct sq *q)
{
	return (size_t)q->leaf_slots * 8u;
}

static inline uint64_t child(uint32_t i)
{
	return get_u64(&root_buf[HDR_LEN + (size_t)i * 8u]);
}

static inline void set_child(uint32_t i, uint64_t id)
{
	put_u64(&root_buf[HDR_LEN + (size_t)i * 8u], id);
}

static inline uint64_t leaf_get(uint32_t s)
{
	return get_u64(&leaf_buf[(size_t)s * 8u]);
}

static inline void leaf_set(uint32_t s, uint64_t id)
{
	put_u64(&leaf_buf[(size_t)s * 8u], id);
}

static uint32_t children_for(uint8_t depth, uint32_t cap, uint16_t leaf_slots)
{
	return depth == 1 ? cap : DIV_ROUND_UP(cap, leaf_slots);
}

/* Encode @q's header into root_buf, leaving the children as they are. */
static void root_store(const struct sq *q)
{
	put_u32(&root_buf[0], q->dying ? SEQ_DYING : SEQ_MAGIC);
	root_buf[4] = SEQ_VERSION;
	root_buf[5] = q->depth;
	put_u16(&root_buf[6], q->leaf_slots);
	put_u32(&root_buf[8], q->cap);
	put_u32(&root_buf[12], q->len);
	put_u32(&root_buf[16], q->trim);
	put_u32(&root_buf[20], 0);
}

static int root_write(uint64_t root, const struct sq *q)
{
	root_store(q);
	return kv_update(root, root_buf, root_len(q));
}

/*
 * Load and validate the root into root_buf. A root this build cannot hold
 * (larger than its payload cap, or with leaves larger than its leaf buffer)
 * is -EIO, as is anything that is not a seq root.
 */
static int root_load_raw(uint64_t root, struct sq *q)
{
	size_t got = 0;
	int rc = blob_db_get(root, root_buf, sizeof(root_buf), &got);

	if (rc == -ENOMEM) {
		return -EIO;
	}
	if (rc != 0) {
		return rc;
	}
	if (got < HDR_LEN) {
		return -EIO;
	}

	uint32_t magic = get_u32(&root_buf[0]);

	if (magic != SEQ_MAGIC && magic != SEQ_DYING) {
		return -EIO;
	}
	if (root_buf[4] != SEQ_VERSION) {
		return -EIO;
	}

	q->dying = (magic == SEQ_DYING);
	q->depth = root_buf[5];
	q->leaf_slots = get_u16(&root_buf[6]);
	q->cap = get_u32(&root_buf[8]);
	q->len = get_u32(&root_buf[12]);
	q->trim = get_u32(&root_buf[16]);

	if (q->depth == 1) {
		if (q->leaf_slots != 0) {
			return -EIO;
		}
	} else if (q->depth == 2) {
		if (q->leaf_slots == 0 || q->leaf_slots > LEAF_SLOTS) {
			return -EIO;
		}
	} else {
		return -EIO;
	}
	if (q->cap == 0) {
		return -EIO;
	}
	q->n = children_for(q->depth, q->cap, q->leaf_slots);
	if (q->n > ROOT_SLOTS || got != root_len(q)) {
		return -EIO;
	}
	if (q->len > q->cap || (q->trim != TRIM_NONE && q->trim > q->cap)) {
		return -EIO;
	}
	return 0;
}

/* The data-path load: once a destroy has committed, the sequence is gone for
 * every caller (l2_containers.md §2.4). */
static int root_load(uint64_t root, struct sq *q)
{
	int rc = root_load_raw(root, q);

	if (rc != 0) {
		return rc;
	}
	return q->dying ? -ENOENT : 0;
}

/* Load leaf @lid into leaf_buf. -ENOENT means a leaf of empty slots: an id
 * reserved but never bound, or one already released. */
static int leaf_load(const struct sq *q, uint64_t lid)
{
	size_t got = 0;
	int rc = blob_db_get(lid, leaf_buf, sizeof(leaf_buf), &got);

	if (rc == -ENOMEM) {
		return -EIO;
	}
	if (rc != 0) {
		return rc;
	}
	return got == leaf_len(q) ? 0 : -EIO;
}

/* The id held by slot @i (0 for none). At depth 2 leaves leaf_buf holding its
 * leaf when one exists. */
static int slot_id(const struct sq *q, uint32_t i, uint64_t *id)
{
	if (q->depth == 1) {
		*id = child(i);
		return 0;
	}

	uint64_t lid = child(i / q->leaf_slots);
	int rc;

	*id = 0;
	if (lid == 0) {
		return 0;
	}
	rc = leaf_load(q, lid);
	if (rc == -ENOENT) {
		return 0;
	}
	if (rc != 0) {
		return rc;
	}
	*id = leaf_get(i % q->leaf_slots);
	return 0;
}

/*
 * Copy element @id out, or probe it when @out_sz is 0. -ENOENT means the slot
 * reads empty. On -ENOMEM @out_len gets the true length.
 */
static int elem_read(uint64_t id, void *out, size_t out_sz, size_t *out_len)
{
	size_t got = 0;
	int rc;

	if (out_sz == 0) {
		rc = blob_db_size(id, &got);
		if (rc != 0) {
			return rc;
		}
		if (out_len) {
			*out_len = got;
		}
		return got == 0 ? 0 : -ENOMEM;
	}

	rc = blob_db_get(id, out, out_sz, &got);
	if (rc == 0) {
		if (out_len) {
			*out_len = got;
		}
		return 0;
	}
	if (rc == -ENOMEM) {
		rc = blob_db_size(id, &got);
		if (rc != 0) {
			return rc;
		}
		if (out_len) {
			*out_len = got;
		}
		return -ENOMEM;
	}
	return rc;
}

/*
 * Finish a truncate whose release did not complete: release every id at or
 * past q->trim — elements before the slots naming them, a leaf after its
 * elements — then clear the mark with one root write. Anything past len was
 * invisible already, so nothing here changes what a reader sees; a failure
 * leaves the mark for the next mutation, and root_buf must not be reused.
 */
static int finish_trim(uint64_t root, struct sq *q)
{
	if (q->trim == TRIM_NONE) {
		return 0;
	}

	uint32_t from = q->trim;
	int first_err = 0;
	int rc;

	if (q->depth == 1) {
		for (uint32_t i = from; i < q->cap; i++) {
			uint64_t id = child(i);

			if (id == 0) {
				continue;
			}
			rc = release(id);
			if (rc != 0) {
				first_err = first_err ? first_err : rc;
				continue;
			}
			set_child(i, 0);
		}
	} else {
		uint32_t ls = q->leaf_slots;

		for (uint32_t li = from / ls; li < q->n; li++) {
			uint64_t lid = child(li);
			uint32_t base = li * ls;
			uint32_t s0 = from > base ? from - base : 0;
			bool all_released = true;
			bool dirty = false;

			if (lid == 0) {
				continue;
			}
			rc = leaf_load(q, lid);
			if (rc == -ENOENT) {
				set_child(li, 0); /* nothing on flash to name */
				continue;
			}
			if (rc != 0) {
				first_err = first_err ? first_err : rc;
				continue;
			}
			for (uint32_t s = s0; s < ls; s++) {
				uint64_t id = leaf_get(s);

				if (id == 0) {
					continue;
				}
				rc = release(id);
				if (rc != 0) {
					first_err = first_err ? first_err : rc;
					all_released = false;
					continue;
				}
				leaf_set(s, 0);
				dirty = true;
			}
			if (!all_released) {
				continue; /* the leaf still names what is left */
			}
			if (s0 == 0) {
				rc = release(lid);
				if (rc != 0) {
					first_err = first_err ? first_err : rc;
					continue;
				}
				set_child(li, 0);
			} else if (dirty) {
				rc = kv_update(lid, leaf_buf, leaf_len(q));
				if (rc != 0) {
					first_err = first_err ? first_err : rc;
				}
			}
		}
	}

	if (first_err != 0) {
		return first_err;
	}
	q->trim = TRIM_NONE;
	return root_write(root, q);
}

/*
 * Make sure slots [lo, hi), all at or past len, hold no id, before len is
 * raised over them. Normally they hold none and this only reads the leaves
 * that exist; ids found are crash residue and are released. At depth 1 the
 * cleared slots are in root_buf only, and the caller's root write stores
 * them.
 */
static int gap_clear(const struct sq *q, uint32_t lo, uint32_t hi)
{
	int rc;

	if (lo >= hi) {
		return 0;
	}
	if (q->depth == 1) {
		for (uint32_t i = lo; i < hi; i++) {
			uint64_t id = child(i);

			if (id == 0) {
				continue;
			}
			rc = release(id);
			if (rc != 0) {
				return rc;
			}
			set_child(i, 0);
		}
		return 0;
	}

	uint32_t ls = q->leaf_slots;

	for (uint32_t li = lo / ls; li <= (hi - 1) / ls; li++) {
		uint64_t lid = child(li);
		uint32_t base = li * ls;
		uint32_t s0 = MAX(lo, base) - base;
		uint32_t s1 = MIN(hi, base + ls) - base;
		bool dirty = false;

		if (lid == 0) {
			continue;
		}
		rc = leaf_load(q, lid);
		if (rc == -ENOENT) {
			continue;
		}
		if (rc != 0) {
			return rc;
		}
		for (uint32_t s = s0; s < s1; s++) {
			uint64_t id = leaf_get(s);

			if (id == 0) {
				continue;
			}
			rc = release(id);
			if (rc != 0) {
				return rc;
			}
			leaf_set(s, 0);
			dirty = true;
		}
		if (dirty) {
			rc = kv_update(lid, leaf_buf, leaf_len(q));
			if (rc != 0) {
				return rc;
			}
		}
	}
	return 0;
}

/*
 * Load the root for a mutation, check @index (when not NULL) against the
 * capacity, and finish any pending trim.
 */
static int mut_begin(uint64_t root, struct sq *q, const uint32_t *index)
{
	int rc = root_load(root, q);

	if (rc != 0) {
		return rc;
	}
	if (index != NULL && *index >= q->cap) {
		return -EINVAL;
	}
	return finish_trim(root, q);
}

/*
 * Store @data in slot @i (below the capacity). Order and commit point:
 *
 *   slot occupied (its id resolves):
 *       update the element in place                  COMMIT if i < len
 *   slot empty:
 *       reserve an id; write the arrays naming it, top-down (a new leaf is
 *       itself reserved and named by the root before it is written);
 *       bind the element                             COMMIT if i < len
 *   i >= len, either way:
 *       clear the gap [len, i) first, and finish with a root write of the
 *       new len                                      COMMIT
 *
 * Until its commit every step is invisible: an unbound id reads empty, and
 * anything at or past len is ignored.
 */
static int do_set(uint64_t root, struct sq *q, uint32_t i,
		  const void *data, size_t dlen)
{
	uint32_t old_len = q->len;
	uint64_t id = 0;
	uint64_t lid = 0;
	uint32_t li = 0;
	uint32_t s = i;
	bool leaf_live = false;
	int rc;

	if (i > old_len) {
		rc = gap_clear(q, old_len, i);
		if (rc != 0) {
			return rc;
		}
	}

	if (q->depth == 1) {
		id = child(i);
	} else {
		li = i / q->leaf_slots;
		s = i % q->leaf_slots;
		lid = child(li);
		if (lid != 0) {
			rc = leaf_load(q, lid);
			if (rc == 0) {
				leaf_live = true;
			} else if (rc != -ENOENT) {
				return rc;
			}
		}
		id = leaf_live ? leaf_get(s) : 0;
	}

	if (id != 0) {
		size_t sz;

		rc = blob_db_size(id, &sz);
		if (rc == 0) {
			rc = kv_update(id, data, dlen);
			if (rc != 0 || i < old_len) {
				return rc;
			}
			q->len = i + 1;
			return root_write(root, q);
		}
		if (rc != -ENOENT) {
			return rc;
		}
		/* Reads empty: never bind it again (L1 D3), take a fresh id. */
	}

	uint64_t nid = blob_db_alloc_id();

	if (nid == 0) {
		return -ENOSPC;
	}

	if (q->depth == 1) {
		set_child(i, nid);
		rc = root_write(root, q);
		if (rc != 0) {
			return rc;
		}
	} else {
		if (!leaf_live) {
			lid = blob_db_alloc_id();
			if (lid == 0) {
				return -ENOSPC;
			}
			set_child(li, lid);
			rc = root_write(root, q);
			if (rc != 0) {
				return rc;
			}
			memset(leaf_buf, 0, leaf_len(q));
		}
		leaf_set(s, nid);
		rc = kv_update(lid, leaf_buf, leaf_len(q));
		if (rc != 0) {
			return rc;
		}
	}

	rc = kv_update(nid, data, dlen);
	if (rc != 0 || i < old_len) {
		return rc;
	}
	q->len = i + 1;
	return root_write(root, q);
}

/* ---- seq_ops ---- */

static int seq_create(uint64_t root, const struct seq_config *cfg)
{
	uint32_t cap = (cfg != NULL && cfg->max_elems != 0) ? cfg->max_elems
							     : ROOT_SLOTS;
	struct sq q = {
		.dying = false,
		.len = 0,
		.trim = TRIM_NONE,
		.cap = cap,
	};
	int rc;

	if (cap > MAX_CAPACITY) {
		return -EINVAL; /* nothing written: validation is arithmetic */
	}
	q.depth = cap <= ROOT_SLOTS ? 1 : 2;
	q.leaf_slots = q.depth == 2 ? LEAF_SLOTS : 0;
	q.n = children_for(q.depth, cap, q.leaf_slots);

	memset(root_buf, 0, root_len(&q));
	rc = root_write(root, &q);
	if (rc == 0) {
		LOG_DBG("created seq root=%llu depth=%u capacity=%u",
			(unsigned long long)root, q.depth, cap);
	}
	return rc;
}

static int seq_stat(uint64_t root, struct seq_info *out)
{
	struct sq q;
	int rc;

	if (out == NULL) {
		return -EINVAL;
	}
	rc = root_load(root, &q);
	if (rc != 0) {
		return rc;
	}
	out->depth = q.depth;
	out->capacity = q.cap;
	out->elem_bytes_limit = ELEM_LIMIT;
	return 0;
}

static int seq_len(uint64_t root, uint32_t *out_len)
{
	struct sq q;
	int rc;

	if (out_len == NULL) {
		return -EINVAL;
	}
	rc = root_load(root, &q);
	if (rc != 0) {
		return rc;
	}
	*out_len = q.len;
	return 0;
}

static int seq_get(uint64_t root, uint32_t index,
		   void *out, size_t out_sz, size_t *out_len)
{
	struct sq q;
	uint64_t id;
	int rc;

	if (out == NULL && out_sz != 0) {
		return -EINVAL;
	}
	rc = root_load(root, &q);
	if (rc != 0) {
		return rc;
	}
	if (index >= q.cap) {
		return -EINVAL;
	}
	if (index >= q.len) {
		return -ENOENT;
	}
	rc = slot_id(&q, index, &id);
	if (rc != 0) {
		return rc;
	}
	if (id == 0) {
		return -ENOENT;
	}
	return elem_read(id, out, out_sz, out_len);
}

static int seq_set(uint64_t root, uint32_t index, const void *data, size_t len)
{
	struct sq q;
	int rc;

	if ((data == NULL && len != 0) || len > ELEM_LIMIT) {
		return -EINVAL;
	}
	rc = mut_begin(root, &q, &index);
	if (rc != 0) {
		return rc;
	}
	return do_set(root, &q, index, data, len);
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
	rc = mut_begin(root, &q, NULL);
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
 * Delete. The element's delete is the commit: from then on the slot names an
 * id that reads empty. Clearing the slot afterwards is tidying; its failure
 * leaves a slot that still reads empty, so it is logged, not returned.
 */
static int seq_del(uint64_t root, uint32_t index)
{
	struct sq q;
	uint64_t id;
	int rc;

	rc = mut_begin(root, &q, &index);
	if (rc != 0) {
		return rc;
	}
	if (index >= q.len) {
		return -ENOENT;
	}
	rc = slot_id(&q, index, &id);
	if (rc != 0) {
		return rc;
	}
	if (id == 0) {
		return -ENOENT;
	}
	rc = kv_delete(id);
	if (rc != 0) {
		return rc; /* -ENOENT: the slot was already empty */
	}

	if (q.depth == 1) {
		set_child(index, 0);
		rc = root_write(root, &q);
	} else {
		leaf_set(index % q.leaf_slots, 0);
		rc = kv_update(child(index / q.leaf_slots), leaf_buf, leaf_len(&q));
	}
	if (rc != 0) {
		LOG_WRN("root=%llu: slot %u released but not cleared: %d",
			(unsigned long long)root, index, rc);
	}
	return 0;
}

/*
 * Truncate. Growing raises len over a gap that is cleared first. Shrinking
 * commits the new len together with the trim mark in one root write, then
 * releases everything past it (finish_trim); if that is cut short, the next
 * mutation finishes it.
 */
static int seq_truncate(uint64_t root, uint32_t new_len)
{
	struct sq q;
	int rc;

	rc = mut_begin(root, &q, NULL);
	if (rc != 0) {
		return rc;
	}
	if (new_len > q.cap) {
		return -EINVAL;
	}
	if (new_len == q.len) {
		return 0;
	}
	if (new_len > q.len) {
		rc = gap_clear(&q, q.len, new_len);
		if (rc != 0) {
			return rc;
		}
		q.len = new_len;
		return root_write(root, &q);
	}

	q.len = new_len;
	q.trim = new_len;
	rc = root_write(root, &q); /* commit */
	if (rc != 0) {
		return rc;
	}
	return finish_trim(root, &q);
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

	uint32_t end = q.len;

	if (from >= end) {
		return -ENODATA;
	}

	if (q.depth == 1) {
		for (uint32_t i = from; i < end; i++) {
			uint64_t id = child(i);

			if (id == 0) {
				continue;
			}
			rc = elem_read(id, out, out_sz, out_len);
			if (rc == -ENOENT) {
				continue;
			}
			*out_index = i;
			return rc;
		}
		return -ENODATA;
	}

	uint32_t ls = q.leaf_slots;

	for (uint32_t li = from / ls; li <= (end - 1) / ls; li++) {
		uint64_t lid = child(li);
		uint32_t base = li * ls;
		uint32_t s0 = MAX(from, base) - base;
		uint32_t s1 = MIN(end, base + ls) - base;

		if (lid == 0) {
			continue;
		}
		rc = leaf_load(&q, lid);
		if (rc == -ENOENT) {
			continue;
		}
		if (rc != 0) {
			return rc;
		}
		for (uint32_t s = s0; s < s1; s++) {
			uint64_t id = leaf_get(s);

			if (id == 0) {
				continue;
			}
			rc = elem_read(id, out, out_sz, out_len);
			if (rc == -ENOENT) {
				continue;
			}
			*out_index = base + s;
			return rc;
		}
	}
	return -ENODATA;
}

/*
 * Destroy is resumable. Marking the root 'CSQD' is the commit point: after it
 * every other op answers -ENOENT, and a repeat re-enters here and carries on.
 * Every id the root reaches is released — past len too, so crash residue goes
 * with it — children before their parent, so a surviving parent always still
 * names whatever has not gone yet. The root goes last.
 */
static int seq_destroy(uint64_t root)
{
	struct sq q;
	int first_err = 0;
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

	for (uint32_t c = 0; c < q.n; c++) {
		uint64_t cid = child(c);

		if (cid == 0) {
			continue;
		}
		if (q.depth == 2) {
			bool all_released = true;

			rc = leaf_load(&q, cid);
			if (rc == -ENOENT) {
				continue;
			}
			if (rc != 0) {
				first_err = first_err ? first_err : rc;
				continue;
			}
			for (uint32_t s = 0; s < q.leaf_slots; s++) {
				uint64_t id = leaf_get(s);

				if (id == 0) {
					continue;
				}
				rc = release(id);
				if (rc != 0) {
					first_err = first_err ? first_err : rc;
					all_released = false;
				}
			}
			if (!all_released) {
				continue; /* keep the leaf: it names the rest */
			}
		}
		rc = release(cid);
		if (rc != 0) {
			first_err = first_err ? first_err : rc;
		}
	}

	if (first_err != 0) {
		return first_err; /* still dying; the caller repeats */
	}
	rc = kv_delete(root);
	if (rc == 0) {
		LOG_DBG("destroyed seq root=%llu", (unsigned long long)root);
	}
	return rc;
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
