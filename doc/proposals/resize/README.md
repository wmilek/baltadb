# Evidence for the volume-resize proposal

**This is not project code and is not built by CMake.** It exists so the
capacity, write-cost, crash-safety and code-size figures in
`doc/proposals/2026-12-20-volume-resize.md` can be re-derived instead of
taken on trust.

```
python3 doc/proposals/resize/sim_resize.py > doc/proposals/resize/RESULTS.md   # 20 seeds, several minutes on 4 cores
python3 doc/proposals/resize/sim_resize.py --quick                             # 2 seeds, under a minute
python3 -I doc/proposals/resize/crash_model.py --seeds 1000                    # narrow configuration
python3 -I doc/proposals/resize/crash_model.py --seeds 1000 --cap 10 --cut-window 8 --no-enospc-reset   # wide
sh doc/proposals/resize/measure.sh                                             # needs arm-none-eabi-gcc
```

The Python scripts use the standard library only.

| File | What it is |
|---|---|
| `sim_resize.py` | bucket-fill simulation: each placement rule (rehash, linear hashing, jump, anchored jump, two epoch rules, sub-bucket redirect with its policies and variants) through five experiments: how full "full" is, grow a full store once, grow on demand, no resize, grow then churn |
| `RESULTS.md` | its output, 20 seeds, with 95 % intervals |
| `crash_model.py` | randomised crash model of the redirect move protocol: the proposed rules, batched moves, and one variant per rule switched off |
| `CRASH_RESULTS.md` | its output, 1000 seeds, in two configurations, with the cut and `-ENOSPC` rates |
| `resolvers.c` | the id → bucket resolvers, written as they would sit in `blob_db.c`, arithmetic only; the redirect resolver also gated on the feature bit and the header magic |
| `measure.sh` | compiles `resolvers.c` for Cortex-M33 at `-Os`, and prints each function's size and how many 64-bit divisions it calls |

## Caveats

These are repeated from the proposal (§5.7, §8).

- **The simulation compares rules; it does not predict a device.**
  - It models fixed-capacity LEBs, append-only logs and compaction.
  - It does not model time, wear, write alignment beyond the slot size,
    or large-payload segments.
  - Writes are inserts of fresh ids, with no rebinds and no growth of
    existing blobs.
- **"Full" is a stop rule:** 10 failed writes in the last 1 000.
  Experiment 0 measures it against the instantaneous failure rate. On
  4 KB blocks it fires near a 1 % rate (0.9–1.7 %). On 64 KB blocks a
  1 000-write window spans several points of fill, so it fires 2–5
  points after the 1 % point, at 2.4 % for `id % n` and 7.6 % for
  move-on-full. The bias differs between rules.
- **The 4 KB mixed workload caps payloads at 1 962 B,** today's limit for a
  3 968 B UBI LEB. A store with the redirect bit is limited to 1 946 B;
  about 0.3 % of the payloads lie between.
- **The mixed payload sizes are assumptions** (log-normal, median 120 B
  or 400 B, σ = 1). No application's profile was replayed, and the
  mixed-payload gains depend on it.
- **The stream rebalance keeps per-LEB projections in arrays.** A device
  implementation must recompute them (proposal §7.5). The "no per-LEB
  state" variant models a device that keeps none.
- **Moves commit once per home per source,** which on a device needs the
  batch's pending set (proposal §7.4). The "a commit per move" variant
  shows the cost without it.
- **The crash model works at the logical level:**
  - an append or a LEB replace is atomic;
  - torn bytes (a torn bucket header included), UBI damage and reverts
    are not modelled;
  - neither are grow, shrink, `erase_all` or segments.

  A LEB holds a fixed number of slots of any size. A cut is armed on 15 %
  of operations but fires on about 5 % (narrow) or 3 % (wide). Rare
  failures (the CLOCK variant, 2 seeds in 1 000) need about 1 000 seeds;
  a run with fewer marks a missed one `UNEXPECTED` and exits 1.
- **`measure.sh` measures only the resolver arithmetic.** The redirect
  table is read with the header read that a lookup already makes. The
  4–7 KB estimate for the whole feature in the proposal (§9) is not
  measured here, because no implementation exists.
