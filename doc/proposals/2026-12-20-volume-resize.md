# Design change proposal — a store that grows and shrinks with its UBI volume

Status: **proposal** — exploration, nothing implemented · 2026-12-20
· Target: `doc/impl/l1_bucketlog.md`, `lib/blob_db/blob_db.c`,
  `lib/blob_db/blob_db_slot_index.c`, `lib/blob_db/blob_db_store_ubi.c`,
  `doc/layers/l0_flash.md`, `doc/layers/l1_blob_db.md`
· Evidence: `doc/proposals/resize/` — bucket-fill simulation
  (`sim_resize.py`, `RESULTS.md`), crash model (`crash_model.py`,
  `CRASH_RESULTS.md`), resolver code sizes (`measure.sh`)
· Governed by `doc/principles.md`

**The ask.** zephyr-ubi resizes a volume at run time
(`ubi_volume_resize()`). BaltaDB should be able to use that: a store that
starts small and grows, or gives blocks back to another volume. The
`blob_db` design has to change for it. Explore the possibilities, including
keeping more than one `blob_db` implementation, one of them resizable, if
that makes a difference in performance or code size; and weigh alternative
implementations.

**Short answer.**

- **Keep one `blob_db`.** Add resize as an opt-in format feature, with its
  code in its own source file behind Kconfig, as the slot index is today.
  A second implementation would read flash the same way, so it would be
  no faster. It would also be no smaller: the resize code is the same
  4–7 KB (an estimate) either way, beside an 8.9 KB core. It would double
  the crash-critical code and its 24-scenario test matrix (§6).
- **The placement rule is sub-bucket redirect** (§4, §7). An id's home is
  still `id % n0`, where n0 is the bucket count at format, so a store that
  is never resized stays byte for byte today's.
  - Each home's ids are dealt into q = 16 sub-buckets.
  - When a sub-bucket lives in another LEB, the home's own bucket header
    says where, in a 32 B table. Every lookup reads that header anyway.
  - **Grow** appends empty LEBs and moves whole sub-buckets onto them.
  - **Shrink** moves sub-buckets off the last LEBs and hands the LEBs back.
  - **Lookup cost:** +8 µs for an id at home, on a store with the
    feature. A moved id costs one more 16 B header read, +5 % on
    persondb's 1.56 ms get. No RAM per bucket.
- **The textbook hashing rules fail here, because a blob_db bucket has no
  overflow:** the store is full when its fullest bucket is (§3).
  - Rehash moves 88–98 % of the data and overfills most LEBs on the way.
  - Linear hashing and anchored jump leave the old buckets full until the
    store has doubled.
  - Jump hash costs 30 % of capacity before any resize.
- **Measured** (4 KB blocks, mixed payload sizes). Redirect uses two
  policies: a two-pass rebalance at resize ("stream"), and a move of one
  sub-bucket when a write finds its LEB full ("move-on-full"). Together
  they hold 1.10, 1.23, 1.48 and 1.95× the data after growing a full
  store by 10, 25, 50 and 100 % (the ideal is 1.10–2.00×). The store
  stays 80–82 % full after each of those grows. Grown on demand from a
  quarter of the device, it ends 80 % full against 38–48 % for every
  other rule (§5).
- **A finding that matters more than resize.** With mixed payload sizes,
  today's store is already full at **44 %** of its capacity on 4 KB blocks
  and **76 %** on 64 KB blocks, because `id % n` balances counts, not
  bytes.
  - Move-on-full alone, with no resize, raises that to **82 % / 98 %**.
    The extra writes are 0.45× / 1.66× the data stored (§5.3).
  - It is the same machinery, and it works on flash_area too.
- **Costs:**
  - an estimated 4–7 KB of code, not measured;
  - no persistent RAM;
  - write amplification from moves, since every move rewrites its home LEB;
  - a one-way format bit: a store once redirected is refused by builds
    without the feature, and the way back is export, format and import;
  - about 20 sites that must all learn the new header (§7.3). One missed
    site formats a home and loses its data. A test-only "pre-redirected"
    format mode is proposed to run the existing suite over every site
    (§10).
- **Needed whatever the L1 rule (§11, phase 0):** today the volume takes the
  whole UBI device, and the L0 contract forbids `n_pebs` from changing
  (§1). Phase 0 adds an initial volume size, amends the contract and
  writes the feature-upgrade call.

---

## 1. Why a resized volume is refused today

Three things pin the store to its block count.

| | where | effect |
|---|---|---|
| A blob's bucket is `id % n_buckets` | `blob_db.c:1275` (`id_to_bucket()`), and a copy in `blob_db_slot_index.c:76` | change the count and almost every id resolves to another bucket |
| The count is part of the format | master header `n_buckets`, checked at mount, `blob_db.c:389` | a volume of another size is refused: `-ENOTSUP`, "another geometry", nothing written |
| The volume takes the whole device | `open_volume()`, `blob_db_store_ubi.c:286`: free LEBs less `BLOB_DB_UBI_SPARE_LEBS` | there is nothing left to give another volume, and nothing to grow into; the 4 spare LEBs are blob_db's own free pool for replaces and relocation |

The L0 contract states the rule outright: the same store reports the same
`n_pebs` on every boot, because "L1 places blobs by block count, so a store
that reports a different `n_pebs` on a later boot is a different store"
(`doc/layers/l0_flash.md` §2).

So today a volume resized behind blob_db's back is refused, not damaged
(P9 holds). A shrink, which needs the last LEBs unmapped first, would
destroy the buckets there. Resizing needs three changes:

- a placement rule that survives a change of count;
- a migration that moves what the new rule moves;
- a format that records the count the store is actually using.

The UBI backend itself needs little: `open_volume()` already reads the
volume's LEB count on every open (`ubi_volume_get_info()`), so after a
resize it reports the new count.

## 2. What UBI offers

From `include/ubi/ubi.h`, `library/ubi_volume.c` and `docs/operations.md` of
zephyr-ubi v0.1.3:

- **Grow** appends unmapped LEBs at the end of the volume, taken from the
  device's free LEBs. They cost no physical block until written. They read
  as erased even if the volume once had LEBs there: growing purges stale
  copies of those LEB numbers before the volume table commits
  (`ubi_volume.c:487–494`).
- **Shrink** removes LEBs from the end, and they must be unmapped or erased
  first (`-EBUSY` otherwise).
- **Atomic.** "volume create, resize or remove: the old layout or the new"
  across a power cut. At attach, blocks that name a LEB beyond the volume
  are orphans and are reclaimed.
- **Reservation, not overcommit.** A volume reserves its LEB count out of the
  device's free LEBs whether or not the LEBs are mapped. A volume created at
  the maximum it might ever need therefore takes that space from every other
  volume: thin provisioning has to be done by resizing, not by a large
  sparse volume.
- **Unmap is not durable; erase is.** An unmapped LEB that a reclaim has
  not yet erased comes back with its old contents at the next attach.
  `ubi_leb_erase()` erases the block and every old copy left by
  `ubi_leb_change()`, and "the next attach does not bring them back".

blob_db's layout already suits growth at the end: the two masters and the
scratch block are LEBs 0–2, and buckets follow from LEB 3, so new LEBs are
new buckets and nothing fixed has to move.

## 3. What decides the design

### 3.1 `id % n` is perfectly balanced in count, and blob_db depends on it

`alloc_id()` hands out ids in sequence, so `id % n` deals consecutive ids to
consecutive buckets: in any run of ids, every bucket gets the same count, to
within one. The design relies on it — "round-robin allocation keeps fill
uniform, so buckets fill together" (`l1_bucketlog.md` §10).

It matters because **a bucket is one LEB of fixed capacity with no
overflow**: an update is refused (`-ENOSPC`) when *its* bucket cannot take
the slot, however empty the others are. The usable capacity of the store is
set by its fullest bucket. Any placement that spreads ids pseudo-randomly
gives a binomial count per bucket. With 64 B payloads, about 49 slots fit a
4 KB bucket. Pseudo-random placement (jump hash) then fills the store to
70 % of its capacity, against 99 % for `id % n` (§5.1).

### 3.2 Growing a full store means taking data out of every bucket

If buckets fill together, a store that is full is full everywhere. Adding k
empty LEBs helps only if every old bucket hands about k/(n+k) of its data
over. A rule that moves data out of only some buckets leaves the rest full,
and the next write to one of them fails as before. Of the classic schemes:

- **rehash** (`id % n'`) takes data out of every bucket, but moves nearly all
  of it, not k/(n+k);
- **linear hashing** splits buckets one at a time, so until the store has
  doubled, most buckets have given nothing away;
- **consistent hashing** (jump hash) takes k/(n+k) from every bucket on
  average, but at random, so some buckets give little, and its placement is
  unbalanced before any resize (§3.1).

### 3.3 Where the moved data lands decides whether migration can run full

A migration that moves data only into buckets that are new (grow) or that
only receive (shrink) never needs more room in a bucket than the bucket's
final contents. A rehash moves data between old buckets. A bucket receives
from the buckets before it while it still holds its own outgoing data, so
in place it transiently needs up to about twice its contents. A full store
does not have that room: §5.1 counts 1 842 of 2 038 LEBs overfilled on the
way to a 10 % grow.

### 3.4 Ids are never reused, and the store is reached from one integer

Nothing may change an id (they are stored in parent i-nodes, P5), so
placement can change only through the rule that maps an id to a block. And
mount reads nothing but the masters and the root's bucket (P3, P5): a rule
that needs a table must keep it on flash where a lookup already reads, or
not at all.

### 3.5 With mixed payload sizes, `id % n` balances counts, not bytes

Round-robin gives every bucket the same number of blobs, not the same
number of bytes. Take payload sizes spread log-normally (median 120 B,
σ = 1, capped at 1 962 B). A 4 KB bucket then holds about 8 slots when the
store is full, and bucket loads vary by about 40 % (coefficient of
variation 0.38–0.40). The store starts refusing writes at **44 %** of its
capacity. With 64 KB blocks (median 400 B) it does so at **76 %** (§5.3).

Two effects stack:

- **The size tail.** 1 % of slots exceed 1 232 B, so a bucket with less
  room than that refuses about 1 % of writes even under ideal balance.
- **The imbalance.** Two variants of the simulation (3 seeds) split the
  loss:
  - putting each write into the emptiest bucket would reach 69–75 % on
    the same payloads;
  - with `id % n` and payloads cut at 512 B, the store would reach
    63–66 %.

So most of the loss is imbalance, and only a rule that can move data after
it is placed can recover it. That is the machinery resize needs as well
(§5.3).

These distributions are assumptions: no BaltaDB application's payload
profile was replayed (§12).

## 4. Candidate placement rules

| | rule after a resize to n | state | before any resize |
|---|---|---|---|
| **Rehash** | `id % n` | none | today's rule |
| **Linear hashing** | `b = id % 2m; if b >= n: b = id % m` (m = n0·2^level ≤ n) | none (n) | today's rule |
| **Jump hash** | `jump(mix(id), n)` (Lamping & Veach) | none | different: the store must be formatted with it |
| **Anchored jump** | `id % n0` unless `jump(mix(id), n) >= n0` | none | today's rule |
| **Epoch, new ids to new LEBs** | ids allocated after a grow: `n_old + id % k`; older ids keep their epoch's rule | (first id, LEB range) per grow | today's rule |
| **Epoch, new ids over all LEBs** | ids allocated after a grow: `id % n`; older ids keep their epoch's count | (first id, n) per grow | today's rule |
| **Sub-bucket redirect** | home `h = id % n0`, sub-bucket `u = (id / n0) % q`; lives at home unless h's header names a host LEB for u | q × 2 B in the header of each home that has redirects | today's rule |

The two epoch rules move no data at all; they differ in where new ids go.

Sub-bucket redirect is the "fixed number of partitions plus a map" answer
that distributed stores use for rebalancing. Here the map is split across
the homes' own bucket headers. The lookup reads the home's header anyway,
so the map costs no extra read and no RAM. A sub-bucket is a round class:
ids n0·(r·q + u) … n0·(r·q + u) + n0 − 1 land in sub-bucket u of every
home. So the next rounds of ids go to a known u, which the rebalance uses to
predict inflow (§7.5).

Verdicts, from §5:

| rule | verdict |
|---|---|
| rehash | moves nearly everything, and cannot run in place on a full store |
| linear hashing, anchored jump | leave most buckets full until the store has doubled |
| jump hash | 30 % less capacity before any resize |
| epoch, new ids to new LEBs | collapses under churn: it holds less data than before the grow and refuses 15–24 % of inserts |
| epoch, new ids over all LEBs | gains almost nothing unless the old data churns |
| **sub-bucket redirect** | **proposed** |

## 5. Measurements

**Method.** `doc/proposals/resize/sim_resize.py` reduces blob_db's bucket
log to what decides capacity and write cost:

- A bucket is one LEB of fixed capacity: the LEB less a 16 B header, and
  less 2q B more on a home that redirects.
- A write is refused when the live bytes of its one LEB would exceed that
  capacity, and a refused id is spent.
- Deleted and moved-away bytes stay as garbage until a compaction.

Three workloads are run:

| workload | LEBs | LEB capacity | payloads |
|---|--:|--:|---|
| 4 KB blocks, 64 B payloads | 2 038 | 3 952 B | every payload 64 B |
| 4 KB blocks, mixed payloads | 2 038 | 3 952 B | log-normal, median 120 B, σ 1, cap 1 962 B |
| 64 KB blocks, mixed payloads | 118 | 65 392 B (DK geometry) | log-normal, median 400 B, σ 1, cap 16 384 B |

"Full" is the first time 10 of the last 1 000 writes have failed. The
figures are means over 20 seeds, and ± is the half-width of a 95 %
interval of the mean. "Written" counts what a resize or a move costs in
flash writes:

- copies of moved data;
- the commit rewrite of every home whose table changed;
- compactions that the migration's garbage forced later.

Ordinary appends and compactions are not counted. The full tables are in
`resize/RESULTS.md`; the caveats are in §5.7.

### 5.1 Grow a full store once

Fill the store until it is full, grow it by k LEBs, and fill until full
again.

- **fill**: data ÷ the grown store's capacity.
- **holds**: data after ÷ data before. The ideal is the growth factor.

4 KB blocks, mixed payloads. Each cell is fill · holds:

| rule | full before | +10 % | +25 % | +50 % | +100 % |
|---|--:|--:|--:|--:|--:|
| rehash | 44 % | 44 % · 1.08 | 43 % · 1.21 | 45 % · 1.51 | 44 % · 1.99 |
| linear hashing | 44 % | 44 % · 1.08 | 39 % · 1.10 | 34 % · 1.15 | 44 % · 1.99 |
| jump hash | 34 % | 35 % · 1.15 | 35 % · 1.28 | 34 % · 1.50 | 32 % · 1.91 |
| anchored jump | 44 % | 44 % · 1.08 | 40 % · 1.12 | 37 % · 1.24 | 34 % · 1.52 |
| epoch, new ids to new LEBs | 44 % | 46 % · 1.13 | 46 % · 1.28 | 46 % · 1.55 | 45 % · 2.02 |
| epoch, new ids over all LEBs | 44 % | 43 % · 1.06 | 38 % · 1.07 | 32 % · 1.07 | 25 % · 1.15 |
| redirect q16, stream | 44 % | 49 % · 1.21 | 45 % · 1.27 | 49 % · 1.67 | 50 % · 2.25 |
| redirect q16, move-on-full | 82 % | 78 % · 1.05 | 72 % · 1.09 | 70 % · 1.29 | 72 % · 1.75 |
| **redirect q16, stream + move-on-full** | **82 %** | **82 % · 1.10** | **81 % · 1.23** | **81 % · 1.48** | **80 % · 1.95** |

What each rule moves and writes, ÷ the data before the grow:

| rule | moved | written |
|---|---|---|
| rehash | 88 % (47 % at +100 %) | 103 % at +10 %, after 100 LEBs overfilled on the way |
| redirect, stream + move-on-full | 6–28 % | 105, 126, 144 and 173 % |
| the same, committing by records (§12) | 6–28 % | 25, 56, 110 and 166 % |

4 KB blocks, 64 B payloads (every LEB full at once):

- **rehash** holds the ideal 1.10–2.00×, but moves 98 % of the data and
  overfills 1 842, 1 548 and 1 019 of 2 038 LEBs on the way (+10, +25,
  +50 %). It cannot run in place. Off its special ratios, a 1.49× or
  1.99× grow overfills 1 998 or 2 018 LEBs.
- **Linear hashing** holds 1.00–1.01× until the store doubles.
- **Anchored jump** holds 1.00–1.10×, then 1.44× at +100 %.
- **Jump hash** is full at 70 % before any grow.
- **Redirect with stream** holds 1.06, 1.18, 1.42 and 1.87× and moves
  10–49 %. Its writes are about 100 % of the data: each touched home is
  rewritten.
- **Redirect with move-on-full alone holds 1.00× at every size.** Every
  old LEB is full at the same moment, and a move to the emptiest of 4
  random LEBs finds no room often enough that writes are refused at once.
  This is why the bulk rebalance at resize is needed.
- **Stream stops short of the ideal at +100 %:** 1.87× with q = 16 and
  1.57× with q = 32. This comes from the round-class timing: homes fill in
  the middle of the refill. Adding move-on-full to q = 16 gives 1.88×.

64 KB blocks, mixed payloads (118 LEBs):

| rule | full before | fill after +10 / +25 / +50 / +100 % | holds |
|---|--:|---|---|
| rehash | 76 % | 75 / 74 / 74 / 72 % | 1.10 / 1.23 / 1.47 / 1.92 |
| anchored jump | 76 % | 77 / 75 / 73 / 68 % | 1.13 / 1.25 / 1.45 / 1.80 |
| redirect, stream | 76 % | 87 / 84 / 80 / 73 % | 1.28 / 1.40 / 1.59 / 1.94 |
| redirect, move-on-full | 98 % | 91 / 95 / 94 / 92 % | 1.03 / 1.22 / 1.44 / 1.89 |
| **redirect, stream + move-on-full** | **98 %** | **97 / 96 / 95 / 93 %** | **1.10 / 1.24 / 1.46 / 1.91** |

On 64 KB blocks the writes are larger. Stream + move-on-full writes 195,
237, 268 and 319 % of the data. Move-on-full alone writes 101–788 %: every
move rewrites a 64 KB home for a sub-bucket of a few KB.

### 5.2 Grow on demand

4 KB blocks, mixed payloads. The store is formatted at 509 LEBs, a quarter
of the device. Each time it is full it grows by 25 % of its size, up to
2 038 LEBs (7 grows) or 1 600 LEBs (6 grows).

| rule | final fill (2 038 / 1 600) | mean fill when full | moved | written | LEBs a grow overfilled |
|---|--:|--:|--:|--:|--:|
| rehash | 44 / 45 % | 46 % | 3.30× | 4.78× | 34 |
| linear hashing | 48 / 40 % | 44 % | 0.42× | 0.59× | 0 |
| jump hash | 38 / 39 % | 38 % | 0.61× | 0.82× | 8 |
| anchored jump | 38 / 40 % | 41 % | 0.65× | 0.86× | 12 |
| epoch, new ids over all LEBs | 21 / 24 % | 33 % | 0 | 0 | 0 |
| redirect, stream | 59 / 60 % | 56 % | 0.28× | 4.03× | 0 |
| **redirect, stream + move-on-full** | **80 / 82 %** | **83 %** | 0.59× | 6.60× | 0 |

Moved and written are ÷ the final data, over the whole life of the store.
The 6.60× is about 42 MB written over seven grows: about five erases per
LEB, which is small against NOR endurance. What it costs is time.

### 5.3 Without any resize

Fill until full. "Stream once" rebalances one time at the same size, then
fills again. Move-on-full acts during the fill. Any LEB may host. Each cell
is fill · written ÷ final data:

| workload | `id % n` (today) | stream once | move-on-full d=1 | d=2 | d=4 |
|---|--:|--:|--:|--:|--:|
| 4 KB, 64 B payloads | 99 % | 99 % · 0 | 99 % · 0 | 99 % · 0 | 99 % · 0 |
| 4 KB, mixed | 44 % | 57 % · 0.48 | 68 % · 0.20 | 78 % · 0.37 | **82 % · 0.45** |
| 64 KB, mixed | 76 % | 86 % · 0.38 | 91 % · 0.70 | 95 % · 1.14 | **98 % · 1.66** |

d is the number of random LEBs the move chooses its destination from.
Committing by records instead of rewriting the home (§12) cuts the 4 KB
d=4 figure from 0.45 to 0.38.

On uniform payloads, today's rule is already ideal. On mixed payloads,
move-on-full almost doubles the usable capacity of a 4 KB-block store,
with no resize and no RAM. That is the largest effect this exploration
found.

### 5.4 Grow, then churn

Fill until full, then grow by k LEBs. Then replace twice the live set
with random deletes and fresh inserts, and fill until full again. This
tests whether a layout made at grow time survives use.

- **Move cost**: bytes written by moves during the churn ÷ bytes inserted.

| rule | 4 KB mixed, +25 % / +100 % | 64 KB mixed, +25 % / +100 % |
|---|---|---|
| rehash | 1.23 · 44 % / 1.87 · 41 % | 1.22 · 73 % / 1.91 · 72 % |
| linear hashing | 1.09 · 39 % / 1.87 · 41 % | 1.06 · 64 % / 1.91 · 72 % |
| anchored jump | 1.16 · 41 % / 1.59 · 35 % | 1.21 · 73 % / 1.79 · 68 % |
| epoch, new ids to new LEBs | **0.58** · 21 %, 14.5 % of inserts refused / 1.13 · 25 % | **0.40** · 24 %, 23.8 % refused / 1.13 · 43 % |
| epoch, new ids over all LEBs | 1.21 · 43 % / 1.80 · 40 % | 1.21 · 73 % / 1.81 · 68 % |
| redirect, stream at grow only | 1.07 · 38 % / 1.59 · 35 % | 1.10 · 66 % / 1.81 · 68 % |
| **redirect, stream + move-on-full** | **1.21 · 79 % / 1.92 · 79 %**; move cost 0.77 / 0.07 | **1.25 · 97 % / 1.93 · 94 %**; move cost 0.58 / 0.00 |

Cells are holds · fill after, as in §5.1.

- A rebalance made only at grow time erodes as data is replaced: stream
  alone falls from 1.27 to 1.07 at +25 %.
- Epoch-new collapses: the new LEBs take all new ids while the old LEBs
  empty and stay unused.
- Move-on-full keeps the store about 80 % full on 4 KB blocks and 95 % on
  64 KB blocks. Its price is extra writes, up to 0.77 B per byte inserted.
  That comes on top of ordinary compaction, which the model does not
  count.

### 5.5 Lookup cost

The DK's QSPI NOR read costs about 69 µs plus 0.25 µs per byte
(`l1_bucketlog.md` §5.4a). A persondb get walks 18 slots: 73 µs for the
header, 18 × 72 µs for the slot heads, then the payload and CRC, about
1 557 µs in all.

| case | reads | persondb get |
|---|---|---|
| today, or `CONFIG_BLOB_DB_REDIRECT=n` | header 16 B + walk + payload + CRC | ≈ 1 557 µs |
| option on, store without the feature bit | the same, after one flag test | ≈ 1 557 µs |
| store with the bit, id at home (moved or not) | the home header read as 16 + 2q = 48 B | ≈ 1 565 µs (+0.5 %) |
| store with the bit, id hosted | the same, then the host's 16 B header, then the host's walk | ≈ 1 638 µs (+5 %) |
| slot index, hit at home | 3 reads, unchanged | unchanged |
| slot index, hosted id | home header, then the host's walk: hosted ids get no cells (§7.8) | as without the index |

For a hosted id, the host's walk is taken as long as the home's would be.

### 5.6 Code size of the rule

The resolvers' arithmetic alone, compiled with `arm-none-eabi-gcc -mcpu=
cortex-m33 -Os` (`resize/measure.sh`, `resize/resolvers.c`):

| resolver | bytes | 64-bit divisions |
|---|--:|--:|
| `id % n` (today) | 20 | 1 |
| linear hashing | 50 | 2 |
| sub-bucket redirect (after the header is read) | 54 | 1 |
| jump hash | 200 | 1, in a loop |
| anchored jump | 240 | 2 |

The redirect resolver gated on the store's feature bit and the header
magic is 88 B. On an unresized store it still executes one division, the
same as `id % n`. A division costs a few dozen cycles against 72 µs per
flash read.

### 5.7 What the model leaves out

- **Writes are inserts of fresh ids** with independent sizes. There are
  no rebinds and no growth of existing blobs. Large payloads (segments)
  are not modelled.
- **Byte accounting is simplified.** A LEB's capacity is its byte count;
  the write alignment and the 2 B CRC are in the slot size. Compaction is
  the only garbage collection.
- **The stop rule fires early.** It fires at a mean failure rate of
  0.4–1 %, about 5–10 points of fill before a 1 % rate would. It applies
  to every rule alike.
- **Policies are simplified.** The stream rebalance uses per-LEB
  projections held in arrays. On the device they must be recomputed or
  kept compactly (§7.5).
- **Move-on-full picks its d candidates uniformly.**
- **No time and no wear model.** "Written" is bytes, not erases or
  seconds.
- **Payload profiles are assumed.** No real application's profile was
  replayed. The mixed-payload gains depend on the size distribution
  (§3.5).

## 6. Implementations weighed

### 6.1 One implementation or two

The owner asked whether a separate resizable `blob_db` would pay off in
performance or code size. It would not.

- **Performance.** A resizable fork would make the same flash reads as
  today's code with a resize option: the lookup is the same algorithm
  either way.
  - With the option off, `id_to_bucket()` stays `id % n` byte for byte.
  - With it on and a store without the feature bit, the cost is one flag
    test before the same division (§5.6). The read path is unchanged.
  - A store with the bit reads 32 B more of each home header: +8 µs per
    get (§5.5).
- **Code size.** The resize code (header kind, ownership, move, policies,
  grow and shrink) is the same in a fork and in an option. A product
  links one or the other, so a fork saves nothing. A product that wanted
  both would link the core twice: +8.9 KB.
- **Risk and maintenance.** This is where a fork loses.
  - `blob_db.c` is 5 208 lines of crash-critical code, with 41 commits
    since 2026-08-14. At least six of them fix crash or data-loss bugs,
    and each such fix would have to be made twice.
  - The 24-scenario unit matrix and the contract suite would double.
  - `l1_blob_db.md` D1 gives a different allocator its own on-flash magic
    and a reformat to switch. A fork that shares the format breaks D1; one
    that does not cannot adopt an existing store.

**Recommendation.** Keep one implementation:

- `CONFIG_BLOB_DB_REDIRECT`, default n: the format feature, the move,
  move-on-full and the rebalance. It works with either backend.
- `CONFIG_BLOB_DB_RESIZE`: the grow and shrink calls. It depends on
  `REDIRECT` and the UBI backend.
- The new code lives in `lib/blob_db/blob_db_redirect.c`, compiled with
  `zephyr_library_sources_ifdef()` as `blob_db_slot_index.c` is. That
  gives the file separation a "second implementation" would give,
  without a fork.
- A separate implementation stays the answer for an allocator with a
  genuinely different on-flash base (D1's `choice BLOB_DB_ALLOCATOR`).
  Resize alone does not justify one.

### 6.2 Other allocators and other routes

| option | hot path | code | RAM | on-flash | verdict |
|---|---|---|---|---|---|
| **A. one blob_db, redirect behind Kconfig** (proposed) | unchanged when off or unresized; +8 µs at home, +5 % hosted, once redirected | +4–7 KB when on (estimate) | none persistent | a store never redirected stays today's format; first use sets an incompat bit | **proposed** |
| B. a second, resizable implementation | as A | as A per image; +8.9 KB if both are linked | as A | its own magic (D1), reformat to switch | rejected: twice the crash-critical code and tests, no gain (§6.1) |
| C1. a different allocator: one global log plus an id index | ≥ 1 more read per get (the index), 2 appends per update | a new core and a new crash proof | 12 B per blob in RAM (1.2 MB at 100 000 blobs), or an on-flash index with the same resize problem as the buckets | new format | rejected: breaks R2 (bounded reads per op) or P3 |
| C2. a FAT or extent allocator | a table walk | new core | bitmap | new format | rejected: a freed bit cannot be reused without erasing its block, and tail waste is about 3 MB at 100 000 blobs (`l1_bucketlog.md` appendix B) |
| D. an L0 shim: a resizable view under an unchanged blob_db | — | — | — | — | infeasible: UBI writes must rise within a LEB, and a volume reserves its full size, so a shim can neither remap nor thin-provision under an L1 that hashes by `n_pebs` |
| E. export, format at the new size, import | none | none in blob_db (the shell's export/import is +6.7 KB, already exists) | none | ids and the id counter preserved | **keep** as the offline route and the downgrade path (§6.3) |
| F. copy into a second, larger volume | none | small | none | unchanged | infeasible: needs both volumes' space at once, and the device keeps 4 spare LEBs |

### 6.3 Export, format, import: the route that exists today

`blob_db export` and `import` (`doc/tools/blob_db_export.md`) move a store
between geometries already: the dump is logical, ids and the id counter
survive, and import ignores the bucket count.

- **Cost:** downtime. Over the DK's UART at 115 200 Bd, a 3.2 MB store
  takes about 13 min to export and about 20 min to import (a derivation,
  not a measurement).
- **What the format step lacks:** a way to choose the volume size
  (phase 0, §11).
- **After this proposal it stays the way back:** the only route from a
  redirected store to a build without the feature. For that, export and
  inspect must first honour the ownership rule (§7.3), or a redirected
  store exports stale copies.

## 7. Proposed design

### 7.1 Kconfig, format and feature bit

- **Kconfig.** `CONFIG_BLOB_DB_REDIRECT` and `CONFIG_BLOB_DB_RESIZE` as in
  §6.1, both default n.
- **Feature bit.** `incompat` bit 3, `REDIRECT`. Bits 0–2 are
  `LARGE_PAYLOADS`, the reserved `PROTECTED` and `DELTA`. It owns no slot
  flag; it changes what a bucket header may be. It must be `incompat`: an
  older build would read a redirected home as unformatted and erase it.
- **Master header.** It records n0 (today's `n_buckets` field, unchanged
  in meaning: the homes) and log2 q.
- **How a store gets the bit:**
  - at format: a build with `REDIRECT` writes it, as `LARGE_PAYLOADS` and
    `DELTA` are written today (master-log §4.2);
  - or, on an existing store, by an explicit upgrade call: two master
    rotations, whose writer side does not exist yet (phase 0).
    `blob_db_ubi_resize()` makes that call first.

  Never as a side effect of a write: on a store without the bit,
  move-on-full does nothing.
- **Before setting the bit,** check the payload cap with the larger
  header. A home with a table has 2q B less room. The "sustainable
  payload" check (`blob_db.c:866–885`) must hold with 16 + 2q B,
  otherwise the upgrade is refused.
- **Mount.** On a store with the bit, mount no longer requires the
  volume's bucket count to equal n0. It requires at least n0. On UBI the
  store uses every LEB of the volume and persists no count of its own, so
  a master that falls back to an older copy cannot disagree with the
  volume. Hosts are bucket numbers n0 and above.
- **Builds without the feature (D20).** A build with `REDIRECT` on a
  store without the bit writes that store as today and never moves
  anything. Older builds keep reading it.

### 7.2 Mapping, header and lookup

- `h = id % n0`, `u = (id / n0) % q` (one 64-bit division, §5.6).
- **The `BDBR` header.** A home with at least one sub-bucket away has a
  `BDBR` header: today's 16 B header with that magic, followed by
  `host[q]`, little-endian u16, where `0xffff` means at home. The CRC
  covers the table. A home with nothing away keeps the 16 B `BDBH`
  header.
- **Data offset.** Slot data start after the header:
  `data_off = 16 + 2q` on `BDBR`, 16 on `BDBH`.
- **No in-place edits.** The table is only ever written by rewriting the
  home (§7.4), never edited in place. Programming over `0xffff` would
  break the header CRC and `ubi_leb_change()`'s checksum.
- `loc(id)` = `host[u]` if the home's header is `BDBR` and `host[u]` is
  not `0xffff`, else `h`.
- **The lookup** reads the first 16 + 2q bytes of the home in one read.
  On a `BDBH` home, the bytes after the header are the first slot head,
  which the walk reads next anyway. Then:
  - an id at home walks the home as today;
  - a hosted id reads the host's 16 B header and walks the host.

  The walk is unchanged: slots carry the full id, so ids of other
  sub-buckets in the same LEB are skipped by the id compare that exists
  today.
- **Header states.** The header of the home and of the host has three
  states (CS-10):
  - valid (`BDBH` or `BDBR` with a good CRC);
  - absent (erased or invalidated);
  - corrupt (a known magic with a bad CRC).

  A corrupt home makes lookups of its ids return `-EIO`. Nothing formats
  it: today a corrupt header reads as unformatted and the next write
  formats the bucket. With redirect, that would also orphan every
  sub-bucket the home sends elsewhere.
- **Limits:**
  - homes never move;
  - the store can never shrink below n0 LEBs plus the 3 fixed ones;
  - a sub-bucket cannot span LEBs, so q × n0 is the most LEBs the store
    can use;
  - with q = 16, a store formatted at 509 LEBs can grow to 8 144.

  A product that may want to shrink must format at the smallest size it
  will ever need, and grow.

### 7.3 The ownership rule, and every place it applies

**A slot of id X in LEB L counts only if L = loc(X).** Every other slot of X
anywhere is garbage ("unowned"). Latest-wins inside a LEB is unchanged. The
rule is generic: any LEB may host, homes included, so the store can
rebalance without growing.

The crash model shows that the narrower rules fail, and one subtle variant
is easy to write by mistake:

- a home that keeps only its own ids loses data;
- a home that keeps foreign ids unchecked resurrects deleted ones.

Every site that recognises a bucket header, bounds a loop by the bucket
count, or picks a bucket for an id must learn the rule. The reviews found
these:

| site | today | with redirect |
|---|---|---|
| `id_to_bucket()` and its callers (get, size, read, exists, update, write, delete, segment probing) | `id % n` | `loc(id)` |
| `bucket_hdr_valid()`, `read_bucket_hdr()` (`:1293`, `:1498`) | `BDBH` only | both kinds, three states (§7.2) |
| `BLOB_DB_BUCKET_DATA_OFF` (16 uses in `blob_db.c`, 3 in `blob_db_inspect.c`) | a constant | `data_off` of the header just read |
| "unformatted → format" in `update_impl` (`:3899`), `seg_write_chunk` (`:3211`), `index_commit` (`:3459`) | formats an invalid header | formats only an absent header, never a `BDBR` or corrupt one |
| maintain's preformat (`:4993–5001`, flash_area) | formats an invalid header | the same rule |
| `compact_bucket()` (`:2672`) | keeps the latest version of every id | keeps only owned ids, reading the table of each foreign home represented in the LEB; a home keeps its table |
| `for_each_live_slot()`, count, iterate (`:4261`, `:4336`, `:4374`) | buckets 0 … n−1 | every LEB, owned slots only; a move refuses a LEB that ends foreign or holds an unresolved delta chain (CS-10) |
| mount's root check (`:1162–1210`) | looks in bucket `1 % n`; formats it if the root is missing | looks in `loc(1)`; appends an empty root there if missing; never formats a valid or corrupt LEB (CS-1) |
| doubt scan `scan_bucket()` (`:685`) | `BDBH` buckets 0 … n−1 | every LEB of the volume, both kinds; unowned slots may only raise the ceiling (otherwise ids could be reused) |
| `recover_compaction()`, `scratch_sealed_bucket()` (`:2744–2803`) | bound by `n_buckets`, `BDBH` images | every LEB, both kinds (CS-3) |
| `seg_sweep()`, `seg_release_one()` (`:3315`, `:3261`) | buckets 0 … n−1 | every LEB; checks ownership before tombstoning a segment (CS-6) |
| `invalidate_buckets()` for `erase_all` (`:4863`) | `BDBH` buckets 0 … n−1 | every LEB, both kinds |
| `format_whole_store()`, `blob_db_format()` (`:4753`) | the opened size | every LEB of the volume; n0 = LEBs − 3 at format; refreshes the RAM geometry after a resize (CS-7) |
| master check (`:389`) | `n_buckets == n_pebs − 3` | n0 ≤ LEBs − 3 (§7.1) |
| slot index (`blob_db_slot_index.c:74–77`, reset at `blob_db.c:910`) | `id % n` cells, every bucket | homes only, strict filter (§7.8) |
| inspect, shell export and import (`blob_db_inspect.c:76`, `:95`; `blob_db_shell_xfer.c:239–262`, `:420–450`; `blob_db_shell.c:469`) | buckets 0 … n−1, latest-wins per bucket | every LEB, owned slots only; import's "empty store" check covers hosts; the shell prints `loc(id)` |

### 7.4 The move

Moving sub-bucket (h, u) from A (its home or a host) to B (a host, or home)
runs under the blob_db lock:

1. **Clean and make room in B.** If B holds any slot of an id in (h, u),
   or has too little room for the sub-bucket's live bytes, compact B once,
   dropping unowned slots. Step 1 is required even without power cuts:
   without it, the sequence "move to B, move home, delete X, move to B
   again" resurrects X (crash model: 252/1000 seeds fail without it).
2. **Copy.** Append to B the newest version of each live id of (h, u).
   Tombstones are not copied. Each copy is a full slot: DELTA chains are
   materialised. A verbatim delta copy cannot be read, because its
   `prev_off` points into A. Each append takes its cursor through
   `confirm_cursor()`. After the last copy, re-read the copies and check
   their CRCs; abort on any mismatch (CS-11). The copies are unowned
   until step 3.
3. **Commit.** Rewrite home h through `compact_commit()`, which is atomic
   on every backend: `ubi_leb_change()`, or the scratch-seal protocol. The
   new image carries the new table and h's own live slots, judged under
   the old table.
   - Moving away from h drops (h, u)'s slots.
   - Moving home adds the copies to the image itself. There are no
     appends into h: the crash model shows that appending them first
     serves stale data.

   After the commit, A's slots of (h, u) are unowned garbage that A's next
   compaction drops.

**Batching.** One commit may carry every move of one home. A rebalance
commits once per source LEB, rewriting each home it touched.

**Buffers (CS-12).** B's compaction in step 1 uses the sector buffer before
anything of A is held. The copies are then streamed slot by slot from A's
flash through the slot staging buffer, and the DELTA cache with
`BLOB_DB_DELTA`. Moving home builds h's image in the sector buffer and
streams (h, u)'s slots into its tail. No new buffer is needed; this is a
design intent, not yet shown in code.

**If a move fails or is cut,** the table still names A. B's copies are
unowned and are dropped by B's next compaction, or by step 1 of a retry.
Mount needs no per-move state (§8).

### 7.5 When moves run: the policies

**Stream rebalance (at a resize, or on request).** Bounded RAM, every LEB
read three or four times.

- **Pass 1 counts.** It reads every LEB and sums its live bytes and slots.
  That gives:
  - D, the data held, and m, the mean slot size;
  - C, the capacity;
  - H = (C − D) / (n0 · m), the rounds of ids until the store is full
    again.
- **Inflow is known without a table.** The next id is the id ceiling, so
  the next H rounds go to sub-buckets u = r, r + 1, … of every home
  (r = next_id / n0). Each round adds about m bytes to one u. So q
  numbers give each sub-bucket's expected inflow.
- **Projection.** A LEB's projected load is its live bytes plus the
  inflow of the sub-buckets it serves. Its target is its capacity (the
  projections sum to C). Pass 2 totals the excess E above target and the
  room R below it.
- **Sweeps (one or two).** A sweep visits LEBs in order.
  - A LEB over its target sheds whole sub-buckets, fewest bytes first,
    then least inflow.
  - Each goes to the first LEB, at or after a forward-only cursor and at
    most 8 LEBs ahead, whose projection stays at or below its target with
    it.
  - Each source sheds the share of the excess still to come that the room
    still ahead can take, R_left / E_left, carried over between sources.
    So a shortfall of room is spread over every source rather than left
    to the last ones.
  - Each source commits before the next.
- **Strict acceptance matters.** The sub-buckets a destination takes are
  the ones that receive the next ids. A destination filled past its target
  fills up early, not late.
- **RAM.** q inflow values, the current source's sub-bucket list, and the
  projections of the 8-LEB window. The simulation keeps a projection per
  LEB; the device can recompute one from flash when the cursor reaches the
  LEB. The gap is a hosted sub-bucket with inflow but no live slot: it is
  visible only in its home's table. Either keep one byte per LEB in the
  sector buffer during the rebalance, or accept the error (§12).
- **I/O.** A pass reads each LEB whole into the sector buffer: about
  1.1 ms per 4 KB LEB, 2.2 s for 2 038 LEBs; about 16.5 ms per 64 KB LEB,
  1.9 s for 118. Moves come on top.

**Move-on-full (on the write path).** O(1) RAM.

- **Trigger.** An append that does not fit its LEB L even after
  compacting L, which today is `-ENOSPC`.
- **Destination.** It picks d = 4 random LEBs other than L and reads how
  full each is. That is a walk, or a whole-LEB read: d × 1.1 ms on 4 KB
  LEBs, d × 16.5 ms on 64 KB LEBs. The emptiest one, relative to its
  capacity, is the destination.
- **What moves.** The largest sub-bucket served by L that fits there and
  leaves the destination emptier than L. The pending write counts if it
  belongs to that sub-bucket.
- **Then** it commits and retries the append once. If nothing fits, the
  result is `-ENOSPC` as today.
- **Latency.** The writer pays one move: copies plus a home rewrite. That
  is of the order of the compaction that an update can already trigger.

| | stream | move-on-full |
|---|---|---|
| when | a resize, or `blob_db_maintain()` on request | a write that finds its LEB full |
| what it fixes | a grow's new LEBs are empty, and every old LEB is full at once | the imbalance of mixed sizes, and drift under churn |
| alone | erodes under churn (§5.4) | cannot use new LEBs when all old LEBs are full (§5.1, 64 B: 1.00×) |
| RAM | q values + window + one source | O(1) |

Both are proposed; the measurements in §5 are for the pair. Both can run
incrementally: one source, or one move, per `blob_db_maintain()` step. A
cut between steps leaves a valid store with fewer moves done.

### 7.6 Grow (UBI)

`blob_db_ubi_resize(leb_count)` takes an absolute target. A relative "+k"
would strand LEBs after a cut. Under the blob_db lock:

1. **Bit.** If the store lacks `REDIRECT`, upgrade (two rotations) first.
   Both master headers must carry the bit before the volume grows. A
   build without the feature, or a master fallback to a feature-less
   header, would otherwise meet a grown volume and refuse the store.
2. **Spares.** Keep `BLOB_DB_UBI_SPARE_LEBS` free on the device. Refuse a
   target that would take them; they are blob_db's own pool for replaces.
3. **Resize.** `ubi_volume_resize(vol, target)`. It is atomic, and the new
   LEBs read erased. Do not erase them: UBI has purged any stale copy.
4. **Refresh.** Refresh the RAM geometry: LEB count and data size (CS-7).
5. **Rebalance.** Run the stream rebalance at once or step by step.
   Until it runs, the new LEBs simply sit empty.

A cut after step 3 leaves a larger volume with nothing on its new LEBs:
valid, and the next mount uses them.

### 7.7 Shrink (UBI)

Shrinking to T LEBs (T ≥ n0 + 3):

1. **Evacuate.** Move every sub-bucket hosted at a LEB ≥ T somewhere below
   T, or home, with the same moves. If there is not enough room, stop with
   `-ENOSPC`. The committed moves stay, and the store is valid and still
   its old size.
2. **Verify.** In one locked section, read all n0 home tables (n0 reads of
   48 B: 0.17 s for 2 038 homes) and confirm none names a LEB ≥ T. A
   policy must not target LEBs ≥ T while the call runs (CS-8).
3. **Erase.** `ubi_leb_erase()` each LEB ≥ T, not `ubi_leb_unmap()`. An
   unmapped LEB comes back with its old contents at the next attach, and a
   cut before step 4 would leave hosts' stale headers inside the volume.
4. **Resize.** `ubi_volume_resize(vol, T)`, which is atomic.
5. **Refresh** the RAM geometry.

A cut between steps 3 and 4 leaves erased LEBs at the end of a volume that
is still larger: valid, and a retry finishes. The LEBs given back go to the
device's free pool for another volume.

### 7.8 Slot index

The index (`blob_db_slot_index.c`) keys cells by `id % n` and has no bucket
field per cell. Under redirect, the verified rules are:

- **Homes only.** `sidx_reset(n0)` after the master is loaded, so hosts
  ≥ n0 are off.
- **Strict filter.** `note` and `learn` skip any id with
  `id % n0 != bid`, so a home that hosts foreign sub-buckets indexes only
  its own ids. Without the filter: 39/1000 seeds fail.
- **Table changes forget the home.** Every table change rewrites h, whose
  rebuild purges h's cells. Moving home never appends into h (§7.4).
- **An index hit at the home may skip the table.** Its cell exists only
  while the id is at home.

Indexing every LEB, keyed as today, serves stale values: 284/1000 seeds
fail.

- **CLOCK does not prevent it.** CLOCK only refreshes cells that exist,
  and still fails 2/1000 seeds, or 40/1000 when `-ENOSPC` does not reset
  the index.
- **One path needs no cut at all.** A move that stops at `-ENOSPC` after
  some copies leaves a cell pointing at the copy in B, while the table
  still names A.

The cost is that hosted ids always walk. Indexing hosts needs a bucket in
each cell. It fits: a 16-bit bucket and a 16-bit offset pack into today's
32-bit cell. Each move must then forget source, destination and home
(§12).

### 7.9 Damage and reverts

blob_db consults UBI's damage report only for the two master LEBs
(`blob_db.c:1044–1049`); the backend's damage bitmap covers LEBs below 32
(`blob_db_store_ubi.c:94–104`). Today a bucket that UBI reverts to its
previous copy loses the writes since its last compaction, and deletes come
back.

Redirect adds cross-LEB effects:

- **A reverted home** points back at the old location. The sub-bucket is
  then either lost, if A was compacted since, or served stale.
- **A reverted host** loses what was copied there.

Proposed:

- record each host's header generation in the table at commit, 2q B more,
  and refuse (`-EIO`) a host whose generation is lower;
- extend damage reporting to every LEB, and report rather than serve a
  reverted LEB that carries or hosts a redirect.

Both are open on RAM and header size (§12).

### 7.10 API, seams and contracts

- **The contract (`blob_db.h`) is unchanged.** Ids never change, moves are
  "internal reorganization" (`l1_blob_db.md` §2), and a get reads at most
  one more header.
- **`blob_db_maintain()`.** Gains a rebalance step on stores with the bit:
  one source or one move per step.
- **`<app/lib/blob_db_ubi.h>`.** Gains `blob_db_ubi_resize(uint32_t
  leb_count)` and an accessor for the device, so an application can
  create other volumes. Being outside the contract header, containers
  cannot depend on it (P6).
- **The store seam (`blob_db_store.h`).** Gains `blob_db_store_resize()`
  and `blob_db_store_discard()` (the durable erase of §7.7). flash_area
  returns `-ENOTSUP`, unless the store occupies less than its partition
  (§12).
- **Inspect and export headers.** Report n0 and the LEB count separately,
  in place of today's single `n_buckets`.
- **Contracts.** Amend `l0_flash.md` §2 and §6 so that `n_pebs` may
  change, but only through an L1-initiated resize. Amend `l1_blob_db.md`'s
  "another geometry gives `-ENOTSUP`": it now applies only to stores
  without `REDIRECT`.
- **UBI backend.**
  - A Kconfig or mount parameter for the initial volume size (today: all
    free LEBs less the spares).
  - A fix to the comment in `open_volume()`.
  - The damage map of §7.9.

## 8. Crash safety

**The move is safe at the logical level.** `resize/crash_model.py`
(`CRASH_RESULTS.md`) is a randomised model:

- slot appends and LEB replaces are atomic;
- a power cut aborts an operation before one of its next primitives, then
  the store mounts, half the time with a doubt scan that refills the slot
  index;
- after every operation, every id's get and the iterate set are checked
  against what was acknowledged.

Each run is 1 000 seeds × 400 operations, with 15 % of the operations
cut. Two configurations:

- **narrow:** LEBs of 6 slots, a cut before one of the next 4 primitives,
  and the slot index reset at every `-ENOSPC`, as at a mount;
- **wide:** 10 slots, a cut within the next 8 primitives, and the index
  kept across `-ENOSPC`.

| variant | narrow | wide | what goes wrong |
|---|---|---|---|
| the proposed rules: with and without DELTA, with the strict homes-only index (with or without the fast path), with homes as hosts | no violation | no violation | — |
| no step 1 | 252 fail | 663 fail | a deleted value comes back |
| verbatim DELTA copies | 1000 fail | 1000 fail | object unreadable |
| index over every LEB, keyed as today | 284 fail | 342 fail | stale value after a doubt scan |
| the same with CLOCK | 2 fail | 40 fail | stale value |
| index over every LEB, keyed by home | 316 fail | 361 fail | stale value |
| homes as hosts, index not strict | 39 fail | 37 fail | stale value |
| moving home by appends before the commit | 270 fail | 193 fail | stale value |
| home compaction keeping only its own ids | 1000 fail | 1000 fail | data lost |
| home compaction keeping foreign ids unchecked | 1000 fail | 1000 fail | an id is live twice |

In the narrow configuration, the repo copy reproduces the review's run
seed for seed.

**What the model does not cover:**

- torn bytes inside a primitive, which today's slot CRC and
  `confirm_cursor()` already handle;
- UBI damage and reverts (§7.9);
- grow, shrink and `erase_all`;
- large-payload segments;
- byte sizes: a LEB holds a fixed number of slots.

In the narrow configuration about 37 % of updates end in `-ENOSPC`, which
is why the wide one exists.

**Cut points of a move:**

| cut | on the next mount | why it is safe |
|---|---|---|
| during step 1 (B's compaction) | B old or new | `compact_commit()` is atomic |
| during step 2 | the table names A; B holds some unowned copies | ownership; B's next compaction or a retry's step 1 drops them |
| after step 2, before the commit | the same | the same |
| during step 3 | home h old or new | `ubi_leb_change()` or the scratch seal (§7.4) |
| after step 3 | the table names B; A's slots of (h, u) are unowned | ownership |

**Grow and shrink:**

- the resize itself is atomic in UBI;
- the feature bit lands before any grow (§7.6);
- shrink verifies every table and erases durably before resizing (§7.7).

A cut anywhere leaves either the old volume with valid contents, or the
new one with erased tail LEBs.

**Doubt scan.** Unowned slots can only raise the id ceiling, never lower
it, so ids are not reused (contract §2).

## 9. Costs

| | cost |
|---|---|
| Code, `REDIRECT` + `RESIZE` on | **4–7 KB**, an estimate, not built. An itemised count is about 730 lines: resolver and header kind 110, move 200, ownership in compaction, iterate and scan 110, upgrade and mount 90, resize and UBI seam 120, policies 60, slot index 40. At the 5.3–5.4 B per line that large payloads and the slot index measured, that is 3.9 KB. The review found work missing from the count: the data offset at 19 sites, DELTA materialisation in the move, segment probing and sweep, inspect and export. For scale: the blob_db core is 8.9 KB, large payloads +4.4 KB, the slot index +2.0 KB |
| Code, options off | 0: today's code |
| RAM | no persistent RAM; during a rebalance, q inflow values and an 8-entry window (plus at most one byte per LEB, §7.5) |
| Flash capacity | 2q = 32 B per home that redirects (0.8 % of a 4 KB LEB) |
| Get | +8 µs at home, +5 % hosted (§5.5) |
| Writes | each move copies its sub-bucket and rewrites its home; see "written" in §5 (1.05–1.73× the data per grow on 4 KB, 1.95–3.19× on 64 KB; 0.45× / 1.66× to reach 82 % / 98 % fill without a resize) |
| Mount | unchanged; a doubt scan covers every LEB of the volume |
| Grow | 2 master rotations once, then 1 counting pass + 1 totals pass + up to 2 sweeps (≈ 2 s of reads each on the DK) + the moves |
| Shrink | the evacuating moves + n0 header reads + one erase per LEB given back |
| Compatibility | the incompat bit is one-way: builds without `REDIRECT` refuse the store, even after a shrink back to n0. The route back is export, format and import (§6.3). Master-log §4.2 forbids clearing a bit except by a format |

## 10. Test plan (P8)

- **A test-only pre-redirected format** (in the spirit of
  `BLOB_DB_TEST_MASTER_LOG_CAP`). It formats a store already redirected:
  some sub-buckets away, hosts beyond n0, homes hosting foreign
  sub-buckets.
  - Run the existing suite over it: `main.c`, `torn_append`, `power_cut`,
    `foreign_slot`, `delta`, `maint`, the contract suite.
  - This is the cheapest way to cover every site of §7.3, because a missed
    site formats a home.
  - The tests that hard-code `id % n` (`main.c`, `foreign_slot.c`,
    `delta.c`) stay valid on unredirected stores and need a `loc()`
    helper in this mode.
- **New scenarios,** on UBI unless stated:
  - `lib.blob_db.ubi.redirect`, plus `.large_payloads`, `.slot_index`,
    `.delta`, `.scratch_compaction` (atomic replace off) and
    `.master_log_tiny`;
  - flash_area with redirect and no resize;
  - the contract suite once on a redirected store.
- **Power cuts:**
  - at every primitive of a move, on both commit paths (`power_cut.c`
    already cuts every byte of a compaction);
  - during the upgrade rotations (reuse `master_log.c`);
  - between each step of grow and shrink.
- **Specific tests:**
  - **CS-1:** move the root's sub-bucket (1, 0), remount, check every id
    of home 1;
  - a shrink that runs out of room;
  - a shrink cut after the erase;
  - a corrupt home header (lookups `-EIO`, nothing formatted);
  - export of a redirected store (no stale copies).
- **The crash model as a property test.** Port `crash_model.py` beside
  `power_cut.c`, driving the real code on `native_sim`.

## 11. Phases

| phase | content | depends on |
|---|---|---|
| **0. Prerequisites, for any L1 rule** | initial UBI volume size (Kconfig or mount parameter) and device access for other volumes; `blob_db_store_resize()` and `discard()` seams; `l0_flash.md` §2/§6 and `l1_blob_db.md` amendments; the feature-upgrade writer (master-log open item 7) | — |
| **1. Format and readers** | the `REDIRECT` bit, the `BDBR` header, `loc()`, the ownership rule at every site of §7.3, the slot index rules, the pre-redirected test mode. No mover yet: the riskiest part lands and is tested alone | 0 |
| **2. Move and move-on-full** | the move (§7.4), move-on-full, the rebalance step in `blob_db_maintain()`. Works on flash_area too: this phase alone delivers the capacity gain of §5.3 | 1 |
| **3. Resize** | `blob_db_ubi_resize()`, grow and shrink (§7.6, §7.7), the stream rebalance | 2 |
| **4. Optional** | records commit, host generation in the table, slot index for hosts, damage map for every LEB (§12) | 3 |

Before phase 2 is accepted, replay a real application's payload profile
(persondb, kvhash buckets) through the simulation. The gain of §5.3 depends
on it.

## 12. Open questions

1. **Is the capacity gain wanted on its own?** Move-on-full without resize
   takes 4 KB-block stores from 44 % to 82 % usable on the assumed mixed
   payloads, at 0.45× extra writes. It is phase 2 and needs no UBI change.
   Real payload profiles decide whether it matters (§3.5).
2. **q.** q = 16 is proposed. q = 32 is better on 64 KB blocks at +100 %
   (2.07× against 1.94× with stream alone). It is worse on 4 KB with
   uniform payloads (1.57× against 1.87×) and costs 32 B more per
   redirecting home.
3. **Records commit.** A move out of a home could commit by appending a
   redirect record to the home instead of rewriting it. The home's next
   compaction folds the records into its header. On 4 KB blocks that cuts
   the writes of a +10 % grow from 105 % to 25 % of the data. On 64 KB
   blocks it barely helps (195 % → 187 %). It adds a slot kind and a
   second place to read a table.
4. **Slot index for hosts:** a bucket field per cell (§7.8).
5. **Damage:** host generations in the table (2q B), and a damage map over
   every LEB: a bitmap of LEBs, or a bounded list (§7.9).
6. **Downgrade:** a call that moves everything home, rewrites every home
   as `BDBH` and clears the bit by two rotations. Master-log §4.2 forbids
   it as written. Until then, export, format and import is the only way
   back.
7. **flash_area grow** for a store formatted smaller than its partition.
8. **The rebalance's per-LEB projection on the device** (§7.5): one byte
   per LEB in the sector buffer, or re-reading home tables, or ignoring
   empty hosted sub-buckets.
9. **Move-on-full tuning:**
   - the candidates right after a grow, for example biasing them towards
     LEBs the last grow added;
   - running it from `blob_db_maintain()` once a LEB passes a threshold,
     rather than on the write that fails;
   - its write cost on 64 KB blocks, where each move rewrites a 64 KB
     home.

## Appendix A. Reproducing the figures

```
python3 doc/proposals/resize/sim_resize.py > doc/proposals/resize/RESULTS.md      # 20 seeds, ~2 min on 4 cores
python3 doc/proposals/resize/crash_model.py --seeds 1000                          # ~2 min
sh doc/proposals/resize/measure.sh                                                # needs arm-none-eabi-gcc
```

See `doc/proposals/resize/README.md` for the files and caveats.

## Appendix B. Review record

The draft design, the simulation and the alternatives were reviewed by
three independent reviews. Each finding was then checked by a separate
verifier before it was used. What changed as a result:

- **Simulation.** Four bugs fixed:
  - churn ignored failures;
  - the greedy policy's heap was stale after a host shrank;
  - "over" counts were carried between grows;
  - the redirect header was not charged against capacity.

  Seeds raised from 3 to 20, with intervals. "Written" added, counting
  home rewrites. Rehash also measured off its special ratios. Epoch rules
  added. Grow-then-churn (§5.4) added.
- **Policy.** The first proposal (greedy, a global heap, O(n0·q) RAM) was
  replaced by the stream rebalance and move-on-full. The verifier found
  that moves made only at grow time erode under churn, and that d random
  candidates keep most of the gain of a global search in O(1) RAM.
- **Design (crash safety):**
  - the root check reads `loc(1)` (CS-1);
  - every header site learns `BDBR` (CS-2, CS-3);
  - the slot index rules (CS-4);
  - materialised copies (CS-5);
  - segment sweep and `erase_all` over every LEB (CS-6, CS-7);
  - shrink by verify-then-erase (CS-8);
  - grow by absolute target after the upgrade (CS-9);
  - three header states (CS-10);
  - `confirm_cursor()` and read-back (CS-11);
  - the buffer plan (CS-12);
  - damage (CS-13);
  - the generic ownership rule (CS-14);
  - contract amendments (CS-15).
- **Alternatives.** The fork and a different allocator were weighed and
  rejected (§6). Export, format and import was kept as the offline route,
  once it honours ownership.
