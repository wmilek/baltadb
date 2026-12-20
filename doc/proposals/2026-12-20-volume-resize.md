# Design change proposal — a store that grows and shrinks with its UBI volume

Status: **proposal** — exploration, nothing implemented · 2026-12-20
· Target: `doc/impl/l1_bucketlog.md`, `doc/impl/l0_backends.md`,
  `lib/blob_db/blob_db.c`, `lib/blob_db/blob_db_slot_index.c`,
  `lib/blob_db/blob_db_store_ubi.c`, `doc/layers/l0_flash.md`,
  `doc/layers/l1_blob_db.md`
· Evidence: `doc/proposals/resize/` — bucket-fill simulation
  (`sim_resize.py`, `RESULTS.md`), crash model (`crash_model.py`,
  `CRASH_RESULTS.md`), resolver code sizes (`resolvers.c`, `measure.sh`)
· Governed by `doc/principles.md`

**The ask.** zephyr-ubi resizes a volume at run time
(`ubi_volume_resize()`). BaltaDB should be able to use that: a store that
starts small and grows, or gives blocks back to another volume. The
`blob_db` design has to change for it. Explore the possibilities, including
keeping more than one `blob_db` implementation, one of them resizable, if
that makes a difference in performance or code size; and weigh alternative
implementations. Two follow-up questions:

- After a resize, is a new structure added, and does every get then need
  an extra read?
- How do the two directions, grow and shrink, each work?

**Short answer.**

- **Keep one `blob_db`.** Add resize as an opt-in format feature, with its
  code in its own source file behind Kconfig, as the slot index is today.
  - A second implementation would read flash the same way, so it would be
    no faster.
  - It would be no smaller: the resize code is the same 4–7 KiB (an
    estimate) either way. The core it would duplicate measured 8.9 KiB in
    October, and has grown since.
  - It would double the crash-critical code and its 24-scenario test
    matrix (§6).
- **The placement rule is sub-bucket redirect** (§4, §7). An id's home is
  still `id % n0`, where n0 is the bucket count at format. Each home's ids
  are dealt into q = 16 sub-buckets. When a sub-bucket lives in another
  LEB, the home's own bucket header says where, in a 32 B table.
- **A store stays byte for byte today's format until it is given the
  feature bit.** A build with the option formats today's store. Only an
  explicit call sets the bit: `blob_db_ubi_resize()`, or the call that
  enables move-on-full on a store that is not resized (§7.1). From then on,
  builds without the option refuse the store, whether or not anything has
  moved.
- **What a resize adds, and what a get pays** (§5.5, §7.2).
  - On flash: the bit and log2 q in the master. Each home with a
    sub-bucket away gets a 48 B `BDBR` header instead of the 16 B one,
    carrying a table of q = 16 host numbers. There is no global table and
    no RAM per bucket.
  - On a store with the bit, every get reads the home's header as 48 B:
    +8 µs. An id still at home needs nothing more.
  - A hosted id then reads the host's 16 B header: +81 µs in all, about
    +5 % of a 1.56 ms get. That figure is one `blob_db` get at persondb's
    shipped geometry (18 slots walked, about 200 B payload), derived from
    the DK's read model.
  - Hosted ids are more numerous than the data a grow moves, because new
    ids land in the moved sub-buckets. In the simulation, after the store
    has filled again, 23 / 37 / 52 / 64 % of live ids are hosted after a
    +10 / +25 / +50 / +100 % grow on 4 KB blocks (27 / 41 / 53 / 65 % on
    64 KB). On 4 KB that averages +1.6 / +2.2 / +2.9 / +3.5 % per get.
  - With `CONFIG_BLOB_DB_SLOT_INDEX`, a hosted id has no index cell and
    walks: about 1.64 ms where a hit takes about 0.26 ms. On a store with
    the bit, index-path writes and misses at home also read the 48 B
    header, where today they read no header: +81 µs.
- **Grow** (§7.6). `blob_db_ubi_resize(target)` appends empty LEBs, which
  UBI hands over erased. A rebalance then moves whole sub-buckets onto
  them, and move-on-full keeps the store balanced afterwards. A store can
  grow to q × n0 bucket LEBs.
- **Shrink gives back only LEBs added since format** (§7.7).
  - Homes never move, so the floor is the format size, n0 + 3 LEBs. A
    store formatted over the whole device, today's default, can never
    shrink.
  - Shrink first moves every hosted sub-bucket below the target. If they
    do not fit, it stops with `-ENOSPC`, and the store stays valid at its
    old size. The bit stays either way.
  - A product that may lend LEBs to another volume must format small
    (phase 0's initial volume size) and grow.
- **The textbook hashing rules fail here, because a blob_db bucket has no
  overflow:** the store is full when its fullest bucket is (§3, §4).
  - Rehash moves 88–99 % of the data at any grow except exactly 1.5× and
    2× (about 65 % and 50 % there). More to the point, it cannot run in
    place: an in-place pass overfills most LEBs on uniform 64 B payloads
    (1 842 of 2 038 at +10 %) and on 64 KB blocks at +10 % and +25 %, and
    up to 6 % of LEBs on 4 KB mixed payloads.
  - Linear hashing leaves the unsplit buckets full until the store has
    doubled (1.00–1.15× before that).
  - Anchored jump splits at random. On 4 KB blocks it recovers little at
    any size (at most 1.10× up to +50 % on 64 B payloads, 1.08–1.52× on
    mixed ones). On 64 KB blocks it resizes about as well as rehash
    (1.13 / 1.25 / 1.45 / 1.80×) and writes far less than redirect. Being
    stateless, it cannot carry move-on-full, so it stays at the 76 %
    starting fill against redirect's 93–98 % (§4).
  - Jump hash costs about 30 % of capacity before any resize on uniform
    64 B payloads (70 % against 99 %), and 8–10 points on mixed ones.
- **Simulated** (`sim_resize.py`, 20 seeds; 4 KB blocks, assumed
  log-normal payload sizes). Redirect uses two policies: a two-pass
  rebalance at resize ("stream"), and a move of one sub-bucket when a
  write finds its LEB full ("move-on-full").
  - Together they hold 1.10, 1.23, 1.48 and 1.95× the data after growing
    a full store by 10, 25, 50 and 100 % (the ideal is 1.10–2.00×). The
    store stays 80–82 % full after each of those grows.
  - Grown on demand from a quarter of the device, it ends 80 % full,
    against 21–48 % for every other placement rule (57–59 % for redirect
    without move-on-full) (§5).
- **A finding that matters more than resize.** In the simulation, with
  the assumed mixed payload sizes, today's store is already full at
  **44 %** of its capacity on 4 KB blocks and **76 %** on 64 KB blocks,
  because `id % n` balances counts, not bytes (§3.5).
  - "Full" is the point where 10 of the last 1 000 writes fail. The store
    refuses its first writes from about 22 % and 68 %. At a 1 % failure
    rate it is 43 % and 71 % full.
  - Move-on-full alone, with no resize, raises that to **82 % / 98 %**
    (81 % / 96 % at a 1 % rate). The extra writes are 0.45× / 1.66× the
    data stored (§5.3).
  - It is the same machinery, and it works on flash_area too.
- **The other routes** (§6.2). A different allocator (one global log
  with an id index, or a FAT-style allocator) is rejected. An L0 shim
  under an unchanged blob_db, and copying into a second volume, are
  infeasible. Export, format at the new size and import stays as the
  offline route, and as the way back to a build without the feature: about
  13 + 20 min for 3.2 MB over the DK's UART.
- **Costs:**
  - an estimated 4–7 KiB of code, not measured;
  - no persistent RAM; a static O(q) block for the rebalance;
  - writes. Moves copy data and rewrite homes: 1.05–1.73× the data per
    grow on 4 KB blocks and 1.95–3.19× on 64 KB, and 6.6× the final data
    over a life grown on demand (about six erases per LEB). That is more
    than rehash writes (4.8×). Those figures need the batch's pending set
    (§7.4); a commit per move would write 3.7–9.9× per grow on 4 KB;
  - worst-case write latency: a write that triggers move-on-full can
    rewrite four LEBs, up to about 20 s on the DK's 64 KB NOR through the
    scratch protocol. `CONFIG_BLOB_DB_MOVE_ON_FULL` can turn it off
    (§7.5);
  - a one-way format bit: a store that carries it is refused by builds
    without the feature, and the way back is export, format and import;
  - a new loss mode under UBI damage. If UBI reverts a home to its
    previous copy, the old table comes back, and a sub-bucket is lost or
    served stale; if it reverts a host, the copies made to it are lost.
    Phases 1–3 accept this as a residual risk; host generations and a
    damage map over every LEB are phase 4 (§7.9);
  - about 25 sites that must all learn the new header and the split of
    the bucket count (§7.3). One missed site formats a home and loses its
    data. A test-only "pre-redirected" format mode is proposed to run the
    existing suite over every site (§10).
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
| The volume takes the whole device | `open_volume()`, `blob_db_store_ubi.c:284–287`: free LEBs less `BLOB_DB_UBI_SPARE_LEBS` | there is nothing left to give another volume, and nothing to grow into; the 4 spare LEBs are blob_db's own free pool for replaces and relocation |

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
  (`ubi_volume.c:488–495`).
- **Shrink** removes LEBs from the end, and they must be unmapped or erased
  first (`-EBUSY` otherwise).
- **Atomic.** "volume create, resize or remove: the old layout or the new"
  across a power cut. At attach, a block that names a LEB beyond its
  volume is an orphan and is queued for reclaim (`docs/how-it-works.md`,
  `ubi_scan.c:419–424`).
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
does not have that room: with uniform 64 B payloads, §5.1 counts 1 842 of
2 038 LEBs overfilled on the way to a 10 % grow.

### 3.4 Ids are never reused, and the store is reached from one integer

Nothing may change an id (they are stored in parent i-nodes, P5), so
placement can change only through the rule that maps an id to a block. A
mount reads the masters, the scratch seal and the root's bucket, and every
bucket only when the id ceiling is in doubt (P3, P5). A rule that needs a
table must keep it on flash where a lookup already reads, or not at all.

### 3.5 With mixed payload sizes, `id % n` balances counts, not bytes

Round-robin gives every bucket the same number of blobs, not the same
number of bytes. Take payload sizes spread log-normally (median 120 B,
σ = 1, capped at 1 962 B). Experiment 0 of `resize/RESULTS.md` (20 seeds)
then gives, on 4 KB blocks:

- when the store is full, a bucket holds about 8 slots, and bucket loads
  vary with a coefficient of variation of 0.35–0.41;
- the store refuses its first write at about **22 %** of its capacity;
- it meets the full criterion (10 of the last 1 000 writes refused,
  §5) at **44 %**, where about 1.2 % of writes fail. A 1 % rate comes at
  43 %.

With 64 KB blocks (median 400 B) the first refusal comes at 68 % and the
store is full at **76 %** (71 % at a 1 % rate).

Two effects stack:

- **The size tail.** 1 % of slots exceed 1 232 B, so a bucket with less
  room than that refuses about 1 % of writes even under ideal balance.
- **The imbalance.** Two variants split the 56 points lost on 4 KB:
  - an oracle that puts each write into the emptiest bucket reaches 71 %
    (74 % at a 1 % rate), with loads balanced to a CV of 0.08–0.11. It
    recovers 27 points;
  - `id % n` with payloads cut at 512 B reaches 64 % (62 % at 1 %), so it
    still loses 36 points.

The two variants put the imbalance at roughly half to two-thirds of the
loss. Move-on-full reaches 82 % (§5.3), beyond the emptiest-bucket oracle,
because moving data after it is placed can also gather free room where the
large writes need it. That is the machinery resize needs as well.

These distributions are assumptions: no BaltaDB application's payload
profile was replayed (§12).

## 4. Candidate placement rules

| | rule after a resize to n | state | before any resize |
|---|---|---|---|
| **Rehash** | `id % n` | none | today's rule |
| **Linear hashing** | `b = id % 2m; if b >= n: b = id % m` (m = n0·2^level ≤ n) | none (n) | today's rule |
| **Jump hash** | `jump(mix(id), n)` (Lamping & Veach) | none | different: the store must be formatted with it |
| **Anchored jump** | `id % n0` unless `jump(mix(id), n) >= n0` | n, stored apart from the volume's LEB count | today's rule |
| **Epoch, new ids to new LEBs** | ids allocated after a grow: `n_old + id % k`; older ids keep their epoch's rule | (first id, LEB range) per grow | today's rule |
| **Epoch, new ids over all LEBs** | ids allocated after a grow: `id % n`; older ids keep their epoch's count | (first id, n) per grow | today's rule |
| **Sub-bucket redirect** | home `h = id % n0`, sub-bucket `u = (id / n0) % q`; lives at home unless h's header names a host LEB for u | q × 2 B in the header of each home that has redirects | today's rule |

The two epoch rules move no data at all; they differ in where new ids go.

Sub-bucket redirect is the "fixed number of partitions plus a map" answer
that distributed stores use for rebalancing. Here the map is split across
the homes' own bucket headers. A lookup that walks reads the home's header
anyway, so the map costs no extra read on that path and no RAM; a
slot-index hit is the exception (§5.5). A sub-bucket is a round class: ids
n0·(r·q + u) … n0·(r·q + u) + n0 − 1 land in sub-bucket u of every home.
So the next rounds of ids go to a known u, which the rebalance uses to
predict inflow (§7.5).

Anchored jump needs no table and no extra read per get, but it is not free
of state. After a migration, the source LEBs hold stale copies of moved
ids, so compaction, iterate and the doubt scan need an ownership rule too,
and a cut in the middle of a migration can be recovered only if the
bucket count n is stored apart from the volume's LEB count.

Verdicts, from §5:

| rule | verdict |
|---|---|
| rehash | moves 88–99 % of the data, except at exactly 1.5× and 2×, and cannot run in place on a full store |
| linear hashing | leaves the unsplit buckets full until the store has doubled (1.00–1.15× before that) |
| anchored jump | on 4 KB blocks recovers little at any size (1.00–1.10× up to +50 % and 1.44× at +100 % on 64 B payloads, 1.08–1.52× on mixed) and leaves 29–46 LEBs over capacity on 64 B payloads. On 64 KB blocks it resizes about as well as rehash, but being stateless it cannot carry move-on-full: 76 % starting fill against 93–98 % |
| jump hash | about 30 % less capacity before any resize on uniform 64 B payloads (70 % against 99 %), 8–10 points on mixed payloads |
| epoch, new ids to new LEBs | collapses under churn: after a 25 % grow it holds less data than before the grow (0.58× / 0.40×) and refuses 15–24 % of inserts; after a doubling it holds 1.13× |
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

"Full" is the first time 10 of the last 1 000 writes have failed.
Experiment 0 measures what that means. It probes the instantaneous failure
rate on a grid of fills, without writing:

- on 4 KB blocks the stop fires at a failure rate of 0.9–1.7 %, within
  1–3 points of fill of the 1 % point (1.2 % and 1 point for `id % n` and
  for move-on-full);
- on 64 KB blocks a 1 000-write window spans several points of fill, so
  the stop fires later: at about 2.4 % for `id % n` and 7.6 % for
  move-on-full, 5 and 2 points after the 1 % point.

So the bias differs between rules, and the 64 KB figures below are a few
points higher than a 1 % criterion would give (§5.7).

The figures are means over 20 seeds, and ± is the half-width of a 95 %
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
| redirect q32, stream + move-on-full | 81 % | 84 % · 1.15 | 84 % · 1.29 | 83 % · 1.54 | 80 % · 1.98 |

What each rule moves and writes, ÷ the data before the grow. Moved counts
from the grow to the end of the refill, so it includes the moves
move-on-full makes during the refill:

| rule | moved | written |
|---|---|---|
| rehash | 88 % (64 % at +50 %, 47 % at +100 %) | 103 % at +10 %, after 100 LEBs overfilled on the way |
| redirect q16, stream + move-on-full | 7, 14, 25 and 41 % | 105, 126, 144 and 173 % |
| the same, a commit per move instead of the pending set (§7.4) | the same | 372, 585, 801 and 987 % |
| the same, committing by records (§12) | the same | 25, 56, 110 and 166 % |
| redirect q32, stream + move-on-full | 3, 5, 9 and 21 % | 117, 150, 175 and 207 % |

Hosted ids, the ones a get reaches through a second header: 2 % of live
ids before the grow, from move-on-full alone; after the refill 23, 37, 52
and 64 % with q = 16, and 13, 23, 36 and 61 % with q = 32. The rebalance at
the grow moved only 6, 12, 19 and 28 % of the data (q = 16). The rest are
new ids that landed in moved sub-buckets.

4 KB blocks, 64 B payloads (every LEB full at once):

- **rehash** holds the ideal 1.10–2.00×. It moves 98 % of the data at
  +10 % and +25 % (65 % at +50 %, 49 % at +100 %) and overfills 1 842,
  1 548 and 1 019 of 2 038 LEBs on the way (+10, +25, +50 %). It cannot
  run in place. Off its special ratios, a 1.49× or 1.99× grow moves 98 %
  and overfills 1 998 or 2 018 LEBs.
- **Linear hashing** holds 1.00–1.01× until the store doubles.
- **Anchored jump** holds 1.00–1.10×, then 1.44× at +100 %, and leaves 46
  and 29 LEBs over capacity at +10 % and +25 %.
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
  the middle of the refill. Adding move-on-full gives 1.88× with q = 16
  and 1.93× with q = 32.

64 KB blocks, mixed payloads (118 LEBs):

| rule | full before | fill after +10 / +25 / +50 / +100 % | holds | written |
|---|--:|---|---|---|
| rehash | 76 % | 75 / 74 / 74 / 72 % | 1.10 / 1.23 / 1.47 / 1.92 | 187 / 178 / 136 / 110 % |
| anchored jump | 76 % | 77 / 75 / 73 / 68 % | 1.13 / 1.25 / 1.45 / 1.80 | 21 / 44 / 73 / 99 % |
| redirect, stream | 76 % | 87 / 84 / 80 / 73 % | 1.28 / 1.40 / 1.59 / 1.94 | 81 / 100 / 100 / 101 % |
| redirect, move-on-full | 98 % | 91 / 95 / 94 / 92 % | 1.03 / 1.22 / 1.44 / 1.89 | 101 / 412 / 566 / 788 % |
| **redirect, stream + move-on-full** | **98 %** | **97 / 96 / 95 / 93 %** | **1.10 / 1.24 / 1.46 / 1.91** | **195 / 237 / 268 / 319 %** |
| redirect q32, stream + move-on-full | 98 % | 98 / 98 / 98 / 97 % | 1.10 / 1.25 / 1.49 / 1.96 | 233 / 289 / 349 / 421 % |

On 64 KB blocks the writes are larger: every move rewrites a 64 KB home for
a sub-bucket of a few KB. Anchored jump resizes about as well as rehash and
writes far less than redirect. What it cannot do is move-on-full, so it
keeps the 76 % starting fill. After the refill, 27 / 41 / 53 / 65 % of
live ids are hosted (8 % before the grow).

### 5.2 Grow on demand

4 KB blocks, mixed payloads. The store is formatted at 509 LEBs, a quarter
of the device. Each time it is full it grows by 25 % of its size, up to
2 038 LEBs (7 grows) or 1 600 LEBs (6 grows).

| rule | final fill (2 038 / 1 600) | mean fill when full | moved | written | LEBs overfilled | erases per LEB |
|---|--:|--:|--:|--:|--:|--:|
| rehash | 44 / 45 % | 46 % | 3.30× | 4.78× | 390 | 1.5 |
| linear hashing | 48 / 40 % | 44 % | 0.42× | 0.59× | 0 | 0.2 |
| jump hash | 38 / 39 % | 38 % | 0.61× | 0.82× | 8 | 0.1 |
| anchored jump | 38 / 40 % | 41 % | 0.65× | 0.86× | 12 | 0.2 |
| epoch, new ids over all LEBs | 21 / 24 % | 33 % | 0 | 0 | 0 | 0 |
| redirect, greedy (a global heap, O(n0·q) RAM) | 57 / 56 % | 54 % | 0.96× | 2.37× | 0 | 1.9 |
| redirect, stream | 59 / 60 % | 56 % | 0.28× | 4.03× | 0 | 4.0 |
| **redirect, stream + move-on-full** | **80 / 82 %** | **83 %** | 0.59× | 6.60× | 0 | 6.3 |
| the same, with no per-LEB state (§7.5) | 80 / 82 % | 83 % | 0.59× | 6.53× | 0 | 6.3 |
| the same, a commit per move | 80 / 82 % | 83 % | 0.59× | 9.45× | 0 | 9.1 |
| redirect q32, stream + move-on-full | 83 / 84 % | 85 % | 0.46× | 7.98× | 0 | 7.9 |

- **Moved and written** are ÷ the final data, over the whole life of the
  store. Moved includes the moves of move-on-full.
- **LEBs overfilled** are summed over the grows. For rehash it is LEBs
  that the ascending in-place pass overfills on the way, as in §5.1. For
  the others it is LEBs a grow left over capacity.
- **Erases per LEB** count LEB rewrites (home commits, room-making and
  forced compactions) ÷ the final LEBs. Copies are appends.

The 6.60× is about 42 MB written over seven grows. That is about six
erases per LEB, about 12 800 rewrites, which is small against NOR
endurance. What it costs is time.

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
d=4 figure from 0.45 to 0.38. At a 1 % failure rate instead of the stop
rule, the d=4 fills are 81 % and 96 % (Experiment 0).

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
(`l1_bucketlog.md` §5.4a). Take one `blob_db` get at persondb's shipped
kvhash geometry, which walks 18 slots: 73 µs for the header, 18 × 72 µs for
the slot heads, then about 200 B of payload and the CRC, about 1 557 µs in
all. This is a derivation, not a measurement. A persondb map get makes two
`blob_db` calls, about 7 ms in all (`app_cbor_persondb/RESULTS.md`).

| case | reads | one get |
|---|---|---|
| today, or `CONFIG_BLOB_DB_REDIRECT=n` | header 16 B + walk + payload + CRC | ≈ 1 557 µs |
| option on, store without the feature bit | the same, after one flag test | ≈ 1 557 µs |
| store with the bit, id at home (moved or not) | the home header read as 16 + 2q = 48 B | ≈ 1 565 µs (+0.5 %) |
| store with the bit, id hosted | the same, then the host's 16 B header, then the host's walk | ≈ 1 638 µs (+5 %) |
| slot index, hit at home | 3 reads: slot head, payload, CRC; the cell stands for the table | ≈ 260 µs, unchanged |
| slot index, hosted id | home header, host header, then the host's walk: hosted ids get no cells (§7.8) | ≈ 1 638 µs, where a hit would take ≈ 260 µs |
| slot index, store with the bit: an update with the cursor known, or a miss at home | one 48 B header read where today there is none (§7.2) | +81 µs |

For a hosted id, the host's walk is taken as long as the home's would be.
Averaged over the live ids after a grow and refill (§5.1), a store with the
bit pays +1.6 / +2.2 / +2.9 / +3.5 % per get after a +10 / +25 / +50 /
+100 % grow on 4 KB blocks, without the slot index.

### 5.6 Code size of the rule

The resolvers' arithmetic alone, compiled with `arm-none-eabi-gcc -mcpu=
cortex-m33 -Os` (`resize/measure.sh`, `resize/resolvers.c`):

| resolver | bytes | 64-bit divisions |
|---|--:|--:|
| `id % n` (today) | 20 | 1 |
| linear hashing | 50 | 2 |
| sub-bucket redirect (after the header is read) | 54 | 1 |
| sub-bucket redirect, gated on the feature bit and the header magic | 92 | 1 |
| jump hash | 200 | 1, in a loop |
| anchored jump | 240 | 2 |

On a store without the bit, the gated resolver still executes one
division, the same as `id % n`. A division costs a few dozen cycles
against 72 µs per flash read.

### 5.7 What the model leaves out

- **Writes are inserts of fresh ids** with independent sizes. There are
  no rebinds and no growth of existing blobs. Large payloads (segments)
  are not modelled.
- **Byte accounting is simplified.** A LEB's capacity is its byte count;
  the write alignment and the 2 B CRC are in the slot size. Compaction is
  the only garbage collection.
- **The 4 KB payload cap.** The mixed workload caps payloads at 1 962 B,
  today's limit for a 3 968 B UBI LEB. A store with the bit is limited to
  1 946 B (§7.1); about 0.3 % of the payloads lie between.
- **The stop rule is not a fixed failure rate** (§5, Experiment 0). On
  4 KB blocks it fires near a 1 % rate (0.9–1.7 %). On 64 KB blocks it fires
  2–5 points of fill after the 1 % point, at 2.4 % for `id % n` and
  7.6 % for move-on-full. At a fixed 1 % rate the headline pairs are
  43 % / 81 % (4 KB) and 71 % / 96 % (64 KB), against 44 % / 82 % and
  76 % / 98 % at the stop rule.
- **Policies are simplified.**
  - The stream rebalance's projections are exact per LEB. The "no per-LEB
    state" variant, which a device with O(q) RAM would run, gives the
    same fills (§5.2).
  - Move-on-full picks its d candidates uniformly and judges them by live
    bytes.
  - Batched moves commit once per home per source, which needs the
    pending set of §7.4.
- **No time and no wear model.** "Written" is bytes; erases are counted
  only in §5.2.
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
    get, and a header read that the slot index skips today on its writes
    and misses at home (§5.5).
- **Code size.** The resize code (header kind, ownership, move, policies,
  grow and shrink) is the same in a fork and in an option. A product
  links one or the other, so a fork saves nothing. A product that wanted
  both would link the core twice: +8.9 KiB, the core's size as measured on
  2026-10-26, when `blob_db.c` had 3 787 lines (`app_footprint/RESULTS.md`).
  The core has grown since and was not measured again.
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
  the rebalance and the call that gives a store the feature bit. It works
  with either backend.
- `CONFIG_BLOB_DB_MOVE_ON_FULL`, default y under `REDIRECT`: move-on-full
  on the write path. A product that cannot take its worst-case latency
  (§7.5) turns it off and relies on the rebalance.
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
| **A. one blob_db, redirect behind Kconfig** (proposed) | unchanged when off, or on a store without the bit; with the bit +8 µs per get at home, +81 µs (+5 %) for a hosted id, +81 µs on slot-index writes and misses at home (§5.5) | +4–7 KiB when on (estimate) | none persistent | a store without the bit stays today's format; the bit is set only by an explicit call, never at format or by a write (§7.1) | **proposed** |
| B. a second, resizable implementation | as A | as A per image; +8.9 KiB if both are linked (the 2026-10-26 core) | as A | its own magic (D1), reformat to switch | rejected: twice the crash-critical code and tests, no gain (§6.1) |
| C1. a different allocator: one global log plus an id index | ≥ 1 more read per get (the index), 2 appends per update | a new core and a new crash proof | 12 B per blob in RAM (1.2 MB at 100 000 blobs), or an on-flash index with the same resize problem as the buckets | new format | rejected: breaks R2 (bounded reads per op) or P3 |
| C2. a FAT or extent allocator | a table walk | new core | bitmap | new format | rejected: a freed bit cannot be reused without erasing its block, and tail waste is about 3 MB at 100 000 blobs (`l1_bucketlog.md` appendix B) |
| D. an L0 shim: a resizable view under an unchanged blob_db | — | — | — | — | infeasible: UBI writes must rise within a LEB, and a volume reserves its full size, so a shim can neither remap nor thin-provision under an L1 that hashes by `n_pebs` |
| E. export, format at the new size, import | none | none in blob_db: export and import already exist in the shell. Their own size is not measured; the whole read-only blob_db shell measured +6 664 B (6.5 KiB) on 2026-10-26, before they were added, and import also needs `CONFIG_BLOB_DB_SHELL_ADMIN` | none | ids and the id counter preserved | **keep** as the offline route and the downgrade path (§6.3) |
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
  store with the bit to a build without the feature. For that, export and
  inspect must first enumerate every LEB and honour the ownership rule
  (§7.3). Today's export walks buckets 0 … n0 − 1 and takes the latest
  slot per id in each. On a redirected store it would silently omit the
  objects of `BDBR` homes and of hosts ≥ n0, and emit duplicate records
  and spurious `X id … -ENOENT` lines for unowned copies. It would not
  emit stale values, because payloads are read through `blob_db_read()`,
  which follows `loc(id)`.

## 7. Proposed design

### 7.1 Kconfig, format and feature bit

- **Kconfig.** `CONFIG_BLOB_DB_REDIRECT`, `CONFIG_BLOB_DB_MOVE_ON_FULL` and
  `CONFIG_BLOB_DB_RESIZE` as in §6.1. `REDIRECT` and `RESIZE` default n.
- **Feature bit.** `incompat` bit 3, `REDIRECT`. Bits 0–2 are
  `LARGE_PAYLOADS`, the reserved `PROTECTED` and `DELTA`. It owns no slot
  flag; it changes what a bucket header may be. It must be `incompat`: an
  older build would read a redirected home as unformatted and erase it.
- **Master header.** It records n0 (today's `n_buckets` field, unchanged
  in meaning: the homes) and log2 q.
- **How a store gets the bit: only by an explicit call.**
  `blob_db_redirect_enable()` performs the upgrade: two master rotations,
  whose writer side does not exist yet (phase 0, master-log open item 7).
  `blob_db_ubi_resize()` makes the call first. A product that wants
  move-on-full without resize makes it once.
  - A build with `REDIRECT` formats today's store, without the bit.
  - A write never sets the bit. On a store without it, move-on-full and
    the rebalance do nothing.

  So a store that is never given the bit stays byte for byte today's
  format, pays today's costs (§5.5), and stays readable by builds without
  the option.
- **Payload cap.** A home with a table has 2q B less room, and a rebind
  must still fit two slots in it. The enable call first checks
  `CONFIG_BLOB_DB_MAX_PAYLOAD_LEN ≤ (peb_size − 16 − 2q) / 2 − 14`. If the
  check fails, it returns `-ENOTSUP` and changes nothing.
  - With q = 16 the limit is 2 010 B on 4 KB flash_area sectors, against
    2 026 B today. That is below the `LARGE_PAYLOADS` default of 2 016 B
    (`lib/blob_db/Kconfig:181`), so such a product must lower its cap to
    use the feature.
  - On 4 KB UBI LEBs (3 968 B) the limit is 1 946 B, against 1 962 B
    today.
  - Mount repeats the check on every store with the bit, before the D21
    cap raise (`blob_db.c:1099–1140`). The existing check
    (`blob_db.c:866–884`) runs before the masters are read and assumes a
    16 B header.
- **Two counts in RAM.** Today one variable, `st.n_buckets`, is both the
  bucket count of the format and the volume's LEB count less 3. It splits
  in two:
  - **n0**, the homes. Mount loads it from the master header, and both ok
    masters must agree. `master_write_sector()` writes it
    (`blob_db.c:528`), and nothing refreshes it. `loc()`, the slot index,
    the root and the masters use n0.
  - **n_lebs**, the bucket LEBs now. It comes from the volume geometry
    (`blob_db.c:862`) and is refreshed after a resize. Every loop over
    LEBs and every bound uses it.

  §7.3 lists each use. If a refreshed LEB count reached `:528`, the next
  rotation would record it as n0, and every home would move.
- **Mount.**
  - On UBI with `RESIZE`, a store with the bit requires n0 ≤ n_lebs ≤
    q·n0. It uses every LEB of the volume and persists no count of its
    own, so a master that falls back to an older copy cannot disagree
    with the volume.
  - On flash_area, which cannot resize (its sector count comes from the
    partition size, `blob_db_store_flash.c:79`), mount keeps requiring
    n_lebs = n0, with or without the bit.
  - A volume shrunk behind blob_db's back is outside the contract, as
    today. A table that names a host beyond the volume makes the lookups
    of that sub-bucket return `-EIO`.
- **Hosts.** A host is any bucket of the volume, 0 … n_lebs − 1, homes
  included. Buckets n0 and above exist only after a grow.
- **Stores without the feature (D20).** A build with `REDIRECT` writes a
  store without the bit as today and never moves anything in it. Older
  builds keep reading it.

### 7.2 Mapping, header and lookup

- `h = id % n0`, `u = (id / n0) % q` (one 64-bit division, §5.6).
- **The `BDBR` header.** A home with at least one sub-bucket away has a
  `BDBR` header: today's 16 B header with that magic, followed by
  `host[q]`. Each entry is a little-endian u16 bucket number (LEB − 3),
  and `0xffff` means at home. The CRC covers the table. A home with
  nothing away keeps the 16 B `BDBH` header.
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
- **The slot index's shortcut.** Today `read_bucket_hdr()` and
  `bucket_cursor()` skip the header read when the index holds a cursor
  for the bucket (`blob_db.c:1504–1507`, `:1752–1759`). The cursor stands
  for "the header is valid".
  - On a store with the bit it would also have to stand for "nothing
    away", which a `BDBR` home contradicts. A write would append to the
    home while the table names a host, and be lost. The crash model's
    `index_cursor_skips_table` variant fails on every seed.
  - So on a store with the bit, a home's cursor never stands for its
    header. `loc()` reads the 48 B header unless the id itself has a cell
    at its home, which exists only while the id is at home (§7.8).
  - The cost is a header read where today an index-path write or miss
    makes none (§5.5).
- **Header states.** The header of the home and of the host has three
  states (CS-10):
  - valid: `BDBH` or `BDBR` with a good CRC;
  - absent: erased or invalidated, or a known magic with a bad CRC
    followed only by erased bytes;
  - corrupt: a known magic with a bad CRC, followed by programmed data.

  The middle case is a torn `format_bucket()`. That is the only header
  write that is not atomic, and it writes only `BDBH` into an erased LEB.
  - A corrupt home makes lookups of its ids return `-EIO`. Nothing
    formats it. Today a corrupt header reads as unformatted, and the next
    write formats the bucket. With redirect, that would also orphan every
    sub-bucket the home sends elsewhere.
  - A host's compaction keeps the slots of ids whose home is corrupt,
    because it cannot judge their ownership. Iterate and the doubt scan
    read those slots only to raise the id ceiling.
- **Limits:**
  - homes never move, so the store can never shrink below n0 + 3 LEBs;
  - a sub-bucket cannot span LEBs, so q · n0 bucket LEBs is the most the
    store can use, and the u16 table caps a host at bucket `0xfffe`;
  - with q = 16, a store with 509 homes can grow to 8 144 bucket LEBs
    (8 147 with the fixed LEBs).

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
count, or picks a bucket for an id must learn the rule. Line numbers are
`blob_db.c` unless stated. The reviews found these:

| site | today | with redirect |
|---|---|---|
| `st.n_buckets` | one count | n0 and n_lebs (§7.1); the rows below use n0 for placement and n_lebs for loops |
| `id_to_bucket()` (`:1275`) and its callers (get, size, read, exists, update, write, delete, segment probing, `seg_release_one()` `:3261`) | `id % n` | `loc(id)` |
| `bucket_hdr_valid()`, `read_bucket_hdr()` (`:1293`, `:1498`) | `BDBH` only | both kinds, three states (§7.2) |
| the index cursor in `read_bucket_hdr()` and `bucket_cursor()` (`:1504–1507`, `:1752–1759`) | stands for a valid header | never stands for a home's header on a store with the bit (§7.2) |
| `BLOB_DB_BUCKET_DATA_OFF` (16 uses in `blob_db.c`, 3 in `blob_db_inspect.c`) | a constant | `data_off` of the header just read |
| "unformatted → format" in `update_impl` (`:3899`), `seg_write_chunk` (`:3211`), `index_commit` (`:3459`) | formats an invalid header | formats only an absent header, never a `BDBR` or corrupt one |
| `write_impl()` (`:4633`), and any caller that staged data in the sector buffer | — | after a move-on-full, re-resolve `loc(id)` and stage again (§7.4) |
| maintain: `maint_reset()` (`:4961`), the preformat loop and its root (`:4974–5001`, flash_area) | `% n`, `< n`; formats an invalid header | n_lebs; formats only an absent header; the root is `loc(1)` |
| `compact_bucket()` (`:2672`) | keeps the latest version of every id | keeps only owned ids, reading the table of each foreign home represented in the LEB; keeps the slots of ids whose home is corrupt and the pending copies of a batch (§7.4); a home keeps its table |
| `for_each_live_slot()`, count, iterate (`:4261`, `:4336`, `:4374`) | buckets 0 … n−1 | every LEB, owned slots only; a move refuses a LEB that ends foreign or holds an unresolved delta chain (CS-10) |
| mount's root check (`:1162–1210`), `bind_root_empty()` (`:4829`), `erase_all`'s root skip (`:4915`) | bucket `1 % n`; formats it if the root is missing | `loc(1)` with n0; appends an empty root there if missing; never formats a valid or corrupt LEB (CS-1) |
| doubt scan `scan_bucket()` (`:685`, loop at `:1084`) | `BDBH` buckets 0 … n−1 | every LEB, both kinds; unowned slots may only raise the ceiling (otherwise ids could be reused) |
| `scratch_sealed_bucket()` (`:2744–2776`), `recover_compaction()` (`:2796–2825`) | bound by `n_buckets`, `BDBH` images | every LEB, both kinds (CS-3) |
| `seg_sweep()` (`:3315`, loop at `:3330`) | buckets 0 … n−1 | every LEB; checks ownership before tombstoning a segment (CS-6) |
| `invalidate_buckets()` for `erase_all` (`:4863`) | `BDBH` buckets 0 … n−1 | every LEB, both kinds |
| `format_whole_store()`, `blob_db_format()` (`:4753`, `:5085`) | the opened size | every LEB of the volume; n0 = LEBs − 3 at format; refreshes n_lebs after a resize (CS-7) |
| `store_open_and_validate()` (`:862`) | `n_buckets = n_pebs − 3` | sets n_lebs only; n0 comes from the master |
| `master_write_sector()` (`:528`) | writes `st.n_buckets` | writes n0, never n_lebs |
| master check (`:389`) | `n_buckets == n_pebs − 3` | on UBI with `RESIZE`, n0 ≤ n_lebs ≤ q·n0; otherwise as today (§7.1) |
| slot index (`blob_db_slot_index.c:74–77`; `blob_db_sidx_reset()` at `:910`, `:4756`, `:4912`) | `id % n` cells, every bucket | `blob_db_sidx_reset(n0)`: homes only, strict filter (§7.8) |
| inspect (`blob_db_inspect.c:76`, `:95`; `blob_db_core_state_get()` `:4407`) | `n_buckets`, buckets 0 … n−1 | `n_buckets` = n0, `n_sectors` = the LEB count; every LEB, owned slots only |
| shell export and import (`blob_db_shell_xfer.c:239–268`, `:420–450`) | buckets 0 … n−1, latest-wins per bucket | every LEB, owned slots only; import's "empty store" check covers hosts |
| shell (`blob_db_shell.c:111–115`, `:197`, `:237–241`, `:328–340`, `:401`, `:408`, `:469`) | capacity, stats, the listing and `bucket <bid>` bounded by `n_buckets`; a bucket's sector printed as `bid + n_sectors − n_buckets` | bounded by the LEB count; sector `bid + 3`; prints `loc(id)` |

### 7.4 The move

Moving sub-bucket (h, u) from A (its home or a host) to B (a host, or home)
runs under the blob_db lock:

0. **Check that h's new image fits.** It holds h's live slots kept under
   the old table, plus 2q B if h becomes `BDBR`, plus the copies when
   moving home. It must fit the LEB less what the scratch seal needs.
   Otherwise refuse the move with no I/O. Policies skip such candidates,
   as the simulation's `table_ok()` does.
1. **Clean and make room in B.** If B holds any slot of an id in (h, u),
   or has too little room for the sub-bucket's live bytes, compact B once,
   dropping unowned slots. Step 1 is required even without power cuts:
   without it, the sequence "move to B, move home, delete X, move to B
   again" resurrects X (the crash model's `no_step1`, §8).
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

**Batching: copies must survive until their commit.** Until its home
commits, a move's copies in B are unowned. Any compaction of B drops them:
a later move's step 1 or room-making, or an ordinary write. If the commit
then names B, the sub-bucket is lost. Two ways to batch safely:

- **commit each move before the next**;
- or **keep the batch's pending (h, u) → B set in RAM**, one entry per
  move of the batch, and have every compaction keep those ids' newest
  slots until the commit. Re-verify the copies just before a deferred
  commit.

A batch never spans calls: a call that moves commits everything it moved
before it returns, so ordinary writes never meet pending copies.

- The crash model checks both. A batch without the pending set fails on
  998 and 1 000 of 1 000 seeds; with it there is no violation (§8).
- The simulation's write figures assume a commit per home per source: one
  rewrite of each home a source touched. Committing each move instead
  writes 3.7–9.9× the data per grow on 4 KB blocks, against 1.05–1.73×
  (§5.1). So the pending set is the proposal.

**Buffers (CS-12).** No new buffer is needed. This is a design intent,
not yet shown in code.

- B's compaction in step 1 uses the sector buffer before anything of A is
  held.
- The copies are then streamed slot by slot from A's flash through the
  slot staging buffer, and through the DELTA cache with `BLOB_DB_DELTA`.
- Moving home builds h's image in the sector buffer and streams (h, u)'s
  slots into its tail. A walk of A for each id would be too slow, so
  moving home from a host first compacts that host: each id of (h, u)
  then has exactly one slot there, and one walk streams them all. With
  `BLOB_DB_DELTA`, the DELTA cache can hold A's image instead.
- A move-on-full runs inside a write. `write_impl()` and any caller that
  staged data in the sector buffer re-resolve `loc(id)` and stage again
  before appending.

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
  - Each source's moves commit, one rewrite per home touched, before the
    next source (§7.4).
- **Strict acceptance matters.** The sub-buckets a destination takes are
  the ones that receive the next ids. A destination filled past its target
  fills up early, not late.
- **RAM.** A fixed static block, reserved whenever `REDIRECT` is on:
  - q inflow values, the cursor, the pass, E_left and R_left;
  - the projections of the 8-LEB window;
  - the source's sub-bucket list, bounded (for example to 64 entries),
    with a re-read of the source when it overflows;
  - the batch's pending set (§7.4).

  It is O(q), and it is lost at a reboot (§7.6).
- **The per-LEB projection.** The simulation keeps one per LEB. A device
  recomputes it from flash when the cursor reaches the LEB. The gap is a
  hosted sub-bucket with inflow but no live slot yet: it is visible only
  in its home's table. Three options:
  - n_lebs bytes of RAM during the rebalance (2 KB for 2 038 LEBs). They
    cannot live in the sector buffer, which every pass and every move
    uses;
  - re-read the home tables;
  - accept the error. The simulation's "no per-LEB state" variant
    measures it: the same fills and writes, within noise (§5.2).

  The proposal is to accept the error.
- **I/O.**
  - A pass reads each LEB whole into the sector buffer: about 1.1 ms per
    4 KB LEB, 2.2 s for 2 038 LEBs; about 16.5 ms per 64 KB LEB, 1.9 s
    for 118.
  - Ownership adds one 48 B table read per distinct foreign home in the
    LEB, 81 µs each: up to about 4 ms more for a 4 KB LEB full of 64 B
    payloads.
  - Moves, and a re-read of the source when its list overflows, come on
    top.

**Move-on-full (on the write path, `CONFIG_BLOB_DB_MOVE_ON_FULL`).**

- **Trigger.** An append that does not fit its LEB L even after
  compacting L, which today is `-ENOSPC`.
- **Destination.** It picks d = 4 random LEBs other than L. The emptiest
  one, relative to its capacity, is the destination.
  - Emptiness is live bytes, as simulated. A walk of each candidate
    applies latest-wins, and ownership costs one 48 B table read per
    distinct foreign home in it.
  - The candidates are walked, never read whole, so L's image stays in
    the sector buffer.
  - The physical fill (the write cursor) would be cheaper, but it is not
    what was simulated.
- **What moves.** The largest sub-bucket served by L that fits there and
  leaves the destination emptier than L. The pending write counts if it
  belongs to that sub-bucket.
  - Its bytes come from L's image, just compacted and still in the sector
    buffer.
  - The per-sub-bucket totals are bounded by the slots a LEB can hold
    (about 49 on 4 KB) and fit on the stack. Above a bound, a second pass
    over the image does instead.
- **Then** it commits and retries the append once. If nothing fits, the
  result is `-ENOSPC` as today.
- **RAM.** O(1) beyond those totals.
- **Latency.** Today the worst case of a write is one LEB rewrite. With
  move-on-full it is four:
  - the compaction of L;
  - step 1's compaction of the destination;
  - the home commit;
  - a second compaction of L when the sub-bucket moved is not L's own.

  On top come d candidate walks and their table reads. On the DK's 64 KB
  NOR, an image program takes about 0.8 s (12.2 µs per byte in the DK
  flash model), and an erase up to a second (`blob_db.h:510–511`).
  - With UBI's atomic replace, four image programs take about 3.2 s while
    UBI's free pool lasts, plus an erase per LEB beyond it.
  - Through the scratch protocol, 12 erases and up to 8 image programs
    take up to about 20 s.

  A product that cannot accept that turns `CONFIG_BLOB_DB_MOVE_ON_FULL`
  off. It then relies on the rebalance, which loses the churn resistance
  of §5.4. Running move-on-full from a background call above a threshold
  is open (§12).

| | stream | move-on-full |
|---|---|---|
| when | a resize, or `blob_db_rebalance()` on request | a write that finds its LEB full |
| what it fixes | a grow's new LEBs are empty, and every old LEB is full at once | the imbalance of mixed sizes, and drift under churn |
| alone | erodes under churn (§5.4) | cannot use new LEBs when all old LEBs are full (§5.1, 64 B: 1.00×) |
| RAM | a static O(q) block | O(1) beyond L's per-sub-bucket totals |

Both are proposed; the measurements in §5 are for the pair.

**`blob_db_rebalance(budget)`** runs the stream rebalance in steps, under
the lock, until `budget` LEB rewrites are spent. It commits everything it
moved before it returns, so a step is at most one source's moves and their
commits. A cut between steps leaves a valid store with fewer moves done.
`blob_db_maintain()` is not used, because its contract bounds a step to one
erase (`blob_db.h:510–511`, `:526–528`, `:551–553`). A move erases up to 2
blocks with atomic replace, or 6 through the scratch protocol.

### 7.6 Grow (UBI)

`blob_db_ubi_resize(leb_count)` takes an absolute target. A relative "+k"
would strand LEBs after a cut. Under the blob_db lock:

1. **Validate, changing nothing.** Refuse unless:
   - target ≥ n0 + 3;
   - target ≤ q · n0 + 3;
   - target − 3 ≤ `0xfffe`;
   - the device keeps `BLOB_DB_UBI_SPARE_LEBS` free. The spares are
     blob_db's own pool for replaces.
2. **Bit.** If the store lacks `REDIRECT`, call `blob_db_redirect_enable()`
   (two rotations). Both master headers must carry the bit before the
   volume grows. A build without the feature, or a master fallback to a
   feature-less header, would otherwise meet a grown volume and refuse the
   store.
3. **Resize.** `ubi_volume_resize(vol, target)`. It is atomic, and the new
   LEBs read erased. Do not erase them: UBI has purged any stale copy.
4. **Refresh** n_lebs and the data size (CS-7). n0 does not change.
5. **Rebalance.** Run the stream rebalance at once, or leave it to
   `blob_db_rebalance()`. Until it runs, the new LEBs simply sit empty.

A cut after step 3 leaves a larger volume with nothing on its new LEBs:
valid, and the next mount uses them.

**After a reboot.** The rebalance's progress is in RAM and is lost.

- Mount does not detect an unfinished rebalance.
- The application calls `blob_db_ubi_resize()` with the current size, or
  `blob_db_rebalance()`, which starts again from pass 1.
- Until then the store is valid, only less balanced, and move-on-full
  covers part of the gap.

### 7.7 Shrink (UBI)

Shrinking to T LEBs. T counts volume LEBs, and a host is a bucket number,
so LEB T is bucket T − 3. T ≥ n0 + 3.

1. **Evacuate.** Move every sub-bucket hosted in a bucket ≥ T − 3
   somewhere below it, or home, with the same moves. If there is not
   enough room, stop with `-ENOSPC`. The committed moves stay, and the
   store is valid and still its old size.
2. **Verify.** In one locked section, read all n0 home tables and confirm
   that no host entry is ≥ T − 3, that is, none names a LEB ≥ T. That is
   n0 reads of 48 B, 81 µs each: about 41 ms for 509 homes. A policy must
   not target buckets ≥ T − 3 while the call runs (CS-8).
3. **Erase.** `blob_db_store_erase()` over each LEB ≥ T. On UBI that is
   `ubi_leb_erase()` (`blob_db_store_ubi.c:460–483`), not
   `ubi_leb_unmap()`. An unmapped LEB comes back with its old contents at
   the next attach, and a cut before step 4 would leave hosts' stale
   headers inside the volume.
4. **Resize.** `ubi_volume_resize(vol, T)`, which is atomic.
5. **Refresh** n_lebs.

A cut between steps 3 and 4 leaves erased LEBs at the end of a volume that
is still larger: valid, and a retry finishes. The LEBs given back go to the
device's free pool for another volume.

### 7.8 Slot index

The index (`blob_db_slot_index.c`) keys cells by id with a Fibonacci hash
(`:68–89`). It charges each cell to the bucket `bucket_of(id) = id % n`
(`:74–77`) and has no bucket field per cell. A cell is 12 B: a u64 id and a
u32 offset. Under redirect, the verified rules are:

- **Homes only.** `blob_db_sidx_reset(n0)` (`:207`) after the master is
  loaded, so hosts ≥ n0 are off.
- **Strict filter.** `note` and `learn` skip any id with
  `id % n0 != bid`, so a home that hosts foreign sub-buckets indexes only
  its own ids. Without the filter, 39/1000 seeds fail in the crash model.
- **Table changes forget the home.** Every table change rewrites h, whose
  rebuild purges h's cells. Moving home never appends into h (§7.4).
- **A cell at the home may skip the table.** It exists only while the id
  is at home. A home's cursor alone never skips it (§7.2).

Indexing every LEB, keyed as today, serves stale values: 284/1000 seeds
fail.

- **CLOCK does not prevent it.** CLOCK only refreshes cells that exist,
  and still fails 2/1000 seeds in the narrow configuration and 40/1000 in
  the wide one (§8).
- **One path needs no cut at all.** A move that stops at `-ENOSPC` after
  some copies leaves a cell pointing at the copy in B, while the table
  still names A.

The cost is that hosted ids always walk (§5.5). Indexing hosts needs a
bucket in each cell. A 16-bit bucket and a 16-bit offset fit in the
cell's 32-bit offset field. Each move must then forget source, destination
and home (§12).

### 7.9 Damage and reverts

blob_db consults UBI's damage report only for the two master LEBs
(`blob_db.c:1044–1049`). The backend's damage bitmap covers LEBs below 32
(`blob_db_store_ubi.c:64–71`, set in `on_event()` at `:102–111`, read at
`:518–524`). Today a bucket that UBI reverts to its previous copy loses
the writes since its last compaction, and deletes come back.

Redirect adds cross-LEB effects:

- **A reverted home** points back at the old location. The sub-bucket is
  then either lost, if A was compacted since, or served stale.
- **A reverted host** loses what was copied there.

Proposed for phase 4, which is optional:

- record each host's header generation in the table at commit, 2q B more,
  and refuse (`-EIO`) a host whose generation is lower;
- extend damage reporting to every LEB, and report rather than serve a
  reverted LEB that carries or hosts a redirect.

Both are open on RAM and header size (§12). **Phases 1–3 accept this new
loss mode as a residual risk** (short answer, §9).

### 7.10 API, seams and contracts

- **The contract (`blob_db.h`) is unchanged in what it guarantees.** Ids
  never change, moves are "internal reorganization" (`l1_blob_db.md` §2),
  and a get reads at most one more header. The mount documentation
  (`blob_db.h:141–143`, and the `-ENOTSUP` retval at `:165–167`) is
  amended like `l1_blob_db.md`: "another geometry" applies only to stores
  without the bit.
- **`blob_db_maintain()` is unchanged.** Its one-erase step stays.
- **A new header, `<app/lib/blob_db_redirect.h>`.** It holds
  `blob_db_redirect_enable()` and `blob_db_rebalance(budget)` (§7.5).
- **`<app/lib/blob_db_ubi.h>`.** Gains `blob_db_ubi_resize(uint32_t
  leb_count)` and an accessor for the device, so an application can
  create other volumes.
- Being outside the contract header, neither new call can be a dependency
  of a container (P6).
- **The store seam (`blob_db_store.h`).** Gains only
  `blob_db_store_resize()`. flash_area returns `-ENOTSUP`, unless the
  store occupies less than its partition (§12). Shrink's durable erase is
  the existing `blob_db_store_erase()` (§7.7).
- **Inspect and export.**
  - `blob_db_inspect_info` keeps `n_sectors`, the LEB count.
  - `n_buckets` becomes n0. Its comment, "id `i` lives in bucket
    `i % n_buckets`" (`blob_db_inspect.h:41`), becomes "homes; id i
    lives at loc(i)".
  - The export `H` line gains a field for the LEB count beside
    `buckets=`.
- **Contracts and documents to amend:**
  - `l0_flash.md` §2 and §6, so that `n_pebs` may change, but only through
    an L1-initiated resize;
  - `l1_blob_db.md`'s "another geometry gives `-ENOTSUP`", which now
    applies only to stores without the bit;
  - `doc/impl/l0_backends.md:145–151`, which says the volume takes the
    device's free LEBs less four spares and that its LEB count is
    identical on every boot;
  - the master field comments "must equal the device's"
    (`blob_db_internal.h:231`, `doc/impl/l1_bucketlog.md:178`, `:245`).
- **UBI backend.**
  - A Kconfig or mount parameter for the initial volume size (today: all
    free LEBs less the spares).
  - A fix to the comment in `open_volume()`.
  - The damage map of §7.9, in phase 4.

## 8. Crash safety

**The move is safe at the logical level.** `resize/crash_model.py`
(`CRASH_RESULTS.md`) is a randomised model:

- slot appends and LEB replaces are atomic;
- a power cut aborts an operation before one of its next primitives, then
  the store mounts, half the time with a doubt scan that refills the slot
  index;
- after every operation, every id's get and the iterate set are checked
  against what was acknowledged.

Each run is 1 000 seeds × 400 operations. A cut is armed on 15 % of the
operations. It fires only if the operation reaches that primitive, so
about 5 % of operations are actually cut in the narrow configuration and
3 % in the wide one. Two configurations:

- **narrow:** LEBs of 6 slots, a cut before one of the next 4 primitives,
  and the slot index reset at every `-ENOSPC`, as at a mount. About 32 %
  of updates end in `-ENOSPC`, which is why the wide one exists;
- **wide:** 10 slots, a cut within the next 8 primitives, and the index
  kept across `-ENOSPC`. About 7.5 % of updates end in `-ENOSPC`.

| variant | narrow | wide | what goes wrong |
|---|---|---|---|
| the proposed rules: with and without DELTA, with the strict homes-only index (with or without the cell fast path, on reads and writes), with homes as hosts, and with batches that keep their pending set | no violation | no violation | — |
| no step 1 | 252 fail | 663 fail | a deleted value comes back |
| verbatim DELTA copies | 1000 fail | 1000 fail | object unreadable |
| index over every LEB, keyed as today | 284 fail | 342 fail | stale value after a doubt scan |
| the same with CLOCK | 2 fail | 40 fail | stale value |
| index over every LEB, keyed by home | 316 fail | 361 fail | stale value |
| homes as hosts, index not strict | 39 fail | 37 fail | stale value |
| moving home by appends before the commit | 337 fail | 222 fail | stale value |
| home compaction keeping only its own ids | 1000 fail | 1000 fail | data lost |
| home compaction keeping foreign ids unchecked | 1000 fail | 1000 fail | an id is live twice |
| a batch whose compactions drop the pending copies | 998 fail | 1000 fail | data lost: the commit names a host whose copies are gone |
| the index cursor standing for a home's header on writes | 1000 fail | 1000 fail | a write lands in the home while the table names a host, and is lost |

Some failures are rare: the CLOCK variant fails 2 seeds in 1 000 in the
narrow configuration, so a run with fewer seeds can miss it. The script
marks such a result `UNEXPECTED`.

**What the model does not cover:**

- torn bytes inside a slot append, which today's slot CRC and
  `confirm_cursor()` already handle;
- a torn bucket header from `format_bucket()`. The slot CRC does not cover
  it; §7.2's rule (bad CRC over erased data is absent) does, and §10 tests
  it;
- UBI damage and reverts (§7.9);
- grow, shrink and `erase_all`;
- large-payload segments;
- byte sizes: a LEB holds a fixed number of slots.

**Cut points of a move:**

| cut | on the next mount | why it is safe |
|---|---|---|
| during step 1 (B's compaction) | B old or new | `compact_commit()` is atomic |
| during step 2 | the table names A; B holds some unowned copies | ownership; B's next compaction or a retry's step 1 drops them |
| after step 2, before the commit | the same | the same |
| inside a batch, before its commits | the tables name the old places; the pending set is gone with the RAM | as for step 2: the copies are unowned garbage |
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
| Code, `REDIRECT` + `RESIZE` on | **4–7 KiB**, an estimate, not built. An itemised count is about 730 lines: resolver and header kind 110, move 200, ownership in compaction, iterate and scan 110, upgrade and mount 90, resize and UBI seam 120, policies 60, slot index 40. At the 5.3–5.4 B per line that large payloads and the slot index measured, that is about 3.8 KiB. The reviews found work missing from the count: the data offset at 19 sites, DELTA materialisation in the move, segment probing and sweep, inspect and export, the split of the bucket count, the batch's pending set and the header-state rule. For scale, measured on 2026-10-26, when `blob_db.c` had 3 787 lines: the core 8.9 KiB, large payloads +4.3 KiB (4 428 B), the slot index +1.9 KiB (1 964 B). The core has grown since and was not measured again |
| Code, options off | 0: today's code |
| RAM | no persistent RAM. A static O(q) block for the rebalance and the batch's pending set (§7.5); move-on-full's per-sub-bucket totals of one LEB on the stack |
| Flash capacity | 2q = 32 B per home that redirects (0.8 % of a 4 KB LEB); the payload cap drops by q B (§7.1) |
| Get | +8 µs at home, +81 µs (+5 %) hosted; +1.6 to +3.5 % on average after a grow; with the slot index, hosted ids walk and index-path writes and misses at home pay +81 µs (§5.5) |
| Writes | each move copies its sub-bucket and rewrites its home: 1.05–1.73× the data per grow on 4 KB and 1.95–3.19× on 64 KB with the pending set, 3.7–9.9× on 4 KB with a commit per move; 6.6× over a life grown on demand (about six erases per LEB); 0.45× / 1.66× to reach 82 % / 98 % fill without a resize (§5) |
| Write latency | worst case four LEB rewrites instead of one when move-on-full runs: up to about 3.2 s with atomic replace, or 20 s through the scratch protocol, on the DK's 64 KB NOR (§7.5) |
| Mount | unchanged; a doubt scan covers every LEB of the volume |
| Grow | 2 master rotations once, then 1 counting pass + 1 totals pass + up to 2 sweeps (≈ 2 s of reads each on the DK, plus table reads for foreign homes) + the moves |
| Shrink | the evacuating moves + n0 header reads (about 41 ms for 509 homes) + one erase per LEB given back |
| Compatibility | the incompat bit is one-way: builds without `REDIRECT` refuse the store, even after a shrink back to n0. The route back is export, format and import (§6.3). Master-log §4.2 forbids clearing a bit except by a format |
| Residual risk | until phase 4, a UBI revert of a home or a host can lose or serve stale a whole sub-bucket (§7.9) |

## 10. Test plan (P8)

- **A test-only pre-redirected format** (in the spirit of
  `BLOB_DB_TEST_MASTER_LOG_CAP`). It formats a store already redirected:
  some sub-buckets away, hosts beyond n0, homes hosting foreign
  sub-buckets.
  - Run the existing suite over it: `main.c`, `torn_append`, `power_cut`,
    `foreign_slot`, `delta`, `maint`, `slot_index_clock`, the contract
    suite.
  - This is the cheapest way to cover every site of §7.3, because a missed
    site formats a home.
  - The tests that hard-code `id % n` stay valid on unredirected stores
    and need a `loc()` helper in this mode: `main.c`, `foreign_slot.c`,
    `delta.c`, `torn_append.c`, `power_cut.c` and `slot_index_clock.c`.
    Every test that calls `blob_db_inspect_bucket_get()` with `id % n`
    must use `loc()`. `maint.c`'s loops over `info.n_buckets` must loop
    over every LEB.
- **New scenarios,** on UBI unless stated:
  - `lib.blob_db.ubi.redirect`, plus `.large_payloads`, `.slot_index`,
    `.delta`, `.scratch_compaction` (atomic replace off) and
    `.master_log_tiny`;
  - flash_area with redirect and no resize;
  - the contract suite once on a redirected store.
- **Power cuts:**
  - at every primitive of a move, on both commit paths, and inside a
    batch before its commits. `power_cut.c` already cuts before every
    byte of the first 1 024 written and at a stride beyond, plus both ends
    of every run;
  - inside `format_bucket()` on flash_area and on UBI with atomic replace
    off, including the root bind of a fresh format: the torn header must
    read as absent and be formatted again;
  - during the upgrade rotations (reuse `master_log.c`);
  - between each step of grow and shrink.
- **Specific tests:**
  - **CS-1:** move the root's sub-bucket (1, 0), remount, check every id
    of home 1;
  - a batch of two moves to the same host, with a room-making compaction
    between them;
  - an update and a miss of a hosted id with the slot index on and the
    home's cursor known;
  - a move-on-full inside `blob_db_write()`, which must re-resolve
    `loc(id)` before appending;
  - a shrink that runs out of room;
  - a shrink cut after the erase;
  - a grow cut after the resize and before the rebalance, then a reboot;
  - a corrupt home header (lookups `-EIO`, nothing formatted);
  - export of a redirected store: every live id exactly once, no `X`
    records.
- **The crash model as a property test.** Port `crash_model.py` beside
  `power_cut.c`, driving the real code on `native_sim`.

## 11. Phases

| phase | content | depends on |
|---|---|---|
| **0. Prerequisites, for any L1 rule** | initial UBI volume size (Kconfig or mount parameter) and device access for other volumes; the `blob_db_store_resize()` seam; `l0_flash.md` §2/§6, `l1_blob_db.md`, `l0_backends.md` and the master-field comments amended; the feature-upgrade writer (master-log open item 7) | — |
| **1. Format and readers** | the `REDIRECT` bit and `blob_db_redirect_enable()`, the `BDBR` header and its three states, the n0 / n_lebs split, `loc()`, the ownership rule at every site of §7.3, the slot index rules and the cursor rule, the pre-redirected test mode. No mover yet: the riskiest part lands and is tested alone | 0 |
| **2. Move, move-on-full and the rebalance** | the move (§7.4) with the batch's pending set; move-on-full behind `CONFIG_BLOB_DB_MOVE_ON_FULL`; the stream rebalance at the same size, through `blob_db_rebalance()`. Works on flash_area too: this phase alone delivers the capacity gain of §5.3 (on 4 KB flash_area sectors with a payload cap of at most 2 010 B, §7.1) | 1 |
| **3. Resize** | `blob_db_ubi_resize()`: grow and shrink (§7.6, §7.7), which call the phase-2 rebalance | 2 |
| **4. Optional** | records commit, host generation in the table, slot index for hosts, damage map for every LEB (§7.9, §12) | 3 |

Before phase 2 is accepted, replay a real application's payload profile
(persondb, kvhash buckets) through the simulation. The gain of §5.3 depends
on it.

## 12. Open questions

1. **Is the capacity gain wanted on its own?** Move-on-full without resize
   takes 4 KB-block stores from 44 % to 82 % usable on the assumed mixed
   payloads, at 0.45× extra writes. It is phase 2 and needs no UBI change.
   Real payload profiles decide whether it matters (§3.5). On 4 KB
   flash_area sectors it needs a payload cap of at most 2 010 B.
2. **q.** q = 16 is proposed; log2 q is in the master, so it can be a
   per-product choice. With the proposed pair, q = 32 holds more on every
   workload: 1.15 / 1.29 / 1.54 / 1.98× against 1.10 / 1.23 / 1.48 / 1.95×
   on 4 KB mixed, and 1.96× against 1.91× at +100 % on 64 KB. It also
   leaves fewer ids hosted after small grows (13 % against 23 % at +10 %
   on 4 KB). It writes more (117–207 % per grow against 105–173 % on
   4 KB; 7.98× against 6.60× grown on demand), costs 32 B more per
   redirecting home, and lowers the payload cap by 16 B more.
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
   It needs the LEB count in use persisted, because the partition no
   longer gives it.
8. **The rebalance's per-LEB projection on the device** (§7.5). The
   simulation's "no per-LEB state" variant loses nothing measurable
   (§5.2), so the proposal is to keep none. A real profile with much
   churn could change that.
9. **Move-on-full tuning:**
   - its fullness test: live bytes, as simulated, or the cheaper write
     cursor;
   - the candidates right after a grow, for example biasing them towards
     LEBs the last grow added;
   - running it from a background call once a LEB passes a threshold,
     rather than on the write that fails, which would remove its
     worst-case latency from the write path;
   - its write cost on 64 KB blocks, where each move rewrites a 64 KB
     home.
10. **Restart after a reboot.** Mount does not notice an unfinished
    rebalance (§7.6). A cheap mount-time hint, such as LEBs beyond the
    highest host still empty while the store is above a fill threshold,
    could queue one.

## Appendix A. Reproducing the figures

```
python3 doc/proposals/resize/sim_resize.py > doc/proposals/resize/RESULTS.md      # 20 seeds, about 5 min on 4 cores
python3 -I doc/proposals/resize/crash_model.py --seeds 1000                       # narrow, a few minutes
python3 -I doc/proposals/resize/crash_model.py --seeds 1000 --cap 10 --cut-window 8 --no-enospc-reset   # wide
sh doc/proposals/resize/measure.sh                                                # needs arm-none-eabi-gcc
```

See `doc/proposals/resize/README.md` for the files and caveats.

## Appendix B. Review record

**First round.** The draft design, the simulation and the alternatives were
reviewed by three independent reviews. Each finding was then checked by a
separate verifier before it was used.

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
- **Design (crash safety).** The tags cited in §7 and §10:

  | tag | finding | where |
  |---|---|---|
  | CS-1 | the root check must read `loc(1)`, not `1 % n`, and never format a valid or corrupt LEB | §7.3 |
  | CS-2, CS-3 | every header site, compaction recovery included, must learn `BDBR` | §7.3 |
  | CS-4 | the slot index rules: homes only, strict filter | §7.8 |
  | CS-5 | copies must be materialised, not verbatim deltas | §7.4 |
  | CS-6 | the segment sweep must cover every LEB and check ownership | §7.3 |
  | CS-7 | `erase_all` and format must cover every LEB; the RAM geometry must be refreshed after a resize | §7.3, §7.6 |
  | CS-8 | shrink must verify every table, then erase durably | §7.7 |
  | CS-9 | grow takes an absolute target, after the upgrade | §7.6 |
  | CS-10 | three header states; a move refuses a LEB that ends foreign or holds an unresolved delta chain | §7.2, §7.3 |
  | CS-11 | copies go through `confirm_cursor()` and are read back | §7.4 |
  | CS-12 | the buffer plan of the move | §7.4 |
  | CS-13 | UBI damage and reverts | §7.9 |
  | CS-14 | the ownership rule must be generic, homes included | §7.3 |
  | CS-15 | the contract amendments | §7.10 |
- **Alternatives.** The fork and a different allocator were weighed and
  rejected (§6). Export, format and import was kept as the offline route,
  once it honours ownership.

**Second round.** The revised document was reviewed again on four
dimensions (design, figures, citations, and whether it answers the
questions asked), with every finding verified independently. It found
one blocking design error and changed:

- **Design.**
  - Batched moves could lose data when a later move compacted the same
    host before the commit. Batches now keep a pending set, and the crash
    model has batch variants (§7.4, §8).
  - The slot index's cursor shortcut would have skipped a home's table on
    writes; now a cell, never a cursor, stands for the table (§7.2, §8).
  - A torn `format_bucket()` would have read as a corrupt home forever;
    now a bad CRC over erased data is absent (§7.2).
  - One rule for the bit: only an explicit call sets it (§7.1).
  - The RAM bucket count splits into n0 and n_lebs, with every site
    listed (§7.1, §7.3).
  - Move-on-full's worst-case latency, its Kconfig switch, and what its
    choices read (§7.5).
  - The rebalance runs from its own call, since `blob_db_maintain()`
    bounds a step to one erase (§7.5, §7.10).
  - The rest: the RAM and I/O of the stream; flash_area mount keeps the
    equality; moving home from a host; re-resolving after a move-on-full;
    validation before the upgrade; step 0; the restart after a reboot;
    the payload cap with a 48 B header; the shrink's units.
- **Figures.**
  - The stop rule is now measured (Experiment 0). Its bias differs
    between rules, and the old caveat had it the wrong way round on 64 KB.
  - The §3.5 decomposition is reproducible.
  - "Moved" counts to the end of the refill.
  - Rehash's in-place overfill is reported in §5.2, and erases are
    counted.
  - q = 32, a commit per move and "no per-LEB state" were run with the
    proposed pair.
  - Code sizes use KiB and say when they were measured. The gated
    resolver is measured (92 B), and the crash model prints its cut and
    `-ENOSPC` rates.
- **Citations.** Line numbers checked and corrected. The amendment list
  gained `l0_backends.md`, the master-field comments, `blob_db.h`'s mount
  documentation, the shell sites and the inspect header. The proposed
  `discard()` seam was dropped: `blob_db_store_erase()` already erases
  durably on UBI.
- **Answers.**
  - The two follow-up questions are now answered in the short answer:
    what a resize adds, what a get pays, and how grow and shrink differ.
  - Anchored jump's verdict now gives its real reason.
  - The UBI-revert loss mode is listed as a residual risk.
  - The phase table puts the rebalance in one phase.
