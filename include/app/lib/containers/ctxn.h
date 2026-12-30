/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Transactions over several containers, with writes held back in RAM.
 */

#ifndef APP_LIB_CONTAINERS_CTXN_H_
#define APP_LIB_CONTAINERS_CTXN_H_

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/toolchain.h>

#include <app/lib/blob_db.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup lib_containers_ctxn Container transactions
 * @ingroup lib
 * @{
 *
 * A `ctxn` makes any number of container calls one step with respect to a
 * power cut: after it, either all of them happened or none did.
 *
 * @code{.c}
 * rc = ctxn_begin();
 * if (rc == 0) {
 *         rc = kvhash_map_ops.set(map, key, klen, val, vlen);
 *         if (rc == 0) {
 *                 rc = logring_append(&log, rec, rlen, NULL);
 *         }
 *         if (rc == 0) {
 *                 rc = ctxn_update(my_blob, &state, sizeof(state));
 *         }
 *         rc = ctxn_end(rc);
 * }
 * @endcode
 *
 * It is a `blob_db` transaction (@ref blob_db_txn) in which **writes wait in RAM
 * until the commit**, so a blob updated ten times inside one is written once.
 * `CONFIG_BLOB_CONTAINERS_TXN_BUF_SIZE` bounds the RAM; when it is full, the
 * blob updated longest ago is written early, as part of the same transaction, so
 * a larger group costs flash, never correctness. A group whose only write is one
 * update that still waits at the commit is committed by that update and needs no
 * transaction record.
 *
 * Rules, on top of those of @ref blob_db_txn :
 *
 * - **Blobs.** Once a ctxn has written a blob, or read it with `ctxn_load()`,
 *   every access to that blob goes through `ctxn_*()` until the ctxn ends. The
 *   containers that support ctxn do that (kvhash, logring). `blob_db_exists()`,
 *   `blob_db_size()`, `blob_db_iterate()` and `blob_db_count()` show what the
 *   flash holds, without the writes that wait. An application's own blob may
 *   instead use `blob_db_update()` and `blob_db_get()` throughout: such writes
 *   are part of the transaction too, but do not wait.
 * - **Errors come late.** A write that waits can fail at the commit, or in a
 *   later call that needs its room. From then on every write and the commit
 *   return that error, and the group is undone.
 * - **`-ENOSPC`** can come in a group where the same calls would succeed one by
 *   one: old and new versions need room side by side, and a log cannot make
 *   room by dropping old records. Repeating the group helps only if new ids
 *   land where there is room. Else make the calls without a group, where they
 *   are not one step any more, and where each can still get `-ENOSPC`.
 * - **Results hold after the commit.** What a call inside returned (a record
 *   id, a count) is final only once the commit has returned 0. An undo takes
 *   back flash, and open logs follow it; the application's own RAM is the
 *   application's to restore.
 * - **Lock order.** The lock that serializes a container is taken before
 *   `ctxn_begin()`, not inside.
 * - **Size.** Everybody else waits while a group is open, and undoing one that
 *   wrote rewrites every bucket it wrote to. Keep groups to one request.
 *
 * Inside a transaction begun with `blob_db_txn_begin()` alone the containers
 * work too, but nothing waits.
 *
 * Outside a ctxn, and in a build without `CONFIG_BLOB_CONTAINERS_TXN`,
 * `ctxn_update()` and the others are the `blob_db` calls they are named after.
 */

#if defined(CONFIG_BLOB_CONTAINERS_TXN) || defined(__DOXYGEN__)

/**
 * @brief Begin a transaction, or join the one this thread has open.
 *
 * Holds the `blob_db` lock until the matching end. Writes nothing.
 *
 * @return 0, or an error of `blob_db_txn_begin()`: `-ENOTSUP` when the store
 *         was formatted without transactions
 */
int ctxn_begin(void);

/**
 * @brief End a level, keeping its writes. The outermost one commits.
 *
 * @retval 0          committed, or the inner level ended
 * @retval -EINVAL    this thread has no transaction open
 * @retval -ECANCELED not committed: an inner level was aborted, or a call that
 *                    replaced or removed a payload of several slots
 *                    (`CONFIG_BLOB_DB_LARGE_PAYLOADS`) stopped half way, for
 *                    want of room for example. Everything has been undone
 * @retval other      from `blob_db_txn_commit_update()`, or from the
 *                    `blob_db_update()` of a write that had waited, now or in
 *                    an earlier call. Everything has been undone, except as
 *                    `blob_db_txn_commit_update()` describes for `-EIO`
 */
int ctxn_commit(void);

/**
 * @brief End a level, undoing the whole transaction when its outermost level
 *        ends.
 *
 * @return as `blob_db_txn_abort()`
 */
int ctxn_abort(void);

/**
 * @brief Commit if @p rc is 0, abort otherwise.
 *
 * @return @p rc if it is an error, else what `ctxn_commit()` returned
 */
static inline int ctxn_end(int rc)
{
	if (rc == 0) {
		return ctxn_commit();
	}
	(void)ctxn_abort();
	return rc;
}

/** @brief Whether this thread has a transaction open. */
bool ctxn_active(void);

/** @brief `blob_db_update()`, held back until the commit. */
int ctxn_update(uint64_t id, const void *payload, size_t len);

/** @brief `blob_db_delete()`. Not held back. */
int ctxn_delete(uint64_t id);

/** @brief `blob_db_get()`, seeing what the transaction holds back. */
int ctxn_get(uint64_t id, void *out, size_t out_sz, size_t *out_len);

/**
 * @brief `ctxn_get()` of a blob that is likely to be read or written again
 *        before the commit.
 *
 * With `CONFIG_BLOB_CONTAINERS_TXN_CACHE`, a copy stays in the buffer while
 * there is room.
 */
int ctxn_load(uint64_t id, void *out, size_t out_sz, size_t *out_len);

/** @brief `blob_db_read()`, seeing what the transaction holds back. */
int ctxn_read(uint64_t id, size_t offset, void *out, size_t len,
	      size_t *out_read);

/** @brief What the buffer did, since boot. Knows of `ctxn_*()` calls only. */
struct ctxn_stats {
	uint32_t commits;  /**< outermost commits asked for with writes to make */
	uint32_t single;   /**< of these, with one update in all */
	uint32_t held;     /**< updates taken into the buffer */
	uint32_t merged;   /**< of these, on top of one not yet written */
	uint32_t same;     /**< of these, equal to what the flash holds */
	uint32_t early;    /**< blobs written before the commit, for room */
	uint32_t hits;     /**< reads answered from the buffer */
	uint32_t peak;     /**< most bytes of the buffer in use */
};

/** @brief Read the counters. */
void ctxn_stats_get(struct ctxn_stats *out);

#else /* !CONFIG_BLOB_CONTAINERS_TXN */

static inline int ctxn_begin(void)
{
	return -ENOTSUP;
}

static inline int ctxn_commit(void)
{
	return -EINVAL;
}

static inline int ctxn_abort(void)
{
	return -EINVAL;
}

static inline int ctxn_end(int rc)
{
	return rc != 0 ? rc : -EINVAL;
}

static inline bool ctxn_active(void)
{
	return false;
}

static inline int ctxn_update(uint64_t id, const void *payload, size_t len)
{
	return blob_db_update(id, payload, len);
}

static inline int ctxn_delete(uint64_t id)
{
	return blob_db_delete(id);
}

static inline int ctxn_get(uint64_t id, void *out, size_t out_sz,
			   size_t *out_len)
{
	return blob_db_get(id, out, out_sz, out_len);
}

static inline int ctxn_load(uint64_t id, void *out, size_t out_sz,
			    size_t *out_len)
{
	return blob_db_get(id, out, out_sz, out_len);
}

static inline int ctxn_read(uint64_t id, size_t offset, void *out, size_t len,
			    size_t *out_read)
{
	return blob_db_read(id, offset, out, len, out_read);
}
#endif /* CONFIG_BLOB_CONTAINERS_TXN */

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* APP_LIB_CONTAINERS_CTXN_H_ */
