# Design change proposal — transactions in `blob_db`

Status: **in progress** · 2026-12-23 · step 2 of §9, transactions in `blob_db`
itself, is implemented behind `CONFIG_BLOB_DB_TXN` (default `n`) on top of
PR #131; containers can take part in one through `ctxn`, see `doc/impl/l2_ctxn.md`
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
containers and of blobfs, and close the crash leaks that violate P7 in kvhash,
kvdb, blobfs and persondb. The gain in persondb is fewer broken states, not much
less code (§6.1). `rootreg` and single-key updates gain nothing and should not
use them (§6).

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
- **After an error that leaves an object half written**, the transaction is
  doomed too: further writes and the commit return `-ECANCELED`.

Rules for callers:

- **RAM copies of store state are stale after an abort.** A `logring` handle
  that appended inside the transaction must be reopened.
- **Do not take another library's lock inside a transaction** if that library
  calls `blob_db` while holding it. Today that is only the Zephyr `fs_*`
  adapter for blobfs; `blobfs_*` itself is fine.
- **Abort is for errors, not control flow.** It rewrites buckets (§7). Expected
  answers such as "not found", "exists" or "full" must be found before the first
  write. A container must not abort on them either, or it dooms its caller's
  transaction: `kvhash_del()` of a missing key is one case.
- **One exit.** A plain `return` between begin and the end leaves the store
  locked, and later calls on that thread nest inside a transaction that never
  commits.
- **A nested call is not durable when it returns 0**, only when the outermost
  commit does. `kvdb.h` and `blobfs.h` promise more today and must say so.
- **An interrupted removal did not happen.** After a rolled-back revoke, the
  card still works (§6.1, open decision 7).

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

The second copy goes into the other sector if the log rotated since the opening
record. That sector still ends on "open", and losing the newer one would
otherwise undo the commit.

Every master record carries the current `tx_seq`, so a ceiling update in the
middle of a transaction changes nothing.

The first write rotates the master log if fewer than 8 records are left. The
begin and closing records then normally share a sector, and the transaction
needs no erase of its own.

### 3.3 Which slots count

> A slot counts unless its number equals the odd `tx_seq` of the newest master
> record, and that transaction is not the one this session has open.

- **Reads** are unchanged when no transaction is dead: every slot counts, and
  the newest one wins. Inside a transaction its own slots are the newest, so it
  reads its own writes.
- **Compaction with T open** keeps, for each id, the newest slot from before T
  and the newest slot of T, tombstones of T included. The other slots go as
  they do today. Numbers stay in the slots, so compaction in AUTH mode still
  copies slots byte for byte. There is one exception: compaction that makes room
  for a new version of an id drops T's earlier slot of that id. Mount only
  guarantees room for two versions of a largest blob, and without this rule a
  transaction that writes one id twice would need three. If the append then
  fails, the transaction is doomed.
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
3. **Even, but the newest record is the only one with this value:** write it
   again, into the other sector if that one still ends on "open". A cut between
   the two closing records leaves this.
4. **In doubt** (§3.5 of the master-log proposal): the bucket scan that already
   raises the id ceiling also raises `tx_seq` above every number it finds.
   Slots with a higher number than the master knew stay: the record that closed
   their transaction is what was lost. A transaction the master calls open is
   closed as well if a slot with a higher number exists, since none begins
   before the one ahead of it is closed.

If a bucket cannot be compacted because it is damaged or holds a foreign slot,
its dead slots stay ignored by the rule in §3.3 and single operations keep
working, but every later begin returns `-EIO`. One bad bucket then stops every
operation that needs a transaction, in all layers (open decision 5).

## 4. Evidence: what the counter needs

The crash model runs random histories, cuts power at random writes (recovery
included), and checks every read after mount. Out of 20 000 histories per cell,
these ended in a forbidden state:

| Variant | cuts only | + 1 rotten record | + 2 rotten records | + 1 lost master sector |
|---|---:|---:|---:|---:|
| **As proposed** | 0 | 0 | 0 | 0 |
| Bare counter: valid if number ≤ committed, nothing removed | 15582 | 15525 | 15554 | 15574 |
| Compaction unaware of the open transaction | 1538 | 1556 | 1502 | 1515 |
| One closing record | 0 | 11998 | 274 | 1605 |
| The second closing record never changes sector (§3.2) | 0 | 0 | 113 | 1386 |
| Mount does not complete the pair (§3.4 rule 3) | 0 | 21 | 0 | 0 |
| Mount completes it, but always in the same sector (§3.4 rule 3) | 0 | 0 | 0 | 6 |
| Two bad records still roll back (§3.4 rule 2) | 0 | 0 | 10879 | 0 |
| A higher number on flash proves nothing (§3.4 rule 4) | 0 | 0 | 0 | 1 |
| Begin does not reserve log room (§3.2) | 0 | 0 | 0 | 0 |

The faults strike while no transaction is in flight. About one transaction in
seven writes enough records for the log to rotate inside it.

- "Number ≤ committed" **with** removal passes too. The two tests are
  equivalent once dead slots are removed; §3.3 uses equality because it needs
  no ordering.
- The model found rule 3 of §3.4. The first version of this design did not have
  it. That the second copy may belong in the other sector came out of the
  implementation; the model showed it once its transactions were long enough for
  the log to rotate inside.
- Reserving log room is no longer needed for safety, only to save an erase.
- **Why one record is not enough.** If the only commit record rots, mount sees
  T as open and removes its slots. Compaction may already have dropped the
  versions before T, and then the ids are gone, not merely old.

## 5. Protection

The design adds no new cryptography, no key and no nonce source.

| PR #131 rule | With transactions |
|---|---|
| The record MAC covers bytes 0..43 | `tx_seq` is at 40..43, so it is covered already |
| AEAD authenticates every clear byte before the ciphertext | the number is one of them; it needs no decryption to find a transaction's slots |
| AUTH tags the slot head and the payload | the tag input includes the number |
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
them, so the implementation sits on top of that PR and can only merge after it.

## 6. Does it simplify the upper layers?

Lines are code lines, without comments and blanks, in functions that exist only
to recover from a crash.

| Layer | Today | With transactions | Verdict |
|---|---|---|---|
| Model map (`l1_model_container.md`) | intent blob, 5-step protocol, roll-forward or back: 105 of 410 lines. Insert is 5 slot writes | no intent, no recovery, no abort path. 3 slot writes + 3 records | **much simpler** |
| Model list | the same: 100 of 504 lines. Insert is 6 slot writes | 4 slot writes + 3 records; both link directions change together | **much simpler** |
| blobfs | rename intent in the superblock, finished at mount and before each unlink or rename: about 120 of 690 lines, setup included. Three windows orphan a blob or a Map | rename is one `set` and one `del` in a transaction. The windows close | **much simpler** |
| persondb | person record and card index written in a fixed order, with a repair path; creation strands up to 46 blobs on a cut (B8, major) | adding is all or nothing, creation too (§6.1) | **safer, about the same size** |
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

**Renames across directories** do not need transactions. The intent already
records both directories. What is missing is a check that a directory is not
moved into its own subtree, and either design needs it.

**Large `destroy` calls** keep their resumable stamp. One transaction over
thousands of blobs would touch every bucket, and undoing it would rewrite them.

**Open PRs.** PR #126 has two halves: the fixed-size superblock stays useful,
and the separate intent blob would be removed again. PR #134 (`seq`) commits
with one write per mutation and does not need this.

### 6.1 persondb, operation by operation

A person's cards live in two maps: the record lists them, and the card index
resolves a card to its person. Two maps cannot change together today, so
persondb picks the order in which every cut denies access (rule F5).

| Operation | Today | With transactions |
|---|---|---|
| `card_assign` | record, then index. A cut leaves a card listed but dead, so a repeat must rewrite the index even if the card is listed | both or neither; a repeat has nothing to repair |
| `person_put`, `person_add` | record, then **every** card again. A cut or a full bucket leaves part of the cards dead | all or nothing, and only the added cards are written: a replace that keeps its 2 cards is 1 map write, not 3 (measured) |
| `open`, first time | registry entry, two maps, superblock last. A cut or an error strands up to 46 blobs at 8 000 persons | no store or a whole one |
| `destroy`, last two steps | superblock, then registry entry. `open` must recognise an entry without a superblock | both or neither; `open` reports that state as damage |
| moving a card to another person (new) | revoke, then assign; a cut leaves the card with nobody | one step |
| `card_revoke`, `person_delete` | index first, so the first write already denies. A cut leaves a card listed but dead, and only the form that names the person can finish the job | both or neither; repeating either form works. An interrupted revoke did not happen: the card still works |
| permissions, rename, validity, progress | one map write | keep as today |
| `destroy` of the maps, fill batches, mutate rounds | resumable | keep as today: they touch nearly every bucket |

- **The price is rule F5.** Today every cut inside a revoke denies. With a
  transaction, a cut or an error leaves the card working until the call is
  repeated. A cut just before the first write does that today as well, so a
  caller already has to treat a revoke without a success as not done.
- **It is all or none.** Keeping today's order for revoke alone would keep the
  state "listed but not indexed", and with it the repair code in `card_assign`
  and `person_put`.
- **It is not much less code.** In a prototype, the record and card functions
  went from 136 to 129 code lines. What goes is the ordering argument, the
  repair path and half of the text that explains them. The prototype stubs the
  transaction calls, so it shows the code and the normal behaviour, not crash
  safety.
- **One bug comes first.** `person_put` takes a card from its holder and leaves
  the holder's record listing it. As long as it does, "listed" does not mean
  "indexed", and the repair path has to stay. `card_revoke_from` stays either
  way: naming the person also protects against revoking someone else's card.

## 7. Cost

| | Cost |
|---|---|
| A store that never runs one | no extra flash access; feature off: no code |
| A committed transaction | 3 master records (48 B each, 64 B protected), no erase, plus 4 B per slot |
| Log rotation (one erase) | every 27 transactions on 4 KB sectors, 454 on 64 KB (20 and 340 protected) |
| Rollback, at abort or mount | one pass over the slot headers, and **one bucket rewrite per bucket touched** |
| RAM | the counter, the depth and a flag: a few bytes, independent of the transaction's size (P3) |

- **Rollback is the expensive case.** On the nRF5340-DK's 64 KB sectors, an
  update that compacts takes 0.69 s on average with the default UBI backend and
  2.68 s on `flash_area` (`app_perf_blob_db/RESULTS.md`). A cut inside a
  transaction that touched three buckets therefore adds about 2 s, or 8 s, to the
  next mount.
- **Creating a large store is the worst small transaction.** persondb at 8 000
  persons writes 48 blobs with consecutive ids, so into 48 buckets. A cut there
  costs about 33 s at the next mount, once. Today it costs nothing but leaks.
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
  object touched, about 0.7 s each. Large writes outside a transaction keep
  `seg_owner`; inside one, their slots are numbered like any other.
- **Ownership tags and a garbage collector.** Fixes the leaks, but not updates
  that must change two live blobs together.

## 9. Steps

1. Agree on this proposal, amend D6 (done), and merge PR #131.
2. **Done.** `blob_db`: format, API, compaction and mount
   (`doc/impl/l1_bucketlog.md` §3.8, §5.1, §6.3). The tests
   (`tests/lib/blob_db/src/txn.c`) cut the power across the writes and erases of
   a transaction and of its recovery, in all three protection modes, on both
   backends, and with the small test master log.
3. kvhash, kvdb and blobfs. Remove blobfs' intent. Leak checks after every cut.
   Drafted: kvhash and logring calls take part in a `ctxn`
   (`doc/impl/l2_ctxn.md`), which an application opens around them.
4. persondb: fix the card ownership bug first, then creation, assign, revoke,
   put and delete (§6.1). Close B8.
5. Model container documents: transactions become the first pattern. Remove the
   `container_intent` skeleton, which was never implemented.

## 10. Open decisions

Where step 2 had to choose (1 to 5), it took what is proposed here.

1. **Roll back at mount, or later?** Proposed: at mount, so a dead transaction
   never lingers. The rule in §3.3 would also allow postponing the rewrite to
   idle time, for products that cannot accept the longer mount. The dead slots
   then depend on one odd master record for longer.
2. **Deltas inside a transaction.** Proposed: write full slots first, and add
   deltas later if measurements ask for it.
3. **Bit numbers.** Bit 4 assumes PR #135 keeps bit 3. Whichever merges second
   takes the next one.
4. **Damaged transaction records in a protected store.** Proposed: treat them
   as damage, keep the transaction, and log it. The alternative is to
   refuse the mount. That denies an attacker the partial transaction, but one
   lost master sector then stops the device.
5. **A bucket that cannot be rolled back.** Proposed: begin fails until a
   format. The alternative is to remember several dead numbers, so that one
   damaged bucket does not stop transactions everywhere.
6. **Who needs the feature.** blobfs and persondb can only drop their own crash
   code if they require `CONFIG_BLOB_DB_TXN` and refuse a store formatted
   without it.
7. **An interrupted revoke in persondb.** Proposed: it did not happen, and F5
   becomes "old state or new state". The alternative keeps "every cut denies"
   and gives up most of the gain in persondb.

## 11. Not verified

- Code size and timing on hardware are not measured. All tests run on
  `native_sim`.
- The line counts in §6 are of code that could go, not of a finished rewrite.
- The model leaves out payload rot, deltas, segmented objects and PR #135's
  volume resize. The library's own tests cover large objects, and deltas around
  a transaction.
- Two faults at once are not covered: a cut inside a transaction together with
  damage to its opening record keeps the part that was written.
- UBI can stand an older copy of a block back up. The backend therefore does not
  relocate a master block while a transaction is open; no test forces that case.
