# Crash model for the transactions proposal

**This is not project code and is not built by CMake.** It exists so the
claims in `doc/proposals/2026-12-23-blob-db-transactions.md` §4 can be
re-derived instead of taken on trust.

```
python3 doc/proposals/transactions/crash_model.py 5000 1    # runs, seed; about 30 s
```

It runs random histories of updates, deletes, transactions, commits and
aborts, cuts power at a random flash write (which then lands, does not land,
or tears), mounts, and compares what the store reads with what the contract
allows. Recovery is cut too. Two of the fault columns rot master records and
one loses a whole master sector, each while the store is unmounted with no
transaction in flight.

20 000 histories per cell, seed 7 (about 2 minutes on 4 cores). Each number is a
count of histories that ended in a state the contract forbids:

| Variant | cuts only | 1 record | 2 records | 1 sector |
|---|---:|---:|---:|---:|
| **proposed** | 0 | 0 | 0 | 0 |
| one closing record | 0 | 11998 | 274 | 1605 |
| mount does not complete a pair of closing records | 0 | 21 | 0 | 0 |
| two bad records after an open one still roll back | 0 | 0 | 10879 | 0 |
| a higher number on flash proves nothing | 0 | 0 | 0 | 1 |
| no sweep: a slot counts iff its number <= the committed one | 15582 | 15525 | 15554 | 15574 |
| sweep, and a slot counts iff its number <= the committed one | 0 | 0 | 0 | 0 |
| compaction unaware of the open transaction | 1538 | 1556 | 1502 | 1515 |
| begin does not reserve log room | 0 | 0 | 0 | 0 |
| the closing records stay in one sector | 0 | 0 | 113 | 1386 |
| mount does not replace a sector that ends on an open one | 0 | 0 | 0 | 6 |

Not modelled: payload rot, delta slots, segmented objects, the id and nonce
ceilings, UBI standing an older copy of a block back up, the redirect map of
the volume-resize proposal, and any fault that strikes while a transaction is
in flight.
