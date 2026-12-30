/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: Apache-2.0
 *
 * ctxn -- a blob_db transaction with a write-back buffer in front of it, for
 * groups of container calls. See <app/lib/containers/ctxn.h> for the contract
 * and doc/impl/l2_ctxn.md for the reasons.
 *
 * The buffer is a packed run of items, each a blob's whole payload, in the
 * order they were last written or loaded. An item is dirty (newer than the
 * flash) or clean (a copy of it). Room is made by dropping the oldest clean
 * item, else by writing the oldest dirty one as a slot of the open blob_db
 * transaction; the commit writes the dirty ones that are left.
 *
 * All state is guarded by blob_db's lock: it changes only between a begin that
 * succeeded and the matching end, and the lock is held throughout. Another
 * thread looks at `owner` alone, and that never holds its own id.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <app/lib/blob_db.h>
#include <app/lib/containers/ctxn.h>

LOG_MODULE_REGISTER(ctxn, CONFIG_BLOB_CONTAINERS_TXN_LOG_LEVEL);

#define BUF_SIZE CONFIG_BLOB_CONTAINERS_TXN_BUF_SIZE

struct item {
	uint64_t id;
	uint32_t len;
	uint32_t dirty;
	uint8_t data[];     /* padded to a multiple of 8 */
};
BUILD_ASSERT(sizeof(struct item) == 16, "items keep their payloads aligned");

static struct {
	k_tid_t owner;      /* NULL between transactions */
	uint16_t depth;
	int doomed;         /* why it can only be undone, or 0 */
	bool direct;        /* something was written past the buffer */
	size_t used;
	uint8_t __aligned(8) buf[MAX(BUF_SIZE, 8)];
} cx;

static struct ctxn_stats stats;

static inline bool inside(void)
{
	return cx.owner == k_current_get();
}

/* ---- the buffer --------------------------------------------------------- */

static inline struct item *item_at(size_t off)
{
	return (struct item *)&cx.buf[off];
}

static inline size_t item_size(size_t len)
{
	return sizeof(struct item) + ROUND_UP(len, 8);
}

static struct item *item_find(uint64_t id)
{
	for (size_t off = 0; off < cx.used;) {
		struct item *it = item_at(off);

		if (it->id == id) {
			return it;
		}
		off += item_size(it->len);
	}
	return NULL;
}

static void item_drop(struct item *it)
{
	uint8_t *p = (uint8_t *)it;
	const size_t sz = item_size(it->len);

	memmove(p, p + sz, &cx.buf[cx.used] - (p + sz));
	cx.used -= sz;
}

static void item_add(uint64_t id, const void *payload, size_t len, bool dirty)
{
	struct item *it = item_at(cx.used);

	it->id = id;
	it->len = (uint32_t)len;
	it->dirty = dirty;
	if (len > 0) {
		memcpy(it->data, payload, len);
	}
	cx.used += item_size(len);
	stats.peak = MAX(stats.peak, (uint32_t)cx.used);
}

/* The oldest item that is dirty, or that is clean. */
static struct item *item_oldest(bool dirty)
{
	for (size_t off = 0; off < cx.used;) {
		struct item *it = item_at(off);

		if ((it->dirty != 0) == dirty) {
			return it;
		}
		off += item_size(it->len);
	}
	return NULL;
}

/* Make room for @p sz bytes. Without @p write, only by dropping copies. */
static int make_room(size_t sz, bool write)
{
	while (cx.used + sz > BUF_SIZE) {
		struct item *it = item_oldest(false);

		if (it == NULL) {
			it = write ? item_oldest(true) : NULL;
			if (it == NULL) {
				return -ENOMEM;
			}

			int rc = blob_db_update(it->id, it->data, it->len);

			if (rc != 0) {
				/* The caller of this blob's update was told
				 * that it is in. Whoever asks from here on gets
				 * the reason. */
				LOG_WRN("early write of blob %llu failed: %d",
					(unsigned long long)it->id, rc);
				cx.doomed = rc;
				return rc;
			}
			cx.direct = true;
			stats.early++;
		}
		item_drop(it);
	}
	return 0;
}

/* ---- begin and end ------------------------------------------------------ */

/* Close the state. The blob_db call that gives up the lock comes after it, so
 * the next owner finds it closed; the bytes in the buffer stay until then. */
static void leave(void)
{
	cx.used = 0;
	cx.depth = 0;
	cx.owner = NULL;
}

int ctxn_begin(void)
{
	int rc = blob_db_txn_begin();

	if (rc != 0) {
		return rc;
	}
	/* The lock is held from here on: nobody else is inside. */
	if (cx.depth == 0) {
		cx.owner = k_current_get();
		cx.doomed = 0;
		cx.direct = false;
	}
	cx.depth++;
	return 0;
}

int ctxn_abort(void)
{
	if (!inside()) {
		return -EINVAL;
	}
	if (cx.depth > 1) {
		cx.depth--;
		if (cx.doomed == 0) {
			cx.doomed = -ECANCELED;
		}
	} else {
		leave();
	}
	return blob_db_txn_abort();
}

int ctxn_commit(void)
{
	if (!inside()) {
		return -EINVAL;
	}
	if (cx.depth > 1) {
		const int doomed = cx.doomed;

		cx.depth--;

		const int rc = blob_db_txn_commit();

		return doomed != 0 ? doomed : rc;
	}
	if (cx.doomed != 0) {
		const int doomed = cx.doomed;
		const int rc = ctxn_abort();

		return rc != 0 ? rc : doomed;
	}

	/* Write the dirty blobs, except the last: that one goes with the
	 * commit, and if it is the only write there is no transaction. */
	const struct item *last = NULL;

	for (size_t off = 0; off < cx.used;) {
		const struct item *it = item_at(off);

		off += item_size(it->len);
		if (!it->dirty) {
			continue;
		}
		if (last != NULL) {
			const int rc = blob_db_update(last->id, last->data,
						      last->len);

			if (rc != 0) {
				(void)ctxn_abort();
				return rc;
			}
			cx.direct = true;
		}
		last = it;
	}
	if (last != NULL || cx.direct) {
		stats.commits++;
		stats.single += (last != NULL && !cx.direct);
	}

	leave();
	return last != NULL ? blob_db_txn_commit_update(last->id, last->data,
							last->len)
			    : blob_db_txn_commit();
}

bool ctxn_active(void)
{
	return inside();
}

/* ---- blobs -------------------------------------------------------------- */

int ctxn_update(uint64_t id, const void *payload, size_t len)
{
	if (!inside()) {
		return blob_db_update(id, payload, len);
	}
	if (cx.doomed != 0) {
		return cx.doomed;
	}
	if (id == 0 || (len > 0 && payload == NULL)) {
		return -EINVAL;
	}

	struct item *it = item_find(id);

	if (BUF_SIZE == 0 || len > CONFIG_BLOB_DB_MAX_PAYLOAD_LEN ||
	    item_size(len) > BUF_SIZE) {
		const int rc = blob_db_update(id, payload, len);

		if (rc == 0) {
			cx.direct = true;
			if (it != NULL) {
				item_drop(it);
			}
		}
		return rc;
	}

	stats.held++;

	bool dirty = true;

	if (it != NULL) {
		if (it->dirty) {
			stats.merged++;
		} else if (it->len == len &&
			   (len == 0 || memcmp(it->data, payload, len) == 0)) {
			stats.same++;
			dirty = false;
		}
		item_drop(it);
	}

	const int rc = make_room(item_size(len), true);

	if (rc != 0) {
		return rc;
	}
	item_add(id, payload, len, dirty);
	return 0;
}

int ctxn_delete(uint64_t id)
{
	if (!inside()) {
		return blob_db_delete(id);
	}
	if (cx.doomed != 0) {
		return cx.doomed;
	}

	struct item *it = item_find(id);
	int rc = blob_db_delete(id);

	if (rc == 0) {
		cx.direct = true;
	} else if (rc == -ENOENT && it != NULL && it->dirty) {
		rc = 0;   /* it was never written */
	}
	if (rc == 0 && it != NULL) {
		item_drop(it);
	}
	return rc;
}

static int item_get(const struct item *it, void *out, size_t out_sz,
		    size_t *out_len)
{
	stats.hits++;
	if (out_sz > 0 && out == NULL) {
		return -EINVAL;
	}
	if (out_sz < it->len) {
		return -ENOMEM;
	}
	if (it->len > 0) {
		memcpy(out, it->data, it->len);
	}
	if (out_len != NULL) {
		*out_len = it->len;
	}
	return 0;
}

int ctxn_get(uint64_t id, void *out, size_t out_sz, size_t *out_len)
{
	const struct item *it = inside() ? item_find(id) : NULL;

	return it != NULL ? item_get(it, out, out_sz, out_len)
			  : blob_db_get(id, out, out_sz, out_len);
}

int ctxn_load(uint64_t id, void *out, size_t out_sz, size_t *out_len)
{
	if (!inside()) {
		return blob_db_get(id, out, out_sz, out_len);
	}

	const struct item *it = item_find(id);

	if (it != NULL) {
		return item_get(it, out, out_sz, out_len);
	}

	size_t got = 0;
	const int rc = blob_db_get(id, out, out_sz, &got);

	if (rc == 0) {
		if (BUF_SIZE > 0 && IS_ENABLED(CONFIG_BLOB_CONTAINERS_TXN_CACHE) &&
		    item_size(got) <= BUF_SIZE &&
		    make_room(item_size(got), false) == 0) {
			item_add(id, out, got, false);
		}
		if (out_len != NULL) {
			*out_len = got;
		}
	}
	return rc;
}

int ctxn_read(uint64_t id, size_t offset, void *out, size_t len,
	      size_t *out_read)
{
	const struct item *it = inside() ? item_find(id) : NULL;

	if (it == NULL) {
		return blob_db_read(id, offset, out, len, out_read);
	}
	stats.hits++;
	if (len > 0 && out == NULL) {
		return -EINVAL;
	}

	const size_t n = offset < it->len ? MIN(len, it->len - offset) : 0;

	if (n > 0) {
		memcpy(out, &it->data[offset], n);
	}
	if (out_read != NULL) {
		*out_read = n;
	}
	return 0;
}

void ctxn_stats_get(struct ctxn_stats *out)
{
	*out = stats;
}
