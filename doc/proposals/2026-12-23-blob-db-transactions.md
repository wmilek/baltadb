# Design change proposal — transactions in `blob_db`

Status: **proposal** · 2026-12-23
· Target contract: `doc/layers/l1_blob_db.md` (§2, §4; **amends decision D6**, §5.6)
· Target implementation design: `doc/impl/l1_bucketlog.md` (§3.1, §3.3, §5.1, §5.6, §6)
· Builds on: PR #131 (protection on major 5), which should merge first (§5)
· Evidence: `doc/proposals/transactions/` (crash model and its results)
· Governed by `doc/principles.md`

**The ask.** After a transaction starts, several `blob_db` operations can be
made. If power is cut before the commit, none of them exist. The suggested
mechanism is a counter that tells valid entries from invalid ones. The design
must work with the protection feature and use the existing feature schema.
Backward compatibility does not matter. The question to answer first: does
this make the upper layers simpler?

**Short answer.** Yes, and the counter works. The master record gains one
32-bit transaction counter, and a slot written inside a transaction carries
the transaction's number. A commit is one master record. There is no journal
and nothing to replay: a rollback removes the numbered slots, and the versions
before them are the newest again.

Three things have to be added to the bare counter, and leaving any of them out
loses data in the crash model (§4):

1. An interrupted transaction's slots must be **removed before the next
   transaction starts**. With only the test "number ≤ last committed", they
   become valid as soon as a later transaction commits.
2. **Compaction must keep both versions** of an id while a transaction is open.
3. The commit must be **written twice**. It decides the fate of many ids, so
   one rotten record must not undo it.

In the upper layers, transactions replace the intent machinery of the model
containers and of blobfs, close the crash leaks that violate P7 in kvhash,
kvdb, blobfs and persondb, and make blobfs renames across directories
possible. `rootreg` and single-key updates gain nothing and should not use
them (§6).

---

## 1. Why D6 can be reopened

D6 rejected a transaction API because "it would require an internal journal
with mount-time redo", mandatory for every client. That is true of a redo log.
It is not true here:

- The bucket log already keeps the old version of an id until compaction. The
  store has its undo information for free, so nothing is written twice.
- Mount does no redo. It removes slots, and only after a cut inside a
  transaction. This is the shape `seg_owner` and its sweep already have.
- A client that starts no transaction writes the same bytes as today, and the
  feature is off by default (P4).

D6's other half stands: `multi_*` calls remain unordered sets of independent
operations.

The other argument for change is that client discipline has not delivered P7
("no permanent leak"). kvhash (`kvhash.c:1138`), kvdb (`kvdb.c:120`), blobfs
(`blobfs.c:469`, `:555`, `:593`) and persondb (FINDINGS B8) each document a
window where a cut strands blobs until a format.

## 2. The interface

```c
int blob_db_txn_begin(void);
int blob_db_txn_commit(void);
int blob_db_txn_abort(void);
```

Behind `CONFIG_BLOB_DB_TXN`, default `n`.

- **Between begin and commit**, `alloc_id`, `get`, `update`, `pwrite` and
  `delete` work as usual, and reads see the transaction's own writes.
- **After a cut before commit returns**, either all of it exists or none. If
  commit had not been called, none of it exists.
- **Isolation.** The transaction holds the library lock from begin to the end,
  so no other thread sees uncommitted data. Other threads' `blob_db` calls wait
  meanwhile, so transactions should be short.
- **Nesting** counts depth. A `kvhash_set()` that uses a transaction can run
  inside an application's transaction, and only the outermost commit commits.
  An inner abort dooms the outer one: its commit rolls back and returns
  `-ECANCELED`.
- **Ids** allocated in a rolled-back transaction are burned, as they are after
  a cut today.
- `format`, `erase_all`, `unmount` and `maintain` return `-EBUSY` inside a
  transaction.
- **If commit cannot write its record**, it retries with a rotation. If that
  fails too, it returns `-EIO` and the store refuses writes until a remount,
  which decides the outcome.

Rules for callers:

- **RAM copies of store state are stale after an abort.** A `logring` handle
  that appended inside the transaction must be reopened.
- **Do not take another library's lock inside a transaction** if that library
  calls `blob_db` while holding it. Today that is only the Zephyr `fs_*`
  adapter for blobfs; `blobfs_*` itself is fine.
- **Abort is for errors, not control flow.** It rewrites buckets (§7).

## 3. The mechanism

### 3.1 Format

| What | Where | Note |
|---|---|---|
| Feature `TXN` | `incompat` bit 4 | set at format; bit 3 is taken by PR #135 |
| Slot flag `TXN` | slot flag bit 6 | owned by the feature, as the registry requires |
| `txn` number, 4 B | in the slot, between the id and the nonce or payload | only in slots with the flag |
| `tx_seq`, 4 B | master record bytes 40..43 (`reserved2`) | inside the CRC, and inside the MAC in a protected store |

The number is slot overhead, not payload, exactly like the stored AEAD nonce.
`val_len` keeps its meaning, so `TXN` combines freely with `TOMBSTONE`,
`INDEXED` and `SEGMENT`. The largest payload a bucket can rebind drops by
4 bytes in a store with the feature.

`tx_seq` says whether a transaction is open: **even** means none is, **odd**
means transaction number `tx_seq` is.

### 3.2 One transaction

```
begin      nothing is written; the lock is taken
1st write  master record: tx_seq = T (odd)          the window opens
           slot, flag TXN, number T
others     slots, flag TXN, number T
commit     master record: tx_seq = T+1 (even)       <- the commit point
           the same record again                     commit returns
```

Every master record carries the current `tx_seq`, so a ceiling update in the
middle of a transaction changes nothing.

The first write rotates the master log if fewer than about 8 records are left.
The begin and closing records then stay in one sector, and losing that sector
falls back to a state from before the transaction, not from inside it.

### 3.3 Which slots count

> A slot counts unless its number equals the odd `tx_seq` of the newest master
> record, and that transaction is not the one this session has open.

- **Reads** are unchanged when no transaction is dead: every slot counts, and
  the newest one wins. Inside a transaction its own slots are the newest, so it
  reads its own writes.
- **Compaction with T open** keeps, for each id, the newest slot from before T
  and the newest slot of T, tombstones of T included. The other slots go as
  they do today. Numbers stay in the slots, so compaction in AUTH mode still
  copies slots byte for byte.
- **Rollback**, at abort or at mount, compacts every bucket that holds a slot
  of T, dropping those slots. Then a record with `tx_seq = T+1` closes the
  window. The result is never larger than the bucket was, so it cannot fail for
  space, and a second cut only repeats it.

### 3.4 Mount

After `recover_compaction()`, with `tx_seq` from the newest record that
verifies:

1. **Odd, and at most one bad record after it:** roll T back (§3.3).
2. **Odd, and two or more bad records after it:** T had committed. A cut tears
   only the last record, so the first bad one was once whole. Close T forward.
3. **Even, but the newest record is the only one with this value:** append it
   again. A cut between the two closing records leaves this.
4. **In doubt** (§3.5 of the master-log proposal): the bucket scan that already
   raises the id ceiling also raises `tx_seq` above every number it finds.
   Slots with a higher number than the master knew stay: the record that closed
   their transaction is what was lost.

If a bucket cannot be compacted because it is damaged or holds a foreign slot,
its dead slots stay ignored by the rule in §3.3, the store keeps working, and
the next begin returns `-EIO`.

## 4. Evidence: what the counter needs

The crash model runs random histories, cuts power at random writes (recovery
included), and checks every read after mount. Out of 40 000 histories per cell,
these ended in a forbidden state:

| Variant | cuts only | + 1 rotten record | + 2 rotten records | + 1 lost master sector |
|---|---:|---:|---:|---:|
| **As proposed** | 0 | 0 | 0 | 0 |
| Bare counter: valid if number ≤ committed, nothing removed | 29516 | 29530 | 29505 | 29490 |
| Compaction unaware of the open transaction | 3083 | 3214 | 3104 | 3058 |
| One closing record | 0 | 23282 | 0 | 0 |
| Mount does not complete the pair (§3.4 rule 3) | 0 | 95 | 0 | 0 |
| Two bad records still roll back (§3.4 rule 2) | 0 | 0 | 22059 | 0 |
| Begin does not reserve log room (§3.2) | 0 | 0 | 2112 | 4932 |

- "Number ≤ committed" **with** removal passes too. The two tests are
  equivalent once dead slots are removed; §3.3 uses equality because it needs
  no ordering.
- The model found rule 3 of §3.4. The first version of this design did not have
  it.
- **Why one record is not enough.** If the only commit record rots, mount sees
  T as open and removes its slots. Compaction may already have dropped the
  versions before T, and then the ids are gone, not merely old.

## 5. Protection

The design adds no new cryptography, no key and no nonce source.

| PR #131 rule | With transactions |
|---|---|
| The record MAC covers bytes 0..43 | `tx_seq` is at 40..43, so it is covered already |
| AEAD authenticates every clear byte before the ciphertext | the number is one of them; it needs no decryption to find a transaction's slots |
| AUTH tags the slot head and the payload | the tag input must be extended to include the number |
| An appended slot's nonce comes from `seq`, and its ceiling never goes down | unchanged; a rollback does not lower a ceiling, so no nonce repeats |
| Compaction reseals under a fresh random base | rollback is a compaction, so it does too |
| Compaction drops a tombstone only if it authenticates | the same for a slot of T: one that does not authenticate is kept and reads `-EIO` |

**What an attacker gains.** Atomicity holds against power cuts and single
faults, not against someone who can write the flash. Without the key they
cannot write a commit record that verifies. But §3.4 keeps a transaction whose
records are damaged (rules 2 and 4), because dropping it could lose committed
ids. Someone who cuts power in the middle of a transaction and then damages its
records can therefore make the finished part of it stay. Every value read is
still one the device wrote. This is the same class as a limit the protection
proposal already accepts: clearing bits in an id's newest slot rolls that id
back one version, so an attacker can already mix versions across ids. A
stricter choice for protected builds is open decision 4.

**Order of work.** PR #131 introduces the helpers that compute slot size,
payload offset and CRC offset from the flags. The number is one more term in
them. Building transactions on `main` first would mean doing that refactoring
twice.

## 6. Does it simplify the upper layers?

Lines are code lines, without comments and blanks, in functions that exist only
to recover from a crash.

| Layer | Today | With transactions | Verdict |
|---|---|---|---|
| Model map (`l1_model_container.md`) | intent blob, 5-step protocol, roll-forward or back: 105 of 410 lines. Insert is 5 slot writes | no intent, no recovery, no abort path. 3 slot writes + 3 records | **much simpler** |
| Model list | the same: 100 of 504 lines. Insert is 6 slot writes | 4 slot writes + 3 records; both link directions change together | **much simpler** |
| blobfs | rename intent in the superblock, finished at mount and before each unlink or rename: 66 of 690 lines, plus the setup in `blobfs_rename()`. Three windows orphan a blob or a Map | rename is one `set` and one `del` in a transaction. The windows close. The recovery reason for `-EXDEV` goes | **much simpler** |
| persondb | person record and card index in a fixed order, opposite for assign and revoke, plus redo logic; creation leaks 17 Maps on a cut (B8, major) | order stops mattering for safety; creation is all or nothing | **simpler, and fixes B8** |
| kvhash | a new bucket, a spilled value and a two-level create can leak on a cut | the leaks close. Only the `undo:` path goes | **correct, slightly simpler** |
| kvdb | creation can orphan the structure | closes | **correct, same size** |
| logring | eviction intent inside the root, which already costs no extra write | could go, but works | little gain |
| rootreg, single-key `set` | one `update`, already atomic | nothing; a transaction would only add 3 records | **do not use it** |

A model map insert becomes:

```c
rc = blob_db_txn_begin();
if (rc == 0) rc = blob_db_update(kid, key, klen);
if (rc == 0) rc = blob_db_update(vid, val, vlen);
if (rc == 0) rc = list_store(&l);
return txn_end(rc);           /* commit on 0, else abort and return rc */
```

**Where the complexity goes.** It moves into `blob_db`: the slot walk,
`slot_superseded()`, `build_compacted_image()`, the master commit and mount all
learn about it. That is one implementation with one set of crash tests, in
place of one per container.

**Large `destroy` calls** keep their resumable stamp. One transaction over
thousands of blobs would touch every bucket, and undoing it would rewrite them.

**Open PRs.** PR #126 has two halves: the fixed-size superblock stays useful,
and the separate intent blob would be removed again. PR #134 (`seq`) commits
with one write per mutation and does not need this.

## 7. Cost

| | Cost |
|---|---|
| No transaction in use | no extra flash writes; feature off: no code |
| A committed transaction | 3 master records (48 B each, 64 B protected), no erase, plus 4 B per slot |
| Log rotation (one erase) | every 27 transactions on 4 KB sectors, 454 on 64 KB (20 and 340 protected) |
| Rollback, at abort or mount | one pass over the slot headers, and **one bucket rewrite per bucket touched** |
| RAM | the counter, the depth and a flag: a few bytes, independent of the transaction's size (P3) |

- **Rollback is the expensive case.** A 64 KB erase takes about 0.5 s on the
  nRF5340-DK's flash (`app_perf_blob_db/RESULTS.md`). A cut inside a
  transaction that touched three buckets adds about 1.5 s to the next mount.
- **Space.** Until commit, a bucket holds both versions of every id the
  transaction changed there. A nearly full bucket can return `-ENOSPC` where
  separate updates would have fitted, and the caller then aborts.

## 8. Rejected alternatives

- **Redo journal.** Writes every payload twice and needs replay. This is what
  D6 rejected.
- **Collect the writes in RAM and flush at commit.** Unbounded RAM (P3), and
  the flush still needs an atomic commit across buckets.
- **The number as a payload prefix**, as segments do it. It would change what
  `val_len` means and exclude other flags. Slot overhead is cleaner after #131.
- **Undo by appending the old version again**, with no erase. Cheaper, but the
  aborted value stays on flash just below the restored one. If the restored
  slot rots, reads fall back to a value that was never committed.
- **Replacing `seg_owner` with an internal transaction.** The segment sweep
  appends one tombstone per orphan. A rollback would rewrite every bucket the
  object touched, up to 0.5 s each. Large writes outside a transaction keep
  `seg_owner`; inside one, their slots are numbered like any other.
- **Ownership tags and a garbage collector.** Fixes the leaks, but not updates
  that must change two live blobs together.

## 9. Steps

1. Agree on this proposal, amend D6, and merge PR #131.
2. `blob_db`: format, API, compaction and mount. Tests cut at every flash write
   of a transaction and of its recovery, in all three protection modes, with
   the small test master log so rotation is covered.
3. kvhash, kvdb and blobfs. Remove blobfs' intent. Leak checks after every cut.
4. persondb: creation, assign and revoke. Close B8.
5. Model container documents: transactions become the first pattern. Remove the
   `container_intent` skeleton, which was never implemented.

## 10. Open decisions

1. **Roll back at mount, or later?** Proposed: at mount, so a dead transaction
   never lingers. The rule in §3.3 would also allow postponing the rewrite to
   idle time, for products that cannot accept the longer mount. The dead slots
   then depend on one odd master record for longer.
2. **Deltas inside a transaction.** Proposed: write full slots first, and add
   deltas later if measurements ask for it.
3. **Bit numbers.** Bit 4 assumes PR #135 keeps bit 3. Whichever merges second
   takes the next one.
4. **Damaged transaction records in a protected store.** Proposed: treat them
   as damage, keep the transaction, and report an event. The alternative is to
   refuse the mount. That denies an attacker the partial transaction, but one
   lost master sector then stops the device.

## 11. Not verified

- Nothing is implemented. Code size and timing on hardware are not measured,
  and the line counts in §6 are of code that could go, not of a finished
  rewrite.
- The model leaves out payload rot, deltas, segmented objects and PR #135's
  volume resize.
- Known remaining hole: a master sector lost after a transaction so large that
  the log rotated in the middle of it. The other sector's newest record then
  says the transaction is open.
- Two faults at once are not covered: a cut inside a transaction together with
  damage to its begin record keeps the part that was written.
- To check in step 2: UBI can stand an older copy of a block back up. A master
  block must therefore not be relocated while a transaction is open, or that
  older copy could end on an odd record.
