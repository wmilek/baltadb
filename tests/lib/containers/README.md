# L2 containers — test suite

Two ztest suites in `src/main.c`, plus the `logring/` and `seq/` subdir
suites.

## `map_contract`

Written against the **shape** (`include/app/lib/containers/shape_map.h`), not
against a container. Every test loops over the `providers[]` table, so adding
kvlist or kvtree is one row plus one Kconfig line in `prj.conf` — the existing
tests then cover it unchanged. That portability is what the `map_ops` vtable
buys, so it is worth exercising.

The suite is two-tier:

- **Tier 1** asserts behaviour `shape_map.h` documents. A failure is a
  provider bug.
- **Tier 2** is marked `UNSPECIFIED-n` in the source. The shape does not
  document these yet, so the tests pin what kvhash does today and a second
  provider cannot silently disagree. Each marker names the open question. When
  the shape is amended, the marker goes.

Note that this suite builds **without kvdb or rootreg** — L2 is tested with no
L3 consumer present, which is the point of having a shape header.

## `kvhash_layout`

Provider-specific: things that follow from kvhash's directory-of-buckets
layout (capacity clamping, bucket overflow, foreign-root rejection). These
must **not** be promoted into the contract.

Two tests here are deliberately pinning known defects rather than desired
behaviour, and both say so in a comment:

- `test_wrong_type_root_is_refused` expects `-EIO`, while
  `doc/layers/l2_containers.md` §2.3 specifies `-EINVAL` for a wrong-type
  root. One of the two has to move.
- `test_create_on_populated_root_orphans_its_buckets` asserts the leak that
  `create()` on an already-built root causes. It flips when `create()` learns
  `-EEXIST`. Its opposite number is `map_contract`'s
  `test_destroy_releases_every_blob_it_owned` — the same `blob_db_count()`
  measurement, with the opposite expectation.

## `kvhash_spill` (`src/spill.c`)

kvhash's spilling of large keys and values into blobs of their own
(`doc/proposals/2026-10-09-kvhash-spill.md`). The requirement it pins: the
inline thresholds are a write policy, not a format. Entries written under one
threshold must read, walk and count identically under any other, and move only
when their key is next set. Placement is read off `blob_db_count()`. Fingerprint
collisions are forced with `CONFIG_BLOB_CONTAINER_KVHASH_TEST_HOOKS` (set in
`prj.conf`).

## `kvhash_spill_crash` (`src/spill_crash.c`)

Power loss inside a spilled set or delete. `kvhash_test_cut_after` (same test
hooks) makes kvhash's N-th flash write and every one after it do nothing, as if
power had gone; blob_db writes are atomic, so sweeping N from 0 until the
operation completes uncut reaches every state a power cut can leave. Eight
scenarios: insert into a fresh or an existing bucket, a same-length and a
new-length rewrite of a spilled value, inline-to-spilled and spilled-to-inline
rewrites, and delete with and without neighbours. After each cut and a remount,
the key must be wholly old or wholly new, progress must be monotonic,
neighbours intact, count must equal a full walk, a retry must succeed, and
destroy must leave no more unreferenced blobs than the scenario allows (none
without a cut).

## `logring/`

A separate suite under `logring/` for the per-entry log container, which has
its own append/scan API rather than the Map shape: append/drain order and
increasing ids, pre-reservation, tail rebuild and exact counts across
unmount/mount, soft-budget eviction and evicted-position detection, cursor
resume via a portable moniker, a per-log epoch rejecting stale/foreign
monikers, zero-length/binary records, reset and destroy.

## `seq/`

The sparse indexed array (`doc/impl/l2_seq.md`), in its own build because it
needs `CONFIG_BLOB_CONTAINER_SEQ_TEST_HOOKS`. Three scenarios: the 256 B default
payload on UBI, large payloads on `flash_area` (2016 B payloads, elements
larger than one slot), and inline storage off
(`CONFIG_BLOB_CONTAINER_SEQ_INLINE_MAX=0`).

- **`seq`** (`src/main.c`) — the `shape_seq.h` contract at depth 1 and depth
  2: capacity picking the depth and `-EINVAL` past two levels, sparse
  set/get in any order, empty slot vs empty element, the `-ENOMEM` probe,
  `len` across set/del/truncate, `append` to `-EFBIG`, `next` with and without
  buffers and across mutation, small elements kept in their slot and large
  ones in a blob (sticky once spilled), damaged roots (an inline length over
  7, a wrapped capacity) answering `-EIO`, remount, and `destroy` returning
  `blob_db_count()` to its baseline.
- **`seq_crash`** (`src/crash.c`) — `seq_test_cut_after` (the power-cut
  counter all containers share) cuts power after N of seq's writes, swept
  from 0 until the operation completes uncut, over 32 mutations at both
  depths: every inline/spilled transition, holes, appends (one opening a
  leaf), set past `len`, del of both kinds, truncate shrink/to-0/grow. After
  each cut a follow-up `set` (small, and large over a small slot) is swept the
  same way, and a repeat `truncate` and destroy are swept on their own. After
  each cut and a remount the sequence must be wholly old or wholly new,
  progress monotonic, a retry must succeed, and destroy must leave exactly
  the blobs there were before the sequence was created.

## Running

```sh
west twister -T key_value_db/tests/lib/containers -p native_sim --inline-logs
```
