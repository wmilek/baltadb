/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: Apache-2.0
 *
 * Helpers shared by the L2 containers for the blobs they own ("parts": a
 * spilled kvhash key or value, a seq element, a bucket, a leaf). Private to
 * lib/containers.
 *
 * Everything a container writes goes through cpart_update/cpart_delete, so a
 * test can cut power between any two writes (CONFIG_BLOB_CONTAINERS_TEST_HOOKS).
 * In a production build both are the blob_db call itself, inlined: no code.
 */

#ifndef APP_LIB_CONTAINERS_PART_H_
#define APP_LIB_CONTAINERS_PART_H_

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <app/lib/blob_db.h>

#if defined(CONFIG_BLOB_CONTAINERS_TEST_HOOKS)
/* One counter for every container: cut power after this many writes (-1:
 * never). When it reaches 0 that write and every later one fail with -EINTR
 * and do nothing; container_test_cut_fired records it. Declared for tests in
 * the containers' public headers (kvhash.h, seq.h). */
extern int container_test_cut_after;
extern bool container_test_cut_fired;

int cpart_update(uint64_t id, const void *payload, size_t len);
int cpart_delete(uint64_t id);
#else
static inline int cpart_update(uint64_t id, const void *payload, size_t len)
{
	return blob_db_update(id, payload, len);
}

static inline int cpart_delete(uint64_t id)
{
	return blob_db_delete(id);
}
#endif

/* Delete a part that may already be gone: -ENOENT, the resumed case, is 0. */
int cpart_release(uint64_t id);

/*
 * Copy part @id out whole, or probe it when @out_sz is 0 (0 for an empty
 * part, else -ENOMEM). -ENOENT means no such blob: the caller decides whether
 * that is "empty" (seq) or damage. On 0 and on -ENOMEM, *out_len (when not
 * NULL) gets the part's length.
 */
int cpart_read(uint64_t id, void *out, size_t out_sz, size_t *out_len);

/* Host-order packed accessors: the store is read back on the CPU that wrote
 * it, as in blob_db. __builtin_memcpy, because -ffreestanding would otherwise
 * make each one an out-of-line memcpy call. */
static inline uint16_t get_u16(const uint8_t *p)
{
	uint16_t v;

	__builtin_memcpy(&v, p, sizeof(v));
	return v;
}

static inline void put_u16(uint8_t *p, uint16_t v)
{
	__builtin_memcpy(p, &v, sizeof(v));
}

static inline uint32_t get_u32(const uint8_t *p)
{
	uint32_t v;

	__builtin_memcpy(&v, p, sizeof(v));
	return v;
}

static inline void put_u32(uint8_t *p, uint32_t v)
{
	__builtin_memcpy(p, &v, sizeof(v));
}

static inline uint64_t get_u64(const uint8_t *p)
{
	uint64_t v;

	__builtin_memcpy(&v, p, sizeof(v));
	return v;
}

static inline void put_u64(uint8_t *p, uint64_t v)
{
	__builtin_memcpy(p, &v, sizeof(v));
}

#endif /* APP_LIB_CONTAINERS_PART_H_ */
