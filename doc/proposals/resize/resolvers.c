/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: Apache-2.0
 *
 * NOT project code. The id -> bucket resolvers compared in
 * doc/proposals/2026-12-20-volume-resize.md, written as they would sit in
 * blob_db.c, so their Cortex-M code size can be measured:
 *
 *   sh doc/proposals/resize/measure.sh
 *
 * Only the arithmetic is here. The redirect resolver's header read is the
 * read a lookup already makes; what it adds is the table lookup below.
 */

#include <stdint.h>
#include <string.h>

struct geo {
	uint16_t n;        /* buckets now */
	uint16_t n0;       /* buckets at format: the base */
};

/* Today: blob_db.c id_to_bucket(). */
uint16_t map_mod(const struct geo *g, uint64_t id)
{
	return (uint16_t)(id % g->n);
}

/* Linear hashing over base n0. */
uint16_t map_linear(const struct geo *g, uint64_t id)
{
	uint32_t m = g->n0;

	while (2u * m <= g->n) {
		m *= 2u;
	}

	const uint32_t b = (uint32_t)(id % (2u * m));

	return (uint16_t)(b < g->n ? b : id % m);
}

static uint64_t mix64(uint64_t x)
{
	x += 0x9E3779B97F4A7C15ull;
	x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
	x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
	return x ^ (x >> 31);
}

/* Jump consistent hash, integer form. */
static int32_t jump(uint64_t key, int32_t n)
{
	int64_t b = -1, j = 0;

	while (j < n) {
		b = j;
		key = key * 2862933555777941757ull + 1;
		j = (int64_t)(((uint64_t)(b + 1) << 31) / ((key >> 33) + 1));
	}
	return (int32_t)b;
}

uint16_t map_jump(const struct geo *g, uint64_t id)
{
	return (uint16_t)jump(mix64(id), g->n);
}

uint16_t map_anchored(const struct geo *g, uint64_t id)
{
	const uint16_t b0 = (uint16_t)(id % g->n0);

	if (g->n == g->n0) {
		return b0;
	}

	const int32_t j = jump(mix64(id), g->n);

	return j < g->n0 ? b0 : (uint16_t)j;
}

/* Sub-bucket redirect: the home and sub-bucket come from one division;
 * where the sub-bucket lives comes from the home's header, which the walk
 * reads anyway. 0xffff = at home. q is a power of two. */
#define Q 16u
struct home_hdr {
	uint16_t host[Q];
};

uint16_t map_redirect(const struct geo *g, uint64_t id,
		      const struct home_hdr *home, uint16_t *home_bid)
{
	const uint64_t row = id / g->n0;
	const uint16_t h = (uint16_t)(id - row * g->n0);
	const uint16_t loc = home->host[row & (Q - 1u)];

	*home_bid = h;
	return loc == 0xffffu ? h : loc;
}

/* The same resolver as it would sit in blob_db.c on a store that may or may
 * not carry the feature: gated on the store's incompat bit 3 and on the
 * home header's magic (compared with memcmp, as BUCKET_MAGIC is today).
 * hdr is the home's first 16 + 2Q bytes, read in one go; the table is
 * little-endian u16 after the 16 B header. */
#define INCOMPAT_REDIRECT (1u << 3)
static const uint8_t BDBR_MAGIC[4] = { 'B', 'D', 'B', 'R' };

struct store_state {
	uint32_t incompat;
	uint16_t n0;
};

uint16_t map_redirect_gated(const struct store_state *st, uint64_t id,
			    const uint8_t *hdr, uint16_t *home_bid)
{
	const uint64_t row = id / st->n0;
	const uint16_t h = (uint16_t)(id - row * st->n0);

	*home_bid = h;
	if ((st->incompat & INCOMPAT_REDIRECT) == 0u ||
	    memcmp(hdr, BDBR_MAGIC, 4) != 0) {
		return h;
	}

	const uint8_t *p = hdr + 16u + 2u * (uint32_t)(row & (Q - 1u));
	const uint16_t loc = (uint16_t)(p[0] | ((uint16_t)p[1] << 8));

	return loc == 0xffffu ? h : loc;
}
