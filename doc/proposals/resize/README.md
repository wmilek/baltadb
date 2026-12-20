# Evidence for the volume-resize proposal

**This is not project code and is not built by CMake.** It exists so the
capacity, write-cost, crash-safety and code-size figures in
`doc/proposals/2026-12-20-volume-resize.md` can be re-derived instead of
taken on trust.

```
python3 doc/proposals/resize/sim_resize.py > doc/proposals/resize/RESULTS.md   # 20 seeds, ~2 min on 4 cores
python3 doc/proposals/resize/sim_resize.py --quick                             # 2 seeds
python3 doc/proposals/resize/crash_model.py --seeds 1000                       # ~2 min
python3 doc/proposals/resize/crash_model.py --seeds 1000 --cap 10 --cut-window 8 --no-enospc-reset
sh doc/proposals/resize/measure.sh                                             # needs arm-none-eabi-gcc
```

The Python scripts use the standard library only.

| File | What it is |
|---|---|
| `sim_resize.py` | bucket-fill simulation: each placement rule (rehash, linear hashing, jump, anchored jump, two epoch rules, sub-bucket redirect with its policies) through four experiments: grow a full store once, grow on demand, no resize, grow then churn |
| `RESULTS.md` | its output, 20 seeds, with 95 % intervals |
| `crash_model.py` | randomised crash model of the redirect move protocol: the proposed rules, and one variant per rule switched off |
| `CRASH_RESULTS.md` | its output, 1000 seeds, in two configurations |
| `resolvers.c` | the id → bucket resolvers, written as they would sit in `blob_db.c`, arithmetic only |
| `measure.sh` | compiles `resolvers.c` for Cortex-M33 at `-Os`, and prints each function's size and how many 64-bit divisions it calls |

## Caveats

These are repeated from the proposal (§5.7, §8).

- **The simulation compares rules; it does not predict a device.**
  - It models fixed-capacity LEBs, append-only logs and compaction.
  - It does not model time, wear, write alignment beyond the slot size,
    or large-payload segments.
  - Writes are inserts of fresh ids, with no rebinds and no growth of
    existing blobs.
- **"Full" is a stop rule:** 10 failed writes in the last 1 000. It fires
  at a mean failure rate of about 0.4–1 %, before a 1 % rate would, and
  applies to every rule alike.
- **The mixed payload sizes are assumptions** (log-normal, median 120 B
  or 400 B, σ = 1). No application's profile was replayed, and the
  mixed-payload gains depend on it.
- **The stream rebalance keeps per-LEB projections in arrays.** A device
  implementation must recompute them or keep them compactly (proposal
  §7.5).
- **The crash model works at the logical level:**
  - an append or a LEB replace is atomic;
  - torn bytes, UBI damage and reverts are not modelled;
  - neither are grow, shrink, `erase_all` or segments.

  A LEB holds a fixed number of slots of any size.
- **`measure.sh` measures only the resolver arithmetic.** The redirect
  table is read with the header read that a lookup already makes. The
  4–7 KB estimate for the whole feature in the proposal (§9) is not
  measured here, because no implementation exists.
