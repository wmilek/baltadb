# Implementation design — `ctxn` transactions over containers (L2)

Status: draft · **Implemented** for `kvhash` and `logring`, off by default
(`CONFIG_BLOB_CONTAINERS_TXN`) · describes `lib/containers/ctxn/ctxn.c`. The
contract is in `include/app/lib/containers/ctxn.h`; the `blob_db` transaction
below it is described in `doc/proposals/2026-12-23-blob-db-transactions.md`.

---

## 1. What it is for

An operation of an application usually changes several containers: an entry in
one map, its reverse in another, a counter, a log record. A `ctxn` makes the
calls one step with respect to a power cut:

```c
rc = ctxn_begin();
if (rc == 0) {
        /* any kvhash and logring calls, and ctxn_update() of own blobs */
        rc = ctxn_end(rc);      /* commits, or undoes everything if rc != 0 */
}
```

A `blob_db` transaction alone already gives that. `ctxn` adds a buffer in RAM
that holds writes back until the commit, to pay for the transaction by writing
less.

## 2. How it works

**Write-back.** `ctxn_update()` copies the payload into the buffer
(`CONFIG_BLOB_CONTAINERS_TXN_BUF_SIZE`, 4 KB by default). A later update of the
same blob replaces the copy, so at the commit the blob is written once. Reads
through `ctxn_*()` look there first.

**A full buffer** gives up the oldest clean copy, else it writes the oldest held
blob as a slot of the open `blob_db` transaction. The group stays atomic
whatever its size.

**Clean copies** (`CONFIG_BLOB_CONTAINERS_TXN_CACHE`). `ctxn_load()` keeps what
it read in the free part of the buffer. The copies are valid because the
transaction holds the `blob_db` lock: no other thread can change the blobs. They
go when the group ends.

**One blob.** A group whose only write is one update that still waits is
committed by that update (`blob_db_txn_commit_update()`). One update is atomic by
itself, so it writes no transaction record. A delete, or a write that did not
wait, does need the records.

**Containers** call `ctxn_*()` in place of `blob_db_*()`. Outside a group, and
without the option, those are the same calls, and a build that never opens a
group does exactly the same flash operations as one without the option. The
order of a container's writes does not change, so it is as crash safe outside a
group as before.

**Handles.** An open `logring_t` runs ahead of the log's root blob. When a
transaction is undone, the flash goes back and the handle would not. `blob_db`
therefore keeps a number that changes with every undo, mount and format
(`blob_db_txn_undone()`). A handle remembers the number it was read under, and
on a difference the next call opens the log again. This needs no list of
handles, writes to no memory that the caller may have reused, and covers handles
opened inside the group and transactions begun with `blob_db_txn_begin()`.

## 3. Cost

A group costs three master records, 4 bytes more in each slot, and its share of
the master sector's erase: on 4 KB sectors, one erase in about 25 groups. No
slot written inside a transaction is a delta.

Measured by replaying a recorded request stream on `native_sim` and counting
flash operations: 2,000 inserts, each of which looks up a map, advances a counter
in a small blob of its own, and sets an entry in that map and one in a second
map. A request makes one insert or ten, rewrites one more small blob, which has
usually not changed, and appends one log record. Each request is one group. The
store has 4 KB sectors, runs on UBI, and has every bucket erased beforehand.

The numbers are ms per insert, modelled from the counts with the costs per
operation that `app_perf_l0/RESULTS.md` measured on a serial NOR (a read 66 µs
and 0.26 µs/B, a write 157 µs and 12.2 µs/B) and 58 ms to erase 4 KB. They
contain no CPU time, and have not been measured on a device. Each is the mean of
10 runs that place the blobs differently. The differences between columns have
the same sign in all 10, except where marked with ≈.

| Options of both builds | Inserts per request | Without groups | With groups | |
|---|--:|--:|--:|--:|
| default | 10 | 14.3 | 11.6 | −19 % |
| read shortcuts, unchanged writes skipped | 10 | 12.9 | 10.6 | −18 % |
| the same and delta slots | 10 | **8.1** | 10.6 | **+31 %** |
| default | 1 | 22.0 | 26.4 | +20 % |
| read shortcuts, unchanged writes skipped | 1 | 14.7 | 19.2 | +30 % |
| the same and delta slots | 1 | **9.7** | 19.2 | **+97 %** |

The same inserts, with new keys, into a store that has been in use long enough
for its log to wrap:

| Options of both builds | Inserts per request | Without groups | With groups | |
|---|--:|--:|--:|--:|
| default | 10 | 19.2 | 12.3 | −36 % |
| read shortcuts, unchanged writes skipped | 10 | 14.2 | 9.3 | −34 % |
| the same and delta slots | 10 | **9.5** | 9.3 | ≈ −2 % |
| default | 1 | 37.1 | 40.6 | +9 % |
| read shortcuts, unchanged writes skipped | 1 | 18.8 | 23.1 | +23 % |
| the same and delta slots | 1 | **12.6** | 23.1 | **+84 %** |

What this says:

- **A group saves only what repeats inside it.** With ten inserts that is the
  counter, written once and not ten times, and the directories, read once. With
  one insert nothing repeats: the group buys atomicity, for about 4 ms without
  delta slots and about 10 ms with them.
- **Delta slots are worth more than write-back here**, and a transaction turns
  them off. A build that has them on gets slower with groups, or stays about the
  same in a store that has been in use.
- **The rows with delta slots depend on the flash.** With half the cost per
  written byte, their four changes are +25 %, +94 %, −13 % and +72 %, in the
  order of the tables; with an erase of 120 ms, +52 %, +139 %, +11 % and
  +123 %. The other rows move by seven points at most. Only ten inserts in a store
  that has been in use can come out either way.
- **Buffer.** With ten inserts, 1 KB gives about three quarters of what 4 KB
  gives, and 8 KB adds almost nothing. With no buffer a group costs more than it
  saves.
- **The first write to a bucket erases it**, once in the life of a store. On a
  store whose buckets were not erased beforehand this adds about 50 ms per
  insert to every row, with groups or without. `blob_db_maintain()` can do it
  ahead of time.

## 4. Limits

- **Format.** Transactions are a feature of the store, chosen when it is
  formatted. On a store without it `ctxn_begin()` returns `-ENOTSUP`, and the
  caller can make the same calls without a group.
- **Room.** Until the commit a bucket holds old and new versions side by side,
  and deleting frees nothing. `logring`'s out-of-space backstop therefore does
  not run inside a transaction: it would drop the whole log without gaining a
  byte. Repeating a group that got `-ENOSPC` helps only if its new ids land in
  buckets that have room. Else the calls have to be made without a group, where
  they are not one step any more, and where each can still get `-ENOSPC`.
- **Time under the lock.** The library lock is held from begin to end, so other
  threads wait for the whole request. In the runs above with delta slots built
  in, modelled:

  | One group of | Store | Median | 95 % within | Longest |
  |---|---|--:|--:|--:|
  | 10 inserts | erased beforehand | 0.08 s | 0.34 s | 0.67 s |
  | 10 inserts | in use | 0.06 s | 0.23 s | 0.41 s |
  | 10 inserts | not erased beforehand | 0.54 s | 1.2 s | 1.4 s |
  | 1 insert | in use | 0.01 s | 0.10 s | 0.40 s |

- **Time to undo.** Undoing a group that wrote rewrites every bucket it wrote to:
  at least one erase per bucket on UBI and up to three on the raw partition, in
  the abort, or in the mount after a power cut. For ten inserts that is some 30
  buckets: 2 s on UBI and 6 s on the raw partition with 4 KB sectors. With 64 KB
  sectors, at the times that the transaction proposal quotes (§7), it would be
  about 20 s and 80 s, added to the boot after a cut.
- **An abort that wrote nothing** costs no write, but each open log is read again
  from its last checkpoint when it is next used: up to 32 records with the
  default interval, about 14 ms.
- **Lock order.** An application lock that serializes a container has to be taken
  before `ctxn_begin()`. Taken inside, it deadlocks with a thread that holds it
  and waits for `blob_db`.
- **Ids after an undo.** The next record of a log gets the id that the undone one
  had. An id or cursor position must not leave the device before the commit.
- **Not converted:** `rootreg` and `kvdb` calls and `blobfs` go to `blob_db`
  directly. Inside a group they are part of the transaction, but do not wait in
  the buffer, and a blob they touch may not have been written, or read with
  `ctxn_load()`, through `ctxn` in the same group.
- **`-EIO` with large payloads.** A group whose only write replaces a payload of
  several slots can return `-EIO` with the new value in place, as
  `blob_db_update()` can.

## 5. What would change the result

Measured with prototypes that replay the stream correctly but have had no
power-cut tests, on the build with delta slots, against that build without
groups:

| Change | 10 per request: erased / in use | 1 per request: erased / in use |
|---|--:|--:|
| groups as they are | +31 % / ≈ −2 % | +97 % / +84 % |
| groups, delta slots allowed inside a transaction | −17 % / −35 % | +46 % / +29 % |
| no groups, `kvhash` without directories | **−49 % / −31 %** | **−37 % / −21 %** |
| both | −59 % / −56 % | +12 % / +16 % |

- **Delta slots inside a transaction.** The format leaves them undefined because
  a delta names its base by offset. Compaction inside a transaction keeps the old
  version and the new one, and both can grow when their deltas are written out in
  full, so it needs a bound that is checked before the slot is written.
- **`kvhash` without directories.** A map reserves one range of ids when it is
  created and finds a bucket by arithmetic. As long as keys and values are
  stored in the bucket, which is the default, a set is then one blob: it needs
  no directory write, no transaction to be atomic, and leaves no orphaned
  bucket. The cost moves to `next`, `count` and `destroy`, which ask for every
  bucket id. It needs an L1 call that allocates consecutive ids.
- **Fewer master records.** The three records and their share of an erase are the
  whole price of a commit. With write-back, a group that fits the buffer is known
  in full before its first slot is written, which may allow a cheaper commit.

## 6. Tests

`tests/lib/containers/ctxn`: the power is cut in the flash simulator, at every
erase and at some 400 places in the bytes of a group that touches two maps, a
counter and a log, with and without a compaction inside, and during an abort.
After the mount the store has to equal the state before the group or after it,
whole and without a blob that nothing refers to, and to go on working through the
handle that was open. A random history of groups, single calls, aborts, remounts
and cuts runs against a model. The suite runs with no buffer, a small one and the
default, without clean copies, with keys and values in blobs of their own, on UBI
and on the raw partition, with delta slots, and in a protected store.
